// The bar the operator places with DOWNBEAT, and what a ÷2, the filter's own mind, a silence and
// the next record do to it — in every order of the same presses, since each of the faults these
// came from sat beside an order that had been tested.

#include "core/tracking/tempo_tracker.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

using Catch::Approx;
using takt4::tracking::BeatEvent;
using takt4::tracking::TempoTracker;
using takt4::tracking::TrackedFrame;

namespace {

constexpr double kFramePeriod = 0.02;

constexpr double bpmOf(double intervalFrames) {
    return 60.0 / (intervalFrames * kFramePeriod);
}

TempoTracker::Options options() {
    TempoTracker::Options out;
    out.octaveFold = false;
    out.lockAfter = 5;
    out.confidenceSmoothing = 2.0;
    return out;
}

/// Music of four beats to the bar and a filter that calls every beat of it, with its own idea of
/// where the bar is: `filterLate` beats after where it really is.
struct Music {
    explicit Music(const TempoTracker::Options& with = options()) : tracker(kFramePeriod, with) {}

    /// `count` more beats, `interval` frames apart. `heard` is what came out of them.
    void play(int count, std::uint32_t interval = 23) {
        for (int i = 0; i < count; ++i) {
            wait(static_cast<int>(interval) - 1, interval);
            call(interval);
        }
    }

    /// `frames` with no beat in them.
    void wait(int frames, std::uint32_t interval = 23) {
        for (int i = 0; i < frames; ++i) {
            (void)tracker.process(frame(interval));
        }
    }

    /// The next beat, on the next frame. `passed`: the filter says nothing on it.
    void call(std::uint32_t interval = 23, bool passed = false) {
        TrackedFrame at = frame(interval);
        const bool downbeat = ((beat - filterLate) % 4 + 4) % 4 == 0;
        if (!passed) {
            at.emitted = downbeat ? TrackedFrame::Emitted::Downbeat : TrackedFrame::Emitted::Beat;
            at.beatActivation = downbeat ? 0.2f : 0.7f;
            at.downbeatActivation = downbeat ? 0.5f : 0.0f;
        }
        if (const std::optional<BeatEvent> event = tracker.process(at)) {
            heard.push_back({beat, *event});
        }
        ++beat;
    }

    /// The frame the music has got to, with nothing called on it.
    TrackedFrame frame(std::uint32_t interval) {
        TrackedFrame out;
        out.frameIndex = next++;
        out.intervalFrames = interval;
        out.refinedIntervalFrames = static_cast<double>(interval);
        out.bpm = bpmOf(interval);
        out.tempoAgreement = 0.9;
        out.beatsPerBar = meter;
        return out;
    }

    void silence(int frames) {
        tracker.setNoSignal(true);
        for (int i = 0; i < frames; ++i) {
            TrackedFrame quiet = frame(23);
            quiet.tempoAgreement = 0.0;
            (void)tracker.process(quiet);
        }
        tracker.setNoSignal(false);
    }

    /// Up to the music's next beat 1, called.
    void toBeatOne() {
        do {
            play(1);
        } while ((beat - 1) % 4 != 0);
    }

    /// Which of the music's beats, 1 to 4, went out, and which of them as a downbeat — "1 3 / 1".
    std::string sent() const {
        std::vector<int> all;
        std::vector<int> down;
        const auto add = [](std::vector<int>& to, int place) {
            if (std::find(to.begin(), to.end(), place) == to.end()) {
                to.push_back(place);
            }
        };
        for (const Heard& one : heard) {
            const int place = (one.beat % 4 + 4) % 4 + 1;
            add(all, place);
            if (one.event.downbeat) {
                add(down, place);
            }
        }
        std::sort(all.begin(), all.end());
        std::sort(down.begin(), down.end());
        std::string out;
        for (const int place : all) {
            out += std::to_string(place) + " ";
        }
        out += "/";
        for (const int place : down) {
            out += " " + std::to_string(place);
        }
        return out;
    }

    struct Heard {
        int beat = 0;
        BeatEvent event;
    };
    TempoTracker tracker;
    std::vector<Heard> heard;
    std::uint64_t next = 0;
    int beat = 0; ///< the next one; the music's beat 1 is every fourth from 0
    int filterLate = 0;
    std::uint32_t meter = 4; ///< what the filter reads it as
};

} // namespace

TEST_CASE("a DOWNBEAT and a divide in any order leave beat 1 of the bar on the beat that was named",
          "[tracking][tempo][bar]") {
    // A ÷2 after a DOWNBEAT threw it away: the grid went back to the filter's own bar, the one just
    // corrected, and beat 1 went out on the music's 2, 3 or 4 — for two of the three with only its
    // 2 and 4 sent at all, and no press could put it right.
    const int late = GENERATE(0, 1, 2, 3);
    INFO("the filter's bar is " << late << " beats late");
    Music music;
    music.filterLate = late;
    music.play(17); // the last is the music's beat 1
    REQUIRE(music.tracker.state().locked);
    const auto settled = [&music] {
        music.play(8);
        music.heard.clear();
        music.play(48);
        return music.sent();
    };

    SECTION("DOWNBEAT") {
        music.tracker.snapDownbeat();
        CHECK(settled() == "1 2 3 4 / 1");
    }
    SECTION("DOWNBEAT, then ÷2 on whichever beat of the bar") {
        music.tracker.snapDownbeat();
        music.play(GENERATE(0, 1, 2, 3, 5));
        music.tracker.halve();
        CHECK(settled() == "1 3 / 1");
    }
    SECTION("÷2, then DOWNBEAT on the music's beat 1, sent or not") {
        music.play(GENERATE(1, 2, 3, 4));
        music.tracker.halve();
        music.toBeatOne();
        music.tracker.snapDownbeat();
        CHECK(music.tracker.state().beatInBar == 1);
        CHECK(settled() == "1 3 / 1");
    }
    SECTION("÷2, then DOWNBEAT a moment before beat 1 is called") {
        music.tracker.halve();
        music.toBeatOne();
        music.play(3);
        music.wait(16); // of the 22 before it
        music.tracker.snapDownbeat();
        music.wait(6);
        music.call();
        CHECK(settled() == "1 3 / 1");
    }
    SECTION("DOWNBEAT, ÷2, ÷2") {
        music.tracker.snapDownbeat();
        music.play(6);
        music.tracker.halve();
        music.play(6);
        music.tracker.halve();
        CHECK(settled() == "1 / 1");
    }
    SECTION("DOWNBEAT, ÷2, ×2") {
        music.tracker.snapDownbeat();
        music.tracker.halve();
        music.play(GENERATE(1, 5, 6, 11));
        music.tracker.redouble();
        CHECK(settled() == "1 2 3 4 / 1");
    }
    SECTION("DOWNBEAT, ÷2, ×2, ÷2") {
        music.tracker.snapDownbeat();
        music.tracker.halve();
        music.play(7);
        music.tracker.redouble();
        music.play(7);
        music.tracker.halve();
        CHECK(settled() == "1 3 / 1");
    }
}

