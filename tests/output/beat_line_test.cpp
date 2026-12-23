// The line through the last beats that says where the next one heard is.

#include "core/engine/beat_source.hpp"
#include "core/output/beat_line.hpp"
#include "core/output/output_runner.hpp"
#include "core/output/output_target.hpp"
#include "core/output/transports.hpp"
#include "core/trigger/rule.hpp"

#include "support/fake_beat_source.hpp"
#include "support/loopback_receiver.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <thread>
#include <vector>

using Catch::Approx;
using takt4::output::BeatLine;

namespace {

/// 128 BPM on the network's frames: each beat on the frame before it, as the tracker hears it.
constexpr double kPeriod = 60.0 / 128.0;
double onFrame(double moment) {
    return std::floor(moment / 0.02) * 0.02;
}

} // namespace

TEST_CASE("beats a frame off are put on the line through the ones before them", "[output][line]") {
    BeatLine line;
    double worstHeard = 0.0;
    double worstPlaced = 0.0;
    for (int k = 0; k < 64; ++k) {
        // Every seventh beat on the frame after its own, as the network now and then has it.
        const double beat = 100.0 + k * kPeriod;
        const double heard = onFrame(beat) + (k % 7 == 3 ? 0.02 : 0.0);
        const double placed = line.place(heard, kPeriod, true);
        if (k < static_cast<int>(BeatLine::kNeeds) - 1) {
            CHECK(placed == heard); // too few beats to say
        }
        if (k >= 16) {
            // Against the beats as they are heard on average: half a frame early, and a seventh of
            // them a frame late.
            const double fair = beat - 0.01 + 0.02 / 7.0;
            worstHeard = std::max(worstHeard, std::abs(heard - fair));
            worstPlaced = std::max(worstPlaced, std::abs(placed - fair));
        }
    }
    CHECK(worstHeard > 0.015);
    CHECK(worstPlaced < 0.007);
}

TEST_CASE("a line is only through beats that make one", "[output][line]") {
    BeatLine line;
    double at = 50.0;
    for (int k = 0; k < 20; ++k, at += 0.5) {
        CHECK(line.place(at, 0.5, true) == Approx(at).margin(1e-9));
    }
    SECTION("music that moves by half a beat is followed on the beat it moves") {
        at += 0.25;
        CHECK(line.place(at, 0.5, true) == at);
        for (int k = 1; k < 10; ++k) {
            CHECK(line.place(at + 0.5 * k, 0.5, true) == Approx(at + 0.5 * k).margin(1e-9));
        }
        // And has a line of its own there: a beat 20 ms late is put most of the way back.
        CHECK(line.place(at + 5.0 + 0.02, 0.5, true) == Approx(at + 5.0).margin(0.008));
    }
    SECTION("a stray goes out where it was heard, and leaves the line as it was") {
        CHECK(line.place(at + 0.1, 0.5, true) == at + 0.1);
        CHECK(line.place(at + 0.5, 0.5, true) == Approx(at + 0.5).margin(1e-9));
    }
    SECTION("a beat that never came leaves a gap in it") {
        CHECK(line.place(at + 0.5, 0.5, true) == Approx(at + 0.5).margin(1e-9));
    }
    SECTION("another tempo starts another") {
        // The tracker's tempo leaves the line's by more than a lock would: the beats' own moments.
        CHECK(line.place(at + 0.01, 0.46, true) == at + 0.01);
        CHECK(line.place(at + 0.01 + 0.46 + 0.02, 0.46, true) == at + 0.01 + 0.46 + 0.02);
    }
    SECTION("beats doubled by the operator start another") {
        CHECK(line.place(at - 0.25, 0.25, true) == at - 0.25);
        CHECK(line.place(at, 0.25, true) == at);
    }
    SECTION("nor through a hunting tracker's") {
        CHECK(line.place(at + 0.03, 0.5, false) == at + 0.03);
        CHECK(line.place(at + 0.5 + 0.03, 0.5, true) == at + 0.5 + 0.03); // from the first again
    }
    SECTION("a moment or a tempo that is none is given back") {
        CHECK(line.place(at + 0.03, 0.0, true) == at + 0.03);
        CHECK(std::isnan(line.place(std::numeric_limits<double>::quiet_NaN(), 0.5, true)));
        CHECK(line.place(at + 0.5, 0.5, true) == at + 0.5);
    }
}

