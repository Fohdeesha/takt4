// What a rule owes a little later: the release of a fire held for the rule's wait, which comes due
// with the next press, and a tempo that changed when it could not be sent.

#include "core/output/rule_sink.hpp"
#include "core/output/transports.hpp"
#include "core/trigger/trigger_engine.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <cstdint>
#include <functional>
#include <memory>
#include <random>
#include <span>
#include <string>
#include <utility>
#include <vector>

using Catch::Approx;
using takt4::trigger::Context;
using takt4::trigger::GeneratorKind;
using takt4::trigger::Message;
using takt4::trigger::Rule;
using takt4::trigger::Trigger;
using takt4::trigger::TriggerEngine;
using takt4::trigger::Value;

namespace {

class Recorder final : public takt4::trigger::Sink {
public:
    bool send(const Message& message) override {
        sent.push_back(message);
        return true;
    }
    std::vector<Message> sent;
};

/// Every beat, then wait half a beat, a note, and let go of it one beat later — at the moment of
/// the next press.
Rule::Config waitingNote() {
    Rule::Config rule;
    rule.id = "wait";
    rule.trigger = Trigger::Beat;
    rule.sendKind = Message::Kind::MidiNote;
    rule.number.kind = GeneratorKind::Fixed;
    rule.number.fixed = Value::ofInt(60);
    rule.value.kind = GeneratorKind::Fixed;
    rule.value.fixed = Value::ofInt(100);
    rule.delayOn = true;
    rule.delayUnit = takt4::trigger::DelayUnit::Beats;
    rule.delayBeats = 0.5;
    takt4::trigger::FollowUp off;
    off.unit = takt4::trigger::DelayUnit::Beats;
    off.delayBeats = 1.0;
    rule.followUps.push_back(off);
    return rule;
}

bool isOn(const Message& message) {
    return message.kind == Message::Kind::MidiNote && message.value > 0;
}

/// Beats at 125 BPM, each up to `uneven` seconds early or late, played through `engine` in rounds
/// of a millisecond, the tempo shown `shown` times the real one.
void play(TriggerEngine& engine, int beats, double uneven, double shown,
          const std::function<void(double)>& round = {}) {
    const double period = 60.0 / 125.0;
    std::mt19937 random(11);
    std::vector<double> at;
    for (int i = 0; i < beats; ++i) {
        const double off = (static_cast<double>(random()) / 4294967296.0 * 2.0 - 1.0) * uneven;
        at.push_back(1.0 + i * period + off);
    }
    std::size_t next = 0;
    for (double now = 0.9; now < at.back() + 0.1; now += 0.001) {
        if (round) {
            round(now);
        }
        Context context;
        context.bpm = 125.0 * shown;
        context.beatSeconds = period / shown;
        context.confidence = 0.9;
        context.locked = true;
        context.meter = 4;
        context.now = now;
        if (next < at.size() && at[next] <= now) {
            context.beats = next + 1;
            context.beatInBar = static_cast<std::uint32_t>(next % 4) + 1;
            context.bars = next / 4 + 1;
            context.moment = at[next];
            engine.sendFollowUpsAbout(at[next] + 0.010, context.beats, at[next]);
            engine.onBeat(context);
            context.moment.reset();
            ++next;
        }
        engine.advance(context);
    }
}

} // namespace

TEST_CASE("a rule that waits lets go of its last note before it strikes the next",
          "[trigger][engine][owed]") {
    // Both came due at the same moment, half a beat after a beat, and which went first was a matter
    // of a few milliseconds: with beats 3 ms uneven, half the presses were cut by the release of
    // the press before them. A laser clip went dark for the beat it had just been given.
    const double uneven = GENERATE(0.0, 0.003, 0.004);
    const double shown = GENERATE(1.0, 0.997, 1.003);
    INFO("beats " << uneven * 1000.0 << " ms uneven, the tempo shown " << shown
                  << " of the music's");
    Recorder sink;
    TriggerEngine engine(sink);
    engine.setRules({waitingNote()});
    play(engine, 40, uneven, shown);
    REQUIRE(sink.sent.size() > 70);
    for (std::size_t i = 0; i < sink.sent.size(); ++i) {
        INFO("message " << i << " of " << sink.sent.size());
        CHECK(isOn(sink.sent[i]) == (i % 2 == 0));
    }
}