TEST_CASE("a divided bar is four of the beats sent, and starts on the beat that was named",
          "[tracking][tempo][bar]") {
    Music music;
    music.filterLate = 1;
    music.play(17);
    music.tracker.snapDownbeat();
    music.tracker.halve();
    music.heard.clear();
    music.play(40);
    // Every eighth beat of the music, counted 1 2 3 4 in between.
    std::uint32_t expected = 2; // the press was beat 1, and two beats on is the next sent
    for (const Music::Heard& one : music.heard) {
        INFO("the music's beat " << one.beat);
        CHECK(one.event.beatInBar == expected);
        CHECK(one.event.downbeat == (expected == 1));
        CHECK((one.beat - 16) % 8 == static_cast<int>(expected - 1) * 2);
        expected = expected % 4 + 1;
    }
    CHECK(music.heard.size() == 20);
}

TEST_CASE("the filter finding another bar does not move the one the operator placed",
          "[tracking][tempo][bar]") {
    // It was kept as a rotation of the filter's own count, so the filter putting itself right —
    // or wrong, which it does every few bars — moved the operator's bar by as much.
    const int late = GENERATE(1, 2, 3);
    const int then = GENERATE(0, 1, 2, 3);
    INFO("the filter's bar is " << late << " late, and " << then << " after the press");
    Music music;
    music.filterLate = late;
    music.play(17);
    music.tracker.snapDownbeat();
    const bool divided = GENERATE(false, true);
    if (divided) {
        music.tracker.halve();
    }
    music.play(5);
    music.filterLate = then;
    music.play(8);
    music.heard.clear();
    music.play(48);
    CHECK(music.sent() == (divided ? "1 3 / 1" : "1 2 3 4 / 1"));

    SECTION("nor do beats the filter lets pass, and their bars are counted") {
        music.toBeatOne();
        const std::uint64_t bars = music.tracker.state().bars;
        const int from = music.beat - 1;
        const int passed = GENERATE(1, 2, 3, 4, 5);
        music.play(3); // then nothing from beat 1 of the next bar on
        for (int i = 0; i < passed; ++i) {
            music.wait(22);
            music.call(23, true);
        }
        music.play(4);
        // A published bar is four of the music's, or eight under the ÷2.
        const int length = divided ? 8 : 4;
        CHECK(music.tracker.state().bars - bars ==
              static_cast<std::uint64_t>((music.beat - 1 - from) / length));
        music.play(3);
        music.heard.clear();
        music.play(16);
        CHECK(music.sent() == (divided ? "1 3 / 1" : "1 2 3 4 / 1"));
    }
    SECTION("until the next press") {
        music.play(1); // the music's 2
        while ((music.beat - 1) % 4 != 1) {
            music.play(1);
        }
        music.tracker.snapDownbeat();
        music.heard.clear();
        music.play(32);
        CHECK(music.sent() == (divided ? "2 4 / 2" : "1 2 3 4 / 2"));
    }
}

TEST_CASE("a press on a beat a divide left out starts a bar on it, and says so to the outputs",
          "[tracking][tempo][bar]") {
    Music music;
    music.play(17);
    music.tracker.halve();
    music.play(9); // the last is the music's 2, which is not sent
    REQUIRE(music.heard.back().beat == 24);
    const auto before = music.tracker.state();
    music.tracker.snapDownbeat();
    const auto after = music.tracker.state();
    CHECK(after.beatInBar == 1);
    CHECK(after.bars == before.bars + 1);
    CHECK(after.barsDeclared == before.barsDeclared + 1);
    CHECK(after.declaredBar == after.bars);
    music.heard.clear();
    music.play(8);
    REQUIRE(music.heard.size() == 4);
    CHECK(music.heard.front().event.snapped);
    CHECK(music.heard.front().event.beatInBar == 2);
    CHECK(music.sent() == "2 4 / 2");

    SECTION("and pressed again on a bar already begun, it counts no other") {
        while (music.tracker.state().beatInBar != 1) {
            music.play(1);
        }
        const auto bars = music.tracker.state().bars;
        music.tracker.snapDownbeat();
        CHECK(music.tracker.state().bars == bars);
    }
}

TEST_CASE("music that comes back after a silence with a divide in force has a bar",
          "[tracking][tempo][bar]") {
    // The half of the beats a ÷2 sends was chosen by the stopped record's bar and kept. Where the
    // next one's downbeats fell on the other half they were never sent, and nothing had a place in
    // the bar at all: no bar rule, no bar for Link, no Start for a waiting MIDI clock.
    const int late = GENERATE(0, 1, 2, 3);
    const int gap = GENERATE(200, 211, 223, 230);
    const bool twice = GENERATE(false, true);
    const bool pressed = GENERATE(false, true);
    INFO("back with its bar " << late << " beats on, after " << gap << " frames, "
                              << (twice ? "÷4" : "÷2") << (pressed ? ", DOWNBEAT pressed" : ""));
    Music music;
    music.play(17);
    if (pressed) {
        music.tracker.snapDownbeat();
    }
    music.tracker.halve();
    if (twice) {
        music.tracker.halve();
    }
    music.play(20);
    music.silence(gap);
    music.filterLate = late;
    music.heard.clear();
    music.play(80);
    REQUIRE(music.tracker.state().locked);
    REQUIRE(music.tracker.state().beatDivisor == (twice ? 4u : 2u));
    // Within two of its own bars, on its own beat 1, and every bar after.
    int first = -1;
    std::vector<int> downbeats;
    for (const Music::Heard& one : music.heard) {
        if (one.event.downbeat) {
            first = first < 0 ? one.beat : first;
            downbeats.push_back(((one.beat - late) % 4 + 4) % 4);
        }
    }
    REQUIRE(first >= 0);
    CHECK(first - 37 <= 8);
    CHECK(downbeats.size() >= (twice ? 4u : 8u));
    CHECK(std::all_of(downbeats.begin(), downbeats.end(), [](int place) { return place == 0; }));
}

