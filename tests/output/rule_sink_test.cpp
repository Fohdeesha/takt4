#include "core/dmx/fixture.hpp"
#include "core/dmx/liberation.hpp"
#include "core/output/midi_clock.hpp"
#include "core/output/rule_sink.hpp"
#include "core/output/transports.hpp"
#include "core/trigger/rule.hpp"

#include "support/loopback_receiver.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using Catch::Matchers::ContainsSubstring;
using takt4::output::RuleSink;
using takt4::output::Transports;
using takt4::testing::LoopbackReceiver;
using takt4::trigger::Message;
using takt4::trigger::Value;

namespace {

Transports::Config withTarget(std::uint16_t port) {
    Transports::Config config;
    config.outputs = takt4::output::oscOutputs({{"127.0.0.1", port}});
    return config;
}

Message oscTo(std::string address, Value argument) {
    Message message;
    message.kind = Message::Kind::Osc;
    message.address = std::move(address);
    message.argument = argument;
    return message;
}

} // namespace

TEST_CASE("a rule's message reaches a socket that really receives", "[output][trigger]") {
    // The whole point of the adapter: `trigger` builds messages and has no business owning
    // a socket, `Transports` sends the generic namespace and has no business knowing what a
    // rule is, and this is the one file that knows both. That a rule's address is *built*
    // correctly is tests/trigger's business; that it goes out is this one's.
    LoopbackReceiver receiver;
    Transports transports(withTarget(receiver.port()));
    RuleSink sink(transports);

    // Resolume's clip trigger, with its templated segments already filled in.
    sink.send(oscTo("/composition/layers/2/clips/5/connect", Value::ofInt(1)));
    const std::string datagram = receiver.receive();
    REQUIRE_FALSE(datagram.empty());
    CHECK_THAT(datagram, ContainsSubstring("/composition/layers/2/clips/5/connect"));
    CHECK(sink.delivered() == 1);
    CHECK(sink.undeliverable() == 0);

    SECTION("the OSC prefix is not applied to it") {
        // It names this app inside the generic namespace. A rule's address belongs to
        // whatever is listening, and prefixing it would send Resolume's own address to
        // somewhere Resolume is not.
        CHECK_THAT(datagram, !ContainsSubstring(transports.oscPrefix()));
    }

    SECTION("the argument goes out as the type the generator produced") {
        // OSC is typed: a host expecting a float and given an int ignores the message
        // rather than guessing, so an operator who chose a float generator gets a float.
        sink.send(oscTo("/f", Value::ofFloat(0.25f)));
        CHECK_THAT(receiver.receive(), ContainsSubstring(",f"));
        sink.send(oscTo("/i", Value::ofInt(3)));
        CHECK_THAT(receiver.receive(), ContainsSubstring(",i"));
        sink.send(oscTo("/s", Value::ofText("intro")));
        const std::string text = receiver.receive();
        CHECK_THAT(text, ContainsSubstring(",s"));
        CHECK_THAT(text, ContainsSubstring("intro"));
        // A bool is carried as an int by OSC and by MIDI alike.
        sink.send(oscTo("/b", Value::ofBool(true)));
        CHECK_THAT(receiver.receive(), ContainsSubstring(",i"));
    }

    SECTION("an address that takes no argument sends none") {
        Message bare = oscTo("/composition/tempocontroller/resync", Value{});
        bare.hasArgument = false;
        sink.send(bare);
        const std::string only = receiver.receive();
        CHECK_THAT(only, ContainsSubstring("/composition/tempocontroller/resync"));
        // ",", padded to four bytes, and nothing after it.
        CHECK(only.size() == 40);
    }
}

TEST_CASE("a rule with nowhere to send is counted, not silent", "[output][trigger]") {
    // A rule firing into an app with no OSC target and no MIDI port sends nothing, and has
    // to say so: otherwise it looks exactly like a rule that never fired, and an operator
    // staring at a card reading "0 fires" has no way to tell them apart.
    Transports transports{Transports::Config{}};
    RuleSink sink(transports);
    REQUIRE(transports.osc().targetCount() == 0);
    REQUIRE(transports.midiPort() == nullptr);

    sink.send(oscTo("/anything", Value::ofInt(1)));
    Message note;
    note.kind = Message::Kind::MidiNote;
    sink.send(note);

    CHECK(sink.delivered() == 0);
    CHECK(sink.undeliverable() == 2);
}

