#include "core/engine/beat_engine.hpp"
#include "core/output/beat_scheduler.hpp"
#include "core/tracking/tempo_tracker.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <random>
#include <vector>

using Catch::Approx;
using takt4::engine::EngineBeat;
using takt4::output::BeatScheduler;
using takt4::output::ScheduledBeat;

namespace {

/// A beat the tracker called: the `n`th, in a bar of four, at `bpm`.
EngineBeat beat(std::uint64_t n, double bpm, bool locked = true) {
    EngineBeat out;
    out.event.bpm = bpm;
    out.event.locked = locked;
    out.event.confidence = 0.9;
    out.event.beatsPerBar = 4;
    out.event.beatInBar = static_cast<std::uint32_t>((n - 1) % 4 + 1);
    out.event.downbeat = out.event.beatInBar == 1;
    out.state.bpm = bpm;
    out.state.calledBpm = bpm;
    out.state.beatDivisor = 1;
    out.state.locked = locked;
    out.state.beats = n;
    out.state.bars = (n - 1) / 4 + 1;
    out.state.beatInBar = out.event.beatInBar;
    out.state.beatsPerBar = 4;
    out.hostMicros = 1; // stamped; the scheduler is handed the moment itself
    return out;
}

/// One fire, as the output thread would make it: which beat, when in the music, and when sent.
struct Fire {
    ScheduledBeat beat;
    double sentAt = 0.0;
};

/// Runs the scheduler the way the output thread does — 1 ms rounds, beats heard a pipeline
/// after their moment — over a steady grid, and returns every fire.
std::vector<Fire> run(double bpm, double lead, std::size_t count, double pipeline,
                      double jitter = 0.0, const std::vector<std::size_t>& missed = {}) {
    BeatScheduler scheduler;
    std::vector<Fire> fires;
    const double period = 60.0 / bpm;
    std::mt19937 random(7);
    std::vector<double> moments;
    for (std::size_t k = 0; k < count; ++k) {
        const double noise = (static_cast<double>(random()) / 4294967296.0 * 2.0 - 1.0) * jitter;
        moments.push_back(1.0 + static_cast<double>(k) * period + noise);
    }
    std::size_t next = 0;
    std::uint64_t called = 0;
    // Long enough after the last beat for the one prediction past it, and not the second.
    const double end = moments.back() + 0.5;
    for (std::size_t round = 0;; ++round) {
        const double now = static_cast<double>(round) * 0.001;
        if (now > end) {
            break;
        }
        while (next < count && moments[next] + pipeline <= now) {
            bool skip = false;
            for (const std::size_t m : missed) {
                skip = skip || m == next;
            }
            if (!skip) {
                ++called;
                if (auto heard = scheduler.heard(beat(called, bpm), moments[next], now, 0.35)) {
                    fires.push_back({*heard, now});
                }
            }
            ++next;
        }
        while (auto due = scheduler.due(now, lead, 0.35)) {
            fires.push_back({*due, now});
        }
    }
    return fires;
}

} // namespace

TEST_CASE("a locked beat is fired ahead of its moment by the lead, and only once",
          "[output][scheduler]") {
    // A negative offset has to put a beat's cue *before* that beat, which a beat heard 60 ms
    // after its moment cannot do. So while locked the next beat is fired on a prediction,
    // 200 ms ahead here, and the beat heard afterwards is not fired again.
    const double bpm = 128.0;
    const std::vector<Fire> fires = run(bpm, -0.200, 64, 0.060, 0.004);
    // One fire for every beat, the first heard and the rest predicted. The last is predicted
    // and never heard, as it would be at the end of a record.
    REQUIRE(fires.size() == 65);
    CHECK_FALSE(fires.front().beat.predicted);
    for (std::size_t i = 1; i < fires.size(); ++i) {
        INFO("fire " << i);
        CHECK(fires[i].beat.predicted);
        // Sent the lead ahead of its moment, to the round.
        CHECK(fires[i].sentAt == Approx(fires[i].beat.moment - 0.200).margin(0.0011));
        // Counted on, never repeated: what "every fourth beat" counts.
        CHECK(fires[i].beat.beats == fires[i - 1].beat.beats + 1);
        CHECK(fires[i].beat.event.beatInBar == (fires[i - 1].beat.event.beatInBar % 4) + 1);
        CHECK(fires[i].beat.event.downbeat == (fires[i].beat.event.beatInBar == 1));
    }
    // The bars count on as the tracker counts them.
    CHECK(fires.back().beat.bars == 17);
}

