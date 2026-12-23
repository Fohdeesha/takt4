// What the rig is sent when the bar line moves under beats already fired — by the tracker, by a
// DOWNBEAT press before or after the beat it names, or because a beat never came. On the path
// takt4 fires on by default, a prediction, where the beat is out before the tracker has said what
// it is; and at the leads where it is not.

#include "core/control/osc_parse.hpp"
#include "core/output/beat_scheduler.hpp"
#include "core/output/output_runner.hpp"
#include "core/output/transports.hpp"
#include "core/trigger/rule.hpp"

#include "support/fake_beat_source.hpp"
#include "support/loopback_receiver.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

using Catch::Approx;
using takt4::engine::EngineBeat;
using takt4::output::BeatScheduler;
using takt4::output::ScheduledBeat;

namespace {

constexpr double kBpm = 128.0;
constexpr double kPeriod = 60.0 / kBpm;

/// What the tracker does with one beat of the music.
struct Call {
    std::uint32_t place = 0;    ///< the place in the bar it calls; 0 is a beat it never calls
    bool pressed = false;       ///< a DOWNBEAT pressed before it was called made it beat 1
    std::uint32_t declared = 0; ///< pressed after it was called: beat 1 from then on
};

/// One beat sent, or one bar said for a press (`place` 1 and `late`).
struct Sent {
    std::uint64_t bar = 0;
    std::uint32_t place = 0;
    bool downbeat = false;
    bool repeats = false;
    bool late = false;
    double moment = 0.0;
};

/// The output thread's rounds over what the tracker calls, 60 ms after each beat of the music.
struct Rig {
    explicit Rig(double leadSeconds) : lead(leadSeconds) {}

    void play(const std::vector<Call>& calls) {
        for (const Call& call : calls) {
            const double moment = 1.0 + static_cast<double>(beat++) * kPeriod;
            const double heardAt = moment + 0.060;
            rounds(heardAt);
            if (call.place == 0) {
                continue;
            }
            state.bpm = kBpm;
            state.calledBpm = kBpm;
            state.gridBpm = kBpm;
            state.locked = true;
            state.acquired = true;
            state.beatsPerBar = 4;
            state.beatInBar = call.place;
            ++state.beats;
            state.bars += call.place == 1 ? 1U : 0U;
            EngineBeat heard;
            heard.event.bpm = kBpm;
            heard.event.gridBpm = kBpm;
            heard.event.locked = true;
            heard.event.acquired = true;
            heard.event.confidence = 0.9;
            heard.event.beatsPerBar = 4;
            heard.event.beatInBar = call.place;
            heard.event.downbeat = call.place == 1;
            heard.event.snapped = call.pressed;
            heard.state = state;
            if (const auto fired = scheduler.heard(heard, moment, heardAt, 0.35)) {
                keep(*fired);
            }
            if (const auto bar = scheduler.takePressed()) {
                say(*bar);
            }
            if (call.declared != 0) {
                rounds(heardAt + 0.1);
                state.beatInBar = 1;
                ++state.bars;
                say(state.bars);
                scheduler.restate(state);
            }
        }
        rounds(1.0 + static_cast<double>(beat) * kPeriod - 0.5 * kPeriod);
    }

    void rounds(double until) {
        for (; now < until; now += 0.001) {
            while (const auto due = scheduler.due(now, lead, 0.35)) {
                keep(*due);
            }
        }
    }
    void keep(const ScheduledBeat& fired) {
        sent.push_back({fired.bars, fired.event.beatInBar, fired.event.downbeat, fired.repeatsPlace,
                        false, fired.moment});
    }
    void say(std::uint64_t trackerBar) {
        if (const auto bar = scheduler.declare(trackerBar)) {
            sent.push_back({*bar, 1, true, false, true, now});
        }
    }

    /// The bars said, in order.
    std::vector<std::uint64_t> bars() const {
        std::vector<std::uint64_t> out;
        for (const Sent& one : sent) {
            if (one.downbeat) {
                out.push_back(one.bar);
            }
        }
        return out;
    }
    /// "5.1 5.2 5.- 5.3": every beat sent, `-` one with no place, `*` a bar said late.
    std::string said() const {
        std::string out;
        for (const Sent& one : sent) {
            out += out.empty() ? "" : " ";
            out += std::to_string(one.bar) + "." +
                   (one.place == 0 ? std::string("-") : std::to_string(one.place)) +
                   (one.late ? "*" : "");
        }
        return out;
    }