TEST_CASE("a released note puts a real note off on the wire, not a note on of zero",
          "[output][trigger][midi]") {
    // Liberation, a laser controller, holds its clip until 0x80
    // arrives. This file used to assert the opposite in a comment — "a note with velocity
    // zero is a note-off on every device made since 1983" — and the rig never released.
    CHECK(takt4::output::midiStatusFor(Message::Kind::MidiNote, 1) == 0x90);
    CHECK(takt4::output::midiStatusFor(Message::Kind::MidiNoteOff, 1) == 0x80);
    CHECK(takt4::output::midiStatusFor(Message::Kind::MidiCc, 1) == 0xB0);
    CHECK(takt4::output::midiStatusFor(Message::Kind::MidiProgramChange, 1) == 0xC0);
    CHECK(takt4::output::midiStatusFor(Message::Kind::MidiPitchBend, 1) == 0xE0);

    // The channel is the low nibble, counted from one by people and from zero on the wire.
    CHECK(takt4::output::midiStatusFor(Message::Kind::MidiNoteOff, 3) == 0x82);
    CHECK(takt4::output::midiStatusFor(Message::Kind::MidiNoteOff, 16) == 0x8F);
    // Out of range is clamped rather than wrapped into another channel's status.
    CHECK(takt4::output::midiStatusFor(Message::Kind::MidiNoteOff, 0) == 0x80);
    CHECK(takt4::output::midiStatusFor(Message::Kind::MidiNoteOff, 99) == 0x8F);

    // Program change is two bytes; there is nowhere to put a value.
    CHECK(takt4::output::midiLengthFor(Message::Kind::MidiProgramChange) == 2);
    CHECK(takt4::output::midiLengthFor(Message::Kind::MidiNote) == 3);
    CHECK(takt4::output::midiLengthFor(Message::Kind::MidiPitchBend) == 3);
}

TEST_CASE("a note rule's follow-up is a note off, carrying the same note and channel",
          "[trigger][midi]") {
    // A rule's press-then-release, which is what turns a clip off. The follow-up must name the
    // same note on the same channel or it releases something else.
    takt4::trigger::Rule::Config config;
    config.id = "lasers";
    config.sendKind = Message::Kind::MidiNote;
    config.channel = 3;
    config.followUps.push_back(takt4::trigger::FollowUp{});
    takt4::trigger::Rule rule(config);

    Message fired;
    fired.kind = Message::Kind::MidiNote;
    fired.channel = 3;
    fired.number = 96;
    fired.value = 127;

    std::vector<std::pair<std::size_t, Message>> owed;
    rule.followUpsFor(takt4::trigger::Context{}, fired, owed);
    REQUIRE(owed.size() == 1);
    const Message& follow = owed[0].second;
    CHECK(follow.kind == Message::Kind::MidiNoteOff);
    CHECK(follow.number == 96);
    CHECK(follow.channel == 3);
    CHECK(follow.value == 0);
    // ...and that really is a note off on the cable, which is the half a kind alone does not
    // say. Channel 3 is wire channel 2, so 0x80 | 0x02.
    CHECK(takt4::output::midiStatusFor(follow.kind, follow.channel) == 0x82);
}

namespace {

/// A MIDI device that keeps every message it is sent, as bytes, under its own name.
struct Cable {
    std::vector<std::pair<std::string, std::vector<unsigned char>>> heard;
};

class CablePort final : public takt4::output::MidiPort {
public:
    CablePort(std::string name, std::shared_ptr<Cable> cable)
        : name_(std::move(name)), cable_(std::move(cable)) {}
    std::string open(std::string_view spec) override { return std::string(spec); }
    void close() noexcept override {}
    void send(std::span<const unsigned char> message) override {
        cable_->heard.emplace_back(name_, std::vector<unsigned char>(message.begin(), message.end()));
    }

private:
    std::string name_;
    std::shared_ptr<Cable> cable_;
};

takt4::output::OutputTarget midiOutput(const std::string& name, double delay = 0.0) {
    takt4::output::OutputTarget target;
    target.id = "o-" + name;
    target.name = name;
    target.kind = takt4::output::OutputTarget::Kind::Midi;
    target.device = name;
    target.delaySeconds = delay;
    return target;
}

Transports::Config midiRig(const std::vector<takt4::output::OutputTarget>& outputs,
                           const std::shared_ptr<Cable>& cable) {
    Transports::Config config;
    config.outputs = outputs;
    config.openMidi = [cable](const std::string& name) {
        return std::make_unique<takt4::output::MidiOutput>(name,
                                                           std::make_unique<CablePort>(name, cable));
    };
    return config;
}

Message midi(Message::Kind kind, int number, int value, std::uint64_t outputs = ~std::uint64_t{0}) {
    Message message;
    message.kind = kind;
    message.channel = 5;
    message.number = number;
    message.value = value;
    message.outputs = outputs;
    return message;
}

} // namespace