TEST_CASE("with no lead a locked beat is fired on its moment, not a pipeline late",
          "[output][scheduler]") {
    const std::vector<Fire> fires = run(128.0, 0.0, 32, 0.060);
    REQUIRE(fires.size() == 33);
    for (std::size_t i = 1; i < fires.size(); ++i) {
        CHECK(fires[i].beat.predicted);
        CHECK(fires[i].sentAt == Approx(fires[i].beat.moment).margin(0.0011));
    }
}

TEST_CASE("a hunting tracker's beats fire as they are heard", "[output][scheduler]") {
    // Nothing to predict with: the tempo is the hunt's and flips octaves. A beat goes the
    // moment it is heard, which is as early as it can.
    BeatScheduler scheduler;
    const double period = 60.0 / 128.0;
    std::size_t fired = 0;
    for (std::uint64_t n = 1; n <= 16; ++n) {
        const double moment = 1.0 + static_cast<double>(n) * period;
        const auto heard = scheduler.heard(beat(n, 128.0, false), moment, moment + 0.06, 0.35);
        REQUIRE(heard.has_value());
        CHECK_FALSE(heard->predicted);
        CHECK(heard->moment == Approx(moment));
        ++fired;
        CHECK_FALSE(scheduler.due(moment + 0.06 + period, -0.2, 0.35).has_value());
    }
    CHECK(fired == 16);
    CHECK(scheduler.predictedFires() == 0);
}

TEST_CASE("a beat with no timeline fires as it arrives, however close to the last",
          "[output][scheduler]") {
    // Offline, and in tests that feed audio faster than it plays, beats arrive a millisecond
    // apart with no host-clock stamp. Each is fired, and nothing is predicted from any of them.
    BeatScheduler scheduler;
    for (std::uint64_t n = 1; n <= 20; ++n) {
        const double now = 0.001 * static_cast<double>(n);
        const auto heard = scheduler.heard(beat(n, 128.0), std::nullopt, now, 0.35);
        REQUIRE(heard.has_value());
        CHECK(heard->moment == Approx(now));
        CHECK_FALSE(scheduler.due(now + 10.0, -0.5, 100.0).has_value());
    }
    CHECK(scheduler.heardFires() == 20);
}

TEST_CASE("a backlog of stale beats is not fired in a burst", "[output][scheduler]") {
    // After the model worker stalls, the beats it owed arrive together, and firing them all as
    // "now" was a burst of cues for music long gone.
    BeatScheduler scheduler;
    const double period = 60.0 / 128.0;
    const double now = 10.0;
    std::size_t fired = 0;
    for (std::uint64_t n = 1; n <= 4; ++n) {
        const double moment = now - 2.0 + static_cast<double>(n) * period; // 1.53 s to 0.13 s old
        if (scheduler.heard(beat(n, 128.0), moment, now, 0.35)) {
            ++fired;
        }
    }
    // Only the one heard in time — the last, 0.13 s old.
    CHECK(fired == 1);
    CHECK(scheduler.stale() == 3);
}

