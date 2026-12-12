#pragma once
// A phone's sideways swipe on one row of a list, as music apps have it: a track slid right goes into the queue, a
// queued song slid left leaves it. The list's onWheel hands over the finger's horizontal steps (touch only:
// Window_android turns a sideways drag into horizontal wheel notches of touch::kNotchDip, > 0 when the finger goes
// left). The row follows the finger; past the threshold the action arms with a light vibration; when the finger lifts,
// an armed action runs and the row slides back.
#include "ui/Anim.h"

#include <algorithm>
#include <cmath>
#include <functional>

namespace st::ui {

class RowSwipe {
public:
    static constexpr float kThreshold = 88;   // DIP the row moves before letting go acts
    static constexpr float kMax = 180;        // the row stops following past this (DIP)

    RowSwipe() = default;
    RowSwipe(const RowSwipe&) = delete;
    RowSwipe& operator=(const RowSwipe&) = delete;
    ~RowSwipe() { touch::dropRelease(this); }

    // A horizontal wheel step over `row` (dx in notches, as onWheel gets it). `right` / `left`: the directions this row
    // has an action for. False when it is no swipe of this list (no action that way, a mouse or touchpad, no row): the
    // step goes on to the parent.
    bool step(int row, float dx, bool right, bool left) {
        if (!touch::active() || row < 0) return false;
        const float d = -dx * touch::kNotchDip;   // > 0: the finger went right
        started_ = false;
        if (!live_ || row_ != row) {
            if (d == 0 || (d > 0 && !right) || (d < 0 && !left)) return false;
            started_ = true;
            row_ = row;
            live_ = true;
            right_ = right;
            left_ = left;
            x_ = 0;
            armed_ = false;
            touch::onRelease(this, [this](bool cancelled) { release(cancelled); });
        }
        x_ = std::clamp(x_ + d, left_ ? -kMax : 0.f, right_ ? kMax : 0.f);
        const bool past = std::abs(x_) >= kThreshold;
        if (past != armed_) {
            armed_ = past;
            if (past) touch::haptic();
        }
        back_.snap(x_);
        return true;
    }

    // The last step began a new swipe (a new finger, or another row): the list notes the row's item now.
    bool started() const { return started_; }
    // The row being moved (or sliding back), -1: none.
    int row() const { return live_ || back_.running() ? row_ : -1; }
    // How far it is moved (DIP, > 0: to the right).
    float offset() const { return live_ ? x_ : back_.value(); }
    // 0..1: how close it is to arming.
    float reach() const { return std::min(1.f, std::abs(offset()) / kThreshold); }
    bool armed() const { return live_ && armed_; }
    // Forget the row (the list was rebuilt under it).
    void reset() {
        touch::dropRelease(this);
        live_ = armed_ = started_ = false;
        back_.snap(0);
        row_ = -1;
    }

    // Letting go past the threshold: the row and the direction (+1: right, -1: left). Runs after the finger lifted.
    std::function<void(int row, int dir)> onAction;

private:
    void release(bool cancelled) {
        live_ = false;
        back_.snap(x_);
        back_.to(0, motion::medium, Ease::Decelerate);
        frame::requestNext();
        const bool act = armed_ && !cancelled;
        armed_ = false;
        if (act && onAction) {
            const auto fn = onAction;   // the handler may change the list
            fn(row_, x_ > 0 ? 1 : -1);
        }
    }

    int row_ = -1;
    bool live_ = false, armed_ = false, right_ = false, left_ = false, started_ = false;
    float x_ = 0;
    Anim back_;
};

} // namespace st::ui
