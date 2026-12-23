#pragma once

#include "ui/delete_guard.hpp"

#include <chrono>
#include <string>
#include <string_view>
#include <utility>

namespace takt4::ui {

/// **A press that has to be meant**: the first arms it, and the second carries it out — a LOAD
/// over a show that is saved nowhere else.
///
/// Let go of after a few seconds, and by its owner at anything else the operator does (`clear`): a
/// press armed in the afternoon is not to be carried out by the first click of the evening. And the
/// second click of a double-click is the same press, not a second one.
class Armed {
public:
    static constexpr double kSeconds = 6.0;

    /// A press on `what` at `now`, in seconds on any steady clock: true when it is the second.
    bool press(std::string what, double now) {
        if (what_ == what && now < until_) {
            if (now - at_ < std::chrono::duration<double>(DeleteGuard::interval()).count()) {
                at_ = now; // and a third click as quick is the same press still
                return false;
            }
            clear();
            return true;
        }
        what_ = std::move(what);
        at_ = now;
        until_ = now + kSeconds;
        return false;
    }
    void clear() { what_.clear(); }
    bool any() const noexcept { return !what_.empty(); }
    bool is(std::string_view what) const noexcept { return !what.empty() && what_ == what; }
    /// Lets go of it once its time is up: true when it has just been.
    bool lapse(double now) {
        if (what_.empty() || now < until_) {
            return false;
        }
        clear();
        return true;
    }

private:
    std::string what_;
    double at_ = 0.0;
    double until_ = 0.0;
};

} // namespace takt4::ui