TEST_CASE("pitch bend and program change go on the wire as MIDI spells them", "[output][trigger][midi]") {
    // The bytes themselves, which nothing read. Pitch bend is fourteen bits sent low seven
    // first; program change is two bytes and no third.
    const auto cable = std::make_shared<Cable>();
    Transports transports(midiRig({midiOutput("desk")}, cable));
    RuleSink sink(transports);

    sink.send(midi(Message::Kind::MidiPitchBend, 0, 0x1234)); // 4660: low 0x34, high 0x24
    sink.send(midi(Message::Kind::MidiPitchBend, 0, 8192));   // centre
    sink.send(midi(Message::Kind::MidiPitchBend, 0, 20000));  // past the top: the top
    sink.send(midi(Message::Kind::MidiPitchBend, 0, -5));     // below the bottom: the bottom
    sink.send(midi(Message::Kind::MidiProgramChange, 42, 99));
    REQUIRE(cable->heard.size() == 5);
    using Bytes = std::vector<unsigned char>;
    CHECK(cable->heard[0].second == Bytes{0xE4, 0x34, 0x24});
    CHECK(cable->heard[1].second == Bytes{0xE4, 0x00, 0x40});
    CHECK(cable->heard[2].second == Bytes{0xE4, 0x7F, 0x7F});
    CHECK(cable->heard[3].second == Bytes{0xE4, 0x00, 0x00});
    CHECK(cable->heard[4].second == Bytes{0xC4, 42});
    CHECK(sink.delivered() == 5);
}

TEST_CASE("held MIDI follows its output through an edit of the outputs, and goes with it",
          "[output][trigger][midi]") {
    // A note held for an output's delay carries the output's place in the list, and the list can
    // change before it goes — a row added above, one removed. `remap` moves each held message to
    // where its output now is, and drops one whose output is gone, rather than sending it to
    // whatever took its place.
    const auto cable = std::make_shared<Cable>();
    Transports transports(midiRig(
        {midiOutput("a", 0.5), midiOutput("b", 0.5), midiOutput("c", 0.5)}, cable));
    RuleSink sink(transports);
    sink.setNow(10.0);
    // A different note to each, so where each one lands shows.
    for (int i = 0; i < 3; ++i) {
        Message note = midi(Message::Kind::MidiNote, 60 + i, 100, std::uint64_t{1} << i);
        note.moment = 10.0;
        sink.send(note);
    }
    REQUIRE(sink.queued() == 3);
    REQUIRE(cable->heard.empty());

    // "a" removed, and the other two the other way round.
    transports.setOutputs({midiOutput("c", 0.5), midiOutput("b", 0.5)});
    sink.remap({-1, 1, 0}, {});
    CHECK(sink.queued() == 2);
    sink.releaseDue(10.6);
    CHECK(sink.queued() == 0);
    std::vector<std::pair<std::string, int>> landed;
    for (const auto& [device, bytes] : cable->heard) {
        landed.emplace_back(device, bytes.at(1));
    }
    std::sort(landed.begin(), landed.end());
    CHECK(landed == std::vector<std::pair<std::string, int>>{{"b", 61}, {"c", 62}});
}

