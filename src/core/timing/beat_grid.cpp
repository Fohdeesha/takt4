#include "core/timing/beat_grid.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <optional>

namespace takt4::timing {

namespace {

constexpr double kMicrosPerSecond = 1e6;

std::int64_t wholeBelow(double position) noexcept {
    return static_cast<std::int64_t>(std::floor(position));
}

} // namespace

BeatGrid::BeatGrid() : BeatGrid(Options{}) {}

BeatGrid::BeatGrid(Options options) : options_(options) {
    state_.beatsPerBar = options.beatsPerBar;
}

void BeatGrid::reset(Options options) noexcept {
    *this = BeatGrid(options);
}

double BeatGrid::scale() const noexcept {
    return std::ldexp(1.0, octaveShift_);
}

void BeatGrid::halve() noexcept {
    if (octaveShift_ <= -kMaxOctaveShift) {
        return;
    }
    --octaveShift_;
    // The published position is scaled about the anchor, so where the grid had got to is scaled
    // with it: the next reading is no jump, and the next whole number is the next beat kept.
    lastP_ *= 0.5;
    // The published beats are numbered afresh on the new grid.
    indexKnown_ = false;
    forgetRate();
}

void BeatGrid::redouble() noexcept {
    if (octaveShift_ >= kMaxOctaveShift ||
        (lastSourceBpm_ > 0.0 && lastSourceBpm_ * std::ldexp(1.0, octaveShift_ + 1) > kMaxBpm)) {
        return;
    }
    ++octaveShift_;
    lastP_ *= 2.0;
    indexKnown_ = false;
    forgetRate();
}

void BeatGrid::forgetRate() noexcept {
    // The gaps measured so far are another grid's, and read against this one they say the beats
    // are going out at the other octave — which the window turned into "press ×2 to match" just
    // after ÷2 was pressed, for up to five seconds. The tracker
    // forgets its own the same way.
    sentCount_ = 0;
    state_.beatsBpm = 0.0;
}

void BeatGrid::snapDownbeat() noexcept {
    snapPending_ = true;
}

std::optional<BeatGrid::Grid> BeatGrid::follow(const GridReading& reading) noexcept {
    if (reading.stopped) {
        goQuiet();
        return std::nullopt;
    }
    // A tempo no source has, or a position that is no number, is no reading: run on through it as
    // through a source gone (see the class).
    const bool sane = std::isfinite(reading.bpm) && reading.bpm >= kMinBpm &&
                      reading.bpm <= kMaxBpm && std::isfinite(reading.beat);
    if (reading.present && sane) {
        good_ = reading;
        haveGood_ = true;
        coasting_ = false;
        // A lock since START, or since the source last went quiet: the rig may fire from here.
        state_.locksEarned += state_.acquired ? 0 : 1;
        state_.locked = true;
        state_.acquired = true;
        state_.noSignal = false;
        return Grid{reading.bpm,   reading.beat,     reading.anchored,   reading.placements,
                    reading.moves, reading.placedAt, reading.countsLost, reading.onBeats};
    }
    if (!state_.locked || !haveGood_) {
        return std::nullopt; // nothing heard since START, or gone quiet since
    }
    const double gone = static_cast<double>(reading.at - good_.at) / kMicrosPerSecond;
    if (gone >= options_.coastSeconds) {
        goQuiet();
        return std::nullopt;
    }
    // Gone, and run on at its last tempo and phase: the lock stays, as the tracker's does while
    // it flywheels.
    coasting_ = true;
    return Grid{good_.bpm,        good_.beat + gone * good_.bpm / 60.0,
                good_.anchored,   good_.placements,
                good_.moves,      good_.placedAt,
                good_.countsLost, good_.onBeats};
}

void BeatGrid::goQuiet() noexcept {
    state_.locked = false;
    state_.acquired = false;
    state_.noSignal = true;
    coasting_ = false;
    haveGood_ = false;
    barOwed_ = false;
    // Whatever comes back is followed from wherever it is then.
    haveLast_ = false;
    indexKnown_ = false;
}

void BeatGrid::moveAnchor(double anchor) noexcept {
    lastP_ += (anchor_ - anchor) * scale();
    anchor_ = anchor;
    // The published beats are numbered from the new anchor.
    indexKnown_ = false;
}

void BeatGrid::declareBar() noexcept {
    const bool wasBarStart = state_.beatInBar == 1;
    state_.beatInBar = 1;
    if (!wasBarStart) {
        // A bar the count did not make, whose first beat has already gone out as another: the
        // output thread fires its rules now, late by the press, as it does for the tracker's.
        ++state_.bars;
        ++state_.barsDeclared;
        state_.declaredBar = state_.bars;
    }
}

void BeatGrid::snap(std::int64_t at, const Grid& grid) noexcept {
    snapUnsent_ = true;
    barSet_ = true;
    const double scaled = scale();
    const double period = 60.0 * kMicrosPerSecond / (grid.bpm * scaled);
    const bool lastIsNearer = sent_ && static_cast<double>(at - lastSentAt_) < 0.5 * period;
    barOwed_ = !lastIsNearer;
    if (lastIsNearer) {
        ++state_.barsPlaced;
    }
    if (!grid.anchored && !grid.onBeats) {
        // No phase of the source's own — a MIDI clock that has had no Start — so the operator,
        // pressing on a beat they can hear, is the only one who knows where the beats are. The
        // grid moves under the press, which is beat 1: sent by this very reading as the grid
        // crosses it, unless a beat went out less than half a beat ago, which was then that
        // beat, sent a little off the music.
        moveAnchor(grid.beat);
        if (lastIsNearer) {
            declareBar();
            // **And the press's own crossing is that beat, not another.** It was let out whenever
            // the press came more than `kSameBeat` after the beat — 0.4 to 0.5 of one — so the
            // bar was counted twice and its rules fired twice in one round. The beat just sent is
            // now the one at the press.
            lastSentAt_ = at;
            lastSentBeat_ = grid.beat;
            lastSentIndex_ = 0;
            indexKnown_ = true;
        }
        return;
    }
    if (lastIsNearer) {
        // The beat just sent starts the bar, at once — its successor is beat 2.
        moveAnchor(lastSentBeat_);
        declareBar();
        return;
    }
    // The beat nearest the press starts the bar: the one still to come, or one this very reading
    // has crossed and is about to send — taken for the beat after it, the bar was a beat late.
    // Every beat stays where it was.
    const double p = (grid.beat - anchor_) * scaled;
    moveAnchor(anchor_ + std::round(p) / scaled);
}

std::uint32_t BeatGrid::beatInBarOf(std::int64_t k) const noexcept {
    const auto meter = static_cast<std::int64_t>(std::max<std::uint32_t>(options_.beatsPerBar, 1));
    return static_cast<std::uint32_t>(((k % meter) + meter) % meter) + 1;
}

engine::EngineBeat BeatGrid::send(std::int64_t k, std::int64_t moment,
                                  std::int64_t crossed) noexcept {
    for (std::int64_t j = k - crossed + 1; j <= k; ++j) {
        ++state_.beats;
        if (barSet_ && beatInBarOf(j) == 1) {
            ++state_.bars;
        }
    }
    if (barOwed_) {
        barOwed_ = false;
        ++state_.barsPlaced;
    }
    // With no bar known, say so with 0 rather than guess one, as the tracker does.
    state_.beatInBar = barSet_ ? beatInBarOf(k) : 0;
    sent_ = true;
    lastSentAt_ = moment;
    lastSentBeat_ = anchor_ + static_cast<double>(k) / scale();
    lastSentIndex_ = k;
    indexKnown_ = true;
    if (sentCount_ < sentAt_.size()) {
        sentAt_[sentCount_++] = moment;
    } else {
        std::rotate(sentAt_.begin(), sentAt_.begin() + 1, sentAt_.end());
        sentAt_.back() = moment;
    }

    engine::EngineBeat beat;
    beat.event.frameIndex = state_.beats;
    beat.event.time = static_cast<double>(moment - origin_) / kMicrosPerSecond;
    beat.event.beatInBar = state_.beatInBar;
    beat.event.downbeat = state_.beatInBar == 1;
    beat.event.snapped = snapUnsent_;
    snapUnsent_ = false;
    beat.hostMicros = moment;
    return beat;
}

void BeatGrid::publish(std::int64_t now) noexcept {
    state_.beatsPerBar = options_.beatsPerBar;
    state_.confidence = state_.locked ? 1.0 : 0.0;
    // A grid followed has no activation to stand out from: its beats are its own, and as sure as
    // its lock.
    state_.contrast = state_.confidence;
    // Exact, not estimated from beat spacing: nothing here refines.
    state_.refined = true;
    state_.pinned = false;
    state_.holding = false;
    state_.beatDivisor = 1;
    state_.clockOctaves = 0;
    // The rate the beats are going out at, as the tracker measures its own: the median gap of
    // the last few, and nothing once the next is two gaps late.
    state_.beatsBpm = 0.0;
    if (sentCount_ == sentAt_.size()) {
        std::array<double, kBeatRateGaps> gaps{};
        for (std::size_t i = 0; i < kBeatRateGaps; ++i) {
            gaps[i] = static_cast<double>(sentAt_[i + 1] - sentAt_[i]);
        }
        std::sort(gaps.begin(), gaps.end());
        const double median = 0.5 * (gaps[kBeatRateGaps / 2 - 1] + gaps[kBeatRateGaps / 2]);
        if (median > 0.0 && static_cast<double>(now - sentAt_.back()) <= 2.0 * median) {
            state_.beatsBpm = 60.0 * kMicrosPerSecond / median;
        }
    }
}

std::optional<engine::EngineBeat> BeatGrid::advance(const GridReading& reading) noexcept {
    if (!started_) {
        started_ = true;
        origin_ = reading.at;
    }
    const std::optional<Grid> grid = follow(reading);
    if (!grid) {
        // A DOWNBEAT pressed with nothing to follow points at no beat. Kept, it would put bar 1
        // wherever the source happened to come back in.
        snapPending_ = false;
        publish(reading.at);
        return std::nullopt;
    }
    // A source that has just said where its bars are — a MIDI Start, or another — takes its own
    // bar back, from any DOWNBEAT before it, and is followed from there.
    const bool placedNow = grid->placements != placements_;
    const bool movedNow = grid->moves != moves_;
    if (grid->anchored && (!wasAnchored_ || placedNow)) {
        // A bar that was somewhere else has moved, which a bridging Link output has to be told
        // at once, as it is told of a DOWNBEAT.
        snapUnsent_ = snapUnsent_ || barSet_;
        anchor_ = 0.0;
        barSet_ = true;
        haveLast_ = false;
        placedUncrossed_ = true;
        indexKnown_ = false;
    } else if (!grid->anchored && (wasAnchored_ || grid->countsLost != countsLost_)) {
        // **And one that has lost its place has no bar any more** — a MIDI clock back from a gap
        // too long to count across. Its beats went on labelled from the old anchor, so bar rules
        // fired on a stale beat 1 while the window said to press DOWNBEAT. With no bar, a beat
        // says 0, as before the first; DOWNBEAT gives it one again. **Nor one whose only bar was a
        // DOWNBEAT's and that has lost count since**: a DJ mixer's clock, which never says where
        // its song is, went on from the press across ten seconds of a pulled cable.
        barSet_ = false;
    }
    if (movedNow) {
        // **Numbered afresh**: a coast had carried the numbers on past where the beats took up
        // again, and as many of them as it had coasted through were taken for beats already sent.
        indexKnown_ = false;
    }
    countsLost_ = grid->countsLost;
    wasAnchored_ = grid->anchored;
    placements_ = grid->placements;
    moves_ = grid->moves;
    // A tempo that jumped — a DJ halving the session — leaves the gaps before it saying nothing
    // about the beats now: see `kTempoJump`.
    if (lastSourceBpm_ > 0.0 && std::abs(grid->bpm / lastSourceBpm_ - 1.0) > kTempoJump) {
        forgetRate();
    }
    lastSourceBpm_ = grid->bpm;
    // A doubling the source's tempo has since taken past `kMaxBpm`, stepped back as ÷2 steps it.
    while (octaveShift_ > 0 && grid->bpm * scale() > kMaxBpm) {
        halve();
    }

    const double scaled = scale();
    const double bpm = grid->bpm * scaled;
    const double period = 60.0 * kMicrosPerSecond / bpm;
    state_.rawBpm = grid->bpm;
    state_.calledBpm = grid->bpm;
    state_.bpm = bpm;
    state_.gridBpm = bpm;
    state_.octaveShift = octaveShift_;

    if (snapPending_) {
        snapPending_ = false;
        snap(reading.at, *grid);
    }

    const double p = (grid->beat - anchor_) * scaled;
    const std::int64_t now = wholeBelow(p);
    // A beat is a whole number of the published position passed since the last reading — unless
    // the grid jumped there rather than ran (`kJumpBeats`), or the beat is the one just sent,
    // moved a little (`kSameBeat`).
    std::int64_t crossed = 0;
    if (haveLast_ &&
        std::abs((p - lastP_) - static_cast<double>(reading.at - lastAt_) / period) <= kJumpBeats) {
        crossed = std::max<std::int64_t>(now - wholeBelow(lastP_), 0);
    } else if ((placedNow || movedNow) && (grid->anchored || grid->onBeats) &&
               static_cast<double>(now) >= (grid->placedAt - anchor_) * scaled &&
               p - static_cast<double>(now) <= kJumpBeats) {
        // The first reading of a bar the source has just placed has no reading before it on this
        // grid to have crossed a beat since. A beat at or after where the source placed it, only
        // just passed, is the placing tick's own: a Start's downbeat, read together with its
        // first tick — as a DAW that starts its clock with its song sends them.
        crossed = 1;
    } else if (haveLast_ && lastP_ - p >= 1.0) {
        // Jumped back a beat or more — a session started again, a tempo halved under it: the
        // beats it crosses again are the new grid's, followed from where it landed. Only a grid
        // moved back by less than a beat crosses the beat just sent again as that same beat.
        indexKnown_ = false;
    }
    // A beat the grid has already sent, crossed again because the grid moved back over it —
    // between nothing the operator did — is that beat, however long ago it went: a Link peer that
    // moves the phase back by half a beat put the beat just sent out again. Only the beats
    // past it count.
    if (crossed > 0 && indexKnown_) {
        crossed = std::min<std::int64_t>(crossed, now - lastSentIndex_);
    }
    std::optional<engine::EngineBeat> beat;
    if (crossed > 0) {
        // Its own moment, worked back from the reading by the tempo: when it was, not when it was
        // noticed.
        const std::int64_t moment =
            reading.at - std::llround((p - static_cast<double>(now)) * period);
        const std::int64_t since = moment - lastSentAt_;
        if (!sent_ ||
            (static_cast<double>(since) >= kSameBeat * period && since >= kLeastBeatMicros)) {
            beat = send(now, moment, crossed);
        } else {
            if (std::abs(static_cast<double>(since)) < 0.5 * period) {
                // The beat just sent, on a grid numbered afresh: known by its new number from
                // here. By its old one, a DOWNBEAT pressed on it put the bar as many beats out as
                // the two numbers were apart.
                lastSentBeat_ = anchor_ + static_cast<double>(now) / scaled;
                lastSentIndex_ = now;
                indexKnown_ = true;
            }
            if (placedUncrossed_ && beatInBarOf(now) == 1) {
                // The source has just placed its bar, and the bar's first beat comes too soon after
                // the beat just sent to go out as another. The bar is declared on its moment
                // instead — as a DOWNBEAT pressed just after a beat declares one — so its rules
                // fire on time, and the beat's do not fire twice.
                declareBar();
            }
        }
        placedUncrossed_ = false;
    }
    haveLast_ = true;
    lastP_ = p;
    lastAt_ = reading.at;

    publish(reading.at);
    if (beat) {
        beat->event.bpm = state_.bpm;
        beat->event.gridBpm = state_.gridBpm;
        beat->event.clockOctaves = 0;
        beat->event.beatsPerBar = state_.beatsPerBar;
        beat->event.locked = state_.locked;
        beat->event.acquired = state_.acquired;
        beat->event.locksEarned = state_.locksEarned;
        beat->event.barsPlaced = state_.barsPlaced;
        beat->event.confidence = state_.confidence;
        beat->event.contrast = state_.contrast;
        beat->state = state_;
    }
    return beat;
}

} // namespace takt4::timing