    BeatScheduler scheduler;
    double lead;
    double now = 0.5;
    std::size_t beat = 0;
    takt4::tracking::TempoState state;
    std::vector<Sent> sent;
};

std::vector<Call> calls(const std::vector<std::uint32_t>& places) {
    std::vector<Call> out;
    for (const std::uint32_t place : places) {
        Call call;
        call.place = place;
        out.push_back(call);
    }
    return out;
}

/// No bar skipped or said twice, and no place of a bar sent twice — whatever the tracker did.
void checkCounts(const Rig& rig) {
    INFO(rig.said());
    const std::vector<std::uint64_t> bars = rig.bars();
    for (std::size_t i = 1; i < bars.size(); ++i) {
        CHECK(bars[i] == bars[i - 1] + 1);
    }
    std::map<std::pair<std::uint64_t, std::uint32_t>, int> times;
    std::uint64_t last = 0;
    for (const Sent& one : rig.sent) {
        CHECK(one.bar >= last); // never backwards
        last = one.bar;
        CHECK(one.repeats == (one.place == 0));
        if (one.place != 0) {
            CHECK(++times[std::pair{one.bar, one.place}] == 1);
        }
    }
}

} // namespace

TEST_CASE("a bar line the tracker moves skips no bar and sends no place twice, however early the "
          "beats are fired",
          "[output][scheduler][moved]") {
    // Fired on a prediction — the default, with any latency set — a beat is out before the tracker
    // says it was a downbeat. The rig was sent 1 2 2 3 4 with bars 5 5 6 6 6: beat 2 twice, and
    // bar 6 with no downbeat, no /bar and no /phrase.
    const double lead = GENERATE(-0.200, -0.100, 0.0, 0.200);
    const auto [name, places] = GENERATE(table<std::string, std::vector<std::uint32_t>>({
        {"a bar of one", {1, 2, 3, 4, 1, 1, 2, 3, 4, 1, 2, 3, 4, 1, 2}},
        {"a bar of two", {1, 2, 3, 4, 1, 2, 1, 2, 3, 4, 1, 2, 3, 4, 1, 2}},
        {"a bar of three", {1, 2, 3, 4, 1, 2, 3, 1, 2, 3, 4, 1, 2, 3, 4, 1, 2}},
        {"bars of one, twice", {1, 2, 3, 4, 1, 1, 1, 2, 3, 4, 1, 2, 3, 4, 1, 2}},
        {"a bar of two, then of three", {1, 2, 3, 4, 1, 2, 1, 2, 3, 1, 2, 3, 4, 1, 2, 3, 4, 1}},
        {"a bar of three, then of one", {1, 2, 3, 4, 1, 2, 3, 1, 1, 2, 3, 4, 1, 2, 3, 4, 1}},
        {"every other bar short", {1, 2, 3, 1, 2, 3, 4, 1, 2, 3, 1, 2, 3, 4, 1, 2, 1, 2, 3, 4}},
    }));
    INFO(name << ", fired " << lead * 1000.0 << " ms from the beat");
    Rig rig(lead);
    rig.play(calls(places));
    checkCounts(rig);
    // And the music's own beats, every one, none of them twice.
    for (std::size_t i = 1; i < rig.sent.size(); ++i) {
        CHECK(rig.sent[i].moment - rig.sent[i - 1].moment == Approx(kPeriod).margin(1e-6));
    }
    // Right again from the tracker's next downbeat.
    CHECK_FALSE(rig.sent.back().repeats);
}