TEST_CASE("a held lighting effect follows its fixture through a re-patch", "[output][trigger][dmx]") {
    // The same for lighting: an effect waiting for its moment names fixtures by their place in
    // the patch; remove the one before it and it has to start on the fixture it was meant for,
    // which now sits one place up.
    Transports::Config config;
    takt4::dmx::Fixture first = takt4::dmx::fixtureFromMode("first", 1, 0, 1);
    first.id = "first";
    takt4::dmx::Fixture second = takt4::dmx::fixtureFromMode("second", 1, 0, 4);
    second.id = "second";
    config.patch = {first, second};
    Transports transports(config);
    RuleSink sink(transports);
    sink.setNow(10.0);
    Message red;
    red.kind = Message::Kind::Dmx;
    red.fixtures = 0b10; // the second
    red.payload.kind = takt4::dmx::EffectKind::Color;
    red.payload.color = takt4::dmx::Color{255, 0, 0};
    red.moment = 10.5;
    sink.send(red);
    REQUIRE(sink.queued() == 1);

    transports.setPatch({second});
    sink.remap({}, {-1, 0});
    sink.releaseDue(10.6);
    CHECK(sink.queued() == 0);
    // "second" starts at channel 4 and is now the patch's first fixture.
    const auto levels = transports.dmx().levels(0);
    REQUIRE(levels.size() >= 6);
    CHECK(levels[3] == 255);
    CHECK(sink.delivered() == 1);
}

TEST_CASE("held messages stop at the cap, the newest dropped and counted", "[output][trigger][midi]") {
    // A second of delay on a rule firing every 32nd note at 215 BPM is 115 held messages; past
    // `kMaxQueued` something upstream is wrong, and the newest are dropped with a count rather
    // than a queue growing on the thread that runs the MIDI clock. What was kept goes out, in the
    // order it came.
    const auto cable = std::make_shared<Cable>();
    Transports transports(midiRig({midiOutput("desk", 1.0)}, cable));
    RuleSink sink(transports);
    sink.setNow(0.0);
    const std::size_t sent = RuleSink::kMaxQueued + 88;
    for (std::size_t i = 0; i < sent; ++i) {
        Message cc = midi(Message::Kind::MidiCc, static_cast<int>(i % 128), static_cast<int>(i / 128));
        sink.send(cc);
    }
    CHECK(sink.queued() == RuleSink::kMaxQueued);
    CHECK(sink.dropped() == 88);
    sink.releaseDue(1.0);
    REQUIRE(cable->heard.size() == RuleSink::kMaxQueued);
    for (std::size_t i = 0; i < cable->heard.size(); ++i) {
        INFO("message " << i);
        CHECK(cable->heard[i].second.at(1) == i % 128);
        CHECK(cable->heard[i].second.at(2) == i / 128);
    }

    SECTION("and the lighting's queue has the same cap") {
        Transports::Config config;
        takt4::dmx::Fixture par = takt4::dmx::fixtureFromMode("par", 1, 0, 1);
        par.id = "par";
        config.patch = {par};
        Transports lit(config);
        RuleSink lighting(lit);
        lighting.setNow(0.0);
        for (std::size_t i = 0; i < sent; ++i) {
            Message red;
            red.kind = Message::Kind::Dmx;
            red.fixtures = 0b1;
            red.payload.kind = takt4::dmx::EffectKind::Color;
            red.payload.color = takt4::dmx::Color{static_cast<std::uint8_t>(i % 256), 0, 0};
            red.moment = 1.0;
            lighting.send(red);
        }
        CHECK(lighting.queued() == RuleSink::kMaxQueued);
        CHECK(lighting.dropped() == 88);
    }
}

