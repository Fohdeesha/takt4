#include "core/output/beat_scheduler.hpp"

#include <algorithm>
#include <cmath>
#include <utility>

namespace takt4::output {

double beatSeconds(const tracking::TempoState& state, double bpm) noexcept {
    // The tracker's own answer, where it has one: the beats' measured rate whenever the number
    // has been left behind by them, which no octave of the number can say (`TempoState::gridBpm`).
    if (state.gridBpm > 0.0) {
        return 60.0 / state.gridBpm;
    }
    if (!(bpm > 0.0)) {
        return 0.0;
    }
    double octave = 1.0;
    if (state.calledBpm > 0.0) {
        // Beats a minute actually emitted: the filter's own rate, divided by the fold. Only its
        // octave is taken — the refined tempo is the finer number.
        const double emitted =
            state.calledBpm / static_cast<double>(std::max<std::uint32_t>(state.beatDivisor, 1));
        octave = std::exp2(std::round(std::log2(emitted / bpm)));
    }
    return 60.0 / (bpm * octave);
}

void BeatScheduler::reset() noexcept {
    *this = BeatScheduler{};
}

ScheduledBeat BeatScheduler::stepped(std::uint32_t steps) const noexcept {
    ScheduledBeat next = anchor_;
    next.predicted = true;
    next.event.snapped = false; // a DOWNBEAT belongs to the beat it was pressed on
    next.beats = anchor_.beats + steps;
    const std::uint32_t meter = anchor_.event.beatsPerBar;
    const std::uint32_t at = anchor_.event.beatInBar;
    if (meter > 0 && at > 0) {
        // Counted on from the anchor's place in the bar, and a bar counted each time beat 1
        // comes round — `TempoTracker::advanceBar`'s rule, so a rule counting bars agrees.
        std::uint64_t bars = anchor_.bars;
        for (std::uint32_t step = 1; step <= steps; ++step) {
            if ((at - 1 + step) % meter == 0) {
                ++bars;
            }
        }
        next.event.beatInBar = (at - 1 + steps) % meter + 1;
        next.bars = bars;
    }
    next.event.downbeat = next.event.beatInBar == 1;
    next.moment = anchor_.moment + static_cast<double>(steps) * period_;
    // What the tracker would stamp on the beat, so a reader of `event.time` sees a time that
    // moves on with the beat rather than the anchor's.
    next.event.time = anchor_.event.time + static_cast<double>(steps) * period_;
    return next;
}

bool BeatScheduler::passedDownbeat(const ScheduledBeat& beat) const noexcept {
    const std::uint32_t meter = beat.event.beatsPerBar;
    const double period = std::max(period_, firedPeriod_);
    if (repeats_ > 0 || firedPlace_ == 0 || meter == 0 || !(period > 0.0)) {
        return false;
    }
    const double gap = (beat.moment - firedMoment_) / period;
    if (!(gap >= 1.5) || gap > 1e6) {
        return false; // the next beat: nothing went by
    }
    const std::uint64_t at = (firedPlace_ - 1) + static_cast<std::uint64_t>(std::llround(gap));
    return at >= meter && at % meter + 1 == beat.event.beatInBar;
}

ScheduledBeat BeatScheduler::fire(ScheduledBeat beat) noexcept {
    // The tracker's bars, less those it counted that were never fired as bars.
    beat.bars = beat.bars > barLag_ ? beat.bars - barLag_ : 0;
    const std::uint32_t place = beat.event.beatInBar;
    if (firedAny_) {
        // Never backwards. A prediction that carried the outputs over a beat the tracker missed
        // has counted one the tracker has not, and the tracker's next count would repeat it —
        // which to a rule on every fourth beat is a fire twice running.
        beat.beats = std::max(beat.beats, firedBeats_ + 1);
        // The bar line moved: a bar one beat long, or a bar whose downbeat was fired as another
        // beat. The bar fired runs on to the next downbeat, and the tracker's count is ahead of
        // the bars said from here. See the class note. (A bar of one beat that is the meter — a
        // followed source counting one to the bar — is not one; nor is one that somebody asked
        // for, pressing DOWNBEAT a beat after the last downbeat.)
        const std::uint32_t meter = beat.event.beatsPerBar;
        const bool oneBeatBar =
            firedDownbeat_ && beat.event.downbeat && !beat.event.snapped && meter > 1;
        const bool unsaid =
            place > 1 && firedPlace_ > 0 && beat.bars > firedBars_ && !passedDownbeat(beat);
        if (oneBeatBar || unsaid) {
            if (beat.bars > firedBars_) {
                barLag_ += beat.bars - firedBars_;
            }
            beat.bars = firedBars_;
            runningOn_ = true;
            repeats_ = 0;
        }
        beat.bars = std::max(beat.bars, firedBars_);
        // And a place this bar has had already is not had again — where it is the bar line that
        // moved. A deck looping beats 2 and 3 plays them, and says so. Never for as long as a bar
        // after the line last moved: a rule on beat 2 is not left waiting on labels gone wrong.
        const bool had = place > 0 && beat.bars == firedBars_ && place <= firedPlace_ &&
                         (runningOn_ || firedPredicted_ || place == firedPlace_);
        beat.repeatsPlace = oneBeatBar || (had && meter > 1 && repeats_ + 1 < meter);
    }
    if (beat.repeatsPlace) {
        beat.event.downbeat = false;
        beat.event.beatInBar = 0;
        ++repeats_;
    } else {
        firedPlace_ = place;
        repeats_ = 0;
        runningOn_ = runningOn_ && !beat.event.downbeat;
    }
    firedAny_ = true;
    firedPredicted_ = beat.predicted;
    firedDownbeat_ = beat.event.downbeat;
    firedPeriod_ = period_;
    firedMoment_ = beat.moment;
    firedBeats_ = beat.beats;
    firedBars_ = beat.bars;
    return beat;
}

std::optional<std::uint64_t> BeatScheduler::declare(std::uint64_t trackerBar) noexcept {
    const std::uint64_t bar = trackerBar > barLag_ ? trackerBar - barLag_ : 0;
    // How many of the beats after it have gone out: the press names the last beat heard, and a
    // cue sent early is fired ahead of the next.
    std::uint32_t after = 0;
    if (firedAny_ && haveAnchor_ && period_ > 0.0 && firedMoment_ > anchor_.moment) {
        after = static_cast<std::uint32_t>(std::min<long long>(
            std::llround((firedMoment_ - anchor_.moment) / period_), kMaxAhead));
    }
    const bool said = firedAny_ && bar <= firedBars_;
    firedBars_ = std::max(firedBars_, bar);
    firedPlace_ = 1 + after;
    firedDownbeat_ = after == 0;
    runningOn_ = false;
    repeats_ = 0;
    return said ? std::nullopt : std::optional{bar};
}

std::optional<std::uint64_t> BeatScheduler::takePressed() noexcept {
    return std::exchange(pressed_, std::nullopt);
}

std::optional<ScheduledBeat> BeatScheduler::heard(const engine::EngineBeat& beat,
                                                  std::optional<double> stamped, double now,
                                                  double staleAfter) {
    if (beat.state.beats < firedCount_) {
        // The tracker's count went backwards, which only a restart of it does: a new run, whose
        // beats are nothing to do with what was fired in the last one.
        reset();
    }
    firedCount_ = beat.state.beats;
    ScheduledBeat heard;
    heard.event = beat.event;
    heard.beats = beat.state.beats;
    heard.bars = beat.state.bars;
    heard.moment = stamped.value_or(now);
    if (!stamped) {
        // No timeline: see the header. Fired now, and nothing to predict from.
        haveAnchor_ = false;
        ++heardFired_;
        return fire(heard);
    }
    const double moment = *stamped;

    const double period = beatSeconds(beat.state, beat.event.bpm);
    // Fired already: this is the beat a prediction sent — its phase corrected, by up to half a
    // beat after one fired on a prediction (`kCorrection`) — or one older than it.
    const double same = firedPredicted_ ? kCorrection : kSameBeat;
    bool fired = firedAny_ && period > 0.0 && moment <= firedMoment_ + same * period;
    // And, locked, anything closer than `kLockedGap` to the last fire, by the longer spacing.
    if (!fired && firedAny_ && beat.state.locked && !beat.state.holding) {
        const double spacing = std::max(period, firedPeriod_);
        fired = spacing > 0.0 && moment < firedMoment_ + kLockedGap * spacing;
    }

    anchor_ = heard;
    period_ = period;
    haveAnchor_ = true;
    holding_ = beat.state.holding;
    ahead_ = 0;

    if (fired) {
        ++matched_;
        // A DOWNBEAT pressed before this beat made it a bar's first, and it has gone out as
        // whatever it was predicted to be: the bar is still to be said (`declare`).
        if (heard.event.snapped && heard.event.downbeat && heard.bars > firedBars_ + barLag_) {
            pressed_ = heard.bars;
        }
        return std::nullopt;
    }
    if (now - moment > staleAfter) {
        ++stale_;
        return std::nullopt;
    }
    ++heardFired_;
    return fire(heard);
}

void BeatScheduler::restate(const tracking::TempoState& state) noexcept {
    // Only the state *of the anchor's beat*: a newer count means a newer beat is on its way,
    // and it will be the anchor in a moment.
    if (!haveAnchor_ || state.beats != anchor_.beats) {
        return;
    }
    anchor_.event.bpm = state.bpm;
    anchor_.event.locked = state.locked;
    anchor_.event.locksEarned = state.locksEarned;
    anchor_.event.barsPlaced = state.barsPlaced;
    anchor_.event.confidence = state.confidence;
    anchor_.event.beatsPerBar = state.beatsPerBar;
    anchor_.event.beatInBar = state.beatInBar;
    anchor_.event.downbeat = state.beatInBar == 1;
    anchor_.bars = state.bars;
    holding_ = state.holding;
    period_ = beatSeconds(state, state.bpm);
}

std::optional<ScheduledBeat> BeatScheduler::due(double now, double lead, double staleAfter) {
    // Only from a locked tracker that believes what it is hearing: a hunting tempo flips
    // octaves and a held one is the last good number, and neither says where the next beat is.
    if (!haveAnchor_ || !anchor_.event.locked || holding_ || !(period_ > 0.0)) {
        return std::nullopt;
    }
    while (ahead_ < kMaxAhead) {
        const std::uint32_t steps = ahead_ + 1;
        const double moment = anchor_.moment + static_cast<double>(steps) * period_;
        if (firedAny_ && (moment <= firedMoment_ + kSameBeat * period_ ||
                          moment < firedMoment_ + kLockedGap * std::max(period_, firedPeriod_))) {
            // Fired from the anchor before this one — or as good as: closer to the last fire than
            // a locked beat ever is (`kLockedGap`).
            ahead_ = steps;
            continue;
        }
        if (now < moment + lead) {
            return std::nullopt;
        }
        ahead_ = steps;
        if (now - moment > staleAfter) {
            // Its moment has long gone — the output thread itself was held up — and a cue for
            // it now would be one of a burst.
            continue;
        }
        ++predicted_;
        return fire(stepped(steps));
    }
    return std::nullopt;
}

} // namespace takt4::output