TEST_CASE("the next record with the divide kept has a bar of its own, with no silence between",
          "[tracking][tempo][bar]") {
    const int late = GENERATE(0, 1, 2, 3);
    INFO("the next record's bar " << late << " beats on");
    TempoTracker::Options keeps = options();
    keeps.keepOctaveShift = true;
    Music music(keeps);
    music.play(17);
    music.tracker.snapDownbeat();
    music.tracker.halve();
    music.play(40);
    music.filterLate = late;
    music.play(60, 28); // 107, from 130
    REQUIRE(music.tracker.state().bpm == Approx(bpmOf(28) / 2.0).epsilon(0.02));
    music.heard.clear();
    music.play(32, 28);
    std::vector<int> downbeats;
    for (const Music::Heard& one : music.heard) {
        if (one.event.downbeat) {
            downbeats.push_back(((one.beat - late) % 4 + 4) % 4);
        }
    }
    CHECK(downbeats == std::vector<int>(4, 0));
}

TEST_CASE("the next record after a silence goes out at its own tempo from its first locked beat",
          "[tracking][tempo]") {
    // Within the lock's band of the last one it went out at the last one's, for five to eight
    // beats: the refinement was kept through the silence. Link snaps on the first of them.
    const auto [was, now] = GENERATE(std::pair{24u, 25u}, std::pair{25u, 24u}, std::pair{23u, 24u});
    INFO("from " << bpmOf(was) << " to " << bpmOf(now));
    Music music;
    music.play(60, was);
    REQUIRE(music.tracker.state().refined);
    music.silence(220);
    music.heard.clear();
    music.play(30, now);
    bool any = false;
    for (const Music::Heard& one : music.heard) {
        if (one.event.locked) {
            any = true;
            CHECK(one.event.bpm == Approx(bpmOf(now)).epsilon(0.02));
            CHECK(one.event.gridBpm == Approx(bpmOf(now)).epsilon(0.02));
        }
    }
    CHECK(any);
}

TEST_CASE("the contrast is the music's whatever the grid is divided by", "[tracking]") {
    // Half way between two of the beats sent is a beat, under a ÷2, and the contrast of music
    // tracked perfectly fell to nothing on the press.
    Music music;
    music.play(40);
    const double before = music.tracker.state().contrast;
    REQUIRE(before > 0.5);
    music.tracker.halve();
    music.play(40);
    CHECK(music.tracker.state().contrast == Approx(before).margin(0.1));
    music.tracker.halve();
    music.play(80);
    CHECK(music.tracker.state().contrast == Approx(before).margin(0.1));

    // And at a tempo slow enough that four beats of it are longer than the frames remembered: it
    // went on saying the last thing it had measured, for good.
    SECTION("under ÷4 at 75, it still follows the music") {
        Music slow;
        slow.play(40, 40);
        slow.tracker.halve();
        slow.tracker.halve();
        slow.play(40, 40);
        const double clear = slow.tracker.state().contrast;
        REQUIRE(clear > 0.5);
        for (int i = 0; i < 60; ++i) { // the same beats, with the network as sure of every frame
            for (int k = 0; k < 40; ++k) {
                TrackedFrame at = slow.frame(40);
                at.beatActivation = 0.5f;
                if (k == 39) {
                    at.emitted =
                        i % 4 == 0 ? TrackedFrame::Emitted::Downbeat : TrackedFrame::Emitted::Beat;
                }
                (void)slow.tracker.process(at);
            }
        }
        CHECK(slow.tracker.state().contrast < 0.1);
    }
}

TEST_CASE("a divide pressed just after a pin is let go of stays through the lock that comes back",
          "[tracking][tempo]") {
    // The lock compared the halved tempo with the unhalved one the pin had let go of, took the same
    // record for the next one, and dropped the ÷2.
    Music music;
    music.play(40);
    music.tracker.setLockPinned(true);
    music.play(8);
    music.tracker.setLockPinned(false);
    music.wait(1);
    SECTION("÷2") {
        music.tracker.halve();
        music.wait(21);
        music.call();
        music.play(20);
        CHECK(music.tracker.state().locked);
        CHECK(music.tracker.state().bpm == Approx(bpmOf(23) / 2.0).epsilon(0.01));
        CHECK(music.tracker.state().beatDivisor == 2);
    }
    SECTION("a tap at half time") {
        music.tracker.seedTempo(bpmOf(23) / 2.0);
        music.wait(21);
        music.call();
        music.play(20);
        CHECK(music.tracker.state().bpm == Approx(bpmOf(23) / 2.0).epsilon(0.01));
    }
    SECTION("×2") {
        music.tracker.redouble();
        music.wait(21);
        music.call();
        music.play(20);
        CHECK(music.tracker.state().bpm == Approx(bpmOf(23) * 2.0).epsilon(0.01));
    }
}

TEST_CASE("a tap that moves the BPM window off a pinned tempo lets go of the lock",
          "[tracking][tempo]") {
    // Dragged there it did. Tapped, the window moved and nothing else: pinned at 69 on a record at
    // 138 and tapped at 138, takt4 stayed at 69 under a window of 98 to 195.
    TempoTracker::Options window = options();
    window.octaveFold = true;
    window.foldInDecoder = true;
    window.minBpm = 50.0;
    window.maxBpm = 100.0;
    Music music(window);
    music.play(40, 43); // 69.8
    REQUIRE(music.tracker.state().locked);
    music.tracker.setLockPinned(true);
    SECTION("an octave up") {
        music.tracker.seedTempo(bpmOf(43) * 2.0);
        CHECK_FALSE(music.tracker.state().locked);
        CHECK(music.tracker.lockPinned());
    }
    SECTION("within the window it is in, it keeps the lock") {
        music.tracker.seedTempo(bpmOf(43) * 1.04);
        CHECK(music.tracker.state().locked);
    }
}

TEST_CASE("a lock taken on beats an octave off its number goes out at the beats' rate",
          "[tracking][tempo]") {
    // A lock may be taken on beats at half or twice the tempo the cloud reports. Until eight gaps
    // of its own had been counted the grid went out at the number, so Link was snapped to 64 with
    // the beats at 133.
    Music music;
    const auto beatsAt = [&music](int count, std::uint32_t beats, std::uint32_t cloud) {
        for (int i = 0; i < count; ++i) {
            for (std::uint32_t k = 0; k < beats; ++k) {
                TrackedFrame at = music.frame(cloud);
                if (k + 1 == beats) {
                    at.emitted = TrackedFrame::Emitted::Beat;
                    at.beatActivation = 0.7f;
                }
                if (const std::optional<BeatEvent> event = music.tracker.process(at)) {
                    music.heard.push_back({i, *event});
                }
            }
        }
    };
    beatsAt(9, 23, 46);
    bool any = false;
    for (const Music::Heard& one : music.heard) {
        if (one.event.locked) {
            any = true;
            INFO("locked at " << one.event.bpm << ", its grid at " << one.event.gridBpm);
            CHECK(one.event.gridBpm == Approx(bpmOf(23)).epsilon(0.03));
        }
    }
    CHECK(any);
}

