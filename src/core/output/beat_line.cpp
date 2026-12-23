#include "core/output/beat_line.hpp"

#include <algorithm>
#include <cmath>

namespace takt4::output {

BeatLine::Fit BeatLine::fit() const noexcept {
    // From the newest beat, so that no precision goes on how long the run has been going.
    const Point& newest = points_[count_ - 1];
    double beats = 0.0;
    double moments = 0.0;
    for (std::size_t i = 0; i < count_; ++i) {
        beats += points_[i].beat - newest.beat;
        moments += points_[i].moment - newest.moment;
    }
    const auto n = static_cast<double>(count_);
    beats /= n;
    moments /= n;
    double both = 0.0;
    double squares = 0.0;
    for (std::size_t i = 0; i < count_; ++i) {
        const double beat = points_[i].beat - newest.beat - beats;
        both += beat * (points_[i].moment - newest.moment - moments);
        squares += beat * beat;
    }
    Fit out;
    out.period = both / squares; // each beat is at least one past the last, so never by nothing
    out.moment = newest.moment + moments - out.period * beats;
    return out;
}

double BeatLine::startAt(double moment) noexcept {
    points_[0] = Point{0.0, moment};
    count_ = 1;
    wasFar_ = false;
    return moment;
}

bool BeatLine::startsAnother(double moment, double off, double period) noexcept {
    if (!(std::abs(off) > kFar)) {
        wasFar_ = false;
        return false;
    }
    const bool late = off > 0.0;
    if (!wasFar_ || wasLate_ != late) {
        wasFar_ = true;
        wasLate_ = late;
        farMoment_ = moment;
        return false;
    }
    const double first = farMoment_;
    (void)startAt(first);
    points_[1] = Point{std::max(1.0, std::round((moment - first) / period)), moment};
    count_ = 2;
    return true;
}

double BeatLine::onLine(double moment, double period) noexcept {
    if (count_ == 0) {
        return startAt(moment);
    }
    const Point last = points_[count_ - 1];
    const bool lined = count_ >= kNeeds;
    const Fit line = lined ? fit() : Fit{last.moment, period};
    if (!(line.period > 0.0)) {
        return startAt(moment);
    }
    const double step = std::max(1.0, std::round((moment - last.moment) / line.period));
    const double off = moment - (line.moment + step * line.period);
    const double beatsOff = std::abs(off) / line.period;
    if (beatsOff > (lined ? kJump : kOnLine)) {
        return startAt(moment);
    }
    if (lined && startsAnother(moment, off, period)) {
        return moment;
    }
    if (beatsOff > kOnLine) {
        return moment; // a stray: not in the line, and not moved
    }
    if (count_ == kBeats) {
        std::copy(points_.begin() + 1, points_.end(), points_.begin());
        --count_;
    }
    points_[count_] = Point{last.beat + step, moment};
    ++count_;
    if (count_ < kNeeds) {
        return moment;
    }
    const Fit now = fit();
    if (!(now.period > 0.0) || std::abs(period / now.period - 1.0) > kSameTempo) {
        return startAt(moment);
    }
    return now.moment;
}

double BeatLine::place(double moment, double period, bool locked) noexcept {
    if (!locked || !(period > 0.0) || !std::isfinite(moment)) {
        reset();
        return moment;
    }
    return moment + std::clamp(onLine(moment, period) - moment, -kMost, kMost);
}

} // namespace takt4::output