TEST_CASE("a full queue refuses a press before a release, and says what it refused",
          "[output][trigger][midi][release]") {
    // A Note Off or a clip taken off that a full queue drops is a
    // note or a beam left on, where a press dropped is a cue missed: so a release has as much
    // room again past the cap, and one refused even so is said to be (`send` false), so that what
    // it was letting go of stays held for the next PANIC, Stop or silence.
    const auto cable = std::make_shared<Cable>();
    Transports transports(midiRig({midiOutput("desk", 1.0)}, cable));
    RuleSink sink(transports);
    sink.setNow(0.0);
    for (std::size_t i = 0; i < RuleSink::kMaxQueued; ++i) {
        REQUIRE(sink.send(midi(Message::Kind::MidiNote, 60, 100)));
    }
    CHECK_FALSE(sink.send(midi(Message::Kind::MidiNote, 61, 100))); // a press: refused
    CHECK_FALSE(sink.send(midi(Message::Kind::MidiCc, 7, 0)));      // a controller holds nothing
    CHECK(sink.send(midi(Message::Kind::MidiNoteOff, 60, 0)));      // a release: room for it
    CHECK(sink.send(midi(Message::Kind::MidiNote, 60, 0)));         // velocity zero is one too
    for (std::size_t i = 2; i < RuleSink::kMaxQueued; ++i) {
        REQUIRE(sink.send(midi(Message::Kind::MidiNoteOff, 60, 0)));
    }
    CHECK(sink.queued() == 2 * RuleSink::kMaxQueued);
    CHECK_FALSE(sink.send(midi(Message::Kind::MidiNoteOff, 60, 0))); // and then even a release
    CHECK(sink.dropped() == 3);
    // What was taken goes out in the order it came: every press before every release.
    sink.releaseDue(1.0);
    REQUIRE(cable->heard.size() == 2 * RuleSink::kMaxQueued);
    using Bytes = std::vector<unsigned char>;
    CHECK(cable->heard.front().second == Bytes{0x94, 60, 100});
    CHECK(cable->heard[RuleSink::kMaxQueued].second == Bytes{0x84, 60, 0});
    CHECK(cable->heard.back().second == Bytes{0x84, 60, 0});

    SECTION("and the lighting's: a clip refused at the cap, a clip taken off at twice it") {
        Transports::Config config;
        config.patch = {takt4::dmx::liberation::zone("laser", 0, 1)};
        config.patch[0].id = "laser";
        Transports lit(config);
        RuleSink lighting(lit);
        lighting.setNow(0.0);
        const auto clip = [](std::uint16_t which) {
            Message message;
            message.kind = Message::Kind::Dmx;
            message.fixtures = 0b1;
            message.payload.kind = takt4::dmx::EffectKind::Clip;
            message.payload.clip = which;
            message.payload.level = 255;
            message.moment = 1.0;
            return message;
        };
        for (std::size_t i = 0; i < RuleSink::kMaxQueued; ++i) {
            REQUIRE(lighting.send(clip(5)));
        }
        CHECK_FALSE(lighting.send(clip(5)));
        for (std::size_t i = 0; i < RuleSink::kMaxQueued; ++i) {
            REQUIRE(lighting.send(clip(0)));
        }
        CHECK_FALSE(lighting.send(clip(0)));
        CHECK(lighting.queued() == 2 * RuleSink::kMaxQueued);
    }
}

TEST_CASE("letting go of the rig drops what would put a hold on, and keeps the releases",
          "[output][trigger][release]") {
    // Everything still waiting out the latency when the input goes
    // quiet: the note ons and the laser clips go unsent, since nothing would take them off after;
    // the note offs, the clip taken off, a controller and a lamp's cue still go at their time.
    const auto cable = std::make_shared<Cable>();
    Transports::Config config = midiRig({midiOutput("desk", 0.0)}, cable);
    config.patch = {takt4::dmx::liberation::zone("laser", 0, 1),
                    takt4::dmx::fixtureFromMode("lamp", 0, 0, 100)};
    config.patch[0].id = "laser";
    config.patch[1].id = "lamp";
    Transports transports(config);
    transports.setLatencySeconds(0.150);
    RuleSink sink(transports);
    sink.setNow(10.0);
    const auto at = [](Message message) {
        message.moment = 10.0;
        return message;
    };
    REQUIRE(sink.send(at(midi(Message::Kind::MidiNote, 60, 100))));
    REQUIRE(sink.send(at(midi(Message::Kind::MidiNoteOff, 62, 0))));
    REQUIRE(sink.send(at(midi(Message::Kind::MidiNote, 63, 0))));
    REQUIRE(sink.send(at(midi(Message::Kind::MidiCc, 7, 127))));
    Message arm;
    arm.kind = Message::Kind::Dmx;
    arm.fixtures = 0b01;
    arm.payload.kind = takt4::dmx::EffectKind::Clip;
    arm.payload.clip = 5;
    arm.payload.level = 255;
    REQUIRE(sink.send(at(arm)));
    Message lamp;
    lamp.kind = Message::Kind::Dmx;
    lamp.fixtures = 0b10;
    lamp.payload.kind = takt4::dmx::EffectKind::Level;
    lamp.payload.role = takt4::dmx::Role::Dimmer;
    lamp.payload.level = 180;
    REQUIRE(sink.send(at(lamp)));
    REQUIRE(sink.queued() == 6);
    REQUIRE(cable->heard.empty());

    sink.dropQueuedHolds();
    CHECK(sink.queued() == 4);
    sink.releaseDue(10.2);
    using Bytes = std::vector<unsigned char>;
    std::vector<Bytes> heard;
    for (const auto& entry : cable->heard) {
        heard.push_back(entry.second);
    }
    CHECK(heard == std::vector<Bytes>{{0x84, 62, 0}, {0x94, 63, 0}, {0xB4, 7, 127}});
    const auto levels = transports.dmx().levels(0);
    REQUIRE(levels.size() >= 100);
    CHECK(levels[0] == 0);    // the zone never armed
    CHECK(levels[99] == 180); // and the lamp's cue started
}