TEST_CASE("a missed beat is carried over, and the prediction stops after two",
          "[output][scheduler]") {
    // The tracker misses a beat in a quiet passage: the outputs keep the beat through it.
    const std::vector<Fire> carried = run(128.0, -0.05, 24, 0.060, 0.0, {10});
    CHECK(carried.size() == 25); // every beat, the missed one included, and the one after the end
    for (std::size_t i = 1; i < carried.size(); ++i) {
        CHECK(carried[i].beat.beats == carried[i - 1].beat.beats + 1);
        CHECK(carried[i].beat.moment - carried[i - 1].beat.moment ==
              Approx(60.0 / 128.0).margin(1e-6));
    }

    SECTION("but a tracker gone quiet stops being predicted after two beats") {
        BeatScheduler scheduler;
        (void)scheduler.heard(beat(1, 128.0), 1.0, 1.06, 0.35);
        std::size_t predicted = 0;
        for (std::size_t round = 0; round < 5000; ++round) {
            const double now = 1.06 + 0.001 * static_cast<double>(round);
            while (scheduler.due(now, 0.0, 0.35)) {
                ++predicted;
            }
        }
        CHECK(predicted == BeatScheduler::kMaxAhead);
    }
}

TEST_CASE("a DOWNBEAT pressed on a beat already heard relabels the beats after it",
          "[output][scheduler]") {
    // The tracker's state changes between beats; the prediction counts from it.
    BeatScheduler scheduler;
    (void)scheduler.heard(beat(3, 128.0), 1.0, 1.06, 0.35); // beat 3 of the bar
    takt4::tracking::TempoState snapped = beat(3, 128.0).state;
    snapped.beatInBar = 1; // the operator says that one was the downbeat
    scheduler.restate(snapped);
    const auto next = scheduler.due(1.0 + 60.0 / 128.0, 0.0, 0.35);
    REQUIRE(next.has_value());
    CHECK(next->event.beatInBar == 2);
    CHECK_FALSE(next->event.downbeat);
}

TEST_CASE("below the confidence gate nothing is predicted", "[output][scheduler]") {
    BeatScheduler scheduler;
    EngineBeat held = beat(1, 128.0);
    held.state.holding = true;
    (void)scheduler.heard(held, 1.0, 1.06, 0.35);
    CHECK_FALSE(scheduler.due(3.0, 0.0, 10.0).has_value());
}

TEST_CASE("the beats are predicted at the spacing they arrive at, not at the tempo shown",
          "[output][scheduler]") {
    // ×2 doubles the number and cannot double the beats: the filter still calls them at the
    // tempo it hears. Predicting at sixty over the doubled number would fire a phantom beat
    // between every two real ones.
    EngineBeat doubled = beat(1, 256.0);
    doubled.state.calledBpm = 128.0;
    doubled.state.beatDivisor = 1;
    CHECK(takt4::output::beatSeconds(doubled.state, 256.0) == Approx(60.0 / 128.0));

    // A ÷2 divides the beats as well, so the spacing is the halved tempo's.
    EngineBeat halved = beat(1, 64.0);
    halved.state.calledBpm = 128.0;
    halved.state.beatDivisor = 2;
    CHECK(takt4::output::beatSeconds(halved.state, 64.0) == Approx(60.0 / 64.0));

    // A fold the music has not backed yet halves the number and leaves the beats alone.
    EngineBeat folded = beat(1, 87.0);
    folded.state.calledBpm = 174.0;
    folded.state.beatDivisor = 1;
    CHECK(takt4::output::beatSeconds(folded.state, 87.0) == Approx(60.0 / 174.0));

    BeatScheduler scheduler;
    (void)scheduler.heard(doubled, 1.0, 1.06, 0.35);
    const auto next = scheduler.due(2.0, 0.0, 10.0);
    REQUIRE(next.has_value());
    CHECK(next->moment == Approx(1.0 + 60.0 / 128.0));
}

namespace {

/// The output thread's loop again, over beats at the moments and tempos given — heard a pipeline
/// after each — so a test can change the tempo or move the grid part way through.
std::vector<Fire> runAt(const std::vector<double>& moments, const std::vector<double>& bpms,
                        double lead, double pipeline) {
    BeatScheduler scheduler;
    std::vector<Fire> fires;
    std::size_t next = 0;
    // Long enough after the last beat for the one prediction past it, whatever the lead, and not
    // the second.
    const double end = moments.back() + 0.5;
    for (std::size_t round = 0;; ++round) {
        const double now = static_cast<double>(round) * 0.001;
        if (now > end) {
            break;
        }
        while (next < moments.size() && moments[next] + pipeline <= now) {
            if (auto heard = scheduler.heard(beat(next + 1, bpms[next]), moments[next], now, 0.35)) {
                fires.push_back({*heard, now});
            }
            ++next;
        }
        while (auto due = scheduler.due(now, lead, 0.35)) {
            fires.push_back({*due, now});
        }
    }
    return fires;
}

/// The fire nearest `moment`, and how far from it.
double nearestFire(const std::vector<Fire>& fires, double moment) {
    double best = 1e9;
    for (const Fire& fire : fires) {
        best = std::min(best, std::abs(fire.beat.moment - moment));
    }
    return best;
}

} // namespace