TEST_CASE("the next record's beats are believed at once", "[output][line]") {
    // What a mixer sends is records joined together, and a line through the last sixteen beats is
    // for a while a line through two of them: cues in the bars after a change were dragged towards
    // where the old record's beats would have been, twice as many of them more than 40 ms off.
    BeatLine line;
    double at = 50.0;
    for (int k = 0; k < 20; ++k, at += 0.5) {
        (void)line.place(at, 0.5, true);
    }
    SECTION(
        "a little off the old one's beat, at its tempo: no beat is dragged far, and none twice") {
        const double by = GENERATE(-0.06, -0.02, 0.02, 0.045);
        CAPTURE(by);
        CHECK(std::abs(line.place(at + by, 0.5, true) - (at + by)) <= BeatLine::kMost + 1e-9);
        for (int k = 1; k < 30; ++k) {
            const double heard = at + by + 0.5 * k;
            CHECK(line.place(heard, 0.5, true) == Approx(heard).margin(1e-9));
        }
    }
    SECTION("ridden back to its own tempo: never far behind it") {
        // Three per cent slower over twenty seconds, as a pitch fader is brought back.
        double worst = 0.0;
        double period = 0.5;
        for (int k = 0; k < 60; ++k) {
            worst = std::max(worst, std::abs(line.place(at, period, true) - at));
            period = 0.5 * (1.0 + 0.03 * std::min(1.0, k / 40.0));
            at += period;
        }
        CHECK(worst <= BeatLine::kMost + 1e-9);
    }
    SECTION("one beat out, and the next where it belongs, is still the old one") {
        (void)line.place(at + 0.03, 0.5, true);
        // Still sixteen beats' worth of line, so a beat a little late after it is put part of the
        // way back: a line begun again would have too few to move it at all.
        (void)line.place(at + 0.5, 0.5, true);
        CHECK(line.place(at + 1.0 + 0.012, 0.5, true) < at + 1.0 + 0.010);
    }
}

TEST_CASE("the beats predicted run evenly though they are heard a frame early and a frame late",
          "[output][line][realtime]") {
    // The next beat was predicted from the last one heard, so a beat heard 15 ms late made the cue
    // after it 15 ms late.
    takt4::testing::LoopbackReceiver receiver;
    takt4::output::Transports::Config config;
    config.outputs = takt4::output::oscOutputs({{"127.0.0.1", receiver.port()}});
    takt4::testing::FakeBeatSource source;
    takt4::output::OutputRunner runner(source, config);
    runner.start();
    takt4::trigger::Rule::Config rule;
    rule.id = "beat";
    rule.trigger = takt4::trigger::Trigger::Beat;
    rule.address = "/cue";
    runner.post(takt4::output::OutputCommand::rules({rule}));
    REQUIRE(runner.sync());

    using Clock = std::chrono::steady_clock;
    const auto linkNow = [&runner] {
        return runner.inspect([](const auto&, const takt4::output::Transports& transports,
                                 const auto&) { return transports.link().now().count(); });
    };
    constexpr double kFast = 0.25; // 240 BPM, to be quick about it
    const std::int64_t linkStart = linkNow();
    const Clock::time_point start = Clock::now();
    std::vector<double> cues;
    const auto collect = [&](double until) {
        while (std::chrono::duration<double>(Clock::now() - start).count() < until) {
            if (receiver.ready(1) && receiver.receive().rfind("/cue", 0) == 0) {
                cues.push_back(std::chrono::duration<double>(Clock::now() - start).count());
            }
        }
    };
    for (int k = 0; k < 20; ++k) {
        const double heard = 0.1 + k * kFast + (k % 2 == 0 ? -0.015 : 0.015);
        collect(heard + 0.03); // the pipeline's
        takt4::engine::EngineBeat beat;
        beat.event.bpm = 240.0;
        beat.event.confidence = 0.9;
        beat.event.locked = true;
        beat.event.acquired = true;
        beat.event.beatsPerBar = 4;
        beat.event.beatInBar = static_cast<std::uint32_t>(k % 4 + 1);
        beat.event.downbeat = k % 4 == 0;
        beat.state.bpm = 240.0;
        beat.state.gridBpm = 240.0;
        beat.state.locked = true;
        beat.state.acquired = true;
        beat.state.beatsPerBar = 4;
        beat.state.beatInBar = beat.event.beatInBar;
        beat.state.beats = static_cast<std::uint64_t>(k + 1);
        beat.state.bars = static_cast<std::uint64_t>(k / 4 + 1);
        beat.hostMicros = linkStart + static_cast<std::int64_t>(heard * 1e6);
        REQUIRE(source.push(beat));
    }
    runner.stop();
    REQUIRE(cues.size() >= 16);
    // The last eight gaps: 220 and 280 ms by turns, had each cue gone by the beat before it. The
    // middle ones, so one the machine held up does not decide.
    std::vector<double> gaps;
    for (std::size_t i = cues.size() - 8; i < cues.size(); ++i) {
        gaps.push_back(cues[i] - cues[i - 1]);
    }
    std::sort(gaps.begin(), gaps.end());
    INFO("gaps from " << gaps.front() * 1000.0 << " to " << gaps.back() * 1000.0 << " ms");
    CHECK(gaps[6] - gaps[1] < 0.035);
}