TEST_CASE("a rule that waits longer than its note lasts lets go of it when it said",
          "[trigger][engine][owed]") {
    // Nothing is brought forward that is not the last press's own, due with the next.
    Rule::Config rule = waitingNote();
    rule.followUps.front().delayBeats = 0.25;
    Recorder sink;
    TriggerEngine engine(sink);
    engine.setRules({rule});
    play(engine, 8, 0.0, 1.0);
    const double period = 60.0 / 125.0;
    REQUIRE(sink.sent.size() >= 14);
    for (std::size_t i = 0; i + 1 < sink.sent.size(); i += 2) {
        CHECK(isOn(sink.sent[i]));
        CHECK_FALSE(isOn(sink.sent[i + 1]));
        CHECK(sink.sent[i + 1].moment - sink.sent[i].moment == Approx(0.25 * period).margin(1e-6));
    }
}

namespace {

class OrderPort final : public takt4::output::MidiPort {
public:
    explicit OrderPort(std::shared_ptr<std::string> wire) : wire_(std::move(wire)) {}
    std::string open(std::string_view spec) override { return std::string(spec); }
    void close() noexcept override {}
    void send(std::span<const unsigned char> message) override {
        *wire_ += (message[0] & 0xF0) == 0x90 && message[2] > 0 ? '1' : '0';
    }

private:
    std::shared_ptr<std::string> wire_;
};

} // namespace

TEST_CASE("the last note's release goes ahead of the next through an output's delay too",
          "[trigger][output][owed]") {
    // The release was handed over first and about a moment a hair later, so a delayed output held
    // it until after the press.
    const double delay = GENERATE(0.0, 0.05, 0.3);
    INFO("the output's delay " << delay);
    auto wire = std::make_shared<std::string>();
    takt4::output::Transports::Config config;
    takt4::output::OutputTarget desk;
    desk.name = "desk";
    desk.kind = takt4::output::OutputTarget::Kind::Midi;
    desk.device = "Desk";
    desk.delaySeconds = delay;
    config.outputs = {desk};
    config.openMidi = [wire](const std::string& name) {
        return std::make_unique<takt4::output::MidiOutput>(name, std::make_unique<OrderPort>(wire));
    };
    takt4::output::Transports transports(config);
    takt4::output::RuleSink sink(transports);
    TriggerEngine engine(sink);
    engine.setRules({waitingNote()});
    play(engine, 40, 0.004, 0.997, [&](double now) {
        sink.setNow(now);
        sink.releaseDue(now);
    });
    REQUIRE(wire->size() > 60);
    for (std::size_t i = 0; i < wire->size(); ++i) {
        INFO("message " << i << " of " << *wire);
        CHECK((*wire)[i] == (i % 2 == 0 ? '1' : '0'));
    }
}