TEST_CASE("the bar runs on to the tracker's next downbeat, place by place",
          "[output][scheduler][moved]") {
    Rig rig(0.0);
    SECTION("a bar of one") {
        rig.play(calls({3, 4, 1, 1, 2, 3, 4, 1, 2}));
        CHECK(rig.said() == "0.3 0.4 1.1 1.2 1.- 1.3 1.4 2.1 2.2");
    }
    SECTION("a bar of two") {
        rig.play(calls({3, 4, 1, 2, 1, 2, 3, 4, 1, 2}));
        CHECK(rig.said() == "0.3 0.4 1.1 1.2 1.3 1.- 1.- 1.4 2.1 2.2");
    }
    SECTION("a bar of two, fired as heard, is a bar of two") {
        Rig late(0.2);
        late.play(calls({3, 4, 1, 2, 1, 2, 3, 4, 1, 2}));
        CHECK(late.said() == "0.3 0.4 1.1 1.2 2.1 2.2 2.3 2.4 3.1 3.2");
    }
}

TEST_CASE("a downbeat that never came leaves the beats after it where the music has them",
          "[output][scheduler][moved]") {
    // Not a bar line moved: the tracker let beat 1 pass, and what it calls next is beat 2 of the
    // bar the music is in. Past what a prediction carries over, or with nothing predicted at all.
    BeatScheduler scheduler;
    std::vector<std::string> sent;
    const auto hear = [&](std::uint64_t n, std::uint32_t place, std::uint64_t bar, bool locked) {
        EngineBeat heard;
        heard.event.bpm = kBpm;
        heard.event.locked = locked;
        heard.event.beatsPerBar = 4;
        heard.event.beatInBar = place;
        heard.event.downbeat = place == 1;
        heard.state.bpm = kBpm;
        heard.state.gridBpm = kBpm;
        heard.state.locked = locked;
        heard.state.beatsPerBar = 4;
        heard.state.beatInBar = place;
        heard.state.beats = n;
        heard.state.bars = bar;
        const double moment = static_cast<double>(n) * kPeriod;
        const auto fired = scheduler.heard(heard, moment, moment + 0.06, 0.35);
        REQUIRE(fired.has_value());
        sent.push_back(std::to_string(fired->bars) + "." + std::to_string(fired->event.beatInBar));
    };
    const bool locked = GENERATE(false, true);
    hear(3, 3, 5, locked);
    hear(4, 4, 5, locked);
    hear(6, 2, 6, locked); // the fifth is let pass
    hear(7, 3, 6, locked);
    hear(8, 4, 6, locked);
    hear(9, 1, 7, locked);
    CHECK(sent == std::vector<std::string>{"5.3", "5.4", "6.2", "6.3", "6.4", "7.1"});
    CHECK(scheduler.barLag() == 0);
}

TEST_CASE("a beat heard long after the one predicted for it does not take its place again",
          "[output][scheduler][moved]") {
    // More than `kLockedGap` late it is a beat of its own, and it went out as beat 2 a quarter of
    // a second after beat 2.
    BeatScheduler scheduler;
    EngineBeat one;
    one.event.bpm = kBpm;
    one.event.locked = true;
    one.event.beatsPerBar = 4;
    one.event.beatInBar = 1;
    one.event.downbeat = true;
    one.state.bpm = kBpm;
    one.state.gridBpm = kBpm;
    one.state.locked = true;
    one.state.beatsPerBar = 4;
    one.state.beatInBar = 1;
    one.state.beats = 1;
    one.state.bars = 1;
    REQUIRE(scheduler.heard(one, 1.0, 1.06, 0.35).has_value());
    const auto two = scheduler.due(1.0 + kPeriod, 0.0, 0.35);
    REQUIRE(two.has_value());
    REQUIRE(two->event.beatInBar == 2);
    EngineBeat late = one;
    late.event.beatInBar = 2;
    late.event.downbeat = false;
    late.state.beatInBar = 2;
    late.state.beats = 2;
    const double heard = 1.0 + kPeriod + 0.65 * kPeriod;
    const auto again = scheduler.heard(late, heard, heard + 0.06, 0.35);
    REQUIRE(again.has_value());
    CHECK(again->repeatsPlace);
    CHECK(again->event.beatInBar == 0);
    const auto three = scheduler.due(heard + kPeriod, 0.0, 0.35);
    REQUIRE(three.has_value());
    CHECK(three->event.beatInBar == 3);
    CHECK_FALSE(three->repeatsPlace);
}