TEST_CASE("STOP drops every press still waiting out the latency and sends every release",
          "[output][trigger][release]") {
    // A STOP within the latency after a beat sent that beat's presses — a Note On, a controller
    // pushed to 127, a clip — at once, with the releases: rules firing after the button that says
    // nothing fires. A press is what a rule fires, or a follow-up that is a gesture of its own; a
    // release is the follow-up that lets go of it, whatever it is spelled as.
    const auto cable = std::make_shared<Cable>();
    LoopbackReceiver receiver;
    Transports::Config config = midiRig({midiOutput("desk", 0.0)}, cable);
    config.outputs.push_back(takt4::output::oscOutputs({{"127.0.0.1", receiver.port()}}).front());
    config.outputs.back().sendsNamespace = false;
    config.outputs.back().delaySeconds = 0.200; // the rig's offset reaches OSC a round later
    Transports transports(config);
    transports.setLatencySeconds(0.200);
    RuleSink sink(transports);
    sink.setNow(10.0);
    const auto at = [](Message message, bool followUp, bool gesture = false) {
        message.moment = 10.0;
        message.followUp = followUp;
        message.gesture = gesture;
        return message;
    };
    REQUIRE(sink.send(at(midi(Message::Kind::MidiNote, 60, 100, 0b01), false)));    // a press
    REQUIRE(sink.send(at(midi(Message::Kind::MidiCc, 7, 127, 0b01), false)));       // a press
    REQUIRE(sink.send(at(midi(Message::Kind::MidiNoteOff, 59, 0, 0b01), true)));    // a release
    REQUIRE(sink.send(at(midi(Message::Kind::MidiCc, 8, 0, 0b01), true)));          // a release
    REQUIRE(sink.send(at(midi(Message::Kind::MidiNote, 61, 90, 0b01), true, true))); // a gesture
    Message press = oscTo("/composition/layers/1/clips/3/connect", Value::ofInt(1));
    press.outputs = 0b10;
    Message release = oscTo("/composition/layers/1/clips/2/connect", Value::ofInt(0));
    release.outputs = 0b10;
    REQUIRE(sink.send(at(press, false)));
    REQUIRE(sink.send(at(release, true)));
    REQUIRE(sink.queued() == 5);
    REQUIRE(transports.osc().pending() == 2);
    REQUIRE(cable->heard.empty());

    sink.dropQueuedPresses();
    transports.osc().dropPresses();
    sink.flushQueued();
    transports.osc().flushAll();

    using Bytes = std::vector<unsigned char>;
    std::vector<Bytes> heard;
    for (const auto& entry : cable->heard) {
        heard.push_back(entry.second);
    }
    CHECK(heard == std::vector<Bytes>{{0x84, 59, 0}, {0xB4, 8, 0}});
    REQUIRE(receiver.ready(500));
    CHECK_THAT(receiver.receive(), ContainsSubstring("/clips/2/connect"));
    CHECK(!receiver.ready(100)); // and nothing else: the clip's press never left
}

namespace {

/// A port whose device can go: every send throws once it has, as RtMidi's does.
class GoingPort final : public takt4::output::MidiPort {
public:
    explicit GoingPort(std::shared_ptr<bool> gone) : gone_(std::move(gone)) {}
    std::string open(std::string_view spec) override { return std::string(spec); }
    void close() noexcept override {}
    void send(std::span<const unsigned char>) override {
        if (*gone_) {
            throw std::runtime_error("the device has gone");
        }
    }

private:
    std::shared_ptr<bool> gone_;
};

} // namespace