namespace {

/// The places in the bar, 1 to 4 of the music, that went out as downbeats.
std::vector<int> downbeatsOf(const Music& music) {
    std::vector<int> out;
    for (const Music::Heard& one : music.heard) {
        const int place = (one.beat % 4 + 4) % 4 + 1;
        if (one.event.downbeat && std::find(out.begin(), out.end(), place) == out.end()) {
            out.push_back(place);
        }
    }
    std::sort(out.begin(), out.end());
    return out;
}

} // namespace

TEST_CASE("a DOWNBEAT pressed on the next record before the lock has moved to it is that record's",
          "[tracking][tempo][bar]") {
    // The lock follows a mix some seconds after it, and took the press with it as the last
    // record's: the operator put the bar right, and it went wrong again by itself.
    const std::uint32_t next = GENERATE(17u, 28u); // 176 or 107, from 130
    const int pressedAfter = GENERATE(1, 3, 5);
    const bool silence = GENERATE(false, true);
    const int late = GENERATE(1, 2);
    INFO("to " << bpmOf(next) << ", pressed after about " << pressedAfter << " beats, "
               << (silence ? "with" : "without") << " a silence between; the filter's bar " << late
               << " beats out");
    TempoTracker::Options slow = options();
    slow.lockAfter = 400; // eight seconds, as a lock takes to move: the press is before it
    slow.relockAfter = 400;
    Music music(slow);
    music.play(40);
    REQUIRE(music.tracker.state().locked);
    const std::uint64_t locks = music.tracker.state().locksEarned;
    if (silence) {
        music.silence(200);
    }
    music.filterLate = late;
    music.play(pressedAfter, next);
    while (music.beat % 4 != 1) {
        music.play(1, next); // up to the music's beat 1, which has just been called
    }
    REQUIRE(music.tracker.state().locksEarned == locks);
    music.tracker.snapDownbeat();
    music.play(80, next);
    REQUIRE(music.tracker.state().bpm == Approx(bpmOf(next)).epsilon(0.03));
    REQUIRE(music.tracker.state().locksEarned > locks);
    music.heard.clear();
    music.play(16, next);
    CHECK(downbeatsOf(music) == std::vector<int>{1});
}

namespace {

/// Music with a beat every `right` frames, four to the bar, and a filter that calls it at another
/// spacing, `wrong`, until frame `corrected`. DOWNBEAT goes in at frame `press`. What the last
/// eight bars' downbeats were, by the music's own count.
/// `after`: the tracker has been locked at the music's own tempo already, and heard no signal.
std::vector<int> afterCorrection(std::uint32_t wrong, std::uint32_t right, int corrected, int press,
                                 int late, bool hunting, bool after) {
    TempoTracker::Options with = options();
    with.lockAfter = 50; // a second
    with.relockAfter = 100;
    Music music(with);
    TempoTracker& tracker = music.tracker;
    if (after) {
        music.play(40, right);
        REQUIRE(tracker.state().locked);
        music.silence(200);
    }
    const std::uint64_t from = music.next;
    std::vector<int> down;
    const int end = corrected + 48 * static_cast<int>(right);
    for (int at = 0; at < end; ++at) {
        const bool before = at < corrected;
        const std::uint32_t interval = before ? wrong : right;
        TrackedFrame frame;
        frame.frameIndex = from + static_cast<std::uint64_t>(at);
        frame.intervalFrames = interval;
        // The tempo as a decoder has it: near, and no nearer.
        frame.bpm = bpmOf(interval) * 1.003;
        frame.refinedIntervalFrames = static_cast<double>(interval) / 1.003;
        // Not enough for any lock until then, when it is hunting.
        frame.tempoAgreement = before && hunting ? 0.05 : 0.9;
        frame.beatsPerBar = 4;
        if (at % static_cast<int>(interval) == 0) {
            // Its own idea of the bar is `late` beats out.
            const bool one = (at / static_cast<int>(interval) - late) % 4 == 0;
            frame.emitted = one ? TrackedFrame::Emitted::Downbeat : TrackedFrame::Emitted::Beat;
            frame.beatActivation = 0.7f;
        }
        const std::optional<BeatEvent> event = tracker.process(frame);
        if (at == press) {
            tracker.snapDownbeat();
        }
        if (event && event->downbeat && at >= end - 32 * static_cast<int>(right)) {
            const int place = at / static_cast<int>(right) % 4 + 1;
            if (std::find(down.begin(), down.end(), place) == down.end()) {
                down.push_back(place);
            }
        }
    }
    CHECK(tracker.state().locked);
    CHECK(tracker.state().bpm == Approx(bpmOf(right)).epsilon(0.03));
    return down;
}

} // namespace

TEST_CASE("a DOWNBEAT pressed while the beats are called at a wrong tempo is right once they are "
          "not",
          "[tracking][tempo][bar]") {
    // The bar went on counted in the beats that had been called, two for every three of the
    // music's or two for one, so beat 1 came back on any of the four, and stayed there.
    const auto [wrong, right] =
        GENERATE(std::pair{33u, 22u}, std::pair{34u, 17u}, std::pair{23u, 46u}, std::pair{23u, 28u},
                 std::pair{22u, 33u});
    const bool hunting = GENERATE(false, true);
    const bool after = GENERATE(false, true);
    INFO("called at " << bpmOf(wrong) << ", the music at " << bpmOf(right) << ", pressed "
                      << (hunting ? "before the first lock" : "after a lock")
                      << (after ? ", a record at that tempo before it" : ""));
    const int bar = 4 * static_cast<int>(right);
    int wrongs = 0;
    for (int bars = 1; bars * bar <= 300; ++bars) {
        for (const int off : {-4, 0, 3}) { // a hand's: up to 80 ms early, 60 late
            for (const int late : {1, 2}) {
                const int corrected = (500 / bar + 1) * bar + static_cast<int>(right);
                const int press = (500 / bar + 1 - bars) * bar + off;
                const std::vector<int> down =
                    afterCorrection(wrong, right, corrected, press, late, hunting, after);
                if (down != std::vector<int>{1}) {
                    ++wrongs;
                    CAPTURE(bars, off, late);
                    CHECK(down == std::vector<int>{1});
                }
            }
        }
    }
    CHECK(wrongs == 0);
}