TEST_CASE("a tempo change while locked is fired once a beat and followed from the next beat heard",
          "[output][scheduler]") {
    // The predictions run on the spacing of the last beat heard, so the first beat at a new tempo
    // arrives off where it was predicted — 40 ms early here, going from 128 to 140 — and is
    // recognised as the beat already fired, not fired again. From it on the predictions are at
    // the new tempo.
    std::vector<double> moments;
    std::vector<double> bpms;
    double at = 1.0;
    for (std::size_t k = 0; k < 40; ++k) {
        const double bpm = k < 20 ? 128.0 : 140.0;
        if (k > 0) {
            at += 60.0 / bpm;
        }
        moments.push_back(at);
        bpms.push_back(bpm);
    }
    const std::vector<Fire> fires = runAt(moments, bpms, -0.200, 0.060);
    // Every beat once, and the prediction past the last.
    CHECK(fires.size() == moments.size() + 1);
    for (std::size_t i = 1; i < fires.size(); ++i) {
        INFO("fire " << i);
        CHECK(fires[i].beat.beats == fires[i - 1].beat.beats + 1);
        CHECK(fires[i].beat.event.beatInBar == fires[i - 1].beat.event.beatInBar % 4 + 1);
    }
    // On every beat but the one where the tempo changed, which went at the old spacing.
    for (std::size_t k = 0; k < moments.size(); ++k) {
        INFO("beat " << k);
        if (k == 20) {
            CHECK(nearestFire(fires, moments[k]) == Approx(60.0 / 128.0 - 60.0 / 140.0).margin(1e-6));
        } else {
            CHECK(nearestFire(fires, moments[k]) < 1e-6);
        }
    }
}

TEST_CASE("the grid moved by less than a third of a beat while locked is not a second beat",
          "[output][scheduler]") {
    // The tracker moves its phase by a fifth of a beat — a DOWNBEAT pressed a little late, the
    // filter settling. The beat heard on the new grid is the one already predicted on the old
    // one, and is not fired again; the predictions move with it.
    std::vector<double> moments;
    const double period = 60.0 / 128.0;
    for (std::size_t k = 0; k < 32; ++k) {
        moments.push_back(1.0 + static_cast<double>(k) * period + (k >= 16 ? 0.2 * period : 0.0));
    }
    const std::vector<Fire> fires = runAt(moments, std::vector<double>(32, 128.0), -0.200, 0.060);
    CHECK(fires.size() == moments.size() + 1);
    for (std::size_t i = 1; i < fires.size(); ++i) {
        CHECK(fires[i].beat.beats == fires[i - 1].beat.beats + 1);
    }
    for (std::size_t k = 17; k < moments.size(); ++k) {
        INFO("beat " << k);
        CHECK(nearestFire(fires, moments[k]) < 1e-6); // on the new grid from the beat after
    }
}

