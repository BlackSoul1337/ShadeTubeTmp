#include "ui/ScrollPhysics.h"

#include <algorithm>
#include <cmath>

namespace st::ui {

namespace {
// Android's fling curve (OverScroller / Scroller's spline; Flutter's ClampingScrollSimulation, which reproduces it):
// a fling at v lasts T = exp(ln(0.35 |v| / (friction * k)) / (rate - 1)) seconds, travels |v| T / 3.065 in all, along
// f(s) = 1.2 s^3 - 3.27 s^2 + 3.065 s of that, s = t / T, at the speed f'(s) = 3.6 s^2 - 6.54 s + 3.065 times the
// average. f' is lowest at s = 0.908 (6.54 / 7.2), about 3 % of the start: the fling ends there, slowing down all the
// way and resting at once instead of creeping on.
constexpr double kDecelerationRate = 2.358201815;   // ln(0.78) / ln(0.9)
constexpr double kFrictionScale = 61774.04968 * 0.84;
constexpr double kStartSpeed = 3.065;               // f'(0)
constexpr double kEnd = 6.54 / 7.2;
double splineAt(double s) { return ((1.2 * s - 3.27) * s + 3.065) * s; }
double splineSpeed(double s) { return (3.6 * s - 6.54) * s + 3.065; }
const double kEndTravel = splineAt(kEnd);           // ~0.985 of the curve's distance
} // namespace

double ScrollPhysics::omegaFor(ScrollFeel f) const {
    switch (f) {
    case ScrollFeel::Wheel: return tuning_.wheelOmega;
    case ScrollFeel::Precision: return tuning_.precisionOmega;
    case ScrollFeel::Follow: return tuning_.followOmega;
    default: return tuning_.glideOmega;
    }
}

double ScrollPhysics::accel() const {
    const double over = std::max(0.0, streak_ - tuning_.freeNotches);
    return std::min(tuning_.maxAccel, 1.0 + tuning_.accelPerNotch * over);
}

void ScrollPhysics::settleCheck() {
    if (std::abs(x_ - t_) <= tuning_.settleDistance && std::abs(v_) <= tuning_.settleVelocity) {
        x_ = t_;
        v_ = 0;
        moving_ = false;
    } else {
        moving_ = true;
    }
}

void ScrollPhysics::advance(double nowMs) {
    if (!moving_) {
        base_ = std::max(base_, nowMs);
        return;
    }
    if (nowMs <= base_) return;
    if (fling_) {
        base_ = nowMs;
        const double s = std::min(kEnd, (nowMs - flingStart_) * 0.001 / flingDur_);
        x_ = flingX0_ + flingDir_ * flingDist_ * splineAt(s);
        v_ = flingDir_ * flingDist_ / flingDur_ * splineSpeed(s);
        const bool atBound = x_ <= lo_ || x_ >= hi_;
        if (atBound || s >= kEnd) {
            x_ = t_ = std::clamp(x_, lo_, hi_);
            v_ = 0;
            moving_ = fling_ = false;
        }
        return;
    }
    const double dt = (nowMs - base_) * 0.001;
    base_ = nowMs;
    // Critically damped spring toward t_, exact for any dt: e(t) = (e0 + (v0 + w e0) t) e^(-w t).
    const double w = omega_, e0 = x_ - t_, c = v_ + w * e0, k = std::exp(-w * dt);
    x_ = t_ + (e0 + c * dt) * k;
    v_ = (v_ - w * c * dt) * k;
    // Past a bound (only after a reversal or a change of feel; from rest it never overshoots): hard stop there.
    if (x_ < lo_) {
        x_ = lo_;
        v_ = 0;
    } else if (x_ > hi_) {
        x_ = hi_;
        v_ = 0;
    }
    settleCheck();
}

void ScrollPhysics::setBounds(float lo, float hi, double nowMs) {
    if (hi < lo) hi = lo;
    if (lo == lo_ && hi == hi_) return;
    advance(nowMs);
    lo_ = lo;
    hi_ = hi;
    const bool outside = x_ < lo_ || x_ > hi_;
    if (outside) {
        x_ = std::clamp(x_, lo_, hi_);
        v_ = 0;
    }
    t_ = std::clamp(t_, lo_, hi_);
    if (fling_) {   // the content changed under a fling: it goes on within the new range, or stops at its end
        if (!outside) {
            // The planned stop still inside the new range: the fling goes on as it was. A list re-laid out under it
            // (or lyrics growing a line every frame) would otherwise restart the curve at the lower speed each time,
            // and each restart travels less than the rest of the first one. Only an end that now cuts it short re-plans.
            const double stopAt = flingX0_ + flingDir_ * flingDist_ * kEndTravel;
            if (stopAt >= lo_ && stopAt <= hi_) {
                t_ = stopAt;
                return;
            }
            planFling(v_);   // eased into the new end
            return;
        }
        t_ = x_;
        moving_ = fling_ = false;
        return;
    }
    if (moving_ || x_ != t_) settleCheck();
}

void ScrollPhysics::retarget(double target, double omega, ScrollFeel feel, double nowMs) {
    advance(nowMs);
    fling_ = false;   // a spring takes over from where the fling is, with its speed
    t_ = std::clamp(target, lo_, hi_);
    omega_ = omega;
    feel_ = feel;
    if (instant_) {
        x_ = t_;
        v_ = 0;
        moving_ = false;
        return;
    }
    settleCheck();
}

bool ScrollPhysics::wheel(float notches, float step, double nowMs) {
    if (notches == 0 || !(step > 0)) return false;
    advance(nowMs);
    const double n = notches;
    const bool fractional = std::abs(n - std::round(n)) > 1e-3;
    const bool precise = fractional || nowMs < precisionUntil_;
    const double delta = -n * step;   // a notch away from the user (positive) scrolls toward the start
    const double before = t_;
    if (precise) {
        // Touchpad / high-resolution wheel: the target follows the deltas 1:1, the spring only smooths their rhythm.
        precisionUntil_ = nowMs + tuning_.precisionHoldMs;
        lastDir_ = 0;
        streak_ = 0;
        retarget(t_ + delta, tuning_.precisionOmega, ScrollFeel::Precision, nowMs);
        return t_ != before;
    }
    const int dir = delta > 0 ? 1 : -1;
    // Reversing while the content still travels the other way: start from where it is, not from the far target.
    const bool reversing = (t_ - x_) * dir < -0.5;
    if (dir == lastDir_ && !reversing && nowMs - lastNotchAt_ <= tuning_.accelWindowMs) {
        // part of a fast run: accel() reflects the notches before this one
    } else {
        streak_ = 0;
    }
    const double factor = accel();
    streak_ += std::abs(std::round(n));
    lastDir_ = dir;
    lastNotchAt_ = nowMs;
    retarget((reversing ? x_ : t_) + delta * factor, tuning_.wheelOmega, ScrollFeel::Wheel, nowMs);
    return t_ != before;
}

void ScrollPhysics::glideTo(float y, ScrollFeel feel, double nowMs) { retarget(y, omegaFor(feel), feel, nowMs); }

void ScrollPhysics::snap(float y) {
    x_ = t_ = std::clamp(static_cast<double>(y), lo_, hi_);
    v_ = 0;
    moving_ = fling_ = false;
}

bool ScrollPhysics::drag(float delta, double nowMs) {
    advance(nowMs);
    const double before = x_;
    x_ = t_ = std::clamp(x_ + delta, lo_, hi_);
    v_ = 0;
    moving_ = fling_ = false;
    feel_ = ScrollFeel::Touch;
    lastDir_ = 0;
    streak_ = 0;
    return x_ != before;
}

void ScrollPhysics::fling(float velocity, double nowMs) {
    advance(nowMs);
    const double vmax = tuning_.flingMaxVelocity / dpPerDip_;
    const double v = std::clamp(static_cast<double>(velocity), -vmax, vmax);
    if (instant_ || std::abs(v) < tuning_.flingMinVelocity / dpPerDip_) return;
    if ((v < 0 && x_ <= lo_) || (v > 0 && x_ >= hi_)) return;   // pushed against the end it rests on
    base_ = std::max(base_, nowMs);
    planFling(v);
    feel_ = ScrollFeel::Touch;
    moving_ = fling_ = true;
}

// A fling from x_ at velocity v, from base_, along Android's curve. One that would run past an end ends on it instead:
// the same curve over a shorter distance and time, so it still starts at the finger's speed and slows down into the
// end (a short list, a settings page, used to stop dead against its end or creep up to it).
void ScrollPhysics::planFling(double v) {
    const double speed = std::abs(v);
    double dur = std::exp(std::log(0.35 * speed / (tuning_.flingFriction * kFrictionScale / dpPerDip_)) / (kDecelerationRate - 1));
    double dist = speed * dur / kStartSpeed;
    const double end = v > 0 ? hi_ : lo_;
    const double room = std::abs(end - x_);
    if (dist * kEndTravel > room) {
        dist = room / kEndTravel;
        dur = std::max(0.02, kStartSpeed * dist / speed);
    }
    flingDir_ = v > 0 ? 1 : -1;
    flingDist_ = dist;
    flingDur_ = std::max(0.001, dur);
    flingX0_ = x_;
    flingStart_ = base_;
    v_ = v;
    // Where it comes to rest (target(): reveals, saved offsets).
    t_ = std::clamp(x_ + flingDir_ * dist * kEndTravel, lo_, hi_);
}

void ScrollPhysics::stop(double nowMs) {
    advance(nowMs);
    if (!moving_) return;
    t_ = x_;
    v_ = 0;
    moving_ = fling_ = false;
}

} // namespace st::ui
