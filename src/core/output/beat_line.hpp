#pragma once

#include <array>
#include <cstddef>

namespace takt4::output {

/// **Where a heard beat is, by the beats before it.** The tracker puts each beat on one of the
/// network's frames, 20 ms apart, and now and then on the frame beside the right one. A beat is
/// predicted from the last one heard, so that error went whole into the next cue. The beats of
/// steady music are a straight line — the moment against the count — and the line through the last
/// sixteen says where this one is better than its own frame does.
///
/// **And never at the next record's expense.** A mixer's feed is records joined together, and a
/// line through the last sixteen beats is for a while a line through two of them: left at that,
/// twice as many cues came more than 40 ms off in the sixteen beats after a change. So the line
/// begins again at once when two beats running are off it to the same side, and never moves a beat
/// by more than about half a frame (`kMost`), whatever it goes through.
///
/// Measured over the output thread's replay (`tools/refeval/sched.py` and `mixes.py`): on single
/// tracks the beats fired more than 20 ms from madmom's fall from 12.1 % to 9 %. Over 51 joins —
/// cut, dropped in, blended, ridden back to tempo — the sixteen beats after the change are as they
/// were.
///
/// **Only on beats that make a line**: a locked tracker's, at the tempo the tracker has. A source
/// followed from elsewhere puts its beats where they are, and is not given to this
/// (`BeatSource::beatsOnTime`).
class BeatLine {
public:
    /// The beats the line goes through, and how few make one.
    static constexpr std::size_t kBeats = 16;
    static constexpr std::size_t kNeeds = 6;
    /// Off the line, in beats: this far is still on it, and further than `kJump` starts another.
    static constexpr double kOnLine = 0.15;
    static constexpr double kJump = 0.35;
    /// How far the line's tempo may be from the tracker's.
    static constexpr double kSameTempo = 0.04;
    /// Off the line by this many seconds, twice running and to the same side, and it is another
    /// record's: more than a frame's own half, and less than a listener hears as late.
    static constexpr double kFar = 0.015;
    /// The most a beat is moved, in seconds.
    static constexpr double kMost = 0.0125;

    /// The moment to give the beat heard at `moment`, `period` seconds a beat by the tracker.
    /// `moment` itself while there is no line, and for a beat that is not on it.
    double place(double moment, double period, bool locked) noexcept;

    /// Forgets the beats, for a run that starts again from nothing.
    void reset() noexcept {
        count_ = 0;
        wasFar_ = false;
    }

private:
    struct Point {
        double beat = 0.0;
        double moment = 0.0;
    };
    struct Fit {
        double moment = 0.0; ///< at the newest beat
        double period = 0.0;
    };
    /// The least-squares line through the beats there are, two at the least.
    Fit fit() const noexcept;
    /// This beat the first of a line, and its own moment.
    double startAt(double moment) noexcept;
    /// Whether this beat, `off` seconds from the line, is the second running that far to one side —
    /// and then the line is these two.
    bool startsAnother(double moment, double off, double period) noexcept;
    /// The beat put in the line, and its moment by it; or its own.
    double onLine(double moment, double period) noexcept;

    /// Oldest first.
    std::array<Point, kBeats> points_{};
    std::size_t count_ = 0;
    /// The beat before was `kFar` off, to which side, and when it was heard.
    bool wasFar_ = false;
    bool wasLate_ = false;
    double farMoment_ = 0.0;
};

} // namespace takt4::output
