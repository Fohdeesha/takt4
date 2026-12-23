#pragma once

#include "core/engine/beat_source.hpp"
#include "core/tracking/tempo_tracker.hpp"

#include <cstdint>
#include <optional>

namespace takt4::output {

/// One beat for the rules and the OSC namespace to act on, and when it is in the music.
struct ScheduledBeat {
    /// The beat as the namespace sends it: its tempo, its place in the bar, whether it is a
    /// downbeat, whether the tracker is locked.
    tracking::BeatEvent event;
    /// `TempoState::beats` and `bars` at it — what the beat- and bar-counting triggers count.
    std::uint64_t beats = 0;
    std::uint64_t bars = 0;
    /// When it is in the music, on the output thread's clock. Ahead of now for a beat fired on
    /// a prediction; behind it for one fired as it was heard.
    double moment = 0.0;
    /// Fired ahead of being heard, on a prediction.
    bool predicted = false;
    /// **A place its bar has had already** — the tracker moved its bar line back under beats that
    /// had been fired (see `BeatScheduler`). It has no place of its own in the bar: a rule
    /// counting beats has fired at its place already, on a beat before.
    bool repeatsPlace = false;
};

/// **When a beat's messages are sent** — scheduled by prediction.
///
/// A beat reaches the output thread a pipeline's worth after it was in the music — tens of
/// milliseconds, the network and the decoder between them — and a message cannot be sent
/// before the thing it is about has been heard. So a negative offset, the direction an operator
/// actually needs, used to be honoured by holding every message until just before the *next*
/// beat: a bar-1 clip cue landed before beat 2, `/takt4/beat/bar 1` labelled the wrong beat, and
/// a message about nothing in particular waited most of a beat for no reason.
///
/// While the tracker is locked its tempo and phase say when the next beat will be, and that is
/// what this uses: each beat is fired **ahead of its moment by as much as the earliest output
/// needs** (`Transports::leadSeconds`), and every output is then held to its own offset from
/// that moment. When the beat is heard it is recognised as one already fired and nothing
/// happens twice. Hunting, there is nothing to predict with, and a beat fires the moment it is
/// heard — as early as it can be.
///
/// **What a prediction cannot know**, and what this does about it:
///
///   * A DOWNBEAT pressed on a beat already heard relabels that beat. `restate` folds the
///     tracker's newest state in between beats, so the beats predicted after it count from the
///     new bar.
///   * A DOWNBEAT pressed *before* a beat moves that beat, which may already have been fired
///     with its old label. It is not fired again — two fires of one beat would be worse — but the
///     bar it starts is said a moment late, as one pressed just after a beat is (`declare`).
///   * The tracker misses a beat in a quiet passage. The prediction goes on for up to
///     `kMaxAhead` beats past the last one heard, which carries the outputs through the gap;
///     past that it waits to hear one.
///   * The tracker moves its bar line, so its downbeat is a beat already fired as another, or the
///     beat after the one fired as a downbeat. **A bar is never one beat long, and none begins
///     without its downbeat**: the bar being played runs on to the tracker's next downbeat, and
///     **the bars after it are numbered on from this one** (`barLag`): the tracker counted a bar
///     there, and taking its count as it came skipped a bar number — `/bar` went 5, 6, 8, and a
///     phrase starting on 7 was never said. Meanwhile **a place the bar has had is not had
///     again**: the tracker's 1 2 1 2 3 4, fired as 1 2 3, goes on with two beats of no place
///     (`beatInBar` 0, as before the first bar is known, and `repeatsPlace`) and then 4. Every
///     downbeat rule, "beat 2 of the bar" and once-a-bar cue downstream fired twice running.
///     (Unless the meter is one, which a followed source may count.)
///   * A beat that never came is not a bar line moved: with the downbeat itself let pass, the beat
///     after it is beat 2 of the bar the music is in, and says so.
///
/// Pure: times in, beats out, no clock and no thread of its own, so a test drives it exactly.
class BeatScheduler {
public:
    /// How many beats past the last one heard a prediction may run. Two: enough for an
    /// offset larger than a beat less the pipeline, and to carry the outputs over one missed
    /// beat, and no further — a tracker that has heard nothing for two beats is not one whose
    /// phase is worth betting a cue on.
    static constexpr std::uint32_t kMaxAhead = 2;
    /// The share of a beat within which a beat heard is the beat already fired. A beat's stamp
    /// jitters by a few milliseconds; a third of a beat is a hundred and fifty at 128 BPM.
    static constexpr double kSameBeat = 0.35;
    /// The same after a beat fired **on a prediction**, which the beat heard may correct by more
    /// than a stamp's jitter: the tracker moving its phase, by as much as a third of a beat and
    /// more. Inside half a beat of the prediction it is the beat predicted, its phase corrected
    /// — taken as the next anchor and not fired again. Past a third it used to be fired as a beat
    /// of its own: two fires for one beat, and every count after it one ahead for the run, so a
    /// euclidean pattern and a rule on every few beats moved a step. Short of half: a jump of
    /// half a beat is the beat between, not this one moved.
    static constexpr double kCorrection = 0.45;
    /// **While locked, no two fires closer than this share of a beat**, however the beats come.
    /// A locked tracker's tempo says where the beats are, and a beat heard sooner after the last
    /// fire than this is that beat moved, not another one: taken as the next anchor and not fired.
    /// Judged against the longer of the spacing in force at the last fire and the one the beat
    /// heard carries, so the beat a grid halves on is held to the spacing before it (the next is
    /// not: a grid that stays halved is the tracker's, see `TempoState::gridBpm`). Seen on a set
    /// that changed meter (2026-10-27): with the tracker counting the wrong meter its beats came
    /// half a beat apart (seven in 1.4 s at 138 BPM) — which halves the spacing it measures,
    /// `TempoState::gridBpm` being the median of its last eight gaps — and a downbeat already
    /// fired went out again 190 and 275 ms after itself, so a once-a-bar cue fired twice. A jump
    /// of half a beat now costs the music's beat at the jump rather than adding one.
    static constexpr double kLockedGap = 0.6;