TEST_CASE("the grid moved by half a beat while locked fires no beat twice, and the counts go on",
          "[output][scheduler]") {
    // Half a beat is further than a beat's stamp ever jitters, and a prediction already fired
    // cannot be taken back. Until 2026-10-27 the jump cost one fire more than the music had — the
    // beat heard on the new grid fired half a beat after the old grid's — and a once-a-bar cue
    // fired twice wherever the tracker moved its phase like this. Now nothing goes out closer
    // than `kLockedGap` of a beat to the last fire while locked, so the old grid's beat, already
    // fired, stands for the music's beat beside it:
    //
    //   * 50 ms ahead, the jumped beat is heard after the old grid's has gone, half a beat later,
    //     and is the anchor for the next but not fired: from the beat after it, the new grid.
    //   * 200 ms ahead, the old grid's next has gone too by the time the jump is heard, and the
    //     new grid's first is half a beat after that one: so two of the old grid's stand for the
    //     music's two, and from the second beat after the jump, the new grid.
    //
    // Either way one fire for each beat the music had, the counts never repeat, and no two fires
    // are closer than `kLockedGap` of a beat.
    const double lead = GENERATE(-0.050, -0.200);
    INFO("fired " << -lead * 1000.0 << " ms ahead");
    std::vector<double> moments;
    const double period = 60.0 / 128.0;
    for (std::size_t k = 0; k < 32; ++k) {
        moments.push_back(1.0 + static_cast<double>(k) * period + (k >= 16 ? 0.5 * period : 0.0));
    }
    const std::vector<Fire> fires = runAt(moments, std::vector<double>(32, 128.0), lead, 0.060);
    for (std::size_t i = 1; i < fires.size(); ++i) {
        INFO("fire " << i);
        CHECK(fires[i].beat.beats == fires[i - 1].beat.beats + 1);
        CHECK(fires[i].beat.moment - fires[i - 1].beat.moment >=
              BeatScheduler::kLockedGap * period);
    }
    // Every beat once, and the one past the end.
    CHECK(fires.size() == moments.size() + 1);
    // The jumped beat itself is not fired: the old grid's, half a beat before it, stands for it.
    CHECK(nearestFire(fires, moments[16]) == Approx(0.5 * period).margin(1e-6));
    const std::size_t onTheNewGrid = lead > -0.1 ? 17 : 18;
    if (lead < -0.1) {
        CHECK(nearestFire(fires, moments[17]) == Approx(0.5 * period).margin(1e-6));
    }
    for (std::size_t k = onTheNewGrid; k < moments.size(); ++k) {
        INFO("beat " << k);
        CHECK(nearestFire(fires, moments[k]) < 1e-6);
    }
}

TEST_CASE("a downbeat fired on a prediction and heard more than half a beat late goes out once",
          "[output][scheduler]") {
    // 2026-10-27, a set changing meter: the downbeat predicted on the grid went out, then the
    // tracker's own call of it came 0.44 and 0.63 of a beat later and went out again, a downbeat
    // both times — 190 and 275 ms apart, and a once-a-bar cue fired twice.
    const double late = GENERATE(0.44, 0.55, 0.59);
    INFO(late << " of a beat late");
    BeatScheduler scheduler;
    const double period = 60.0 / 138.0;
    const double first = 1.0;
    REQUIRE(scheduler.heard(beat(4, 138.0), first, first + 0.06, 0.35).has_value()); // beat 4
    const auto predicted = scheduler.due(first + period, 0.0, 0.35);
    REQUIRE(predicted.has_value());
    CHECK(predicted->event.downbeat);
    const double heard = first + period + late * period;
    CHECK_FALSE(scheduler.heard(beat(5, 138.0), heard, heard + 0.06, 0.35).has_value());
    // And the next goes out a beat on from the one heard, as beat 2.
    const auto next = scheduler.due(heard + period, 0.0, 0.35);
    REQUIRE(next.has_value());
    CHECK(next->moment == Approx(heard + period));
    CHECK(next->event.beatInBar == 2);
}

namespace {

/// A beat the tracker called with the place in the bar given, hunting (so nothing is predicted
/// and every beat is fired as heard).
EngineBeat placed(std::uint64_t n, std::uint32_t inBar, std::uint32_t meter = 4) {
    EngineBeat out = beat(n, 128.0, false);
    out.event.beatsPerBar = meter;
    out.event.beatInBar = inBar;
    out.event.downbeat = inBar == 1;
    out.state.beatsPerBar = meter;
    out.state.beatInBar = inBar;
    return out;
}

} // namespace

