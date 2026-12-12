#pragma once
// Smooth-scroll physics (one axis), shared by every scrolling surface (ScrollView, the queue / friend panels, the
// lyrics views, the command palette). Standalone: no Windows or UI headers, time is passed in (ms), so tests step it
// deterministically.
//
// Model: the position follows a target through a critically damped spring (x'' = -w^2 (x - T) - 2w x'). Input moves
// the target; position and velocity carry over, so a retarget never restarts a curve or jerks the velocity. The
// spring is solved in closed form for the elapsed time, so the motion is the same at 60, 144 or uneven frame rates.
// From rest it never overshoots its target; a position past a bound is clamped and its velocity dropped (hard stop).
// Each kind of input has its own stiffness w (ScrollFeel): a notched wheel glides (~180 ms), a precision touchpad /
// high-resolution wheel follows nearly 1:1, the keyboard and scrollTo glide a little slower, the lyrics follow slowest.
// Touch is direct: a finger drags the position itself (no spring, no lag), and a lift with speed flings it on along
// Android's own fling curve (OverScroller's spline, as Flutter's ClampingScrollSimulation writes it in closed form):
// a quick start that comes to rest in a set time, so it never creeps the last few DIPs. A fling that would pass a
// bound runs the same curve shortened to end there.
#include <cstdint>

namespace st::ui {

enum class ScrollFeel {
    Wheel,       // notched mouse wheel: ~180 ms glide, fast consecutive notches accelerate
    Precision,   // touchpad / high-resolution wheel (deltas below one notch): light smoothing, ~1 frame of lag
    Glide,       // keyboard, scrollbar track clicks, scrollTo(animate), focus reveal: ~250 ms
    Follow,      // automatic following (lyrics on the active line): ~420 ms
    Touch,       // a finger: dragged 1:1, then flung
};

class ScrollPhysics {
public:
    struct Tuning {
        // Spring stiffness per feel (1/s). Settling to 95 % takes about 4.74 / w from rest.
        double wheelOmega = 27, precisionOmega = 120, glideOmega = 22, followOmega = 11;
        // Notch acceleration: notches less than accelWindowMs apart in one direction (a spin, ~13+ notches/s) build a
        // streak; past freeNotches each one adds accelPerNotch to the step, up to maxAccel times the step. Unhurried
        // scrolling never accelerates.
        double accelWindowMs = 80, accelPerNotch = 0.12, maxAccel = 2.5;
        int freeNotches = 3;
        // A delta below one notch marks the device as a precision one; it stays so while its deltas keep coming.
        double precisionHoldMs = 400;
        // Settled when this close (DIP) and this slow (DIP/s): the position lands exactly on the target.
        double settleDistance = 0.2, settleVelocity = 12;
        // A fling: Android's scroll friction (ViewConfiguration.getScrollFriction: the higher, the shorter a fling),
        // the speed below which it does not start, and the fastest one (DIP/s; ViewConfiguration: 50 and 8000 dp/s).
        double flingFriction = 0.015, flingMinVelocity = 40, flingMaxVelocity = 8000;
    };

    ScrollPhysics() = default;
    explicit ScrollPhysics(const Tuning& t) : tuning_(t) {}
    const Tuning& tuning() const { return tuning_; }
    void setTuning(const Tuning& t) { tuning_ = t; }
    // Android dp per DIP (the phone's DIP is 1.1 dp times the zoom), for every instance: a fling's friction and its
    // speed limits are Android's in dp, so the same flick travels the same distance on screen as in other apps.
    static void setDpPerDip(double v) { dpPerDip_ = v > 0 ? v : 1; }
    // Reduce motion: every move lands at once (no glide).
    void setInstant(bool on) { instant_ = on; }
    bool instant() const { return instant_; }

    // Range of the position. Narrowing it clamps target and position (a position that has to move loses its velocity:
    // content shrinking under a scrolled view follows the end, it doesn't bounce).
    void setBounds(float lo, float hi, double nowMs);
    float lo() const { return static_cast<float>(lo_); }
    float hi() const { return static_cast<float>(hi_); }

    // Evaluates the motion at `nowMs`. Times before the last input / evaluation are ignored (the state stays).
    void advance(double nowMs);
    float position() const { return static_cast<float>(x_); }
    float velocity() const { return static_cast<float>(v_); }   // DIP per second
    float target() const { return static_cast<float>(t_); }
    bool moving() const { return moving_; }
    ScrollFeel feel() const { return feel_; }

    // Wheel input: `notches` in WHEEL_DELTA units (1 = one notch away from the user, i.e. toward the start; fractional
    // = precision device), `step` DIP per notch. Notched input accumulates on the in-flight target (reversing starts
    // from the current position) and accelerates when fast; precision input moves the target 1:1. Returns false when
    // the target could not move (at that bound, zero step).
    bool wheel(float notches, float step, double nowMs);
    // Programmatic / keyboard move toward `y` (clamped to the bounds) with the given feel.
    void glideTo(float y, ScrollFeel feel, double nowMs);
    // Jump: position = target = y, no velocity (scrollbar thumb drag, restoring a page, drag autoscroll).
    void snap(float y);
    // Touch: the position moves by `delta` DIP at once, clamped (a finger dragging the content). Stops any motion.
    // False when it could not move.
    bool drag(float delta, double nowMs);
    // The finger lifted at `velocity` DIP/s (the position's direction): it glides on and slows down to rest. One that
    // would run past a bound comes to rest on it, a little sooner. Too slow, or against the bound it rests on: no fling.
    void fling(float velocity, double nowMs);
    bool flinging() const { return moving_ && fling_; }
    // A finger came down: whatever moves stops where it is.
    void stop(double nowMs);
    // True while the last wheel input came from a precision device (for tests / logs).
    bool precisionActive(double nowMs) const { return nowMs < precisionUntil_; }
    // Current notch acceleration factor (1 = none), as the next fast notch in the same direction would get it.
    double accel() const;

private:
    void retarget(double target, double omega, ScrollFeel feel, double nowMs);
    double omegaFor(ScrollFeel f) const;
    void settleCheck();

    Tuning tuning_;
    static inline double dpPerDip_ = 1;
    double x_ = 0, v_ = 0, t_ = 0;   // position, velocity (DIP/s), target
    double omega_ = 27;
    double base_ = 0;                // time (ms) the state above belongs to
    double lo_ = -1e30, hi_ = 1e30;
    bool moving_ = false, instant_ = false;
    ScrollFeel feel_ = ScrollFeel::Wheel;
    // Wheel history
    double lastNotchAt_ = -1e30, precisionUntil_ = -1e30;
    int lastDir_ = 0;
    double streak_ = 0;              // notches of the current fast run before the next one
    // Fling (moving_ && fling_): x = x0 + dir * dist * f(t / dur) since flingStart_ (planFling)
    bool fling_ = false;
    double flingX0_ = 0, flingDir_ = 1, flingDist_ = 0, flingDur_ = 0, flingStart_ = 0;   // flingDur_: seconds
    void planFling(double v);
};

} // namespace st::ui