    /// A beat the tracker called, which was in the music at `moment` on the output thread's
    /// clock. Returns it to fire now — or nothing when a prediction has already fired it, or
    /// when it is more than `staleAfter` seconds old, a backlog from a stalled worker whose
    /// cues would land in a burst for music long gone.
    ///
    /// Either way it becomes what the next beats are predicted from.
    ///
    /// **No moment is no timeline**: a beat with no host-clock stamp — offline, where a file is
    /// worked through faster than it plays, and in tests that feed audio the same way — says
    /// nothing about when the next one will be, and two of them can arrive a millisecond apart.
    /// Every one is fired as it arrives, at now, and nothing is predicted from it.
    std::optional<ScheduledBeat> heard(const engine::EngineBeat& beat, std::optional<double> moment,
                                       double now, double staleAfter);

    /// The tracker's newest state, between beats. See the class note.
    void restate(const tracking::TempoState& state) noexcept;

    /// The next predicted beat whose time to fire — its moment plus `lead`, zero or negative —
    /// has come, or nothing. A predicted beat already more than `staleAfter` past its moment is
    /// passed over rather than fired, for the reason `heard` gives. Call until it returns
    /// nothing: a large lead can make two due in one round.
    std::optional<ScheduledBeat> due(double now, double lead, double staleAfter);

    /// **A bar the operator started on a beat that had gone out as another**: `trackerBar`, by the
    /// tracker's count, as of the last beat heard. Its number as the beats fired count it, for its
    /// rules and `/bar` to be sent now, late by the press — or nothing, when that bar has been
    /// said, a beat early, by a prediction the press came after. The beats after it count from it.
    std::optional<std::uint64_t> declare(std::uint64_t trackerBar) noexcept;

    /// The bar, by the tracker's count, of a beat just heard that a DOWNBEAT pressed before it
    /// made its bar's first, and that had been fired as another already. For `declare`; once.
    std::optional<std::uint64_t> takePressed() noexcept;

