#include "core/tracking/tempo_tracker.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <stdexcept>
#include <utility>

namespace takt4::tracking {

namespace {

/// Doubling or halving `bpm` until it lands in [low, high), if it can. A window narrower
/// than an octave has gaps no folding reaches, so this gives up rather than looping.
double foldInto(double bpm, double low, double high) noexcept {
    if (!(bpm > 0.0) || !(low > 0.0) || !(high > low)) {
        return bpm;
    }
    double folded = bpm;
    for (int step = 0; step < 16 && folded < low; ++step) {
        folded *= 2.0;
    }
    for (int step = 0; step < 16 && folded >= high; ++step) {
        folded *= 0.5;
    }
    // Overshot: the window is narrower than an octave and nothing lands inside it. Take
    // whichever of the two neighbouring octaves is nearer the window.
    if (folded < low) {
        const double up = folded * 2.0;
        folded = (low - folded) <= (up - high) ? folded : up;
    }
    return folded;
}

double applyShift(double bpm, std::int64_t shift) noexcept {
    return bpm * std::pow(2.0, static_cast<double>(shift));
}

/// What fraction of the incumbent's tenure a challenger has to be agreed with for, before
/// it may replace it — an eighth, bounded by `lockAfter` and `relockAfter`. So a lock held
/// for twelve seconds is defended for one and a half, and anything past twenty-four seconds
/// is defended for the full three. Eight rather than four or sixteen because it is the
/// value at which a lock reaches full defence in about the time a phrase takes, which is
/// the shortest stretch over which "this really is the tempo" means anything.
constexpr std::size_t kDefenceShare = 8;

/// The frame period every count in `TempoTracker::Options` is stated at: the network's.
constexpr double kReferenceSecondsPerFrame = 0.02;

} // namespace

TempoTracker::TempoTracker(double secondsPerFrame) : TempoTracker(secondsPerFrame, Options{}) {}

TempoTracker::TempoTracker(double secondsPerFrame, Options options)
    : secondsPerFrame_(secondsPerFrame), options_(options) {
    if (!(secondsPerFrame > 0.0)) {
        throw std::invalid_argument("TempoTracker: the frame period must be positive");
    }
    // A beat at the slowest tempo the decoders hold (56 BPM, about 1.1 s) and half the next.
    recentActivation_.assign(static_cast<std::size_t>(std::ceil(2.5 / secondsPerFrame)) + 2, 0.0F);
    if (!(options.maxBpm > options.minBpm) || !(options.minBpm > 0.0)) {
        throw std::invalid_argument(
            "TempoTracker: the octave-fold window must be a positive range");
    }
    if (options.lockAfter == 0 || options.unlockAfter == 0 || options.relockAfter == 0) {
        throw std::invalid_argument("TempoTracker: locking needs at least one frame");
    }
    if (!(options.confidenceSmoothing >= 1.0)) {
        throw std::invalid_argument(
            "TempoTracker: the confidence smoother needs at least one frame");
    }
    if (options.refineNeedsBeats < 2 || options.refineOverBeats < options.refineNeedsBeats) {
        throw std::invalid_argument(
            "TempoTracker: refining the tempo needs at least two beat-to-beat gaps, and no "
            "more required than kept");
    }
    if (!(options.sameTempoTolerance > 0.0) || !(options.sameTempoTolerance < 1.0)) {
        throw std::invalid_argument(
            "TempoTracker: two tempi have to differ by some fraction, and by less than all "
            "of one, to be different tempi");
    }
    if (!(options.foldPhaseMemory > 0.0) || !(options.foldPhaseMemory < 1.0)) {
        throw std::invalid_argument(
            "TempoTracker: the fold's sub-grid evidence must decay by some fraction, and "
            "keep some of what it had, from one beat to the next");
    }
    if (!(options.foldPhaseMargin >= 1.0)) {
        throw std::invalid_argument(
            "TempoTracker: a sub-grid may not take the beat from the one in force by "
            "scoring less than it does");
    }
    if (options.foldSupportFrames == 0) {
        throw std::invalid_argument(
            "TempoTracker: believing an octave takes at least one frame of evidence");
    }
    if (options.lockBeats < 2 || options.lockBeats > options.refineOverBeats + 1) {
        throw std::invalid_argument(
            "TempoTracker: a lock needs at least two beats, and no more than are kept");
    }
    if (!(options.refineSmoothing > 0.0) || !(options.refineSmoothing <= 1.0)) {
        throw std::invalid_argument(
            "TempoTracker: the refinement smoother must move some of the way to a new "
            "measurement and no further than all of it");
    }
    beatFrames_.reserve(options_.refineOverBeats + 1);
    scaleFrameCounts();
    reset();
}

void TempoTracker::scaleFrameCounts() noexcept {
    // Stated at 50 Hz, applied at whatever this tracker runs at: a decoder stepping twice a
    // hop gets twice the frames for the same half second. Never below one frame, and never
    // a full-price relock cheaper than an ordinary lock.
    const double scale = kReferenceSecondsPerFrame / secondsPerFrame_;
    const auto frames = [scale](std::size_t at50) {
        return std::max<std::size_t>(
            1, static_cast<std::size_t>(std::llround(static_cast<double>(at50) * scale)));
    };
    lockAfter_ = frames(options_.lockAfter);
    unlockAfter_ = frames(options_.unlockAfter);
    relockAfter_ = std::max(frames(options_.relockAfter), lockAfter_);
    foldSupportFrames_ = frames(options_.foldSupportFrames);
    confidenceSmoothing_ = std::max(1.0, options_.confidenceSmoothing * scale);
}

void TempoTracker::reset() noexcept {
    state_ = TempoState{};
    lockedBpm_ = 0.0;
    candidate_ = 0.0;
    agreeing_ = 0;
    disagreeing_ = 0;
    smoothedConfidence_ = 0.0;
    everConfident_ = false;
    everLocked_ = false;
    refinedBpm_ = 0.0;
    lockHeld_ = 0;
    forgetFold();
    // A reseed leaves nothing for a pin to hold, so it goes with everything else rather
    // than surviving as a pin on a tempo that no longer exists.
    lockPinned_ = false;
    octaveShift_ = 0;
    shiftFromTap_ = false;
    tempoLetGo_ = 0.0;
    tempoLetGoFolded_ = 0.0;
    operatorDivided_ = false;
    beatOctave_ = 0;
    beatOctaveCandidate_ = 0;
    beatOctaveRun_ = 0;
    beatOctaveUnconfirmed_ = false;
    forgetBar();
    framesSinceBeat_ = 0;
    beatsSeen_ = 0;
    publishedCount_ = 0;
    filterIntervalFrames_ = 0;
    resetFoldPhase(1);
    framesSinceCalled_ = 0;
    beatGap_ = 0.0;
    lastGapPassed_ = false;
    calledSinceBeat_ = 0;
    beatsCalled_ = 0;
    foldRun_ = 0;
    foldSupported_ = false;
    beatIntervalCount_ = 0;
    decoderBeatPeriod_ = 0.0;
    unlockedFrames_ = 0;
    beatFrames_.clear();
    forgetContrast();
}

void TempoTracker::forgetContrast() noexcept {
    std::fill(recentActivation_.begin(), recentActivation_.end(), 0.0F);
    newestFrame_ = 0;
    contrastPairs_ = 0;
    contrastLastBeat_ = -1.0;
    state_.contrast = 0.0;
}

void TempoTracker::measureContrast(const TrackedFrame& frame, bool published) noexcept {
    // Half way from a published beat to the next one *called*, whether or not that one is
    // published. Under a ÷2 half way between two published beats is a beat, and the contrast of
    // music tracked perfectly read as nothing the moment the grid was divided.
    const double beat = static_cast<double>(frame.frameIndex) + frame.beatOffsetFrames;
    const double last = contrastLastBeat_;
    contrastLastBeat_ = published ? beat : -1.0;
    if (last < 0.0 || !(beat > last) || recentActivation_.empty()) {
        return;
    }
    // The activation on a frame still in the ring, or nothing.
    const auto activationAt = [this](double where, double& out) noexcept {
        const auto index = static_cast<std::int64_t>(std::llround(where));
        const auto newest = static_cast<std::int64_t>(newestFrame_);
        const auto kept = static_cast<std::int64_t>(recentActivation_.size());
        if (index < 0 || index > newest || newest - index >= kept) {
            return false;
        }
        out = static_cast<double>(recentActivation_[static_cast<std::size_t>(index % kept)]);
        return true;
    };
    double on = 0.0;
    double off = 0.0;
    if (!activationAt(last, on) || !activationAt((last + beat) / 2.0, off)) {
        return;
    }
    contrastOn_[contrastPairs_ % kContrastBeats] = on;
    contrastOff_[contrastPairs_ % kContrastBeats] = off;
    ++contrastPairs_;
    const std::size_t count = std::min(contrastPairs_, kContrastBeats);
    if (count < 2) {
        return;
    }
    double onSum = 0.0;
    double offSum = 0.0;
    for (std::size_t i = 0; i < count; ++i) {
        onSum += contrastOn_[i];
        offSum += contrastOff_[i];
    }
    state_.contrast = std::clamp((onSum - offSum) / static_cast<double>(count), 0.0, 1.0);
}

std::uint32_t TempoTracker::foldDivisor() const noexcept {
    if (!options_.foldBeats) {
        return 1;
    }
    // How far the published tempo sits below the filter's own grid, as a power of two. The
    // fold's octave and the operator's shift both count: they are the two things that move
    // the published tempo off the cloud's, and `inChosenOctave` applies exactly this sum.
    const std::int64_t shift = foldOctave_ + octaveShift_;
    if (shift >= 0) {
        return 1; // publishing at or above the filter's rate; nothing to divide out
    }
    // The window is a promise about the material and can be wrong for the record playing.
    // Dividing the grid on the automatic fold alone would halve a genuinely fast track, so
    // the cloud has to have shown that the slower octave is a reading of the music. A manual
    // ÷2 is an instruction and needs no evidence. See Options::foldSupportFrames.
    if (octaveShift_ == 0 && !foldSupported_) {
        return 1;
    }
    const std::int64_t steps = std::min<std::int64_t>(-shift, 2);
    return static_cast<std::uint32_t>(1) << steps;
}

void TempoTracker::resetFoldPhase(std::uint32_t divisor) noexcept {
    const std::uint32_t was = foldDivisor_;
    foldDivisor_ = divisor;
    foldSlot_ = 0;
    // The published beats' rate is measured afresh on the new grid: gaps from the old one would
    // say the beats disagree with a number that has just been made to agree with them.
    if (was != divisor) {
        publishedCount_ = 0;
        state_.beatsBpm = 0.0;
    }
    foldPhase_ = 0;
    foldAnchored_ = false;
    for (double& score : foldScore_) {
        score = 0.0;
    }
    for (bool& scored : foldScored_) {
        scored = false;
    }
    // **A grid the operator divided keeps the bar's beat 1.** The first beat called after a
    // divide took the grid, whichever beat of the bar it was, and the evidence below never moved
    // it — the halves of a bar score within a few per cent of each other — so after a ÷2, about
    // half the time, the published beats were 2 and 4: the lights on the backbeat, bar rules on
    // beat 2. Divided from an undivided grid with the bar known, the beat about to be called has
    // a known place in it, and its slot is aimed so that beat 1's is the one published.
    // Otherwise the first downbeat the filter calls chooses.
    //
    // The operator's divides only. The fold divides when the filter has gone to double time,
    // and then the filter's bar has moved with it: the first beat is as good a guess as any, and
    // what has always been done there is still done.
    //
    // A bar the operator placed with DOWNBEAT needs none of this: `operatorPlace_` says which
    // beats go out (`process`).
    foldFirstSlot_ = -1;
    foldAnchorOnDownbeat_ = operatorDivided_ && divisor > 1;
    const std::uint32_t meter = state_.beatsPerBar;
    if (foldAnchorOnDownbeat_ && was == 1 && state_.beatInBar != 0 && meter > 0) {
        const std::uint32_t nextInBar = state_.beatInBar % meter + 1;
        foldFirstSlot_ = static_cast<int>((nextInBar - 1) % divisor);
    }
    operatorDivided_ = false;
}

void TempoTracker::forgetGridPhase() noexcept {
    // `resetFoldPhase` again under the divisor in force, asking for the filter's first downbeat to
    // choose the sub-grid when the operator's shift is what divides it.
    const std::uint32_t divisor = foldDivisor_;
    operatorDivided_ = octaveShift_ < 0;
    resetFoldPhase(divisor);
    foldFirstSlot_ = -1; // the bar it would be aimed by is the one just forgotten
    sinceDownbeat_ = 0;
    anyDownbeat_ = false;
}

void TempoTracker::forgetBar() noexcept {
    filterBeatInBar_ = 0;
    operatorBar_ = false;
    operatorPlace_ = 0;
    operatorBarsPassed_ = 0;
    pressedRate_ = 0.0;
    snapPending_ = false;
    snapUnsent_ = false;
    sinceDownbeat_ = 0;
    anyDownbeat_ = false;
}

TempoTracker::Gap TempoTracker::calledGap() const noexcept {
    const double gap = static_cast<double>(framesSinceCalled_);
    const double period = calledPeriodFrames();
    if (!(period > 0.0)) {
        return {};
    }
    // At least one: the filter has just called a beat, however soon after the last.
    const auto byPeriod = static_cast<std::uint64_t>(std::max(1LL, std::llround(gap / period)));
    // **By the cloud's period, unless the last beat was an octave of it.** One gap says little by
    // itself: a beat called late, and the three beats after it were counted as two of those.
    const double octave = beatGap_ > 0.0 ? std::round(std::log2(beatGap_ / period)) : 0.0;
    const double unit = period * std::exp2(octave);
    if (octave == 0.0 && !lastGapPassed_ && std::abs(beatGap_ - period) <= 0.15 * period &&
        std::abs(gap - 0.5 * period) <= 0.075 * period) {
        // Half of one, after a whole one: the beats are out of half time before the cloud is. Not
        // much off the half: a beat called early, 0.6 of one after the last, is a beat.
        return {.steps = 1, .shorter = 2};
    }
    if (octave == 0.0 || std::abs(beatGap_ - unit) > 0.15 * unit) {
        return {.steps = byPeriod};
    }
    // **Then counted in those, when it is a whole number of them**: a cloud that goes to double
    // time under beats that stay where they are made two of each until the octave had been learnt,
    // and the operator's bar went round twice as fast.
    const double times = std::round(gap / unit);
    if (times >= 1.0 && std::abs(gap - times * unit) <= 0.25 * unit) {
        const auto count = static_cast<std::uint64_t>(times);
        // Several twice running, and the cloud says each was one: the beat is longer now.
        if (count > 1 && lastGapPassed_ && byPeriod == 1) {
            return {.steps = 1, .longer = count};
        }
        return {.steps = count};
    }
    // Or a whole number of these to one of those, and the cloud says so: it is shorter now.
    if (octave > 0.0 && byPeriod == 1 && std::abs(gap - period) <= 0.25 * period) {
        return {.steps = 1, .shorter = static_cast<std::uint64_t>(std::exp2(octave))};
    }
    return {.steps = byPeriod};
}

void TempoTracker::placeBar(std::uint64_t place, std::uint64_t named,
                            std::uint64_t between) noexcept {
    operatorBar_ = true;
    ++state_.barsPlaced;
    operatorPlace_ = place;
    operatorHalved_ = 1;
    operatorLeft_ = 0;
    operatorMeter_ = state_.beatsPerBar;
    operatorBarsPassed_ = 0;
    framesSinceNamed_ = named;
    publishedSincePress_ = 0;
    pressedRate_ = 0.0;
    steadyGap_ = 0.0;
    countHolds_ = static_cast<double>(between) <= 0.3 * calledPeriodFrames();
}

void TempoTracker::countOperatorBeat(std::uint64_t bar) noexcept {
    // The operator's bar goes on in the music's own time: by how many beats have gone by, so one
    // the filter lets pass in a quiet bar does not move it. **Counted on from the beat they named
    // and never cut down to a bar**: with 3 or 4 beats to the bar allowed, a few beats read in
    // three took their share off the count, and the bar was the wrong one from there to the next
    // press.
    //
    // Into the filter's beats as they are now, first, when they have become twice as long or half:
    // a BPM window moved, a decoder gone to double time. What does not divide is kept, for when
    // they turn back: half time on the music's 2 and 4 is an odd count.
    const Gap gap = calledGap();
    if (gap.longer > 1) {
        operatorLeft_ = operatorPlace_ % gap.longer;
        operatorHalved_ = gap.longer;
        operatorPlace_ /= gap.longer;
    } else if (gap.shorter > 1) {
        operatorPlace_ =
            operatorPlace_ * gap.shorter + (gap.shorter == operatorHalved_ ? operatorLeft_ : 0);
        operatorHalved_ = 1;
        operatorLeft_ = 0;
    }
    const std::uint64_t was = operatorPlace_;
    operatorPlace_ += gap.steps;
    if (bar > 0 && operatorPlace_ / bar > was / bar) {
        // A beat 1 called is counted as it is sent (`advanceBar`); one let pass, here.
        operatorBarsPassed_ +=
            operatorPlace_ / bar - was / bar - (operatorPlace_ % bar == 0 ? 1 : 0);
    }
    // And whether the beats have gone on at one pace since the press, a tempo being ridden
    // included, or jumped to another: see `recountBar`.
    const double frames = static_cast<double>(framesSinceCalled_);
    if (!(steadyGap_ > 0.0)) {
        steadyGap_ = frames;
        return;
    }
    const double each = frames / std::max(1.0, std::round(frames / steadyGap_));
    countHolds_ = countHolds_ && std::abs(each - steadyGap_) <= 0.15 * steadyGap_;
    steadyGap_ += 0.25 * (each - steadyGap_);
}

void TempoTracker::recountBar() noexcept {
    const std::size_t count = beatFrames_.size();
    if (snapPending_ || countHolds_ || count < 3) {
        return; // a press not yet landed is counted from where it does
    }
    // The closer two of the last three beats, one being let pass now and then; and the cloud's
    // tempo, which is finer than a frame, when it is that spacing or an octave under it.
    const double gap =
        static_cast<double>(std::min(beatFrames_[count - 1] - beatFrames_[count - 2],
                                     beatFrames_[count - 2] - beatFrames_[count - 3]));
    if (!(gap > 0.0) || !(state_.calledBpm > 0.0)) {
        return;
    }
    const double period = 60.0 / (state_.calledBpm * secondsPerFrame_);
    // More than one of its beats both times: every other one let pass.
    const bool passing = gap > 1.5 * period;
    const double fine =
        passing ? period : period * std::exp2(std::min(0.0, std::round(std::log2(gap / period))));
    const double spacing = passing || std::abs(gap - fine) <= 0.25 * fine ? fine : gap;
    const auto beatsSince = [&](std::uint64_t frames) {
        return (static_cast<double>(frames) - static_cast<double>(framesSinceCalled_)) / spacing;
    };
    // From the beat the press named, when that is one of the beats as they are now; and otherwise
    // from the press itself, which was on the music whatever was being called.
    const double named = beatsSince(framesSinceNamed_);
    const double pressed = beatsSince(framesSincePress_);
    const bool onBeat =
        std::abs(named - std::round(named)) <= 0.25 && std::abs(named - pressed) <= 0.5;
    operatorPlace_ =
        static_cast<std::uint64_t>(std::max(0.0, std::round(onBeat ? named : pressed)));
    operatorHalved_ = 1;
    operatorLeft_ = 0;
    operatorBarsPassed_ = 0;
    // And what comes after it is counted in the same.
    beatGap_ = spacing;
    lastGapPassed_ = passing;
}

bool TempoTracker::onPublishedGrid(const TrackedFrame& frame) noexcept {
    // How many of the filter's beats have gone by since the last one it called — normally
    // one, but the filter drops beats through a quiet passage and a slot counted in *calls*
    // would take the published grid with it every time it did. Counted in periods instead,
    // the grid is anchored to the music's own time and a missed beat costs nothing.
    std::uint32_t slot = foldPhase_;
    if (!foldAnchored_ && foldFirstSlot_ >= 0) {
        slot = static_cast<std::uint32_t>(foldFirstSlot_); // see `resetFoldPhase`
    }
    if (foldAnchored_) {
        std::uint32_t steps = 1;
        if (filterIntervalFrames_ != 0) {
            const double periods = static_cast<double>(framesSinceCalled_) /
                                   static_cast<double>(filterIntervalFrames_);
            // Bounded by the divisor: past that a published beat is due whatever the phase
            // says, and an unbounded step would let one long gap rotate it anywhere.
            steps = static_cast<std::uint32_t>(
                std::clamp(std::llround(periods), 1LL, static_cast<long long>(foldDivisor_)));
        }
        slot = (foldSlot_ + steps) % foldDivisor_;
    }
    foldSlot_ = slot;
    foldAnchored_ = true;

    // After the operator divided the grid, the sub-grid the filter's first downbeat is on is the
    // one published — the aim `resetFoldPhase` took, confirmed, or corrected when the filter had
    // skipped a beat or the bar was not known then. The evidence decides afterwards, by its
    // margin, as it always did.
    if (foldAnchorOnDownbeat_ && frame.emitted == TrackedFrame::Emitted::Downbeat) {
        foldPhase_ = slot;
        foldAnchorOnDownbeat_ = false;
    }

    // P(this frame is a beat of any kind). The classes are a softmax over beat / downbeat /
    // non-beat, so a bar start reads high on the second and low on the first; either alone
    // would score the downbeat sub-grid as the weak one. See TrackedFrame.
    const double evidence =
        static_cast<double>(frame.beatActivation) + static_cast<double>(frame.downbeatActivation);
    // One average per sub-grid, each stepped only on its own beats, so that two of them are
    // compared at the same point in their cycle. See Options::foldPhaseMemory for what
    // decaying all of them on every beat does instead. Started at a sub-grid's first beat, not
    // at zero — see `foldScored_`.
    foldScore_[slot] = foldScored_[slot] ? options_.foldPhaseMemory * foldScore_[slot] +
                                               (1.0 - options_.foldPhaseMemory) * evidence
                                         : evidence;
    foldScored_[slot] = true;

    // The leader takes the grid only by a margin, as the meter is taken in
    // `ParticleFilter::meterOf` and for the same reason: two sub-grids trading places is two
    // beats in the wrong place every time they do it.
    std::uint32_t leader = foldPhase_;
    for (std::uint32_t candidate = 0; candidate < foldDivisor_; ++candidate) {
        if (foldScore_[candidate] > foldScore_[leader]) {
            leader = candidate;
        }
    }
    if (leader != foldPhase_ &&
        foldScore_[leader] > foldScore_[foldPhase_] * options_.foldPhaseMargin) {
        foldPhase_ = leader;
    }
    return slot == foldPhase_;
}

void TempoTracker::rememberBeat(std::uint64_t frameIndex) noexcept {
    if (beatFrames_.size() > options_.refineOverBeats) {
        beatFrames_.erase(beatFrames_.begin());
    }
    beatFrames_.push_back(frameIndex);
}

bool TempoTracker::beatsAtTempo() const noexcept {
    // The period of the tempo the beats are reported at, in frames: `calledBpm` is the cloud's
    // tempo moved onto the octave the beats are on, so this is the one to measure them against.
    if (!(state_.calledBpm > 0.0) || beatFrames_.size() < options_.lockBeats) {
        return false;
    }
    const double period = 60.0 / (state_.calledBpm * secondsPerFrame_);
    const double tolerance = options_.refineGapTolerance;
    // Still coming: a tempo the beats stopped at a while ago is not the one being heard.
    if (static_cast<double>(framesSinceCalled_) > 2.0 * (1.0 + tolerance) * period) {
        return false;
    }
    // A period, or an octave either side of one. Which octave the beats are on is
    // `Options::beatOctaveBeats`'s question, and early in a track the decoder often calls its
    // beats at twice the tempo its cloud reports until that rule has seen eight of them:
    // measured on the 23, refusing the half-period gaps put "01 - 808 State" first lock at 13 s
    // rather than 2.4, and "13 - Winter Now" at 21 rather than 2.9. What this rule asks is only
    // that there are beats, regular ones, still coming; the 0.7 or 1.4 of a gap that belongs to
    // no grid is what it refuses.
    for (std::size_t i = beatFrames_.size() - options_.lockBeats + 1; i < beatFrames_.size(); ++i) {
        const double ratio = static_cast<double>(beatFrames_[i] - beatFrames_[i - 1]) / period;
        const bool onGrid = std::abs(ratio - 1.0) <= tolerance ||
                            std::abs(ratio - 2.0) <= 2.0 * tolerance || // a beat let pass
                            std::abs(ratio - 0.5) <= 0.5 * tolerance;   // the beats an octave up
        if (!onGrid) {
            return false;
        }
    }
    return true;
}

double TempoTracker::refinedIntervalFrames(double cloudIntervalFrames) const noexcept {
    if (beatFrames_.size() < options_.refineNeedsBeats + 1 || !(cloudIntervalFrames > 0.0)) {
        return 0.0;
    }
    // A missed beat leaves a gap of twice the period and a spurious one leaves half; both
    // would wreck a mean, so only gaps near the period the cloud believes are counted.
    const double low = cloudIntervalFrames * (1.0 - options_.refineGapTolerance);
    const double high = cloudIntervalFrames * (1.0 + options_.refineGapTolerance);
    double total = 0.0;
    std::size_t counted = 0;
    for (std::size_t i = 1; i < beatFrames_.size(); ++i) {
        const double gap = static_cast<double>(beatFrames_[i] - beatFrames_[i - 1]);
        if (gap >= low && gap <= high) {
            total += gap;
            ++counted;
        }
    }
    return counted >= options_.refineNeedsBeats ? total / static_cast<double>(counted) : 0.0;
}

void TempoTracker::weighBeatOctave(double cloudIntervalFrames) noexcept {
    // This beat's own gap against the cloud's period *now*. Not a median over the last
    // couple of dozen gaps, which is what this was: that window lags a genuine tempo change
    // by half its length, so when the filter goes to double time — as it does on "03 -
    // Fake Sweat", legitimately — the stale median read as "the beats are an octave below
    // the cloud" for eight beats running and this rule fired on a filter that was agreeing
    // with itself. Measured over the 23 tracks of `references/audio` on 2026-09-08, the
    // median rule flagged a false octave on nine of them (Fake Sweat 14 % of beats, eight
    // changes; Jensen 9 %; Alias 8 %) and the per-beat rule on none, while catching Jamie
    // Lidell (89 %) and Moonlake (85 % against 74 %) at least as well. The run below is
    // what makes one gap safe to read: a missed or doubled beat gives a ratio no octave
    // fits and resets it, and nothing moves until `beatOctaveBeats` beats in a row agree.
    const double gap = beatFrames_.size() >= 2
                           ? static_cast<double>(beatFrames_.back() -
                                                 beatFrames_[beatFrames_.size() - 2])
                           : 0.0;
    std::int64_t candidate = 0;
    if (gap > 0.0 && cloudIntervalFrames > 0.0) {
        // A period twice the cloud's is a tempo half of it, so the sign flips on the way from
        // frames to BPM: the beats being *slower* is a *negative* octave.
        const double octaves = std::log2(gap / cloudIntervalFrames);
        const std::int64_t steps = std::llround(octaves);
        if (steps != 0 && std::abs(steps) <= 2 &&
            std::abs(octaves - static_cast<double>(steps)) <= options_.beatOctaveTolerance) {
            candidate = -steps;
        }
    }
    if (candidate != beatOctaveCandidate_) {
        beatOctaveCandidate_ = candidate;
        beatOctaveRun_ = 0;
    }
    ++beatOctaveRun_;
    if (beatOctaveRun_ < options_.beatOctaveBeats || beatOctave_ == beatOctaveCandidate_) {
        return;
    }
    moveBeatOctave(beatOctaveCandidate_);
}

void TempoTracker::moveBeatOctave(std::int64_t octave) noexcept {
    if (octave == beatOctave_) {
        return;
    }
    // The beats have moved an octave against the cloud, so the tempo the fold and the lock
    // have been arguing about has moved with them. Ask the fold again about the beats' new
    // tempo, and carry the lock across by whatever the two answers add up to — which is
    // nothing at all when the fold takes back what the beats gave (a 214 cloud calling
    // beats at 107 under a 70–140 window: folded to 107 before, unfolded 107 now), and a
    // clean octave with the fold off. Either way the published number does not move for a
    // reason the operator cannot hear, and the lock is not argued with about it.
    const std::int64_t before = beatOctave_ + foldOctave_;
    beatOctave_ = octave;
    beatOctaveCandidate_ = octave;
    beatOctaveRun_ = 0;
    state_.calledBpm = calledBpm(state_.rawBpm);
    chooseOctave(state_.calledBpm);
    const std::int64_t moved = (beatOctave_ + foldOctave_) - before;
    lockedBpm_ = applyShift(lockedBpm_, moved);
    candidate_ = applyShift(candidate_, moved);
    // The refinement described the octave that has just been left, the same reason a lock
    // moving to a different tempo drops it.
    refinedBpm_ = 0.0;
}

bool TempoTracker::beatsShowOctave() const noexcept {
    // The median of the filter's last few gaps — up to eight — against the decoder's period over
    // the last beat: a beat let pass or a stray one between two moves the median by nothing,
    // where it would move a single gap a whole octave, and the dip as each beat arrives moves the
    // period by nothing, where the beat's own frame is the bottom of it.
    std::array<double, kBeatRateGaps> gaps{};
    std::size_t count = 0;
    for (std::size_t i = beatFrames_.size(); i >= 2 && count < gaps.size(); --i) {
        gaps[count++] = static_cast<double>(beatFrames_[i - 1] - beatFrames_[i - 2]);
    }
    if (count < 2 || !(decoderBeatPeriod_ > 0.0)) {
        return true; // nothing to show anything with, so nothing shown against it either
    }
    std::sort(gaps.begin(), gaps.begin() + static_cast<std::ptrdiff_t>(count));
    const double median = count % 2 == 1
                              ? gaps[count / 2]
                              : 0.5 * (gaps[count / 2 - 1] + gaps[count / 2]);
    // `weighBeatOctave`'s test, on the median: beats slower than the cloud are a negative octave.
    const double octaves = std::log2(median / decoderBeatPeriod_);
    const std::int64_t steps = std::llround(octaves);
    // **Only a clean answer says the octave has gone.** Across a lock move the last eight gaps
    // straddle both records — four of Moonlake's 30 and four of the next record's 36 put the
    // median at 33, between octaves of a cloud at 18 — and reading that as "no octave" cleared an
    // octave the beats were on, and locked the next record at twice its beats.
    if (std::abs(octaves - static_cast<double>(steps)) > options_.beatOctaveTolerance ||
        std::abs(steps) > 2) {
        return true;
    }
    return -steps == beatOctave_;
}

bool TempoTracker::publishedSpacing(double& median, double& spread) const noexcept {
    const std::size_t size = publishedFrames_.size();
    if (publishedCount_ < size) {
        return false; // not eight gaps yet
    }
    std::array<double, kBeatRateGaps> gaps{};
    const std::size_t newest = (publishedCount_ - 1) % size;
    for (std::size_t i = 0; i < kBeatRateGaps; ++i) {
        const std::size_t later = (newest + size - i) % size;
        const std::size_t earlier = (later + size - 1) % size;
        gaps[i] = static_cast<double>(publishedFrames_[later] - publishedFrames_[earlier]);
    }
    std::sort(gaps.begin(), gaps.end());
    median = 0.5 * (gaps[kBeatRateGaps / 2 - 1] + gaps[kBeatRateGaps / 2]);
    // The quartiles as numpy's default gives them — linear between the two nearest — so this is
    // the same number the sweep that found the frozen readout measured with.
    const auto quantile = [&gaps](double q) {
        const double at = q * static_cast<double>(kBeatRateGaps - 1);
        const auto low = static_cast<std::size_t>(at);
        const std::size_t high = std::min(low + 1, kBeatRateGaps - 1);
        return gaps[low] + (at - static_cast<double>(low)) * (gaps[high] - gaps[low]);
    };
    spread = quantile(0.75) - quantile(0.25);
    return true;
}

void TempoTracker::measureBeatRate() noexcept {
    // The median gap, which a beat let pass or a stray one between two moves by nothing: the
    // dots' own pace, as an eye counting them would give it.
    double median = 0.0;
    double spread = 0.0;
    if (!publishedSpacing(median, spread)) {
        state_.beatsBpm = 0.0;
        return;
    }
    // And nothing at all once the beats have stopped coming: a rate the dots are not moving at
    // would be a claim about beats that are not there.
    if (!(median > 0.0) || static_cast<double>(framesSinceBeat_) > 2.0 * median) {
        state_.beatsBpm = 0.0;
        return;
    }
    state_.beatsBpm = 60.0 / (median * secondsPerFrame_);
    // Most of the gaps the median is of have to be since the press: taken at once, it was the last
    // record's rate for a DOWNBEAT on the first beats of the next.
    if (operatorBar_ && pressedRate_ == 0.0 && publishedSincePress_ > kBeatRateGaps / 2) {
        pressedRate_ = state_.beatsBpm * foldDivisor_;
    }
}

void TempoTracker::publishGrid() noexcept {
    // How far the published number sits above the published beats *by design*: the fold's and
    // the operator's octaves, less what the grid has been divided by to follow them. Zero when
    // the two agree; one after a ×2, which cannot double the beats; minus one where the fold has
    // halved the number and the music has not yet let it halve the beats.
    const std::uint32_t divisor = foldDivisor();
    const std::int64_t divided = divisor >= 4 ? 2 : divisor >= 2 ? 1 : 0;
    const std::int64_t above = foldOctave_ + octaveShift_ + divided;
    state_.clockOctaves = static_cast<std::int32_t>(std::max<std::int64_t>(0, above));
    if (!(state_.bpm > 0.0)) {
        state_.gridBpm = 0.0;
        return;
    }
    // The number on the beats' octave — the refined tempo's precision, on the grid going out —
    // unless the beats themselves say otherwise by more than the lock's band.
    //
    // Before there are eight gaps to say it with, only when what there is says it plainly
    // (`kEarlyRateBand`): a lock can be taken on beats an octave off its number (`beatsAtTempo`),
    // and Link was snapped to 64 with the beats going out at 133.
    const double fromNumber = applyShift(state_.bpm, -above);
    const bool settled = state_.beatsBpm > 0.0;
    const double measured = settled ? state_.beatsBpm : earlyBeatRate();
    bool disagree = false;
    if (settled) {
        disagree = std::abs(fromNumber - measured) > options_.sameTempoTolerance * measured;
    } else if (measured > 0.0) {
        const double octaves = std::log2(measured / fromNumber);
        const double whole = std::round(octaves);
        disagree = whole != 0.0 && std::abs(octaves - whole) <= kEarlyRateBand;
    }
    state_.gridBpm = disagree ? measured : fromNumber;
}

void TempoTracker::keepLastBeats(std::size_t count) noexcept {
    const std::size_t size = publishedFrames_.size();
    const std::size_t kept = std::min({count, publishedCount_, size});
    std::array<std::uint64_t, kBeatRateGaps + 1> last{};
    for (std::size_t i = 0; i < kept; ++i) {
        last[i] = publishedFrames_[(publishedCount_ - kept + i) % size];
    }
    publishedFrames_ = last;
    publishedCount_ = kept;
}

double TempoTracker::earlyBeatRate() const noexcept {
    const std::size_t size = publishedFrames_.size();
    // Two gaps at least, and not once the beats have stopped, as `measureBeatRate` has it.
    if (publishedCount_ < 3 || publishedCount_ >= size) {
        return 0.0;
    }
    // The ones there are, in order; those there are not yet sort to the end.
    std::array<double, kBeatRateGaps> gaps{};
    gaps.fill(std::numeric_limits<double>::infinity());
    const std::size_t count = publishedCount_ - 1;
    for (std::size_t i = 0; i < count; ++i) {
        gaps[i] = static_cast<double>(publishedFrames_[i + 1] - publishedFrames_[i]);
    }
    std::sort(gaps.begin(), gaps.end());
    const double median = 0.5 * (gaps[(count - 1) / 2] + gaps[count / 2]);
    if (!(median > 0.0) || static_cast<double>(framesSinceBeat_) > 2.0 * median) {
        return 0.0;
    }
    return 60.0 / (median * secondsPerFrame_);
}

double TempoTracker::calledBpm(double cloudBpm) const noexcept {
    return applyShift(cloudBpm, beatOctave_);
}

double TempoTracker::decoderBpm() const noexcept {
    // The inverse of the three steps between the cloud and the published number: the beats'
    // octave (`calledBpm`), then the fold's and the operator's (`inChosenOctave`).
    return applyShift(state_.bpm, -(beatOctave_ + foldOctave_ + octaveShift_));
}

double TempoTracker::calledPeriodFrames() const noexcept {
    return static_cast<double>(filterIntervalFrames_) * applyShift(1.0, -beatOctave_);
}

void TempoTracker::setOptions(const Options& options) noexcept {
    // A window the operator has moved is a new question, so the octave the fold had
    // settled on under the old one is not an answer to it.
    const bool windowMoved = options.octaveFold != options_.octaveFold ||
                             options.foldInDecoder != options_.foldInDecoder ||
                             options.minBpm != options_.minBpm || options.maxBpm != options_.maxBpm;
    // The octave the old window had the tempo in. With the fold here that is the one it chose;
    // with the fold in the decoder nothing is chosen here (`chooseOctave`), and it has to be
    // asked of the old window — or a tempo the beats had put outside it read as octave 0, and
    // any edit of the window at all dropped the lock.
    const bool decoderFolded = options_.octaveFold && options_.foldInDecoder;
    const std::int64_t octaveBefore =
        foldChosen_                                    ? foldOctave_
        : decoderFolded && state_.calledBpm > 0.0 ? windowOctave(state_.calledBpm)
                                                       : 0;
    options_ = options;
    scaleFrameCounts();
    // **Only the window decides the octave, so only the window can cost the lock.** Every
    // change used to test the locked tempo against the window, and a tempo that ÷2, ×2 or the
    // hysteresis had legitimately put outside it was unlocked by a nudge of the latency slider.
    if (!windowMoved) {
        return;
    }
    forgetFold();
    // And a moved window only when it puts the tempo in another octave. Compared as octaves
    // rather than as tempi: the locked tempo is the refined one, which can sit a few BPM from
    // the coarse tempo the octave is chosen from, and a window that leaves the octave alone has
    // not excluded anything that was being published.
    //
    // With the fold in the decoder this folds nothing, so the tempo published stays what it
    // was whatever the window says; the window has excluded it only when it was inside the old
    // window and is outside the new. One the beats or a hold kept outside the window stays
    // locked through any edit.
    const std::int64_t octaveAfter =
        state_.calledBpm > 0.0 ? windowOctave(state_.calledBpm) : std::int64_t{0};
    const bool excluded = options_.foldInDecoder ? octaveBefore == 0 && octaveAfter != 0
                                                 : octaveAfter != octaveBefore;
    if (state_.locked && options_.octaveFold && state_.calledBpm > 0.0 && excluded) {
        dropExcludedLock();
    }
    publishGrid();
}

void TempoTracker::dropExcludedLock() noexcept {
    const double shown = state_.bpm;
    state_.locked = false;
    // The operator has excluded what was being published, so there is nothing left
    // worth holding on to: hunt from what is playing now, following the cloud as
    // during a first acquisition.
    everLocked_ = false;
    refinedBpm_ = 0.0;
    lockHeld_ = 0;
    chooseOctave(state_.calledBpm);
    lockedBpm_ = inChosenOctave(state_.calledBpm);
    state_.bpm = lockedBpm_;
    state_.refined = false;
    candidate_ = lockedBpm_;
    agreeing_ = 0;
    disagreeing_ = 0;
    beatFrames_.clear();
    // The tempo the moved window leaves: a lock taken at it again is this record still,
    // one taken somewhere else is the next (see `tempoLetGo_`). Where the decoder does the
    // folding there are two of them: the number it has now, which it most often locks on again
    // first, and what the window makes of it. Taken for the next record on either, the same one
    // lost its bar and its ÷2.
    tempoLetGo_ = lockedBpm_;
    tempoLetGoFolded_ = fold(state_.calledBpm);
    framesSinceLetGo_ = 0;
    // Moved round the number on screen, the window is to do what the ÷2 or the ×2 did.
    const double without = applyShift(tempoLetGoFolded_, -octaveShift_);
    const bool roundTheNumber =
        options_.foldInDecoder && std::abs(without - shown) <= options_.sameTempoTolerance * shown;
    shiftTheWindowTakes_ = roundTheNumber ? octaveShift_ : 0;
}

double TempoTracker::fold(double bpm) const noexcept {
    const double folded =
        options_.octaveFold ? foldInto(bpm, options_.minBpm, options_.maxBpm) : bpm;
    return applyShift(folded, octaveShift_);
}

void TempoTracker::forgetFold() noexcept {
    foldChosen_ = false;
    foldOctave_ = 0;
}

double TempoTracker::inChosenOctave(double bpm) const noexcept {
    return applyShift(applyShift(bpm, foldOctave_), octaveShift_);
}

void TempoTracker::chooseOctave(double bpm) noexcept {
    // With the window inside the decoder there is nothing to choose: the tempo arrives in
    // the octave the posterior settled on, window and all. See Options::foldInDecoder.
    if (!options_.octaveFold || options_.foldInDecoder || !(bpm > 0.0)) {
        forgetFold();
        return;
    }
    const bool inWindow = bpm >= options_.minBpm && bpm < options_.maxBpm;
    // The window widened by the hysteresis at both ends: more than an octave wide by
    // construction, so inside the overlap an estimate is legitimately in range in two
    // octaves at once and something has to choose between them. Three rules, in order; the
    // second and third are `windowOctave`, which `setOptions` asks as well.
    const double margin = 1.0 + std::max(0.0, options_.foldHysteresis);
    const double low = options_.minBpm / margin;
    const double high = options_.maxBpm * margin;

    // 1. Continuity, but only where the answer is genuinely ambiguous — an estimate that
    //    has left the operator's actual window and is out among the hysteresis. There the
    //    octave already in force stands, which is what stops a track sitting *on* an edge
    //    flipping between octaves. Under the default 70-140, a 140 BPM track is exactly on
    //    one: its cloud reports interval 21 or interval 22, 142.9 BPM or 136.4 with nothing
    //    in between because the state space holds nothing in between, and a plain fold
    //    folds the first and not the second — an octave apart, twice a second, measured
    //    fifty times in 213 seconds on `references/audio`'s "01 - Pirates".
    //
    //    Not before a lock, though: the octave on offer then is whatever the cloud's
    //    opening guesses folded to, and being sticky about that is how a 133 BPM track came
    //    out at 66.7 ("1 - Jungle - GOOD TIMES", measured). A hysteresis holds a position
    //    that was arrived at; it does not freeze the first noise that came along.
    if (!inWindow && foldChosen_ && everLocked_) {
        const double kept = applyShift(bpm, foldOctave_);
        if (kept >= low && kept < high) {
            return;
        }
    }
    // 2. No correction unless one is needed. An estimate inside the window — or inside the
    //    hysteresis with nothing to be continuous with — is published as it stands.
    //
    //    Guarding rule 1 on `inWindow` is what makes this reachable again after an excursion,
    //    and it has to be: the widened window spans 1.27 octaves, so from one octave down
    //    the *whole* of the identity's range still satisfies rule 1. Without the guard a
    //    single passage where the cloud ran to double time left the tempo halved for the
    //    rest of the track — which is exactly what "1 - Jungle - GOOD TIMES" did, reading
    //    66.7 for a cloud whose median was 133.7.
    // 3. Out of range in both directions: fold, as the operator asked.
    foldOctave_ = windowOctave(bpm);
    foldChosen_ = true;
}

std::int64_t TempoTracker::windowOctave(double bpm) const noexcept {
    const double margin = 1.0 + std::max(0.0, options_.foldHysteresis);
    if (bpm >= options_.minBpm / margin && bpm < options_.maxBpm * margin) {
        return 0; // chooseOctave's rule 2
    }
    const double folded = foldInto(bpm, options_.minBpm, options_.maxBpm);
    // Recovered rather than counted, because foldInto gives up when the window is narrower
    // than an octave and the number of steps it took is not the number that lands there.
    return std::llround(std::log2(folded / bpm));
}

void TempoTracker::movePublishedOctave(std::int64_t moved) noexcept {
    // **Everything published moves by exactly the octaves asked for** — the tempo on screen,
    // the lock, the argument for the next lock, and the refinement the beats have earned — so
    // ÷2 publishes half of what was showing and a lock that was there stays. This used to
    // rebuild the published tempo from the filter's continuous estimate: ÷2 published half of
    // *that*, 61.2 rather than 64.15 on the synthetic excerpt, and a tap whose rebuilt number
    // differed from the refined one by more than the lock's tolerance — most of them, measured —
    // dropped the lock, so Link was sent nothing while the operator tapped and then a forced snap
    // at the rough tempo.
    //
    // The beat spacing is kept: it is measured on the filter's own grid, which no octave
    // instruction moves, and turned into a tempo in the chosen octave every time it is read.
    lockedBpm_ = applyShift(lockedBpm_, moved);
    candidate_ = applyShift(candidate_, moved);
    refinedBpm_ = applyShift(refinedBpm_, moved);
    // And the tempo a pin let go of, which the next lock is compared with: left where it was, a
    // ÷2 pressed in the moment after PIN came off made the same record look like the next one,
    // and the lock that came back threw the ÷2 away.
    tempoLetGo_ = applyShift(tempoLetGo_, moved);
    tempoLetGoFolded_ = applyShift(tempoLetGoFolded_, moved);
    state_.bpm = applyShift(state_.bpm, moved);
    // And the grid with it, on the press rather than on the next frame: a reader of the
    // state between the two would otherwise see the number halved and the divisor not. The
    // shift too, so the window says ÷2 the moment the number halves.
    state_.beatDivisor = foldDivisor();
    state_.octaveShift = static_cast<std::int32_t>(octaveShift_);
    // And the beats' own rate measured afresh, for the reason `resetFoldPhase` gives.
    if (moved != 0) {
        publishedCount_ = 0;
        state_.beatsBpm = 0.0;
    }
    // A grid this divides is divided by the operator — see `resetFoldPhase`.
    operatorDivided_ = true;
    publishGrid();
}

void TempoTracker::halve() noexcept {
    if (octaveShift_ <= -kMaxOctaveShift) {
        return; // two octaves down already; see kMaxOctaveShift
    }
    --octaveShift_;
    shiftFromTap_ = false;
    // Now, whether or not the tracker is locked: this is the one case where a hunting
    // tracker's published tempo is allowed to move without a lock behind it, because it
    // moved because they asked.
    movePublishedOctave(-1);
}

void TempoTracker::redouble() noexcept {
    if (octaveShift_ >= kMaxOctaveShift) {
        return; // two octaves up already; see kMaxOctaveShift
    }
    ++octaveShift_;
    shiftFromTap_ = false;
    movePublishedOctave(1);
}

void TempoTracker::seedTempo(double bpm) noexcept {
    if (!(bpm > 0.0)) {
        return;
    }
    // The octave being published, relative to the beats: what a tap is an instruction about.
    const std::int64_t before = foldOctave_ + octaveShift_;
    // With the fold in the decoder the window decides nothing here, so a tap that moves it off the
    // tempo a lock is on has to say so, as dragging it does (`setOptions`). It moved the window
    // and nothing else: pinned at 69 and tapped at 138, takt4 stayed at 69 under a window of 98
    // to 195.
    const bool wasInside = options_.octaveFold && options_.foldInDecoder && state_.locked &&
                           state_.calledBpm > 0.0 && windowOctave(state_.calledBpm) == 0;
    if (options_.octaveFold) {
        // An octave centred on the tap, so a tap 5 % out — which every human tap is — still
        // lands the tempo it meant squarely inside, and its neighbours squarely outside.
        const double half = std::sqrt(2.0);
        options_.minBpm = bpm / half;
        options_.maxBpm = bpm * half;
        octaveShift_ = 0;
        shiftFromTap_ = false;
        forgetFold(); // a new window, so a new question about which octave
    } else if (state_.calledBpm > 0.0) {
        // **A tap does not switch the fold on**, and that is the whole of this branch.
        //
        // It used to: `octaveFold = true` sat here, on the reasoning that an operator naming
        // a tempo has named a window too. But takt4 is handed a *set* — one record after
        // another — and the window that a tap set for the record playing then stayed on and
        // silently halved or doubled the next one. A setting the operator
        // switched off must not come back on because they tapped.
        //
        // So with the fold off, the tap moves the published tempo onto the octave it named
        // using the manual shift — which is exactly what ÷2 and ×2 do, is the only thing
        // "the operator said which octave" can mean without a window, and lasts for as long
        // as the tracker is on this tempo rather than for the rest of the set.
        //
        // Against the tempo the beats are on, not the cloud's: an operator tapping 100 over
        // Moonlake — cloud at 200, beats at 100, readout already 100 — has named the octave
        // being published and asked for nothing to move.
        //
        // Bounded like ÷2 and ×2 (see kMaxOctaveShift), and marked as a tap's, which is what
        // lets the next track drop it: "for as long as the tracker is on this tempo" is the
        // promise above, and nothing used to keep it.
        octaveShift_ = std::clamp<std::int64_t>(std::llround(std::log2(bpm / state_.calledBpm)),
                                                -kMaxOctaveShift, kMaxOctaveShift);
        shiftFromTap_ = octaveShift_ != 0;
    }

    // **Decided by the octave, not by the number.** A tap names an octave; the tempo within it
    // is the filter's to measure, and a human tap is a few per cent out anyway. So a tap that
    // agrees with the octave being published moves nothing at all — not the lock, not the
    // refinement — and one that names another octave moves everything published by exactly
    // that, the way ÷2 and ×2 do, and the lock stays with it. It used to rebuild the tempo from
    // the filter's continuous estimate and drop the lock whenever that differed from what was
    // showing by more than the lock's tolerance, which on the library it was measured on it
    // did on most locked frames.
    chooseOctave(state_.calledBpm);
    movePublishedOctave((foldOctave_ + octaveShift_) - before);
    if (wasInside && windowOctave(state_.calledBpm) != 0) {
        dropExcludedLock();
        publishGrid();
    }
}

bool TempoTracker::pointsAtCalled() const noexcept {
    return foldDivisor_ > 1 && octaveShift_ < 0 && foldOctave_ >= 0;
}

bool TempoTracker::lastBeatIsNearer() const noexcept {
    if (beatsSeen_ == 0 || filterIntervalFrames_ == 0) {
        return false; // no beat behind, or no idea when the next one is due
    }
    // Nearer than the next beat, whose best estimate is one period after the last one. The
    // comparison is doubled rather than halved so it stays in whole frames.
    //
    // Of the beats the operator can hear. Under a fold that halves the grid every second of the
    // filter's beats is no beat of the music's, so the period is the published one. Under a ÷2 of
    // the operator's own every one of them is: the published half was the only half a press could
    // name, so with the bar a beat out no DOWNBEAT could put it right.
    if (pointsAtCalled()) {
        return 2.0 * static_cast<double>(framesSinceCalled_) < calledPeriodFrames();
    }
    return 2.0 * static_cast<double>(framesSinceBeat_) <
           calledPeriodFrames() * static_cast<double>(foldDivisor());
}

void TempoTracker::snapDownbeat() noexcept {
    // Either way a correction is now owed to the outputs, and the next beat carries it.
    snapUnsent_ = true;
    framesSincePress_ = 0;
    if (!lastBeatIsNearer()) {
        snapPending_ = true; // the beat being pointed at has not happened yet
        return;
    }
    // The operator is pointing at the beat just called, so the bar starts there and this
    // beat's successor is beat 2 — not beat 1, which is what made every snap read a beat
    // late. Nothing is left pending: the bar is known now and takes effect now.
    snapPending_ = false;
    // A beat a ÷2 left out is not one the rig has had as anything.
    const std::uint64_t since = pointsAtCalled() ? 0 : calledSinceBeat_;
    const bool wasBarStart = state_.beatInBar == 1 && calledSinceBeat_ == since;
    const std::uint64_t ago = pointsAtCalled() ? framesSinceCalled_ : framesSinceBeat_;
    placeBar(since, ago, ago);
    state_.beatInBar = 1;
    if (!wasBarStart) {
        // A bar the operator has just declared, which the count above did not make. Had it
        // already been beat 1 the bar was counted when it was called, and counting it twice
        // would make a snap that changed nothing move the bar number.
        ++state_.bars;
        // And its first beat has already gone out as another beat, so no downbeat rule heard
        // it. Said here so the output thread can fire that bar's rules now, late by however
        // long the press took, rather than skip the bar.
        ++state_.barsDeclared;
        state_.declaredBar = state_.bars;
    }
}

void TempoTracker::setLockPinned(bool pinned) noexcept {
    if (pinned == lockPinned_) {
        return; // idempotent: a control surface may resend its state at will
    }
    lockPinned_ = pinned;
    state_.pinned = pinned;
    if (pinned) {
        // Pin what is showing — **once a lock has been earned**, the tempo that lock was on or
        // is holding. Before that, `lockedBpm_` is the hunt's candidate of the moment, and
        // raising the flag on it held the decoder to it and fed it to Link as locked: pinning
        // noise. A pin pressed while hunting is kept, and acquisition — which the pin does not
        // touch — raises the flag in its own time.
        // And not after the input has gone quiet (`setNoSignal`): the lock that was earned was
        // on a deck that has since stopped.
        if (everLocked_ && state_.acquired && lockedBpm_ > 0.0) {
            state_.locked = true;
            disagreeing_ = 0;
        }
        return;
    }
    // Released: the lock goes too, and the beat spacing collected under it with it, so
    // what comes back is a genuine re-acquisition rather than the old tempo wearing a
    // new lock. That includes not *holding* the released tempo while hunting, which an
    // ordinary unlock does: the operator letting go is saying "that was wrong, look
    // again", and holding it would be the one thing they were trying to shed.
    //
    // What it was, though, is remembered: a lock taken afterwards at another tempo is the next
    // record, and has its ÷2 or ×2 dropped as any other would (see `tempoLetGo_`).
    if (everLocked_) {
        tempoLetGo_ = lockedBpm_;
        tempoLetGoFolded_ = 0.0;
    }
    state_.locked = false;
    everLocked_ = false;
    refinedBpm_ = 0.0;
    lockHeld_ = 0;
    state_.refined = false;
    agreeing_ = 0;
    disagreeing_ = 0;
    beatFrames_.clear();
}

void TempoTracker::advanceBar(bool filterCalledDownbeat) noexcept {
    const std::uint32_t meter = state_.beatsPerBar;

    // Where the filter says we are, on its own terms and untouched by any press.
    if (filterCalledDownbeat) {
        filterBeatInBar_ = 1;
    } else if (filterBeatInBar_ != 0 && meter > 0) {
        filterBeatInBar_ = filterBeatInBar_ % meter + 1;
    }

    if (snapPending_) {
        // A press that named a beat still to come: this is it, so the bar starts here. The one
        // that named the beat just gone took effect in snapDownbeat() and left nothing pending.
        snapPending_ = false;
        // A beat ago at the most: a press in a passage with none waits for the next there is.
        framesSincePress_ = std::min<std::uint64_t>(framesSincePress_, filterIntervalFrames_);
        placeBar(0, 0, framesSincePress_);
    }

    if (operatorBar_) {
        // **The operator's own count from the beat they named**, whatever the filter thinks the
        // bar is. It was a rotation of the filter's, so the filter finding the right bar by itself
        // — which it does, or fails to, every few bars — moved the operator's off it, and every
        // downbeat was wrong until the next press.
        state_.bars += std::exchange(operatorBarsPassed_, 0);
        const std::uint64_t place = operatorPlace_ / std::max<std::uint32_t>(foldDivisor_, 1);
        state_.beatInBar = meter > 0 ? static_cast<std::uint32_t>(place % meter) + 1 : 1;
    } else {
        // The filter's; or 0, a beat before anything has an opinion on the bar, rather than a
        // guess of 1.
        state_.beatInBar = filterBeatInBar_;
    }
    // A bar starts where the published one does, which without a press is where the
    // filter's does. Without a meter the position cannot advance, so beat 1 would repeat
    // on every beat and count a bar each time: there, only the filter calling a downbeat
    // is a new bar.
    if (state_.beatInBar == 1 && (meter > 0 || filterCalledDownbeat)) {
        ++state_.bars;
    }
}

void TempoTracker::updateLock(double folded) noexcept {
    // "Is this a different tempo?" — never "is this a different number?". The state space's
    // neighbouring intervals are 4.3 % apart at 130 BPM, so a cloud whose median hops
    // between interval 22 and interval 23 is not changing tempo, and counting that as
    // disagreement is why no lock survived a long passage. See Options::sameTempoTolerance.
    const auto sameTempo = [this](double a, double b) noexcept {
        return b > 0.0 && std::abs(a - b) <= options_.sameTempoTolerance * b;
    };

    // Whichever tempo is currently being argued for, tracked whether or not there is a lock
    // — so the frames that unwound one already count towards whatever replaces it, and a
    // genuine change costs `unlockAfter + relockAfter` rather than the two added up twice.
    if (agreeing_ != 0 && sameTempo(folded, candidate_)) {
        ++agreeing_;
        // The band is six per cent wide and a run can start anywhere in it, so let the
        // candidate settle on the middle of its own evidence rather than on its first
        // frame. Capped, or a candidate agreed with for a minute would stop moving at all.
        const double weight = static_cast<double>(std::min(agreeing_, lockAfter_));
        candidate_ += (folded - candidate_) / weight;
    } else {
        candidate_ = folded;
        agreeing_ = 1;
    }

    if (state_.locked) {
        ++lockHeld_;
        if (sameTempo(folded, lockedBpm_)) {
            disagreeing_ = 0;
            return;
        }
        // Disagreement has to be sustained.
        if (++disagreeing_ < unlockAfter_) {
            return;
        }
        if (lockPinned_) {
            // The whole of the pin, in one branch: the disagreement is measured and simply
            // not acted on. Parked at the threshold rather than left to run, so the count
            // keeps meaning "still disagreeing" and not "for how long", which nothing asks
            // and which would overflow given a long enough set.
            disagreeing_ = unlockAfter_;
            return;
        }
        state_.locked = false;
        // `lockedBpm_` deliberately stays where it is. An unlock says the tracker is no
        // longer sure, not that it has a better answer, and moving the published tempo here
        // was the loudest half of "140 to 90 in seconds": the candidate that unwound the
        // lock was published the instant the count ran out, before anything had agreed with
        // it. Now it has to earn a lock of its own first, and a transient excursion — the
        // cloud wandering off through a breakdown and coming back — costs nothing at all,
        // because what it comes back to is the tempo still being published.
        disagreeing_ = 0;
        return;
    }

    // Not locked, pinned or not: a pin holds a flag up, it does not raise one.
    if (!everLocked_) {
        // Nothing to hold yet, so the published tempo follows the cloud and there is
        // something to look at while it hunts. After the first lock it holds — see process().
        lockedBpm_ = candidate_;
    }
    // Replacing an established tempo is a different question from finding one, and costs
    // more agreement: see Options::relockAfter. Coming back to what is already being
    // published is not a replacement, so it re-locks at the ordinary price and the operator
    // never sees the number move.
    const bool replacing = everLocked_ && !sameTempo(candidate_, lockedBpm_);
    // **And a lock the operator let go of — a pin released, a window moved — was a tempo too.**
    // Both leave `everLocked_` false, so the next lock never counted as replacing anything, and
    // a ÷2 pinned on a drum-and-bass record, released after the mix into house, halved the
    // house record with its beats divided.
    const bool nextRecord =
        !isWhatTheWindowMadeOfIt(candidate_) &&
        (replacing || (!everLocked_ && tempoLetGo_ > 0.0 && !isTempoLetGo(candidate_)));
    std::size_t needed = lockAfter_;
    if (replacing) {
        // A share of how long the incumbent has held, between the two bounds. Charging the
        // full price from birth is what made a bad first lock permanent — see relockAfter.
        needed = std::clamp(lockHeld_ / kDefenceShare, lockAfter_, relockAfter_);
    }
    // And whatever the agreement, only a tempo the decoder is calling beats at: Options::lockBeats.
    // And only once something with a pulse has been heard: see `setWaitingForPulse`.
    if (agreeing_ >= needed && beatsAtTempo() && !state_.waitingForPulse) {
        takeLock(replacing, nextRecord);
    }
}

void TempoTracker::takeLock(bool replacing, bool nextRecord) noexcept {
    // What the decoder makes of a window the operator moved is that record still, whichever way the
    // lock came to it — and where the window is round the number they had with a ÷2 or a ×2, that
    // one goes: see `shiftTheWindowTakes_`.
    const bool asTheWindow = isWhatTheWindowMadeOfIt(candidate_);
    nextRecord = nextRecord && !asTheWindow;
    if (asTheWindow && shiftTheWindowTakes_ != 0) {
        const std::int64_t left =
            std::clamp(octaveShift_ - shiftTheWindowTakes_, -kMaxOctaveShift, kMaxOctaveShift);
        candidate_ = applyShift(candidate_, left - octaveShift_);
        octaveShift_ = left;
        shiftFromTap_ = shiftFromTap_ && left != 0;
    }
    // The operator's octave shift goes with the record it was for, unless they asked for it to
    // stay. A different tempo taking the lock is the next
    // record of the set, and a ÷2 that fitted the last one halved this one with its beats
    // divided until somebody pressed ×2. A tap's shift always goes: it named the last record's
    // tempo, not an octave for the rest of the night. The candidate was agreed with under the
    // shift, so the shift comes back out.
    if (nextRecord && octaveShift_ != 0 && (shiftFromTap_ || !options_.keepOctaveShift)) {
        candidate_ = applyShift(candidate_, -octaveShift_);
        octaveShift_ = 0;
        shiftFromTap_ = false;
    }
    // The operator's own letting go, taken back at the tempo it was: the same record.
    const bool sameRecord =
        state_.acquired && (asTheWindow || (tempoLetGo_ > 0.0 && isTempoLetGo(candidate_)));
    if (!sameRecord) {
        ++state_.locksEarned;
    }
    if (asTheWindow || !sameRecord) {
        tempoLetGoFolded_ = 0.0;
        shiftTheWindowTakes_ = 0;
    }
    tempoLetGo_ = 0.0;
    if (replacing) {
        refinedBpm_ = 0.0; // the beat spacing under the old tempo says nothing about this one
        lockHeld_ = 0;     // and this tempo has earned nothing yet either
        // Nor does the octave evidence: it was gathered about a tempo that has just been
        // replaced. See Options::foldSupportFrames.
        foldRun_ = 0;
        foldSupported_ = false;
    }
    // **And the octave the filter's beats sit at against its cloud is kept only if the beats
    // still show it** — on a lock move, and on the first lock after no signal. It is a property
    // of the filter rather than of the tempo, so it used to be kept through both — and nothing but
    // a reset ever cleared it, so an octave learnt on one record could ride into the next one's
    // lock with the beats no longer on it: the number twice the beats, and the outputs predicting
    // at half their spacing. One the beats still show stays (Moonlake's cloud at 200 and beats at
    // 100, throughout), so a lock move costs it nothing; one they do not is cleared, and
    // `weighBeatOctave` learns it again if it comes back. The candidate is carried across, so the
    // lock lands on the beats' tempo either way.
    if ((replacing || beatOctaveUnconfirmed_) && beatOctave_ != 0 && !beatsShowOctave()) {
        moveBeatOctave(0);
    }
    beatOctaveUnconfirmed_ = false;
    // **And the beats' own rate measured afresh from here.** It is the median of the last eight
    // published gaps, and a lock needs only a few beats at its tempo: the rest were the passage
    // before it, so the first locked beats — the one Link snaps its session to among them — went
    // out at that passage's spacing, up to twice off ("locked 89.8, snapped at 171.4"). Until
    // there are eight gaps of the lock's own, the grid goes out at the lock's number — unless the
    // beats that earned the lock, kept here, and those since plainly disagree with it, which they
    // can by an octave (`publishGrid`).
    const bool barStands = operatorBarStands();
    if (barStands && pressIsNews()) {
        recountBar();
    }
    keepLastBeats(options_.lockBeats);
    state_.beatsBpm = 0.0;
    // **A lock at another tempo is the next record, and its bar is the filter's.** A DOWNBEAT was
    // about the record it was pressed on, and so was the half of the beats a ÷2 kept: carried on,
    // the next record's downbeats could fall on the half that is not sent, and be no bar at all.
    // Unless the press was about this record already (`operatorBarStands`).
    if (nextRecord && !barStands) {
        operatorBar_ = false;
        if (foldDivisor_ > 1 && octaveShift_ < 0) {
            forgetGridPhase();
            filterBeatInBar_ = 0;
        }
    }
    state_.locked = true;
    state_.acquired = true;
    everLocked_ = true;
    lockedBpm_ = candidate_;
    disagreeing_ = 0;
}

bool TempoTracker::isTempoLetGo(double bpm) const noexcept {
    const auto near = [&](double was) {
        return was > 0.0 && std::abs(bpm - was) <= options_.sameTempoTolerance * was;
    };
    return near(tempoLetGo_) || near(tempoLetGoFolded_);
}

bool TempoTracker::isWhatTheWindowMadeOfIt(double bpm) const noexcept {
    return tempoLetGoFolded_ > 0.0 &&
           static_cast<double>(framesSinceLetGo_) * secondsPerFrame_ <= kWindowSettleSeconds &&
           std::abs(bpm - tempoLetGoFolded_) <= options_.sameTempoTolerance * tempoLetGoFolded_;
}

bool TempoTracker::operatorBarStands() const noexcept {
    if (!operatorBar_) {
        return false;
    }
    if (pressIsNews()) {
        return true;
    }
    // The number has moved and the beats have not: the same record, read at another octave. By the
    // beats that earned this lock and none before: the two gaps between them, or the shorter where
    // one was let pass, as one is now and then. The two together where they are one length, or a
    // beat called a frame early was a tempo of its own.
    const std::size_t count = beatFrames_.size();
    if (!(pressedRate_ > 0.0) || count < 3) {
        return false;
    }
    const auto last = static_cast<double>(beatFrames_[count - 1] - beatFrames_[count - 2]);
    const auto before = static_cast<double>(beatFrames_[count - 2] - beatFrames_[count - 3]);
    const double shorter = std::min(last, before);
    const double gap = std::abs(last - before) <= 0.25 * shorter ? 0.5 * (last + before) : shorter;
    const double now = gap > 0.0 ? 60.0 / (gap * secondsPerFrame_) : 0.0;
    return std::abs(now - pressedRate_) <= options_.sameTempoTolerance * pressedRate_;
}

void TempoTracker::relockOnBeats(bool confident) noexcept {
    // The frozen readout and nothing else: unlocked after a lock, with the outputs live. A first
    // lock, and a lock that comes back after no signal, are earned the ordinary way.
    if (!options_.relockOnBeats || !confident || state_.locked || !everLocked_ ||
        !state_.acquired || state_.noSignal) {
        return;
    }
    // Not the moment the old lock lets go: see `kRelockWaitSeconds`.
    if (static_cast<double>(unlockedFrames_) * secondsPerFrame_ < kRelockWaitSeconds) {
        return;
    }
    double median = 0.0;
    double spread = 0.0;
    if (!publishedSpacing(median, spread) || !(median > 0.0) || !(spread < kRelockSpread * median) ||
        !(decoderBeatPeriod_ > 0.0)) {
        return;
    }
    // The period of the grid the filter is calling, which the published beats are every
    // `foldDivisor_`th of — the gaps above were all measured under it, since a change of divisor
    // starts the measurement again (`resetFoldPhase`).
    const double called = median / static_cast<double>(std::max<std::uint32_t>(foldDivisor_, 1));
    // The decoder's own tempo, judged over the last beat, has to be calling those beats: on the
    // octave the filter is known to emit at, or on its own cloud's when the beats have left that
    // octave behind — which is then cleared, being the beats' evidence that it is stale.
    const auto agrees = [&](std::int64_t octave) {
        const double period = applyShift(decoderBeatPeriod_, -octave);
        return std::abs(called / period - 1.0) <= options_.sameTempoTolerance;
    };
    if (!agrees(beatOctave_)) {
        if (beatOctave_ == 0 || !agrees(0)) {
            return;
        }
        moveBeatOctave(0);
    }
    // In the published octave: the fold's and the operator's, as every lock is.
    const double beats = inChosenOctave(60.0 / (called * secondsPerFrame_));
    // A replacement only. The tempo still published comes back at the ordinary price, as it
    // always has, and loses nothing by waiting. **The published one**, not the lock's: clearing
    // an octave the beats have left carries the lock across to the beats' tempo — and the beats
    // were then the lock's tempo, and nothing was replaced, with the number frozen an octave off.
    const double shown = state_.bpm;
    if (shown > 0.0 && std::abs(beats - shown) <= options_.sameTempoTolerance * shown) {
        return;
    }
    candidate_ = beats;
    agreeing_ = lockAfter_;
    // The octave the beats are on has just been checked against the decoder, so `takeLock`'s
    // own look at it finds what this found.
    takeLock(true, true);
}

void TempoTracker::setNoSignal(bool noSignal) noexcept {
    if (noSignal == state_.noSignal) {
        return;
    }
    state_.noSignal = noSignal;
    if (!noSignal) {
        return; // the next lock is earned in the ordinary way
    }
    // The beats the contrast was measured on are gone with the music.
    forgetContrast();
    state_.locked = false;
    state_.acquired = false;
    candidate_ = 0.0;
    agreeing_ = 0;
    disagreeing_ = 0;
    // A new acquisition, not a challenge to the old lock: see the declaration.
    lockHeld_ = 0;
    smoothedConfidence_ = 0.0;
    state_.confidence = 0.0;
    // A gap across the silence is not a beat period, and the beats before it are not this
    // tempo's evidence.
    beatFrames_.clear();
    publishedCount_ = 0;
    state_.beatsBpm = 0.0;
    beatIntervalCount_ = 0;
    decoderBeatPeriod_ = 0.0;
    // Nor is the spacing it was refined from: a next record within the lock's band of the last
    // went out at the last one's tempo for its first five to eight locked beats, the one Link
    // snaps to among them.
    refinedBpm_ = 0.0;
    tempoLetGoFolded_ = 0.0; // nor is what comes next the record a window was moved under
    // Nor is the octave the filter's beats were at against its cloud known any more: that was the
    // stopped record's. It is not simply cleared — the same record coming back calls its beats
    // where it did, and a cleared octave read Moonlake (cloud 200, beats 100) at 200 for eight
    // beats after every silence — but the next lock keeps it only if the beats show it, as a lock
    // move does (`takeLock`).
    beatOctaveUnconfirmed_ = beatOctave_ != 0;
    // **Nor is the bar.** The decoder throws its own away in the silence, so a DOWNBEAT's
    // rotation kept from the stopped record turned the next record's every downbeat into beat 4
    // — its downbeat cues, its bar rules, Link's bar and the MIDI clock's — until DOWNBEAT was
    // pressed again. The next record's bar is the filter's, from its first downbeat.
    //
    // **And which half of the beats a ÷2 sends goes with it.** That was chosen by the stopped
    // record's bar; kept, the next record's downbeats fell on the half that is not sent as often
    // as not, and with no downbeat ever sent its beats had no place in a bar at all: no bar rule
    // fired, Link was never put under it, and a waiting MIDI clock went on waiting.
    forgetBar();
    forgetGridPhase();
    publishGrid();
}

std::optional<BeatEvent> TempoTracker::process(const TrackedFrame& frame) noexcept {
    locksBefore_ = state_.locksEarned;
    // Every frame's activation, for the contrast at the beats: see `measureContrast`.
    if (!recentActivation_.empty()) {
        recentActivation_[frame.frameIndex % recentActivation_.size()] =
            frame.beatActivation + frame.downbeatActivation;
        newestFrame_ = frame.frameIndex;
    }
    // One-pole smoothing of the cloud's agreement with its own median. The filter's
    // per-frame value is far too jumpy to gate on directly.
    const double alpha = 1.0 / confidenceSmoothing_;
    smoothedConfidence_ += alpha * (frame.tempoAgreement - smoothedConfidence_);
    state_.confidence = smoothedConfidence_;
    state_.rawBpm = frame.bpm;
    state_.calledBpm = calledBpm(frame.bpm);
    state_.beatsPerBar = frame.beatsPerBar;
    // Where in the beat we are, for a snap arriving between two frames to read. Kept even
    // when the interval is zero, because it is the last one known that says how long a beat
    // lasts, not this frame's absence of one.
    ++framesSinceBeat_;
    ++framesSinceCalled_;
    ++framesSincePress_;
    ++framesSinceNamed_;
    ++framesSinceLetGo_;
    if (frame.intervalFrames > 0) {
        filterIntervalFrames_ = frame.intervalFrames;
        // And the decoder's tempo over the beat in progress, for `relockOnBeats`: every frame's
        // interval, the beat's own included. Past `kBeatIntervals` the oldest are written over.
        beatIntervals_[beatIntervalCount_ % kBeatIntervals] =
            static_cast<float>(frame.intervalFrames);
        ++beatIntervalCount_;
    }

    // The lock is decided on the state space's own whole-frame interval, never on the
    // refined tempo. The refinement moves by tenths of a BPM from one frame to the next,
    // which is finer than the lock tolerance, so locking against it would break the lock
    // on every other frame — the discrete value is what says *which* tempo is being
    // tracked, and that is the only question the lock asks.
    const double discrete =
        frame.intervalFrames > 0
            ? 60.0 / (static_cast<double>(frame.intervalFrames) * secondsPerFrame_)
            : frame.bpm;
    // Both in the octave the filter's *beats* are on rather than the cloud's, because from
    // here down everything is about the beats going out — see Options::beatOctaveBeats for
    // the two tracks published at half their tempo when the fold saw the cloud's octave and
    // the beats' was applied afterwards, on top of it.
    const double beatsBpm = calledBpm(frame.bpm > 0.0 ? frame.bpm : discrete);
    const double beatsDiscrete = calledBpm(discrete);
    const bool confident = smoothedConfidence_ >= options_.confidenceThreshold;
    // Which octave is decided from the cloud's continuous tempo; which tempo interval, from
    // its discrete one. Both used to come from the discrete value, and that is what made a
    // 140 BPM track under a 70-140 window unusable: the cloud reports interval 21 or
    // interval 22 there — 142.9 BPM or 136.4, with nothing between them — so the octave
    // decision was being taken on a number that steps by 6.5 BPM, either side of the edge.
    // The continuous value sits at 140.3 and crosses the edge slowly, which is the only
    // thing a hysteresis can do anything with.
    chooseOctave(beatsBpm);
    if (confident) {
        everConfident_ = true;
        updateLock(inChosenOctave(beatsDiscrete));
    } else if (!everConfident_) {
        // Nothing good has been seen yet, so there is nothing to hold: follow the
        // estimate and let the gate take over once it has been believed once.
        lockedBpm_ = inChosenOctave(beatsDiscrete);
    }
    // Below the gate, state_.bpm keeps whatever it last held: the last good tempo stays, no new
    // one is published, and `holding` says so.
    state_.holding = !confident && everConfident_;

    // Whether the music supports the octave the window asked for: how much of the recent past
    // the beats' own continuous tempo has spent *at* the published tempo rather than at a
    // multiple of it. See Options::foldSupportFrames — this is the whole of what tells a
    // double-timed 92 BPM track from a 204 BPM one, and the activations cannot.
    const bool atPublished =
        lockedBpm_ > 0.0 && beatsBpm > 0.0 &&
        std::abs(beatsBpm - lockedBpm_) <= options_.sameTempoTolerance * lockedBpm_;
    foldRun_ = atPublished ? foldRun_ + 1 : 0;
    if (foldRun_ >= foldSupportFrames_) {
        foldSupported_ = true;
    }

    // Two different questions from here on: whether the *filter* called a beat, and whether
    // one is *published*. They are the same until the fold divides the grid.
    const bool called = frame.emitted != TrackedFrame::Emitted::None;
    // The refinement measures the filter's own spacing against the cloud's own period and
    // folds the answer afterwards, so it goes on seeing every beat the filter calls. Taking
    // only the published ones would leave it averaging gaps twice the length of the band it
    // accepts them in, and it would reject all of them.
    if (called) {
        // The decoder's tempo judged over the beat just ended: the median of its frames, which
        // the dip as the beat arrives — two to four of fifty or sixty — does not move.
        if (const std::size_t n = std::min(beatIntervalCount_, kBeatIntervals); n > 0) {
            std::copy_n(beatIntervals_.begin(), n, intervalScratch_.begin());
            const auto first = intervalScratch_.begin();
            const auto middle = first + static_cast<std::ptrdiff_t>(n / 2);
            std::nth_element(first, middle, first + static_cast<std::ptrdiff_t>(n));
            double median = static_cast<double>(*middle);
            if (n % 2 == 0) {
                median = 0.5 * (median + static_cast<double>(*std::max_element(first, middle)));
            }
            decoderBeatPeriod_ = median;
        }
        beatIntervalCount_ = 0;
        rememberBeat(frame.frameIndex);
        // After the gap has been remembered, so this beat counts towards the measurement.
        weighBeatOctave(frame.refinedIntervalFrames > 0.0
                            ? frame.refinedIntervalFrames
                            : static_cast<double>(frame.intervalFrames));
    }

    const std::uint32_t divisor = foldDivisor();
    // Published so the window can say when the fold moved the number and left the beats
    // where they were — see `TempoState::beatDivisor`.
    state_.beatDivisor = divisor;
    if (divisor != foldDivisor_) {
        // The operator's bar as it stands, so the longer or shorter one starts where this one did —
        // in the meter it was placed in, the filter's being a few beats read in three just then.
        const std::uint32_t meter = operatorMeter_ != 0 ? operatorMeter_ : state_.beatsPerBar;
        if (const std::uint64_t bar = std::uint64_t{meter} * foldDivisor_; bar > 0) {
            operatorPlace_ %= bar;
        }
        // Evidence gathered over two sub-grids says nothing about four, and the fold moving
        // octave means the beats being weighed against each other are different beats.
        resetFoldPhase(divisor);
    } else {
        operatorDivided_ = false; // an instruction that did not divide anything
    }
    bool emitted = called;
    bool downbeat = frame.emitted == TrackedFrame::Emitted::Downbeat;
    if (called && operatorBar_) {
        countOperatorBeat(std::uint64_t{state_.beatsPerBar} * divisor);
    }
    if (called && divisor > 1) {
        emitted = onPublishedGrid(frame);
        if (snapPending_ && pointsAtCalled()) {
            emitted = true; // the beat a press named, whichever half it is on
        } else if (operatorBar_) {
            // Beat 1 of the operator's bar is always one that is sent.
            emitted = operatorPlace_ % divisor == 0;
        }
        // A filter bar is `beatsPerBar` of the filter's beats, so under a divisor the filter
        // calls a downbeat oftener than one is due. A bar may not be shorter than the meter
        // counted in published beats — which is inert at a divisor of one, and closes for
        // any meter: `divisor` filter bars are `beatsPerBar` published beats. See
        // `sinceDownbeat_`.
        downbeat = emitted && downbeat && anyDownbeat_ &&
                   sinceDownbeat_ + 1 >= std::max<std::uint32_t>(state_.beatsPerBar, 1);
        if (emitted && frame.emitted == TrackedFrame::Emitted::Downbeat && !anyDownbeat_) {
            downbeat = true; // the first bar has nothing to be too short against
        }
    }
    if (called) {
        const std::uint64_t steps = calledGap().steps;
        calledSinceBeat_ += steps;
        lastGapPassed_ = steps > 1;
        beatGap_ = static_cast<double>(framesSinceCalled_) / static_cast<double>(steps);
        framesSinceCalled_ = 0;
        ++beatsCalled_;
        measureContrast(frame, emitted);
    }
    if (emitted) {
        framesSinceBeat_ = 0;
        calledSinceBeat_ = 0;
        ++beatsSeen_;
        sinceDownbeat_ = downbeat ? 0 : sinceDownbeat_ + 1;
        anyDownbeat_ = anyDownbeat_ || downbeat;
        publishedFrames_[publishedCount_ % publishedFrames_.size()] = frame.frameIndex;
        ++publishedCount_;
        ++publishedSincePress_;
    }
    measureBeatRate();
    unlockedFrames_ = state_.locked ? 0 : unlockedFrames_ + 1;
    // The lock taken back on the beats, when they say the number has been left behind: see
    // `Options::relockOnBeats`. On a beat just published, which is when there is anything new
    // to say about them.
    if (emitted) {
        relockOnBeats(confident);
    }
    state_.octaveShift = static_cast<std::int32_t>(octaveShift_);

    // Holding below the confidence gate keeps whatever was last published: the last good tempo
    // stays, nothing new replaces it, and `holding` says so. Hunting after a lock has
    // been earned does the same, for the same reason: what the cloud's median says between
    // one lock and the next is a whole-frame interval walking around under a passage with
    // nothing percussive in it, and putting that on screen is how a steady track came to
    // read 140 then 90. `locked` going false is what says the tracker is unsure; the tempo
    // saying it too, by wandering, tells the operator nothing they can use.
    if (!state_.holding && (state_.locked || !everLocked_)) {
        // Already in the octave the beats are actually on: the lock was given the beats'
        // tempo, not the cloud's — see `Options::beatOctaveBeats` — so the refinement below
        // works in whichever octave the beats turn out to be in without anything more.
        const double published = lockedBpm_;
        state_.bpm = published;
        state_.refined = false;
        // Once the tempo is locked, the beats themselves say it more precisely than the
        // state space's whole-frame intervals ever can. Only believe that when it agrees
        // with the lock, so a refinement can sharpen the tempo but never change it.
        if (state_.locked) {
            const double tolerance = options_.refineTempoTolerance * published;
            // Only on a frame that brought a beat. Between beats nothing new is known about
            // the spacing — `beatFrames_` has not changed — and yet recomputing gave a
            // different answer every frame anyway, because the band of gaps it accepts is
            // sized from the cloud's period and *that* moves. So a gap would drop in or out
            // of the mean on a frame carrying no new information, and the published tempo
            // would step by a per cent or two for no reason an operator could name. That
            // accounted for 801 of the 1302 jumps left over `references/audio` once the fold
            // was fixed, all of them while locked.
            //
            // Every beat the *filter* called, not every one published: those are the gaps
            // `beatFrames_` holds, and a beat the fold left out still moved it.
            if (called) {
                const double cloudPeriod =
                    frame.refinedIntervalFrames > 0.0
                        ? frame.refinedIntervalFrames
                        : static_cast<double>(frame.intervalFrames);
                // Banded around the period the beats are *arriving* at rather than the one
                // the cloud reports. They are the same number unless the filter is emitting
                // an octave away from its own tempo, and there the cloud's band rejects every
                // gap — so the refinement went silent exactly where the tempo needed it most.
                const double gaps = refinedIntervalFrames(applyShift(cloudPeriod, -beatOctave_));
                if (gaps > 0.0) {
                    // `inChosenOctave` and not `published`: the gaps are already in the beats'
                    // octave, so applying `beatOctave_` again would move it twice.
                    const double refined = inChosenOctave(60.0 / (gaps * secondsPerFrame_));
                    if (std::abs(refined - published) <= tolerance) {
                        refinedBpm_ = refinedBpm_ > 0.0 ? refinedBpm_ + options_.refineSmoothing *
                                                                            (refined - refinedBpm_)
                                                        : refined;
                    }
                }
            }
            // A frame with too few gaps near the cloud's period — which is every frame in
            // a bar the drums sat out — used to fall back to `lockedBpm_`, and the two
            // differ by up to 5.4 BPM at 130 because one is a whole-frame interval and the
            // other is not. Alternating between them *is* a jump, so the last refinement
            // is kept until the lock itself moves away from it.
            if (refinedBpm_ > 0.0 && std::abs(refinedBpm_ - published) <= tolerance) {
                state_.bpm = refinedBpm_;
                state_.refined = true;
            }
        }
    }

    publishGrid();
    if (!emitted) {
        return std::nullopt;
    }

    const bool snapped = snapUnsent_;
    snapUnsent_ = false;
    advanceBar(downbeat);
    ++state_.beats;

    BeatEvent event;
    event.frameIndex = frame.frameIndex;
    // Where inside the frame the decoder put the beat, when it can say — see
    // `TrackedFrame::beatOffsetFrames`. Zero for the particle filter.
    event.time = (static_cast<double>(frame.frameIndex) + frame.beatOffsetFrames) * secondsPerFrame_ +
                 options_.latencyOffsetSeconds;
    // What the operator sees as the downbeat, which without a snap is the filter's.
    event.downbeat = state_.beatInBar == 1;
    event.snapped = snapped;
    event.beatInBar = state_.beatInBar;
    event.beatsPerBar = state_.beatsPerBar;
    event.bpm = state_.bpm;
    event.gridBpm = state_.gridBpm;
    event.clockOctaves = state_.clockOctaves;
    event.locked = state_.locked;
    event.acquired = state_.acquired;
    event.locksEarned = locksBefore_;
    event.barsPlaced = state_.barsPlaced;
    event.confidence = state_.confidence;
    event.contrast = state_.contrast;
    return event;
}

} // namespace takt4::tracking