TEST_CASE("a DOWNBEAT is counted from when the bar goes by it", "[tracking][tempo][bar]") {
    // What puts another program's bar over on the operator's. Counted at the press, a beat still
    // numbered in the old bar was taken for the new one's first.
    Music music;
    music.play(41);
    CHECK(music.tracker.state().barsPlaced == 0);
    music.tracker.snapDownbeat(); // on the beat just called
    CHECK(music.tracker.state().barsPlaced == 1);
    CHECK(music.tracker.state().beatInBar == 1);
    music.heard.clear();
    music.play(2);
    REQUIRE(music.heard.size() == 2);
    CHECK(music.heard[0].event.barsPlaced == 1);
    music.wait(15); // and nearer the next than the last
    music.tracker.snapDownbeat();
    CHECK(music.tracker.state().barsPlaced == 1);
    CHECK(music.tracker.state().beatInBar == 3);
    music.wait(7);
    music.call();
    REQUIRE(music.heard.size() == 3);
    CHECK(music.heard[2].event.beatInBar == 1);
    CHECK(music.heard[2].event.barsPlaced == 2);
    CHECK(music.tracker.state().barsPlaced == 2);
    // One pressed on what is beat 1 already is a press all the same.
    music.tracker.snapDownbeat();
    CHECK(music.tracker.state().barsPlaced == 3);
    // And one a silence takes away never was.
    music.wait(15);
    music.tracker.snapDownbeat();
    music.silence(10);
    CHECK(music.tracker.state().barsPlaced == 3);
}

TEST_CASE("a DOWNBEAT from long before the next record is not that record's",
          "[tracking][tempo][bar]") {
    Music music;
    music.play(40);
    music.toBeatOne();
    music.tracker.snapDownbeat();
    music.play(40); // eighteen seconds
    music.filterLate = 2;
    music.play(60, 28);
    REQUIRE(music.tracker.state().bpm == Approx(bpmOf(28)).epsilon(0.03));
    music.heard.clear();
    music.play(16, 28);
    CHECK(downbeatsOf(music) == std::vector<int>{3});
}

TEST_CASE("the BPM window moved an octave long after a DOWNBEAT leaves its bar where it was",
          "[tracking][tempo][bar]") {
    // The number goes to its other octave and the lock with it, on beats that go on as they were
    // or, with the window in the decoder, on every other one of them: the same record either way.
    const bool inDecoder = GENERATE(false, true);
    INFO("the window in the " << (inDecoder ? "decoder" : "tracker"));
    TempoTracker::Options high = options();
    high.octaveFold = true;
    high.foldInDecoder = inDecoder;
    high.minBpm = 100.0;
    high.maxBpm = 200.0;
    TempoTracker::Options low = high;
    low.minBpm = 50.0;
    low.maxBpm = 100.0;
    const bool down = GENERATE(true, false);
    INFO((down ? "down" : "up"));
    Music music(down ? high : low);
    // The decoder calls every beat of the music's in the high window, and every other in the low.
    const auto play = [&](int beats, bool everyOther) {
        for (int i = 0; i < beats; ++i) {
            if (everyOther) {
                music.wait(45, 46);
                ++music.beat;
                music.call(46);
            } else {
                music.play(1);
            }
        }
    };
    music.play(1); // so that every other is the music's 1 and 3
    play(40, inDecoder && !down);
    REQUIRE(music.tracker.state().locked);
    const double before = music.tracker.state().bpm;
    while ((music.beat - 1) % 4 != 0) {
        play(1, inDecoder && !down);
        REQUIRE(music.beat < 200);
    }
    music.tracker.snapDownbeat();
    music.filterLate = 2;
    play(60 + GENERATE(0, 2), inDecoder && !down); // twenty-seven seconds
    music.tracker.setOptions(down ? low : high);
    CHECK_FALSE(music.tracker.state().locked);
    if (inDecoder && down && (music.beat - 1) % 2 != 0) {
        music.play(1);
    }
    play(60, inDecoder && down);
    REQUIRE(music.tracker.state().locked);
    REQUIRE(std::abs(music.tracker.state().bpm / before - 1.0) > 0.3);
    music.heard.clear();
    play(32, inDecoder && down);
    CHECK(downbeatsOf(music) == std::vector<int>{1});
}

TEST_CASE(
    "the BPM window moved leaves the operator's halving, whichever tempo the decoder locks on",
    "[tracking][tempo][bar]") {
    // A window in the decoder is a leaning and no more: it locks on the old tempo again a second
    // later, and was taken for the next record, so a ÷2 or a ×2 went and the beats came twice or
    // half as fast. And a cue on the first beat 1 after a lock was sent again. (The halving goes
    // once the decoder is at the halved number itself: the test after this one.)
    TempoTracker::Options with = options();
    with.octaveFold = true;
    with.foldInDecoder = true;
    with.minBpm = 100.0;
    with.maxBpm = 200.0;
    const bool half = GENERATE(true, false);
    const int before = GENERATE(0, 12, 40); // the beats it is where it was for
    const int round = before == 0 ? 40 : GENERATE(0, 40);
    INFO((half ? "halved" : "doubled") << ", the decoder where it was for " << before
                                       << " beats, and at the window's tempo for " << round);
    Music music(with);
    music.play(41);
    REQUIRE(music.tracker.state().locked);
    if (half) {
        music.tracker.halve();
    } else {
        music.tracker.redouble();
    }
    music.play(8);
    const int shift = music.tracker.state().octaveShift;
    REQUIRE(shift == (half ? -1 : 1));
    const std::uint64_t locks = music.tracker.state().locksEarned;
    const double shown = music.tracker.state().bpm;
    with.minBpm = 48.0;
    with.maxBpm = 96.0;
    music.tracker.setOptions(with);
    REQUIRE_FALSE(music.tracker.state().locked);
    music.play(before);
    const auto playHalf = [&music](int beats) {
        for (int i = 0; i < beats; ++i) {
            music.wait(45, 46);
            ++music.beat;
            music.call(46);
        }
    };
    playHalf(round);
    CHECK(music.tracker.state().locked);
    CHECK(music.tracker.state().octaveShift == (half && round > 0 ? 0 : shift));
    CHECK(music.tracker.state().bpm ==
          Approx(half || round == 0 ? shown : 0.5 * shown).epsilon(0.02));
    CHECK(music.tracker.state().locksEarned == locks);
    // And a record that comes long after at that tempo is the next one.
    if (round == 0 && before == 40) {
        music.play(200); // a minute and a half
        playHalf(40);
        CHECK(music.tracker.state().octaveShift == 0);
        CHECK(music.tracker.state().locksEarned == locks + 1);
    }
}