    /// Forgets everything, for a run that starts again from nothing.
    void reset() noexcept;

    /// How many bars the tracker has counted that this has not — one per bar line it moved back
    /// under beats already fired — which every count of the tracker's since is taken down by. Zero
    /// from a reset.
    std::uint64_t barLag() const noexcept { return barLag_; }

    /// Beats fired on a prediction, beats fired as heard, heard beats that a prediction had
    /// already fired, and heard beats dropped as stale.
    std::uint64_t predictedFires() const noexcept { return predicted_; }
    std::uint64_t heardFires() const noexcept { return heardFired_; }
    std::uint64_t matched() const noexcept { return matched_; }
    std::uint64_t stale() const noexcept { return stale_; }

private:
    /// What the anchor's beat is, `steps` beats on: its place in the bar and the bars counted.
    ScheduledBeat stepped(std::uint32_t steps) const noexcept;
    /// Records `beat` as fired, keeping the counts a rule sees from ever going backwards.
    ScheduledBeat fire(ScheduledBeat beat) noexcept;
    /// Whether `beat` is where the last fire's place in the bar, counted on by the time since,
    /// puts it, with the bar line gone by in between: beats that never came, not a bar line moved.
    bool passedDownbeat(const ScheduledBeat& beat) const noexcept;

    /// The last beat heard, which predictions are made from, and how far apart the beats it
    /// is on are — the published beat spacing, which is not always sixty over the published
    /// tempo: see `beatSeconds`.
    ScheduledBeat anchor_;
    double period_ = 0.0;
    bool haveAnchor_ = false;
    /// Whether the tracker's newest state is below the confidence gate. A held tempo is
    /// something to publish, not something to predict beats from.
    bool holding_ = false;
    /// Predictions fired from this anchor.
    std::uint32_t ahead_ = 0;
    /// The latest moment fired, and the counts it carried — and whether it was fired on a
    /// prediction, which a beat heard may correct (`kCorrection`); whether it was a downbeat; and
    /// the beat spacing in force when it was (`kLockedGap`).
    double firedMoment_ = 0.0;
    bool firedAny_ = false;
    bool firedPredicted_ = false;
    bool firedDownbeat_ = false;
    double firedPeriod_ = 0.0;
    std::uint64_t firedBeats_ = 0;
    std::uint64_t firedBars_ = 0;
    /// The furthest place in `firedBars_` a beat has been fired at, or 0 with no bar known; whether
    /// that bar is running on past a bar line the tracker moved; and how many beats running have
    /// gone out with no place since (`repeatsPlace`).
    std::uint32_t firedPlace_ = 0;
    bool runningOn_ = false;
    std::uint32_t repeats_ = 0;
    /// See `takePressed`.
    std::optional<std::uint64_t> pressed_;
    /// The tracker's own count at the last beat heard, which is what tells a restart of it.
    std::uint64_t firedCount_ = 0;
    /// See `barLag`.
    std::uint64_t barLag_ = 0;
    std::uint64_t predicted_ = 0;
    std::uint64_t heardFired_ = 0;
    std::uint64_t matched_ = 0;
    std::uint64_t stale_ = 0;
};

/// How far apart the beats the tracker publishes are, in seconds — which is sixty over the
/// published tempo **only when the beats are on the published grid**. A ×2 doubles the number
/// and cannot double the beats, and a fold the music has not yet backed halves the number and
/// leaves the beats alone (`TempoState::beatDivisor`); in both the beats are an octave from the
/// tempo. `TempoState::gridBpm` is the tracker's answer, and it is used whenever it is set: it
/// also covers a number left behind by the beats at some other ratio — a lock lost at 176 over a
/// record at 130 — which no octave of the number reaches. Without one (a state built by hand),
/// worked out from the rate the filter calls beats at and the divisor, snapped to the octave of
/// the published tempo so the refined tempo's precision is kept. Zero with no tempo.
double beatSeconds(const tracking::TempoState& state, double bpm) noexcept;

} // namespace takt4::output