TEST_CASE("a deck looping two beats of a bar has them both sent, every time round",
          "[output][scheduler][moved]") {
    // Followed, the source says where the music is, and a loop is where it is: nothing is
    // predicted, and no bar line has moved.
    BeatScheduler scheduler;
    std::uint64_t n = 0;
    std::vector<std::uint32_t> sent;
    for (const std::uint32_t place : {1U, 2U, 3U, 2U, 3U, 2U, 3U, 4U, 1U}) {
        EngineBeat heard;
        heard.event.bpm = kBpm;
        heard.event.locked = true;
        heard.event.beatsPerBar = 4;
        heard.event.beatInBar = place;
        heard.event.downbeat = place == 1;
        heard.state.bpm = kBpm;
        heard.state.gridBpm = kBpm;
        heard.state.locked = true;
        heard.state.beatsPerBar = 4;
        heard.state.beatInBar = place;
        heard.state.beats = ++n;
        heard.state.bars = n < 9 ? 1 : 2;
        const double moment = static_cast<double>(n) * kPeriod;
        const auto fired = scheduler.heard(heard, moment, moment, 0.35);
        REQUIRE(fired.has_value());
        sent.push_back(fired->event.beatInBar);
    }
    CHECK(sent == std::vector<std::uint32_t>{1, 2, 3, 2, 3, 2, 3, 4, 1});
}

TEST_CASE("a DOWNBEAT press says its bar whichever side of the beat it falls",
          "[output][scheduler][moved]") {
    // The bar and downbeat rules of a late press fired; `/bar`, `/phrase` and `/downbeat` never
    // went, so a receiver had 6, 8. And pressed a moment *before* the tracker had called the beat
    // — with a beat heard 60 ms after it sounds, that is half the presses made on the beat — the
    // beat had gone out as beat 3 already, and nothing of the bar was said at all.
    const double lead = GENERATE(-0.200, -0.100, 0.0, 0.200);
    INFO("fired " << lead * 1000.0 << " ms from the beat");
    const std::uint32_t place = GENERATE(2U, 3U, 4U);
    INFO("on what the tracker had as beat " << place);
    std::vector<Call> played = calls({1, 2, 3, 4, 1, 2, 3, 4});
    played.resize(4 + place);
    SECTION("before it is called") {
        played.back().place = 1;
        played.back().pressed = true;
    }
    SECTION("after") {
        played.back().declared = 1;
    }
    for (const Call& next : calls({2, 3, 4, 1, 2, 3, 4, 1})) {
        played.push_back(next);
    }
    Rig rig(lead);
    rig.play(played);
    INFO(rig.said());
    const std::vector<std::uint64_t> bars = rig.bars();
    for (std::size_t i = 1; i < bars.size(); ++i) {
        CHECK(bars[i] == bars[i - 1] + 1);
    }
    REQUIRE(bars.size() == 5);
    // The bar pressed is bar 3, on its beat or a moment after it; and the ones after it start four
    // beats of the music apart from there, whatever had gone out ahead.
    std::vector<double> starts;
    for (const Sent& one : rig.sent) {
        if (one.downbeat && one.bar >= 3) {
            starts.push_back(one.moment);
        }
    }
    const double press = 1.0 + static_cast<double>(3 + place) * kPeriod;
    CHECK(starts[0] >= press - 1e-9);
    CHECK(starts[0] < press + 0.17);
    CHECK(starts[1] == Approx(press + 4.0 * kPeriod));
    CHECK(starts[2] == Approx(press + 8.0 * kPeriod));
    CHECK(rig.scheduler.barLag() == 0);
    // Counted from the press, no beat is one the bar has had: not even past those out ahead of it.
    CHECK(std::none_of(rig.sent.begin(), rig.sent.end(),
                       [](const Sent& one) { return one.repeats; }));
}

TEST_CASE("a bar a prediction said before the press is not said again",
          "[output][scheduler][moved]") {
    // A cue wanted 400 ms early: the next bar's downbeat is out before the press on beat 4.
    Rig rig(-0.400);
    std::vector<Call> played = calls({1, 2, 3, 4, 1, 2, 3, 4});
    played.back().declared = 1;
    rig.play(played);
    rig.play(calls({2, 3, 4, 1, 2, 3, 4, 1}));
    checkCounts(rig);
    CHECK(std::none_of(rig.sent.begin(), rig.sent.end(),
                       [](const Sent& one) { return one.late || one.repeats; }));
}