TEST_CASE("a tempo that changed when it could not be sent is sent when it can",
          "[trigger][engine][owed]") {
    // The change was the new baseline as soon as it was seen. A DJ riding 126 to 130 under a
    // cooldown left the host at whatever was sent last, for good.
    Rule::Config rule;
    rule.id = "tempo";
    rule.trigger = Trigger::TempoChange;
    rule.address = "/tempo";
    rule.value.kind = GeneratorKind::Live;
    rule.value.source = takt4::trigger::LiveSource::Bpm;
    Recorder sink;
    TriggerEngine engine(sink);
    Context context;
    context.bpm = 126.0;
    context.confidence = 0.9;
    context.locked = true;
    context.meter = 4;
    const auto at = [&](double now, double bpm) {
        context.now = now;
        context.bpm = bpm;
        engine.advance(context);
    };
    const auto last = [&] {
        return sink.sent.empty() ? 0.0 : static_cast<double>(sink.sent.back().argument.asFloat());
    };

    SECTION("inside the cooldown") {
        rule.cooldownSeconds = 1.0;
        engine.setRules({rule});
        at(0.0, 126.0);
        for (int i = 0; i <= 400; ++i) { // four seconds of riding the pitch
            at(1.0 + i * 0.01, 126.0 + 4.0 * i / 400.0);
        }
        for (int i = 0; i < 200; ++i) {
            at(5.0 + i * 0.01, 130.0);
        }
        CHECK(last() == Approx(130.0).epsilon(0.005));
        CHECK(sink.sent.size() <= 6); // and still no more than one a second
        const std::size_t sent = sink.sent.size();
        for (int i = 0; i < 300; ++i) {
            at(7.0 + i * 0.01, 130.0);
        }
        CHECK(sink.sent.size() == sent); // once
    }
    SECTION("during PANIC") {
        engine.setRules({rule});
        at(0.0, 126.0);
        engine.panic(context);
        at(1.0, 130.0);
        CHECK(sink.sent.empty());
        engine.release();
        at(2.0, 130.0);
        at(2.1, 130.0);
        CHECK(sink.sent.size() == 1);
        CHECK(last() == Approx(130.0));
    }
    SECTION("while muted, one muted fire a change") {
        engine.setRules({rule});
        int muted = 0;
        engine.setFireObserver([&](std::string_view, const Message&, bool, std::span<const Value>,
                                   bool wasMuted, bool) { muted += wasMuted ? 1 : 0; });
        at(0.0, 126.0);
        engine.find("tempo")->setMuted(true);
        for (int i = 0; i < 50; ++i) {
            at(1.0 + i * 0.001, 130.0);
        }
        CHECK(muted == 1);
        CHECK(sink.sent.empty());
        engine.find("tempo")->setMuted(false);
        at(2.0, 130.0);
        at(2.1, 130.0);
        CHECK(sink.sent.size() == 1);
        CHECK(last() == Approx(130.0));
    }
    SECTION("while muted, and back again before it was unmuted: nothing to say") {
        engine.setRules({rule});
        at(0.0, 126.0);
        engine.find("tempo")->setMuted(true);
        at(1.0, 130.0);
        at(1.5, 126.0);
        engine.find("tempo")->setMuted(false);
        at(2.0, 126.0);
        CHECK(sink.sent.empty());
    }
    SECTION("a lock that lands below the confidence asked for") {
        rule.conditionsOn = true;
        rule.conditions.minConfidence = 0.8;
        engine.setRules({rule});
        context.acquired = false;
        at(0.0, 90.0);
        context.acquired = true;
        context.confidence = 0.5;
        at(1.0, 128.0);
        CHECK(sink.sent.empty());
        context.confidence = 0.9;
        at(2.0, 128.0);
        CHECK(sink.sent.size() == 1);
        CHECK(last() == Approx(128.0));
    }
    SECTION("but a chance that did not come up is not drawn again for the same change") {
        rule.conditionsOn = true;
        rule.conditions.probability = 0.5;
        engine.setRules({rule});
        at(0.0, 126.0);
        // Two hundred changes, each there for fifty rounds: half of them, not every one.
        double now = 1.0;
        for (int change = 0; change < 200; ++change) {
            for (int i = 0; i < 50; ++i) {
                at(now, change % 2 == 0 ? 130.0 : 126.0);
                now += 0.001;
            }
        }
        CHECK(sink.sent.size() > 60);
        CHECK(sink.sent.size() < 140);
    }
    SECTION("nor is one that happened while the rule was switched off") {
        engine.setRules({rule});
        at(0.0, 126.0);
        engine.find("tempo")->setEnabled(false);
        at(1.0, 130.0);
        engine.find("tempo")->setEnabled(true);
        at(2.0, 130.0);
        CHECK(sink.sent.empty());
    }
}