TEST_CASE("a BPM window moved round the number a halving or a doubling made takes over from it",
          "[tracking][tempo][bar]") {
    // A record at 130 halved, and the window then moved round its 65: the decoder came down to 65
    // by itself a minute later, the halving stayed on top, and the outputs went to 33.
    const bool half = GENERATE(true, false);
    const int before = GENERATE(0, 13, 40); // the beats the decoder stays where it was for
    const bool pressedAgain = GENERATE(false, true);
    const bool onBeats = before != 0 && GENERATE(false, true);
    INFO((half ? "halved" : "doubled")
         << ", there after " << before << " beats"
         << (pressedAgain ? ", pressed again after the move" : "")
         << (onBeats ? ", the lock taken back on the beats" : ", the lock earned"));
    TempoTracker::Options with = options();
    with.octaveFold = true;
    with.foldInDecoder = true;
    with.minBpm = half ? 100.0 : 48.0;
    with.maxBpm = half ? 200.0 : 96.0;
    Music music(with);
    music.filterLate = 2;
    const auto play = [&music](int beats, bool everyOther) {
        for (int i = 0; i < beats; ++i) {
            if (everyOther) {
                music.wait(45, 46);
                ++music.beat; // the one between, let pass
                music.call(46);
            } else {
                music.play(1);
            }
        }
    };
    const auto press = [&] {
        if (half) {
            music.tracker.halve();
        } else {
            music.tracker.redouble();
        }
    };
    music.play(1); // so that every other is the music's 1 and 3
    play(40, !half);
    REQUIRE(music.tracker.state().locked);
    press();
    while ((music.beat - 1) % 4 != 0) {
        play(1, !half);
    }
    music.tracker.snapDownbeat(); // on the music's own 1
    play(40, !half);
    const std::uint64_t locks = music.tracker.state().locksEarned;
    with.minBpm = half ? 48.0 : 100.0;
    with.maxBpm = half ? 96.0 : 200.0;
    music.tracker.setOptions(with);
    REQUIRE_FALSE(music.tracker.state().locked);
    if (pressedAgain) {
        press();
    }
    const double shown = music.tracker.state().bpm;
    play(before, !half);
    if (half && (music.beat - 1) % 2 != 0) {
        music.play(1);
    }
    CHECK(music.tracker.state().octaveShift == (half ? -1 : 1) * (pressedAgain ? 2 : 1));
    if (onBeats) {
        REQUIRE(music.tracker.state().locked);
        with.lockAfter = with.relockAfter = 100000; // out of reach: `relockOnBeats` it is
        music.tracker.setOptions(with);
    }
    play(half ? 40 : 80, half); // and the decoder is at the window's tempo
    CHECK(music.tracker.state().locked);
    CHECK(music.tracker.state().octaveShift == (pressedAgain ? (half ? -1 : 1) : 0));
    CHECK(music.tracker.state().locksEarned == locks);
    for (const Music::Heard& one : music.heard) {
        if (one.beat > music.beat - 40) {
            CHECK(one.event.bpm == Approx(shown).epsilon(0.02));
        }
    }
    music.heard.clear();
    play(half ? 32 : 64, half);
    CHECK(downbeatsOf(music) == std::vector<int>{1});
    // The beats at the number's rate, or at the decoder's own where that is slower.
    REQUIRE(music.heard.size() >= 2);
    const double seconds = music.heard.back().event.time - music.heard.front().event.time;
    const double rate = 60.0 * static_cast<double>(music.heard.size() - 1) / seconds;
    CHECK(rate == Approx(std::min(shown, bpmOf(half ? 46 : 23))).epsilon(0.02));
}

TEST_CASE("a beat called early leaves the operator's bar where it was", "[tracking][tempo][bar]") {
    // Six tenths of a beat after the last, it was read as the end of half time, and the beats since
    // the press were counted twice.
    const int since = GENERATE(1, 2, 3, 4);
    INFO(since << " beats after the press");
    Music music;
    music.play(41);
    while ((music.beat - 1) % 4 != 0) {
        music.play(1);
    }
    music.tracker.snapDownbeat();
    music.filterLate = 2;
    music.play(since - 1);
    music.wait(13); // of the 22 there are
    music.call();
    music.wait(31);
    music.call();
    music.play(8);
    music.heard.clear();
    music.play(16);
    CHECK(downbeatsOf(music) == std::vector<int>{1});
}

TEST_CASE("a DOWNBEAT pressed early in a record whose beats are an octave under its number stays",
          "[tracking][tempo][bar]") {
    // Two of the decoder's beats to each of the record's until eight have shown the octave, and
    // the count was in those: it was not halved when the octave was learnt.
    const int pressed = GENERATE(1, 2, 3, 4, 5, 6, 7, 8);
    const std::uint32_t was = GENERATE(24u, 30u, 15u);
    INFO("on its beat " << pressed << ", after a record at " << bpmOf(was));
    Music music;
    music.play(40, was);
    REQUIRE(music.beat % 4 == 0);
    const auto play = [&music](int beats) {
        for (int i = 0; i < beats; ++i) {
            music.wait(29, 15);
            music.call(15);
        }
    };
    play(pressed);
    music.tracker.snapDownbeat();
    music.filterLate = 2;
    play(40);
    music.heard.clear();
    play(16);
    CHECK(downbeatsOf(music) == std::vector<int>{(pressed - 1) % 4 + 1});
}

TEST_CASE("a DOWNBEAT pressed as a DJ rides the tempo down keeps its beat 1",
          "[tracking][tempo][bar]") {
    // The time since was divided by the spacing at the end of the ride, and came out a beat short:
    // the count had been right.
    const bool down = GENERATE(true, false);
    const int before = GENERATE(0, 4, 8);
    INFO("ridden " << (down ? "down" : "up") << ", pressed " << before << " beats into it");
    TempoTracker::Options with = options();
    with.lockAfter = 50;
    with.relockAfter = 100;
    Music music(with);
    std::vector<std::uint32_t> ride;
    for (const std::uint32_t gap : {23u, 24u, 25u, 26u}) { // twelve per cent in thirteen seconds
        ride.insert(ride.end(), 7, gap);
    }
    if (!down) {
        std::reverse(ride.begin(), ride.end());
    }
    music.play(40, ride.front());
    while (music.beat % 4 != 1 || music.beat < 41) {
        music.play(1, ride.front());
    }
    const std::uint64_t locks = music.tracker.state().locksEarned;
    for (std::size_t i = 0; i < ride.size(); ++i) {
        if (static_cast<int>(i) == before) {
            music.tracker.snapDownbeat();
            music.filterLate = 2;
        }
        music.play(1, ride[i]);
    }
    music.play(20, ride.back());
    REQUIRE(music.tracker.state().locksEarned > locks); // the lock moved, and the count was kept
    music.heard.clear();
    music.play(16, ride.back());
    CHECK(downbeatsOf(music) == std::vector<int>{1});
}