TEST_CASE("a release to a MIDI device that has gone keeps its hold", "[output][trigger][midi]") {
    // A Note Off sent while the device was unplugged was counted as taken, so the note it was for
    // was forgotten: a clip or a laser note on the far side, on again once the device was back,
    // had nothing left that knew to release it — PANIC included.
    auto gone = std::make_shared<bool>(false);
    Transports::Config config;
    config.outputs = {midiOutput("desk")};
    config.openMidi = [gone](const std::string& name) {
        return std::make_unique<takt4::output::MidiOutput>(name, std::make_unique<GoingPort>(gone));
    };
    Transports transports(config);
    RuleSink sink(transports);
    sink.setNow(1.0);
    CHECK(sink.send(midi(Message::Kind::MidiNoteOff, 60, 0))); // there: taken
    *gone = true;
    for (int i = 0; i < 3; ++i) {
        (void)sink.send(midi(Message::Kind::MidiCc, 7, 1)); // three failures: lost
    }
    REQUIRE(transports.midiTarget(0)->lost());
    CHECK_FALSE(sink.send(midi(Message::Kind::MidiNoteOff, 60, 0)));
    CHECK_FALSE(sink.send(midi(Message::Kind::MidiNote, 60, 0))); // a velocity-0 one too
    CHECK(sink.send(midi(Message::Kind::MidiNote, 61, 100)));     // a press holds nothing yet
}

TEST_CASE("a delay or a latency that is not a number is refused where it is set", "[output]") {
    // Every path from the window and the settings refuses one first. Clamped, not-a-number stays
    // what it is, and a message held to a moment that is not one is held for ever.
    LoopbackReceiver receiver;
    Transports transports(withTarget(receiver.port()));
    const std::string id = transports.outputs().front().id;
    REQUIRE(transports.setOutputDelay(id, 0.2));
    transports.setLatencySeconds(0.1);
    for (const double bad : {std::numeric_limits<double>::quiet_NaN(),
                             std::numeric_limits<double>::infinity()}) {
        CHECK_FALSE(transports.setOutputDelay(id, bad));
        transports.setLatencySeconds(bad);
    }
    CHECK(transports.outputs().front().delaySeconds == 0.2);
    CHECK(transports.latencySeconds() == 0.1);
}

TEST_CASE("an OSC message that cannot be encoded is undeliverable, not sent", "[output][trigger]") {
    // A text argument with a NUL in it was written whole, and a receiver read up to the NUL; one
    // too long for a datagram became an empty packet. Both were counted as delivered, and the
    // fired log said they had gone.
    LoopbackReceiver receiver;
    Transports transports(withTarget(receiver.port()));
    RuleSink sink(transports);
    const Message withNul = oscTo("/text", Value::ofText(std::string_view("ab\0cd", 5)));
    const Message tooLong = oscTo("/" + std::string(400, 'x'), Value::ofInt(1));
    for (const Message& message : {withNul, tooLong}) {
        INFO(message.address);
        const std::uint64_t delivered = sink.delivered();
        const std::uint64_t undeliverable = sink.undeliverable();
        CHECK_FALSE(sink.send(message));
        CHECK(sink.delivered() == delivered);
        CHECK(sink.undeliverable() == undeliverable + 1);
    }
    CHECK_FALSE(receiver.ready(100));
    // And one that can be is sent as ever.
    CHECK(sink.send(oscTo("/text", Value::ofText("fine"))));
    CHECK(receiver.ready(500));
}

TEST_CASE("a CC follow-up stays a CC, because a controller has no off message", "[trigger][midi]") {
    takt4::trigger::Rule::Config config;
    config.id = "dimmer";
    config.sendKind = Message::Kind::MidiCc;
    config.followUps.push_back(takt4::trigger::FollowUp{});
    takt4::trigger::Rule rule(config);

    Message fired;
    fired.kind = Message::Kind::MidiCc;
    fired.number = 21;
    fired.value = 127;

    std::vector<std::pair<std::size_t, Message>> owed;
    rule.followUpsFor(takt4::trigger::Context{}, fired, owed);
    REQUIRE(owed.size() == 1);
    CHECK(owed[0].second.kind == Message::Kind::MidiCc);
    CHECK(owed[0].second.value == 0);
}