TEST_CASE("the bar a DOWNBEAT press starts reaches the wire: its number, its phrase, its downbeat",
          "[output][moved][bars]") {
    takt4::testing::LoopbackReceiver monitor;
    takt4::output::Transports::Config config;
    takt4::output::OutputTarget target;
    target.id = "o-monitor";
    target.name = "monitor";
    target.host = "127.0.0.1";
    target.port = monitor.port();
    target.sendsNamespace = true;
    config.outputs = {target};
    takt4::testing::FakeBeatSource source;
    takt4::output::OutputRunner runner(source, config);
    takt4::trigger::Rule::Config rule;
    rule.id = "every-bar";
    rule.trigger = takt4::trigger::Trigger::Bar;
    rule.address = "/rule";
    rule.outputs = {"o-monitor"};
    runner.post(takt4::output::OutputCommand::rules({rule}));
    runner.post(takt4::output::OutputCommand::phraseBars(4));
    runner.start();
    runner.setTracking(true);

    takt4::tracking::TempoState state;
    state.bpm = 120.0;
    state.confidence = 0.9;
    state.locked = true;
    state.acquired = true;
    state.beatsPerBar = 4;
    const auto beat = [&](std::uint32_t place) {
        ++state.beats;
        state.bars += place == 1 ? 1U : 0U;
        state.beatInBar = place;
        EngineBeat called;
        called.event.bpm = 120.0;
        called.event.confidence = 0.9;
        called.event.locked = true;
        called.event.acquired = true;
        called.event.beatsPerBar = 4;
        called.event.beatInBar = place;
        called.event.downbeat = place == 1;
        called.state = state;
        REQUIRE(source.push(called));
        REQUIRE(runner.sync());
    };
    /// What has come since the last look, of the addresses that say a bar.
    const auto heard = [&] {
        std::vector<std::string> out;
        const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(200);
        while (std::chrono::steady_clock::now() < until) {
            if (!monitor.ready(10)) {
                continue;
            }
            const std::string datagram = monitor.receive();
            const auto view = takt4::control::parseOsc(std::span<const std::byte>(
                reinterpret_cast<const std::byte*>(datagram.data()), datagram.size()));
            REQUIRE(view.has_value());
            const std::string address(view->address());
            const std::string name = address.rfind("/takt4/", 0) == 0 ? address.substr(7) : "";
            if (name == "bar" || name == "phrase") {
                out.push_back(name + " " +
                              std::to_string(static_cast<int>(view->number(0).value_or(0.0))));
            } else if (name == "downbeat" || name == "beat") {
                out.push_back(name);
            } else if (address == "/rule") {
                out.push_back("rule");
            }
        }
        return out;
    };

    for (const std::uint32_t place : {1U, 2U, 3U, 4U, 1U, 2U}) {
        beat(place);
    }
    (void)heard();
    // Pressed just after beat 2 of bar 2: that beat is bar 3's first.
    state.beatInBar = 1;
    ++state.bars;
    ++state.barsDeclared;
    state.declaredBar = state.bars;
    source.publish(state);
    REQUIRE(runner.sync());
    CHECK(heard() == std::vector<std::string>{"bar 3", "phrase 3", "downbeat", "rule"});
    // Once: the state stays as it is until the next beat, which is the bar's second.
    beat(2);
    CHECK(heard() == std::vector<std::string>{"beat"});
    beat(3);
    beat(4);
    (void)heard();
    beat(1);
    CHECK(heard() == std::vector<std::string>{"bar 4", "phrase 4", "beat", "downbeat", "rule"});

    SECTION("and not while takt4 is stopped") {
        runner.setTracking(false);
        REQUIRE(runner.sync());
        (void)heard();
        ++state.bars;
        ++state.barsDeclared;
        state.declaredBar = state.bars;
        source.publish(state);
        REQUIRE(runner.sync());
        CHECK(heard().empty());
    }
    runner.stop();
}