TEST_CASE("one beat called late does not miscount the ones let pass after it",
          "[tracking][tempo][bar]") {
    // Three beats let go by were counted in the late one's length, as two.
    const int late = GENERATE(-6, -3, 0, 3, 5, 6);
    const int passed = GENERATE(1, 2, 3, 7);
    INFO("a beat " << late << " frames late, and then " << passed << " let pass");
    Music music;
    music.play(41);
    music.tracker.snapDownbeat();
    music.filterLate = 2;
    music.play(4);
    music.wait(22 + late);
    music.call();
    music.wait(22 - late);
    for (int i = 0; i < passed; ++i) {
        music.call(23, true);
        music.wait(22);
    }
    music.call();
    music.play(8);
    music.heard.clear();
    music.play(16);
    CHECK(downbeatsOf(music) == std::vector<int>{1});
}

TEST_CASE("every other beat let pass as a lock is earned does not move the operator's bar",
          "[tracking][tempo][bar]") {
    const int into = GENERATE(0, 1, 2);
    const int off = GENERATE(0, 7); // a hand's, near the beat or not very
    INFO("from " << into << " beats after a press " << off << " frames after its beat");
    TempoTracker::Options with = options();
    with.lockAfter = 60;
    with.relockAfter = 120;
    Music music(with);
    music.play(40);
    while (music.beat % 4 != 0) {
        music.play(1);
    }
    music.play(1, 17); // the next record's beat 1
    music.wait(off, 17);
    music.tracker.snapDownbeat();
    music.filterLate = 2;
    music.wait(16 - off, 17);
    music.call(17);
    music.play(into, 17);
    const std::uint64_t locks = music.tracker.state().locksEarned;
    for (int i = 0; i < 6; ++i) { // not so many that they are taken for the beat
        music.wait(16, 17);
        music.call(17, true);
        music.play(1, 17);
    }
    REQUIRE(music.tracker.state().locksEarned > locks);
    music.play(8, 17);
    REQUIRE(music.tracker.state().bpm == Approx(bpmOf(17)).epsilon(0.03));
    music.heard.clear();
    music.play(16, 17);
    CHECK(downbeatsOf(music) == std::vector<int>{1});
}

TEST_CASE("a passage in half time gives the operator's bar back as it was",
          "[tracking][tempo][bar]") {
    // On the music's 2 and 4 the count is odd, and the half that does not divide was lost.
    // And whether the decoder's tempo goes with the beats, and how many beats late it comes back.
    const int into = GENERATE(4, 5, 6, 7);
    const int halves = GENERATE(2, 3, 5, 8, 12);
    const bool follows = GENERATE(true, false);
    const int late = follows ? GENERATE(0, 1, 2) : 0;
    INFO("half time from " << into << " beats after the press, for " << halves << ", the decoder "
                           << (follows ? "with it, and back late by " : "where it was ") << late);
    Music music;
    music.play(41);
    music.tracker.snapDownbeat();
    music.filterLate = 2;
    music.play(into);
    const std::uint32_t cloud = follows ? 46 : 23;
    for (int i = 0; i < halves; ++i) {
        music.wait(45, cloud);
        ++music.beat;
        music.call(cloud);
    }
    for (int i = 0; i < late; ++i) {
        music.wait(22, 46);
        music.call(46);
    }
    music.play(24);
    music.heard.clear();
    music.play(16);
    CHECK(downbeatsOf(music) == std::vector<int>{1});
}

TEST_CASE("the number moving under beats that go on as they were keeps the bar",
          "[tracking][tempo][bar]") {
    // Read at 65 for a while, with every beat at 130 where it was: the lock moves, and the record
    // does not.
    const auto [was, now] = GENERATE(std::pair{23u, 46u}, std::pair{46u, 23u});
    INFO("read at " << bpmOf(was) << ", then at " << bpmOf(now));
    Music music;
    const auto play = [&music](int beats, std::uint32_t cloud) {
        for (int i = 0; i < beats; ++i) {
            music.wait(22, cloud);
            music.call(cloud);
        }
    };
    play(40, was);
    REQUIRE(music.tracker.state().locked);
    while (music.beat % 4 != 1) {
        play(1, was);
    }
    music.tracker.snapDownbeat();
    music.filterLate = 2;
    play(60, was); // twenty-seven seconds
    const std::uint64_t locks = music.tracker.state().locksEarned;
    play(60, now);
    REQUIRE(music.tracker.state().locksEarned > locks);
    music.heard.clear();
    play(16, now);
    CHECK(downbeatsOf(music) == std::vector<int>{1});
}

TEST_CASE("a beat let pass while the number is an octave out does not move the operator's bar",
          "[tracking][tempo][bar]") {
    // Counted in the number's beats, the gap was four of them or one rather than two, and with the
    // last gap no longer one beat, each after it was counted so as well.
    const std::uint32_t cloud = GENERATE(12u, 46u); // the music at 23
    const int pass = GENERATE(1, 2, 3, 4, 5, 6);
    const int more = GENERATE(0, 1);
    INFO("the number at " << bpmOf(cloud) << ", beat " << pass << (more != 0 ? " and the next" : "")
                          << " let pass");
    Music music;
    music.play(40);
    music.toBeatOne();
    music.tracker.snapDownbeat();
    music.filterLate = 2;
    music.play(5);
    for (int i = 0; i < 8; ++i) {
        music.wait(22, cloud);
        music.call(cloud, i == pass || (more != 0 && i == pass + 1));
    }
    music.play(24);
    music.heard.clear();
    music.play(16);
    CHECK(downbeatsOf(music) == std::vector<int>{1});
}