TEST_CASE("a bar is never one beat long: a downbeat on the beat after one has no place in the bar",
          "[output][scheduler]") {
    // The tracker moves its bar line by a beat — at a change of meter, or counting the wrong one —
    // and calls a downbeat on the beat after the one it called before. Every downbeat rule and
    // once-a-bar cue fired on both. The second goes out with no place in the bar, as a beat before
    // the first bar is known, and the bar runs on to the tracker's next downbeat.
    BeatScheduler scheduler;
    const double period = 60.0 / 128.0;
    const std::vector<std::uint32_t> called{3, 4, 1, 1, 2, 3, 4, 1, 2};
    // The tracker's bar count, which moves on at each of its downbeats — the second one too.
    const std::vector<std::uint64_t> trackerBars{4, 4, 5, 6, 6, 6, 6, 7, 7};
    std::vector<std::uint32_t> sent;
    std::vector<bool> downbeats;
    std::vector<std::uint64_t> bars;
    std::vector<bool> repeats;
    for (std::size_t i = 0; i < called.size(); ++i) {
        const double moment = 1.0 + static_cast<double>(i) * period;
        EngineBeat heard = placed(i + 1, called[i]);
        heard.state.bars = trackerBars[i];
        const auto fired = scheduler.heard(heard, moment, moment + 0.06, 0.35);
        REQUIRE(fired.has_value());
        sent.push_back(fired->event.beatInBar);
        downbeats.push_back(fired->event.downbeat);
        bars.push_back(fired->bars);
        repeats.push_back(fired->repeatsPlace);
    }
    CHECK(sent == std::vector<std::uint32_t>{3, 4, 1, 0, 2, 3, 4, 1, 2});
    CHECK(downbeats ==
          std::vector<bool>{false, false, true, false, false, false, false, true, false});
    // **The bars run on**: the beat taken off is still bar 5's, and the next downbeat starts 6 —
    // taken as the tracker counted it, /bar went 5, 7 and bar 6 was never said.
    CHECK(bars == std::vector<std::uint64_t>{4, 4, 5, 5, 5, 5, 5, 6, 6});
    CHECK(repeats ==
          std::vector<bool>{false, false, false, true, false, false, false, false, false});
    CHECK(scheduler.barLag() == 1);

    SECTION("but a meter of one, which a followed source may count, is a downbeat on every beat") {
        BeatScheduler one;
        for (std::uint64_t n = 1; n <= 4; ++n) {
            const double moment = 1.0 + static_cast<double>(n) * period;
            const auto fired = one.heard(placed(n, 1, 1), moment, moment + 0.06, 0.35);
            REQUIRE(fired.has_value());
            CHECK(fired->event.downbeat);
            CHECK(fired->event.beatInBar == 1);
        }
    }
}

TEST_CASE("a tracker that starts again starts the counts again", "[output][scheduler]") {
    BeatScheduler scheduler;
    for (std::uint64_t n = 1; n <= 8; ++n) {
        (void)scheduler.heard(beat(n, 128.0, false), static_cast<double>(n), static_cast<double>(n),
                              0.35);
    }
    // A Stop and a Start: the tracker's count is back at one.
    const auto first = scheduler.heard(beat(1, 128.0, false), 20.0, 20.0, 0.35);
    REQUIRE(first.has_value());
    CHECK(first->beats == 1);
}

TEST_CASE("the beats are predicted at the rate they go out at when the number is left behind",
          "[output][scheduler][relock]") {
    // A lock on its way out — or a number left where a lost lock put it — at 176 over a record
    // at 130: four to three, which no octave of the number reaches. The tracker's own rate for
    // the beats (`TempoState::gridBpm`) is what the next beat is predicted from.
    EngineBeat left = beat(1, 176.0);
    left.state.calledBpm = 130.0;
    left.state.gridBpm = 130.0;
    CHECK(takt4::output::beatSeconds(left.state, 176.0) == Approx(60.0 / 130.0));

    BeatScheduler scheduler;
    (void)scheduler.heard(left, 1.0, 1.06, 0.35);
    const auto next = scheduler.due(2.0, 0.0, 10.0);
    REQUIRE(next.has_value());
    CHECK(next->moment == Approx(1.0 + 60.0 / 130.0));
}

TEST_CASE("a predicted beat the heard one corrects is not fired again", "[output][scheduler]") {
    // A beat fired on a prediction, then heard 0.4 of a beat later: the tracker moving its phase
    // by more than a stamp's jitter. It is the beat predicted, its phase corrected — not fired a
    // second time, and the counts go on as the tracker's. Past a third of a beat it used to be
    // fired as a beat of its own, and every count after it was one ahead for the run.
    BeatScheduler scheduler;
    const double period = 60.0 / 128.0;
    const double first = 1.0;
    REQUIRE(scheduler.heard(beat(1, 128.0), first, first + 0.06, 0.35).has_value());
    const auto predicted = scheduler.due(first + period, 0.0, 0.35);
    REQUIRE(predicted.has_value());
    CHECK(predicted->beats == 2);
    const double corrected = first + period + 0.4 * period;
    CHECK_FALSE(scheduler.heard(beat(2, 128.0), corrected, corrected + 0.06, 0.35).has_value());
    // The next is predicted from the corrected beat, and counted as the tracker's third.
    CHECK_FALSE(scheduler.due(corrected + 0.06, 0.0, 0.35).has_value());
    const auto next = scheduler.due(corrected + period, 0.0, 0.35);
    REQUIRE(next.has_value());
    CHECK(next->beats == 3);
    CHECK(next->moment == Approx(corrected + period));
}

namespace {

/// A beat from an external grid — Link, a MIDI clock, a CDJ — as a timing source publishes it:
/// locked and believed from the start, allowed to fire, and its spacing named outright
/// (`gridBpm`) with nothing folded or divided.
EngineBeat gridBeat(std::uint64_t n, double bpm) {
    EngineBeat out = beat(n, bpm);
    out.event.gridBpm = bpm;
    out.event.acquired = true;
    out.event.confidence = 1.0;
    out.state.gridBpm = bpm;
    out.state.acquired = true;
    out.state.confidence = 1.0;
    return out;
}

/// The output thread's loop over such a source. The grid is exact, and each beat is heard
/// `heardAfter` its own moment: none at all for a source that pushes a beat as its moment passes
/// and is drained in that round, or the millisecond or two a round of its own worker and one of
/// the output thread can add between them.
std::vector<Fire> runGrid(double bpm, double lead, std::size_t count, double heardAfter) {
    BeatScheduler scheduler;
    std::vector<Fire> fires;
    const double period = 60.0 / bpm;
    // Off the round boundaries, so no beat's moment and no round are the same instant.
    const double origin = 1.00037;
    std::size_t next = 0;
    // Half a beat past the last: long enough for it to be heard, and for the prediction past it
    // only where the lead puts that prediction inside the half beat.
    const double end = origin + (static_cast<double>(count) - 0.5) * period;
    for (std::size_t round = 0;; ++round) {
        const double now = static_cast<double>(round) * 0.001;
        if (now > end) {
            break;
        }
        while (next < count && origin + static_cast<double>(next) * period + heardAfter <= now) {
            const double moment = origin + static_cast<double>(next) * period;
            if (auto heard = scheduler.heard(gridBeat(next + 1, bpm), moment, now, 0.35)) {
                fires.push_back({*heard, now});
            }
            ++next;
        }
        while (auto due = scheduler.due(now, lead, 0.35)) {
            fires.push_back({*due, now});
        }
    }
    return fires;
}

} // namespace