TEST_CASE("the filter going to double time does not move the operator's bar",
          "[tracking][tempo][bar]") {
    // Its beats come twice as fast, and the window sends every other: beat 1 has to be the music's
    // still, and never one of the beats between.
    TempoTracker::Options with = options();
    with.octaveFold = true;
    with.foldInDecoder = false;
    with.minBpm = 70.0;
    with.maxBpm = 140.0;
    const int after = GENERATE(20, 21, 22, 23);
    INFO(after << " beats after the press");
    Music music(with);
    music.play(40, 24);
    while (music.beat % 4 != 1) {
        music.play(1, 24);
    }
    music.tracker.snapDownbeat();
    music.filterLate = 2;
    music.play(after, 24);
    std::vector<int> down;
    int sent = 0;
    for (int half = 1; half <= 240; ++half) {
        music.wait(11, 12);
        TrackedFrame at = music.frame(12);
        // The filter's bar is four of its own beats, wherever it likes.
        at.emitted = half % 4 == 3 ? TrackedFrame::Emitted::Downbeat : TrackedFrame::Emitted::Beat;
        at.beatActivation = half % 2 == 0 ? 0.8f : 0.3f;
        const std::optional<BeatEvent> event = music.tracker.process(at);
        if (event && half > 160) {
            ++sent;
            CHECK(half % 2 == 0);
            // In half beats from the music's beat 1.
            const int place = (after % 4 * 2 + half) % 8;
            if (event->downbeat && std::find(down.begin(), down.end(), place) == down.end()) {
                down.push_back(place);
            }
        }
    }
    REQUIRE(music.tracker.state().beatDivisor == 2);
    CHECK(sent == 40);
    CHECK(down == std::vector<int>{0});
}

TEST_CASE("halving while a few beats are read in three keeps the bar the operator placed",
          "[tracking][tempo][bar]") {
    // The count was cut down to one bar of three.
    const int misread = GENERATE(1, 2, 3, 4);
    const int after = GENERATE(8, 9, 10, 11);
    const int way = GENERATE(0, 1, 2);
    INFO(misread << " beats read in three, " << after << " after the press, "
                 << (way == 0   ? "halved"
                     : way == 1 ? "halved before, doubled then"
                                : "both then"));
    Music music;
    music.play(40);
    music.toBeatOne();
    music.tracker.snapDownbeat();
    music.filterLate = 2;
    if (way == 1) {
        music.tracker.halve();
    }
    music.play(after);
    music.meter = 3;
    music.play(misread);
    if (way != 1) {
        music.tracker.halve();
    }
    if (way != 0) {
        music.play(way == 2 ? 1 : 0);
        music.tracker.redouble();
    }
    music.play(2);
    music.meter = 4;
    music.play(8);
    music.heard.clear();
    music.play(32);
    CHECK(downbeatsOf(music) == std::vector<int>{1});
}

TEST_CASE("the bar kept with the number's octave is judged by the record it was placed on",
          "[tracking][tempo][bar]") {
    SECTION("a beat called a frame early as the lock moves") {
        // Of a fast record, whose beats are seventeen frames apart: one frame is six per cent.
        const int early = GENERATE(0, 1, 2, 3, 4, 5);
        INFO("beat " << early << " early");
        Music music;
        music.play(40, 17);
        while (music.beat % 4 != 1) {
            music.play(1, 17);
        }
        music.tracker.snapDownbeat();
        music.filterLate = 2;
        music.play(60, 17);
        const std::uint64_t locks = music.tracker.state().locksEarned;
        for (int i = 0; i < 60; ++i) {
            const int shift = i % 6 == early ? 1 : i % 6 == (early + 1) % 6 ? -1 : 0;
            music.wait(16 - shift, 34);
            music.call(34);
        }
        REQUIRE(music.tracker.state().locksEarned > locks);
        music.heard.clear();
        for (int i = 0; i < 16; ++i) {
            music.wait(16, 34);
            music.call(34);
        }
        CHECK(downbeatsOf(music) == std::vector<int>{1});
    }
    SECTION("pressed on the first beats of the next record, a pinned lock let go of later") {
        Music music;
        music.play(40);
        music.tracker.setLockPinned(true);
        while (music.beat % 4 != 0) {
            music.play(1);
        }
        music.play(1, 28); // the next record's beat 1
        music.tracker.snapDownbeat();
        music.filterLate = 2;
        music.play(40, 28); // twenty-two seconds
        music.tracker.setLockPinned(false);
        music.play(60, 28);
        REQUIRE(music.tracker.state().bpm == Approx(bpmOf(28)).epsilon(0.03));
        music.heard.clear();
        music.play(16, 28);
        CHECK(downbeatsOf(music) == std::vector<int>{1});
    }
}

TEST_CASE("a few beats read in three do not move the bar the operator placed",
          "[tracking][tempo][bar]") {
    const int misread = GENERATE(1, 2, 3, 4, 5, 6, 7, 8);
    const int divide = GENERATE(0, 1);
    INFO(misread << " beats read in three" << (divide != 0 ? ", halved" : ""));
    Music music;
    music.play(40);
    while (music.beat % 4 != 1) {
        music.play(1);
    }
    music.tracker.snapDownbeat();
    if (divide != 0) {
        music.tracker.halve();
    }
    music.play(10);
    music.meter = 3;
    music.play(misread);
    music.meter = 4;
    music.play(8);
    music.heard.clear();
    const std::uint64_t bars = music.tracker.state().bars;
    music.play(32);
    CHECK(downbeatsOf(music) == std::vector<int>{1});
    CHECK(music.tracker.state().bars - bars == (divide != 0 ? 4 : 8));
}

TEST_CASE("a beat let pass before a lock does not make its grid two thirds of the tempo",
          "[tracking][tempo]") {
    // Two gaps, one of them over the beat let pass, average to one and a half beats: far enough
    // from the number to be believed, and Link was snapped to 70 for a record at 105.
    const int passed = GENERATE(0, 1, 2, 3, 4, 5, 6, 7, 8);
    INFO("beat " << passed << " let pass");
    Music music;
    // Between the beats too: the outputs are told the grid as it stands, every round.
    bool any = false;
    double least = 1000.0;
    double most = 0.0;
    const auto look = [&] {
        if (music.tracker.state().locked) {
            any = true;
            least = std::min(least, music.tracker.state().gridBpm);
            most = std::max(most, music.tracker.state().gridBpm);
        }
    };
    for (int i = 0; i < 12; ++i) {
        for (int frame = 0; frame < 22; ++frame) {
            music.wait(1);
            look();
        }
        music.call(23, i == passed);
        look();
    }
    REQUIRE(any);
    CHECK(least == Approx(bpmOf(23)).epsilon(0.03));
    CHECK(most == Approx(bpmOf(23)).epsilon(0.03));
}