TEST_CASE("an external grid heard on its own moment fires each beat once, on the beat",
          "[output][scheduler][follow]") {
    // What a timing source that follows Link, a MIDI clock or a CDJ hands the output thread: no
    // pipeline between a beat and its being heard, because the source pushes each beat as its
    // moment passes, and a period that is exact. Every lead `Transports::leadSeconds` can give —
    // a rig ahead of the beat, one on it, one a hair behind once the prediction margin is taken,
    // and one wholly behind. Each beat of the grid has to go out exactly once, at its own moment
    // — the predictions land on the beats they stand in for, to the microsecond — and when the
    // lead says, never later than when it was heard.
    const double bpm = GENERATE(90.0, 128.0, 174.0);
    const double lead = GENERATE(-0.200, -0.050, -0.001, 0.0, 0.0005, 0.150);
    const double heardAfter = GENERATE(0.0, 0.0015);
    INFO(bpm << " BPM, lead " << lead * 1000.0 << " ms, heard " << heardAfter * 1000.0
             << " ms after its moment");
    constexpr std::size_t kBeats = 48;
    const double period = 60.0 / bpm;
    const double origin = 1.00037;
    const double last = origin + static_cast<double>(kBeats - 1) * period;
    const std::vector<Fire> fires = runGrid(bpm, lead, kBeats, heardAfter);

    std::size_t onGrid = 0;
    std::size_t pastTheEnd = 0;
    for (std::size_t i = 0; i < fires.size(); ++i) {
        INFO("fire " << i << " at " << fires[i].beat.moment);
        const Fire& fire = fires[i];
        if (fire.beat.moment > last + 0.5 * period) {
            // The one prediction past the last beat, as at the end of a record: one beat on.
            CHECK(fire.beat.moment == Approx(last + period).margin(1e-9));
            ++pastTheEnd;
            continue;
        }
        // On a beat of the grid, and on the next one after the last fire's: none twice, none
        // skipped.
        const auto k = static_cast<std::size_t>(std::llround((fire.beat.moment - origin) / period));
        CHECK(k == onGrid);
        CHECK(fire.beat.moment == Approx(origin + static_cast<double>(k) * period).margin(1e-9));
        ++onGrid;
        // Sent when the lead says, or when it was heard if that came first — and the first beat,
        // with nothing before it to predict from, when it was heard.
        const double heardAt = fire.beat.moment + heardAfter;
        const double sendAt = k == 0 ? heardAt : std::min(fire.beat.moment + lead, heardAt);
        CHECK(fire.sentAt >= sendAt - 1e-9);
        CHECK(fire.sentAt < sendAt + 0.0011);
        // Counted on as the source counts them.
        if (i > 0) {
            CHECK(fire.beat.beats == fires[i - 1].beat.beats + 1);
            CHECK(fire.beat.event.beatInBar == fires[i - 1].beat.event.beatInBar % 4 + 1);
        }
        CHECK(fire.beat.event.downbeat == (fire.beat.event.beatInBar == 1));
    }
    CHECK(onGrid == kBeats);
    CHECK(pastTheEnd <= 1);
}

TEST_CASE("with every output behind the beat a locked beat goes out as it was heard",
          "[output][scheduler]") {
    // A positive lead — the rig's offset and every output later than the beat — waits for the
    // measured beat, so the lights go out on the beat heard as Link and the MIDI clock do, and a
    // phase correction reaches all of them in the same beat. They used to go out on the beat
    // predicted from the one before, whatever slack the offset left.
    SECTION("heard in time, every beat goes as heard") {
        // (The one past the end would be predicted the lead after its moment, which the run does
        // not wait for.)
        const std::vector<Fire> fires = run(128.0, 0.150, 32, 0.060, 0.004);
        REQUIRE(fires.size() == 32);
        for (std::size_t i = 0; i < fires.size(); ++i) {
            INFO("fire " << i);
            CHECK_FALSE(fires[i].beat.predicted);
            CHECK(fires[i].sentAt == Approx(fires[i].beat.moment + 0.060).margin(0.0011));
        }
    }
    SECTION("heard too late, the prediction stands in, the lead after its moment") {
        const std::vector<Fire> fires = run(128.0, 0.150, 32, 0.200, 0.004);
        REQUIRE(fires.size() == 32);
        CHECK_FALSE(fires.front().beat.predicted);
        for (std::size_t i = 1; i < fires.size(); ++i) {
            INFO("fire " << i);
            CHECK(fires[i].beat.predicted);
            CHECK(fires[i].sentAt == Approx(fires[i].beat.moment + 0.150).margin(0.0011));
            CHECK(fires[i].beat.beats == fires[i - 1].beat.beats + 1);
        }
    }
}
