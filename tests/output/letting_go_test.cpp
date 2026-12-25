// Everything that lets go of the rig, or of one light of it, through the runner: a patch edited, a
// rule tested while it is off, a rule given another channel, STOP and START, PANIC, a crash, an
// input reopened. What each leaves lit is the question, so the levels are read and not the calls.

#include "core/dmx/fixture.hpp"
#include "core/dmx/liberation.hpp"
#include "core/engine/beat_source.hpp"
#include "core/output/midi_ports.hpp"
#include "core/output/output_runner.hpp"
#include "core/output/output_target.hpp"
#include "core/output/transports.hpp"
#include "core/trigger/rule.hpp"

#include "support/fake_beat_source.hpp"
#include "support/loopback_receiver.hpp"
#include "support/osc_messages.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using takt4::dmx::EffectKind;
using takt4::dmx::Fixture;
using takt4::dmx::Role;
using takt4::output::OutputCommand;
using takt4::output::OutputRunner;
using takt4::output::OutputTarget;
using takt4::output::Transports;
using takt4::testing::FakeBeatSource;
using takt4::testing::LoopbackReceiver;
using takt4::trigger::Rule;

namespace {

using Bytes = std::vector<std::vector<unsigned char>>;

class RecordingPort final : public takt4::output::MidiPort {
public:
    explicit RecordingPort(std::shared_ptr<Bytes> sent) : sent_(std::move(sent)) {}
    std::string open(std::string_view spec) override { return std::string(spec); }
    void close() noexcept override {}
    void send(std::span<const unsigned char> message) override {
        sent_->emplace_back(message.begin(), message.end());
    }

private:
    std::shared_ptr<Bytes> sent_;
};

Fixture made(std::string id, std::size_t mode, std::uint16_t address, std::string group = {}) {
    Fixture fixture = takt4::dmx::fixtureFromMode(id, mode, 0, address);
    fixture.id = std::move(id);
    fixture.group = std::move(group);
    return fixture;
}

Fixture zone(std::string id, std::uint16_t address, std::string group = {}) {
    Fixture fixture = takt4::dmx::liberation::zone(id, 0, address);
    fixture.id = std::move(id);
    fixture.group = std::move(group);
    return fixture;
}

/// A laser with a shutter and a pattern wheel and nothing else: closed below 8, open from there.
/// `parkedOpen` is how such a fixture was imported before its shutter was known for what it is.
Fixture shutterLaser(std::string id, std::uint16_t address, bool parkedOpen) {
    Fixture fixture;
    fixture.name = id;
    fixture.id = std::move(id);
    fixture.address = address;
    fixture.channels = {Role::Gobo, Role::Strobe};
    fixture.parked = {0, static_cast<std::uint8_t>(parkedOpen ? 200 : 3)};
    fixture.closed = {0, 3};
    return fixture;
}

/// A manual lighting rule on `who`: a level on `role` at once.
Rule::Config lighting(std::string id, std::vector<std::string> who, Role role, int level) {
    Rule::Config rule;
    rule.id = std::move(id);
    rule.trigger = takt4::trigger::Trigger::Manual;
    rule.sendKind = takt4::trigger::Message::Kind::Dmx;
    rule.dmx.effect = EffectKind::Level;
    rule.dmx.role = role;
    rule.dmx.fixtures = std::move(who);
    rule.dmx.level = takt4::trigger::fixedNumber(level);
    rule.dmx.unit = takt4::trigger::DelayUnit::Milliseconds;
    rule.dmx.durationSeconds = 0.0;
    return rule;
}

Rule::Config onGroup(Rule::Config rule, std::string group) {
    rule.dmx.fixtures = {std::move(group)}; // a group by its label, a fixture by its id
    return rule;
}

Rule::Config clipOn(std::string id, std::vector<std::string> who) {
    Rule::Config rule = lighting(std::move(id), std::move(who), Role::Dimmer, 255);
    rule.dmx.effect = EffectKind::Clip;
    rule.dmx.clip.kind = takt4::trigger::GeneratorKind::Fixed;
    rule.dmx.clip.fixed = takt4::trigger::Value::ofInt(takt4::dmx::liberation::indexOf({4, 2}));
    return rule;
}

int at(const OutputRunner& runner, int channel) {
    return runner.inspect([channel](const auto&, const Transports& transports, const auto&) {
        const auto levels = transports.dmx().levels(0);
        return levels.empty() ? -1 : int{levels[static_cast<std::size_t>(channel) - 1]};
    });
}

/// Waits up to `seconds` for channel `channel` to be at `level`.
bool comesTo(const OutputRunner& runner, int channel, int level, double seconds) {
    const auto until = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
    while (at(runner, channel) != level) {
        if (std::chrono::steady_clock::now() > until) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{2});
    }
    return true;
}

void rest(double seconds) {
    std::this_thread::sleep_for(std::chrono::duration<double>(seconds));
}

/// How long a light handed back takes, and a little over.
constexpr double kHandedBack = takt4::dmx::DmxEngine::kReleaseSeconds + 0.5;

/// A beat as a tracker locked at 120 calls it: `inBar` of a bar of four, `bars` begun so far.
takt4::engine::EngineBeat lockedBeat(std::uint32_t inBar, std::uint64_t beats, std::uint64_t bars) {
    takt4::engine::EngineBeat called;
    called.event.bpm = 120.0;
    called.event.confidence = 0.9;
    called.event.locked = true;
    called.event.acquired = true;
    called.event.beatsPerBar = 4;
    called.event.beatInBar = inBar;
    called.event.downbeat = inBar == 1;
    called.state.bpm = 120.0;
    called.state.confidence = 0.9;
    called.state.locked = true;
    called.state.acquired = true;
    called.state.beatsPerBar = 4;
    called.state.beatInBar = inBar;
    called.state.beats = beats;
    called.state.bars = bars;
    return called;
}

/// The 512 levels of an ArtDmx packet, or nothing for any other datagram.
std::vector<int> artDmx(const std::string& datagram) {
    if (datagram.size() != 18 + 512 || datagram.compare(0, 8, std::string("Art-Net\0", 8)) != 0) {
        return {};
    }
    std::vector<int> levels;
    for (std::size_t i = 18; i < datagram.size(); ++i) {
        levels.push_back(static_cast<std::uint8_t>(datagram[i]));
    }
    return levels;
}

} // namespace

TEST_CASE("a fixture taken out of a rule's group in the patch lets go of that rule's look",
          "[output][dmx][release]") {
    // The rule stopped reaching it and nothing else was ever going to move it: a lamp at the rule's
    // last level, a laser on its last clip until STOP. Re-aiming the rule itself always let go.
    Transports::Config config;
    config.patch = {zone("z1", 1, "lasers"), zone("z2", 33, "lasers"), made("a", 0, 100, "front"),
                    made("b", 0, 101, "front")};
    FakeBeatSource source;
    OutputRunner runner(source, config);
    runner.start();
    runner.post(OutputCommand::rules({onGroup(clipOn("clip", {}), "lasers"),
                                      onGroup(lighting("lamp", {}, Role::Dimmer, 180), "front")}));
    runner.post(OutputCommand::manual());
    REQUIRE(runner.sync());
    REQUIRE(comesTo(runner, 1, 255, 1.0));
    REQUIRE(at(runner, 33) == 255);
    REQUIRE(at(runner, 100) == 180);
    REQUIRE(at(runner, 101) == 180);
    REQUIRE(runner.holds().zones == 2);

    std::vector<Fixture> patch = config.patch;
    SECTION("its group changed") {
        patch[1].group = "side";
        patch[3].group.clear();
    }
    SECTION("its group changed as another fixture goes in above it") {
        patch[1].group = "side";
        patch[3].group = "back";
        patch.insert(patch.begin(), made("new", 0, 200, "front"));
    }
    runner.post(OutputCommand::patch(patch));
    REQUIRE(runner.sync());
    CHECK(comesTo(runner, 33, 0, 0.5)); // a laser at once, not over the lamps' half second
    CHECK(comesTo(runner, 101, 0, kHandedBack));
    // And what the rules still reach is left as it was.
    CHECK(at(runner, 1) == 255);
    CHECK(at(runner, 100) == 180);
    CHECK(runner.holds().zones == 1);
    runner.stop();
}

TEST_CASE("a patch edit that leaves a rule's aim alone leaves its look", "[output][dmx][release]") {
    Transports::Config config;
    config.patch = {zone("z1", 1, "lasers"), made("a", 0, 100, "front")};
    FakeBeatSource source;
    OutputRunner runner(source, config);
    runner.start();
    runner.post(OutputCommand::rules({onGroup(clipOn("clip", {}), "lasers"),
                                      onGroup(lighting("lamp", {}, Role::Dimmer, 180), "front")}));
    runner.post(OutputCommand::manual());
    REQUIRE(runner.sync());
    REQUIRE(comesTo(runner, 100, 180, 1.0));
    std::vector<Fixture> patch = config.patch;
    patch[0].name = "renamed";
    patch.insert(patch.begin(), made("new", 0, 200, "front"));
    runner.post(OutputCommand::patch(patch));
    REQUIRE(runner.sync());
    rest(kHandedBack);
    CHECK(at(runner, 1) == 255);
    CHECK(at(runner, 100) == 180);
    CHECK(runner.holds().zones == 1);
    runner.stop();
}

TEST_CASE("a TEST on a rule that is not sending gives its lights back", "[output][dmx][release]") {
    // Nothing fires such a rule again, so nothing ever moved what its TEST lit: deleting the rule
    // did not, and with takt4 stopped there is no STOP to press.
    Transports::Config config;
    config.patch = {made("a", 0, 1), made("par", 1, 10)}; // a dimmer, and an RGB par with none
    FakeBeatSource source;
    OutputRunner runner(source, config);
    runner.start();
    Rule::Config full = lighting("full", {"a"}, Role::Dimmer, 255);
    const double left = 3.0; // as a channel's TEST

    SECTION("switched off: after its three seconds") {
        full.enabled = false;
        runner.setTracking(true);
        runner.post(OutputCommand::rules({full}));
        runner.post(OutputCommand::testRule("full"));
        REQUIRE(runner.sync());
        REQUIRE(comesTo(runner, 1, 255, 0.5));
        rest(left - 0.6);
        CHECK(at(runner, 1) == 255);
        CHECK(comesTo(runner, 1, 0, 0.6 + kHandedBack));
    }
    SECTION("switched off, with a release of its own to play first") {
        full.enabled = false;
        takt4::trigger::FollowUp half;
        half.value = takt4::trigger::Value::ofInt(128);
        half.unit = takt4::trigger::DelayUnit::Milliseconds;
        half.delaySeconds = 1.0;
        full.followUps.push_back(half);
        runner.post(OutputCommand::rules({full}));
        runner.post(OutputCommand::testRule("full"));
        REQUIRE(runner.sync());
        CHECK(comesTo(runner, 1, 128, 1.5));
        rest(left - 0.6); // counted from the last of it
        CHECK(at(runner, 1) == 128);
        CHECK(comesTo(runner, 1, 0, 0.6 + kHandedBack));
    }
    SECTION("deleted, muted or switched off again before then: at once") {
        full.enabled = false;
        runner.post(OutputCommand::rules({full}));
        runner.post(OutputCommand::testRule("full"));
        REQUIRE(runner.sync());
        REQUIRE(comesTo(runner, 1, 255, 0.5));
        const int how = GENERATE(0, 1, 2);
        if (how == 0) {
            runner.post(OutputCommand::rules({}));
        } else if (how == 1) {
            runner.post(OutputCommand::ruleEnabled("full", false));
        } else {
            runner.post(OutputCommand::ruleMuted("all", true));
        }
        CHECK(comesTo(runner, 1, 0, kHandedBack));
    }
    SECTION("enabled, before takt4 has been started once") {
        // Not stopped either, which was taken for listening: its lights were left for a rule that
        // fires nothing yet.
        runner.post(OutputCommand::rules({full}));
        runner.post(OutputCommand::testRule("full"));
        REQUIRE(runner.sync());
        REQUIRE(comesTo(runner, 1, 255, 0.5));
        CHECK(comesTo(runner, 1, 0, left + kHandedBack));
    }
    SECTION("enabled, with takt4 stopped") {
        runner.setTracking(false);
        runner.post(OutputCommand::rules({full}));
        runner.post(OutputCommand::testRule("full"));
        REQUIRE(runner.sync());
        REQUIRE(comesTo(runner, 1, 255, 0.5));
        SECTION("after its three seconds") {
            CHECK(comesTo(runner, 1, 0, left + kHandedBack));
        }
        SECTION("or as takt4 starts") {
            runner.setTracking(true);
            CHECK(comesTo(runner, 1, 0, kHandedBack));
        }
        SECTION("or at PANIC, which holds the rules' look and not this") {
            runner.panic(true);
            CHECK(comesTo(runner, 1, 0, 0.2));
        }
    }
    SECTION("switched on while it is up: its own again") {
        full.enabled = false;
        runner.setTracking(true);
        runner.post(OutputCommand::rules({full}));
        runner.post(OutputCommand::testRule("full"));
        runner.post(OutputCommand::ruleEnabled("full", true));
        REQUIRE(runner.sync());
        rest(left + kHandedBack);
        CHECK(at(runner, 1) == 255);
    }
    SECTION("a muted flash on the dimmer of a par another rule has coloured") {
        // The flash rests at dark, so the colour under it was gone until STOP.
        Rule::Config red = lighting("red", {"par"}, Role::Red, 255);
        Rule::Config flash = lighting("flash", {"par"}, Role::Dimmer, 255);
        flash.dmx.effect = EffectKind::Flash;
        flash.dmx.durationSeconds = 0.2;
        flash.trigger = takt4::trigger::Trigger::Bar; // so MANUAL is the red rule's alone
        runner.setTracking(true);
        runner.post(OutputCommand::rules({red, flash}));
        runner.post(OutputCommand::ruleMuted("flash", true));
        runner.post(OutputCommand::manual());
        REQUIRE(runner.sync());
        REQUIRE(comesTo(runner, 10, 255, 0.5));
        runner.post(OutputCommand::testRule("flash"));
        REQUIRE(comesTo(runner, 10, 0, 1.0));
        CHECK(comesTo(runner, 10, 255, left + kHandedBack));
        CHECK(at(runner, 11) == 0);
    }
    runner.stop();
}

TEST_CASE("a rule set to drive something else lets go of what it drove", "[output][dmx][release]") {
    // The channel it had was still its own, so nothing gave it back, and STOP leaves a strobe, a
    // wheel or a head where it is.
    Transports::Config config;
    config.patch = {made("head", 6, 1)}; // 16-bit head: dimmer 6, strobe 7 parked open, red 8
    FakeBeatSource source;
    OutputRunner runner(source, config);
    runner.start();
    runner.setTracking(true);
    Rule::Config rule = lighting("rule", {"head"}, Role::Strobe, 90);
    runner.post(OutputCommand::rules({rule}));
    runner.post(OutputCommand::manual());
    REQUIRE(runner.sync());
    REQUIRE(comesTo(runner, 7, 90, 0.5));

    SECTION("its channel") {
        rule.dmx.role = Role::Dimmer;
        runner.post(OutputCommand::rules({rule}));
        CHECK(comesTo(runner, 7, 255, kHandedBack));
    }
    SECTION("its effect") {
        rule.dmx.effect = EffectKind::Color;
        runner.post(OutputCommand::rules({rule}));
        CHECK(comesTo(runner, 7, 255, kHandedBack));
    }
    SECTION("its level alone: the same channel is still its own") {
        rule.dmx.level = takt4::trigger::fixedNumber(120);
        rule.dmx.curve = takt4::dmx::Curve::Linear;
        runner.post(OutputCommand::rules({rule}));
        REQUIRE(runner.sync());
        rest(kHandedBack);
        CHECK(at(runner, 7) == 90);
    }
    SECTION("a channel its effect does not read") {
        rule.dmx.effect = EffectKind::Color;
        runner.post(OutputCommand::rules({rule}));
        runner.post(OutputCommand::manual());
        REQUIRE(comesTo(runner, 11, 255, kHandedBack)); // white, on the head's white LED
        rule.dmx.role = Role::Gobo;
        runner.post(OutputCommand::rules({rule}));
        REQUIRE(runner.sync());
        rest(kHandedBack);
        CHECK(at(runner, 11) == 255);
    }
    runner.stop();
}

TEST_CASE("START puts back what is parked after a STOP", "[output][dmx][release]") {
    // A par parked white, so that a rule on the dimmer alone lights it, came back from a STOP with
    // no colour, and that rule lit nothing until takt4 was opened again.
    Transports::Config config;
    config.patch = {made("par", 3, 1)}; // dimmer + RGB
    config.patch[0].parked = {0, 255, 255, 255};
    FakeBeatSource source;
    OutputRunner runner(source, config);
    runner.start();
    runner.setTracking(true);
    runner.post(OutputCommand::rules({lighting("full", {"par"}, Role::Dimmer, 255)}));
    runner.post(OutputCommand::manual());
    REQUIRE(runner.sync());
    REQUIRE(comesTo(runner, 1, 255, 0.5));
    runner.setTracking(false);
    REQUIRE(runner.sync());
    CHECK(at(runner, 1) == 0);
    CHECK(at(runner, 2) == 0);
    SECTION("and a TEST while stopped is in the colour the lamp is parked in") {
        // On the dimmer over no colour at all, it lit nothing.
        runner.post(OutputCommand::testRule("full"));
        REQUIRE(comesTo(runner, 1, 255, 0.5));
        CHECK(at(runner, 2) == 255);
        CHECK(comesTo(runner, 1, 0, 3.0 + kHandedBack)); // and dark again after it
    }
    runner.setTracking(true);
    REQUIRE(runner.sync());
    CHECK(at(runner, 1) == 0);
    CHECK(at(runner, 2) == 255);
    runner.post(OutputCommand::manual());
    CHECK(comesTo(runner, 1, 255, 0.5));
    CHECK(at(runner, 2) == 255);
    runner.stop();
}

TEST_CASE("a laser with a shutter and no dimmer is shut by STOP, PANIC and a blackout",
          "[output][dmx][release]") {
    // Parked open like any other shutter, its beam was on from the moment it was patched, and none
    // of the three turned it off.
    Transports::Config config;
    const bool parkedOpen = GENERATE(false, true);
    INFO((parkedOpen ? "parked open" : "parked shut"));
    config.patch = {shutterLaser("laser", 1, parkedOpen), made("head", 6, 20)};
    const int parked = parkedOpen ? 200 : 3;
    FakeBeatSource source;
    OutputRunner runner(source, config);
    runner.start();
    runner.setTracking(true);
    Rule::Config open = lighting("open", {"laser"}, Role::Strobe, 220);
    Rule::Config out = lighting("out", {"laser", "head"}, Role::Dimmer, 0);
    out.trigger = takt4::trigger::Trigger::Bar;
    out.dmx.effect = EffectKind::Blackout;
    runner.post(OutputCommand::rules({open, out}));
    REQUIRE(runner.sync());
    CHECK(at(runner, 2) == parked);
    runner.post(OutputCommand::manual());
    REQUIRE(comesTo(runner, 2, 220, 0.5));

    SECTION("STOP, until START parks it") {
        runner.setTracking(false);
        REQUIRE(runner.sync());
        CHECK(at(runner, 2) == 3);
        SECTION("PANIC let go of while stopped leaves it shut") {
            runner.panic(true);
            runner.panic(false);
            REQUIRE(runner.sync());
            CHECK(at(runner, 2) == 3);
        }
        runner.setTracking(true);
        REQUIRE(runner.sync());
        CHECK(at(runner, 2) == parked);
    }
    SECTION("PANIC, until it is let go of") {
        runner.panic(true);
        REQUIRE(runner.sync());
        CHECK(at(runner, 2) == 3);
        runner.panic(false);
        REQUIRE(runner.sync());
        CHECK(at(runner, 2) == parked);
    }
    SECTION("PANIC, whatever parks the rig meanwhile") {
        // START puts every lamp back where it is parked, and so does the PC waking up; a fixture
        // edited is parked again. None of them is RELEASE.
        runner.panic(true);
        SECTION("START") {
            runner.setTracking(false);
            runner.setTracking(true);
        }
        SECTION("START, never having stopped") {
            runner.setTracking(true);
        }
        SECTION("the laser edited") {
            std::vector<Fixture> patch = config.patch;
            patch[0].parked = {5, static_cast<std::uint8_t>(parked)};
            patch[0].address = 9;
            runner.post(OutputCommand::patch(patch));
            REQUIRE(runner.sync());
            CHECK(at(runner, 10) == 3);
            runner.post(OutputCommand::patch(config.patch));
        }
        REQUIRE(runner.sync());
        CHECK(at(runner, 2) == 3);
        runner.panic(false);
        REQUIRE(runner.sync());
        CHECK(at(runner, 2) == parked);
    }
    SECTION("a rule, and it is not letting go of PANIC that opens it") {
        Rule::Config shut = lighting("shut", {"laser"}, Role::Strobe, 3);
        shut.trigger = takt4::trigger::Trigger::Bar; // so MANUAL is the opening rule's alone
        runner.post(OutputCommand::rules({open, out, shut}));
        runner.post(OutputCommand::testRule("shut"));
        REQUIRE(comesTo(runner, 2, 3, 0.5));
        runner.panic(true);
        SECTION("pressed once") {}
        SECTION("pressed twice") {
            runner.panic(true);
        }
        runner.panic(false);
        REQUIRE(runner.sync());
        CHECK(at(runner, 2) == 3);
        // And one that PANIC did shut is opened, though it was pressed again meanwhile.
        runner.post(OutputCommand::manual());
        REQUIRE(comesTo(runner, 2, 220, 0.5));
        runner.panic(true);
        runner.panic(true);
        runner.panic(false);
        REQUIRE(runner.sync());
        CHECK(at(runner, 2) == parked);
    }
    SECTION("a blackout, until its rule is muted") {
        runner.post(OutputCommand::testRule("out"));
        CHECK(comesTo(runner, 2, 3, 0.5));
        runner.post(OutputCommand::ruleMuted("out", true));
        CHECK(comesTo(runner, 2, parked, kHandedBack));
    }
    // A shutter with a dimmer beside it is left open by all three, or the next rule lights nothing.
    CHECK(at(runner, 26) == 255);
    runner.stop();
}

TEST_CASE("a laser a rule had shut before PANIC is still that rule's after it",
          "[output][dmx][release]") {
    // PANIC made it nobody's: muting the rule, which gives a laser back to where it is parked, then
    // did nothing, and it stayed dark until STOP and START.
    Transports::Config config;
    config.patch = {shutterLaser("laser", 1, true)}; // parked open at 200, shut at 3
    FakeBeatSource source;
    OutputRunner runner(source, config);
    runner.start();
    runner.setTracking(true);
    // The level a rule shuts it with need not be the one the fixture's file gives.
    const int level = GENERATE(3, 0);
    INFO("shut with " << level);
    runner.post(OutputCommand::rules({lighting("shut", {"laser"}, Role::Strobe, level)}));
    runner.post(OutputCommand::manual());
    REQUIRE(runner.sync());
    REQUIRE(comesTo(runner, 2, level, 0.5));
    runner.panic(true);
    REQUIRE(runner.sync());
    CHECK(at(runner, 2) == 3);
    SECTION("PANIC let go of, and then the rule muted") {
        SECTION("pressed once") {}
        SECTION("pressed twice") {
            runner.panic(true);
        }
        SECTION("and takt4 started again meanwhile") {
            runner.setTracking(true); // as the PC waking up does
        }
        runner.panic(false);
        REQUIRE(runner.sync());
        CHECK(at(runner, 2) == 3);
        rest(0.05);
        CHECK(at(runner, 2) == 3);
        runner.post(OutputCommand::ruleMuted("shut", true));
        CHECK(comesTo(runner, 2, 200, kHandedBack));
    }
    SECTION("the rule muted under PANIC, which it does not open, and letting go of it does") {
        runner.post(OutputCommand::ruleMuted("shut", true));
        REQUIRE(runner.sync());
        rest(kHandedBack);
        CHECK(at(runner, 2) == 3);
        runner.panic(false);
        REQUIRE(runner.sync());
        CHECK(at(runner, 2) == 200);
    }
    SECTION("STOP and START, which are a new run") {
        runner.setTracking(false);
        runner.setTracking(true);
        REQUIRE(runner.sync());
        CHECK(at(runner, 2) == 3);
        runner.panic(false);
        REQUIRE(runner.sync());
        CHECK(at(runner, 2) == 200);
    }
    runner.stop();
}

TEST_CASE("nothing edited or tested while takt4 is stopped is left lit", "[output][dmx][release]") {
    // STOP puts the lights out, and out they stay until START: a lamp parked lit came on when its
    // address was typed again, and stayed on once a TEST of it was over.
    Transports::Config config;
    // An RGB par parked red, a par with a dimmer parked up in white, and a laser parked open; a
    // lamp that is a dimmer and nothing else, and a head, both parked up.
    config.patch = {made("bare", 1, 1), made("par", 3, 10), shutterLaser("laser", 20, true),
                    made("flood", 0, 40), made("head", 6, 50)}; // its dimmer 55, its red 57
    config.patch[0].parked = {200, 0, 0};
    config.patch[1].parked = {255, 255, 255, 255};
    config.patch[3].parked = {240};
    config.patch[4].parked[5] = 230;
    config.patch[4].parked[7] = 99;
    FakeBeatSource source;
    OutputRunner runner(source, config);
    runner.start();
    runner.setTracking(true);
    Rule::Config red = lighting("red", {"par"}, Role::Dimmer, 0);
    red.dmx.effect = EffectKind::Color;
    red.dmx.color.kind = takt4::trigger::GeneratorKind::Fixed;
    red.dmx.color.fixed = takt4::trigger::Value::ofText("#ff0000");
    Rule::Config half = lighting("half", {"bare"}, Role::Dimmer, 128);
    Rule::Config open = lighting("open", {"laser"}, Role::Strobe, 220);
    // At a group with a lamp in it that has no colour, and a head another rule had pointed.
    Rule::Config all = red;
    all.id = "all";
    all.dmx.fixtures = {"flood", "head"};
    Rule::Config gobo = lighting("gobo", {"head"}, Role::Gobo, 40);
    Rule::Config dim = lighting("dim", {"par"}, Role::Dimmer, 180);
    // On the par with no dimmer: a colour, a flash that rests dark, and a long strobe.
    Rule::Config green = red;
    green.id = "green";
    green.dmx.fixtures = {"bare"};
    green.dmx.color.fixed = takt4::trigger::Value::ofText("#00ff00");
    Rule::Config flash = lighting("flash", {"bare"}, Role::Dimmer, 255);
    flash.dmx.effect = EffectKind::Flash;
    flash.dmx.durationSeconds = 0.2;
    Rule::Config strobe = flash;
    strobe.id = "strobe";
    strobe.dmx.effect = EffectKind::Strobe;
    strobe.dmx.cycles = 40.0;
    strobe.dmx.durationSeconds = 4.0;
    Rule::Config slow = lighting("slow", {"flood"}, Role::Dimmer, 200);
    slow.dmx.durationSeconds = 2.0;
    for (Rule::Config* const rule :
         {&red, &half, &open, &all, &dim, &green, &flash, &strobe, &slow}) {
        rule->trigger = takt4::trigger::Trigger::Bar;
    }
    runner.post(
        OutputCommand::rules({red, half, open, all, gobo, dim, green, flash, strobe, slow}));
    runner.post(OutputCommand::manual()); // the gobo, which STOP leaves where it is, the rule's
    REQUIRE(runner.sync());
    REQUIRE(at(runner, 1) == 200);
    REQUIRE(at(runner, 10) == 255);
    REQUIRE(at(runner, 21) == 200);
    runner.setTracking(false);
    REQUIRE(runner.sync());
    const auto dark = [&](std::uint16_t bare, std::uint16_t par, std::uint16_t laser) {
        return at(runner, bare) == 0 && at(runner, par) == 0 && at(runner, laser + 1) == 3 &&
               at(runner, 40) == 0 && at(runner, 55) == 0;
    };
    REQUIRE(dark(1, 10, 20));
    const double tested = 3.0 + kHandedBack;

    SECTION("edited") {
        std::vector<Fixture> patch = config.patch;
        SECTION("where they are parked") {
            patch[0].parked = {0, 90, 0};
            patch[1].parked = {200, 255, 255, 255};
            patch[2].parked = {7, 190};
            runner.post(OutputCommand::patch(patch));
            REQUIRE(runner.sync());
            CHECK(dark(1, 10, 20));
            CHECK(at(runner, 2) == 0);
            CHECK(at(runner, 20) == 7); // the pattern wheel lights nothing
        }
        SECTION("where they are") {
            patch[0].address = 101;
            patch[1].address = 110;
            patch[2].address = 120;
            runner.post(OutputCommand::patch(patch));
            REQUIRE(runner.sync());
            CHECK(dark(101, 110, 120));
        }
        runner.setTracking(true);
        REQUIRE(runner.sync());
        CHECK(at(runner, patch[0].address + (patch[0].parked[1] != 0 ? 1 : 0)) != 0);
        CHECK(at(runner, patch[1].address) == patch[1].parked[0]);
        CHECK(at(runner, patch[2].address + 1) == patch[2].parked[1]);
    }
    SECTION("a colour tested on a lamp whose dimmer is parked up is seen, and then dark") {
        runner.post(OutputCommand::testRule("red"));
        REQUIRE(comesTo(runner, 10, 255, 0.5));
        CHECK(comesTo(runner, 12, 0, 0.5));
        CHECK(at(runner, 11) == 255);
        CHECK(comesTo(runner, 10, 0, tested));
        rest(0.05);
        CHECK(at(runner, 10) == 0);
        runner.setTracking(true);
        REQUIRE(runner.sync());
        CHECK(at(runner, 10) == 255);
        CHECK(at(runner, 12) == 255);
    }
    SECTION("a lamp the rule cannot reach, and one another rule still has the gobo of") {
        // Parked up for the TEST with the rest, neither was the rule's to let go of.
        runner.post(OutputCommand::testRule("all"));
        REQUIRE(comesTo(runner, 55, 230, 0.5));
        CHECK(at(runner, 40) == 240);
        CHECK(comesTo(runner, 57, 255, 0.5));
        CHECK(comesTo(runner, 40, 0, tested));
        CHECK(comesTo(runner, 55, 0, kHandedBack));
        CHECK(comesTo(runner, 57, 0, kHandedBack));
        rest(0.05);
        CHECK(dark(1, 10, 20));
    }
    SECTION("tested again as it goes out") {
        // What was on its way to dark was left to get there: the dimmer came up over no colour.
        const bool par = GENERATE(true, false);
        const char* const rule = par ? "dim" : "half";
        const int channel = par ? 10 : 1;
        const int level = par ? 180 : 100;
        INFO(rule);
        runner.post(OutputCommand::testRule(rule));
        REQUIRE(comesTo(runner, channel, level, 0.5));
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (at(runner, channel) > level * 2 / 3 && std::chrono::steady_clock::now() < until) {
            std::this_thread::sleep_for(std::chrono::milliseconds{2});
        }
        runner.post(OutputCommand::testRule(rule));
        CHECK(comesTo(runner, channel, level, 0.2));
        rest(0.6);
        CHECK(at(runner, channel) == level);
        CHECK(at(runner, channel + 1) == (par ? 255 : 0)); // white, and red
        CHECK(comesTo(runner, channel, 0, tested));
    }
    SECTION("two rules tested on one lamp, one after the other") {
        // The first lit it to show its gobo, and the end of that is not the end of the second.
        runner.post(OutputCommand::testRule("gobo"));
        REQUIRE(comesTo(runner, 55, 230, 0.5));
        rest(2.5);
        runner.post(OutputCommand::testRule("all"));
        REQUIRE(comesTo(runner, 57, 255, 0.5));
        rest(1.2); // the first is over, and would have gone out by now
        CHECK(at(runner, 55) == 230);
        CHECK(at(runner, 57) == 255);
        CHECK(comesTo(runner, 55, 0, tested));
        CHECK(comesTo(runner, 57, 0, kHandedBack));
        rest(0.05);
        CHECK(dark(1, 10, 20));
    }
    SECTION("a dimmer tested over a colour's TEST, which ends first") {
        runner.post(OutputCommand::testRule("red"));
        REQUIRE(comesTo(runner, 12, 0, 0.5));
        rest(2.5);
        runner.post(OutputCommand::testRule("dim"));
        REQUIRE(comesTo(runner, 10, 180, 0.5));
        CHECK(at(runner, 12) == 255); // on the lamp as it is parked, not as the last TEST left it
        rest(1.2);                    // the first is over
        CHECK(at(runner, 10) == 180);
        CHECK(at(runner, 12) == 255);
        CHECK(comesTo(runner, 12, 0, tested));
        CHECK(comesTo(runner, 10, 0, kHandedBack));
        rest(0.05);
        CHECK(dark(1, 10, 20));
    }
    SECTION("a colour tested after a flash, on a par whose brightness is its colour") {
        // The flash rests dark, and the par was left at a few per cent, or none, for the whole
        // TEST.
        runner.post(OutputCommand::testRule("flash"));
        REQUIRE(runner.sync());
        rest(GENERATE(0.4, 3.4)); // over; and on its way back up
        runner.post(OutputCommand::testRule("green"));
        CHECK(comesTo(runner, 2, 255, 0.2));
        rest(1.0);
        CHECK(at(runner, 2) == 255);
        CHECK(comesTo(runner, 2, 0, tested));
        rest(0.6);
        CHECK(at(runner, 1) == 0);
        CHECK(at(runner, 2) == 0);
    }
    SECTION("a strobe tested twice as a colour's TEST goes out under it") {
        runner.post(OutputCommand::testRule("green"));
        REQUIRE(comesTo(runner, 2, 255, 0.5));
        rest(0.9);
        runner.post(OutputCommand::testRule("strobe"));
        rest(2.2);
        runner.post(OutputCommand::testRule("strobe"));
        rest(4.0 + 3.0 + kHandedBack);
        CHECK(at(runner, 1) == 0);
        CHECK(at(runner, 2) == 0);
    }
    SECTION("edited in the middle of a TEST's fade") {
        // Parked again and nobody's, and the fade went on driving it.
        runner.post(OutputCommand::testRule("slow"));
        rest(0.7);
        std::vector<Fixture> patch = config.patch;
        patch[3].address = 45;
        runner.post(OutputCommand::patch(patch));
        REQUIRE(runner.sync());
        rest(1.5);
        CHECK(at(runner, 45) == 200);
        CHECK(comesTo(runner, 45, 0, tested));
        rest(0.05);
        CHECK(at(runner, 45) == 0);
    }
    SECTION("a par with no dimmer, in the colour it is parked in") {
        runner.post(OutputCommand::testRule("half"));
        CHECK(comesTo(runner, 1, 100, 0.5));
        CHECK(at(runner, 2) == 0);
        CHECK(comesTo(runner, 1, 0, tested));
        rest(0.05);
        CHECK(at(runner, 1) == 0);
    }
    SECTION("a laser opened, and shut again after it") {
        runner.post(OutputCommand::testRule("open"));
        REQUIRE(comesTo(runner, 21, 220, 0.5));
        CHECK(comesTo(runner, 21, 3, tested));
        rest(0.05);
        CHECK(at(runner, 21) == 3);
    }
    SECTION("START while they are going dark parks them") {
        runner.post(OutputCommand::testRule("red"));
        runner.post(OutputCommand::testRule("half"));
        runner.post(OutputCommand::testRule("open"));
        REQUIRE(comesTo(runner, 21, 220, 0.5));
        SECTION("as the TESTs end") {
            REQUIRE(comesTo(runner, 21, 3, tested));
        }
        SECTION("the TESTs still on") {}
        SECTION("and a channel under TEST with them") {
            runner.post(OutputCommand::channelTest(0, 10, 40, 0.2));
        }
        runner.setTracking(true);
        CHECK(comesTo(runner, 1, 200, kHandedBack));
        CHECK(comesTo(runner, 10, 255, kHandedBack));
        CHECK(comesTo(runner, 12, 255, kHandedBack));
        CHECK(comesTo(runner, 21, 200, kHandedBack));
    }
    runner.stop();
}

TEST_CASE("a look MANUAL put up while stopped outlives a TEST on the same lamp",
          "[output][dmx][release]") {
    // The TEST had parked the lamp's dimmer up, or took it over from the look, and let go of it.
    Transports::Config config;
    config.patch = {made("head", 6, 50)}; // its dimmer 55, its strobe 56, its red 57
    config.patch[0].parked[5] = 230;
    FakeBeatSource source;
    OutputRunner runner(source, config);
    runner.start();
    runner.setTracking(true);
    Rule::Config look = lighting("look", {"head"}, Role::Dimmer, 0);
    look.dmx.effect = EffectKind::Color;
    look.dmx.color.kind = takt4::trigger::GeneratorKind::Fixed;
    look.dmx.color.fixed = takt4::trigger::Value::ofText("#ff0000");
    Rule::Config strobe = lighting("strobe", {"head"}, Role::Strobe, 90);
    strobe.trigger = takt4::trigger::Trigger::Bar;
    runner.post(OutputCommand::rules({look, strobe}));
    runner.setTracking(false);
    REQUIRE(runner.sync());
    REQUIRE(at(runner, 55) == 0);
    SECTION("the look tested, fired, and then the other tested") {
        runner.post(OutputCommand::testRule("look"));
        runner.post(OutputCommand::manual());
        REQUIRE(comesTo(runner, 57, 255, 0.5));
        runner.post(OutputCommand::testRule("strobe"));
    }
    SECTION("the other tested, and then the look fired") {
        runner.post(OutputCommand::testRule("strobe"));
        REQUIRE(comesTo(runner, 55, 230, 0.5));
        runner.post(OutputCommand::manual());
    }
    REQUIRE(comesTo(runner, 56, 90, 0.5));
    REQUIRE(comesTo(runner, 57, 255, 0.5));
    CHECK(comesTo(runner, 56, 255, 3.0 + kHandedBack)); // the TEST is over
    rest(kHandedBack);
    CHECK(at(runner, 55) == 230);
    CHECK(at(runner, 57) == 255);
    runner.post(OutputCommand::ruleMuted("look", true)); // and the look's own end is
    CHECK(comesTo(runner, 57, 0, kHandedBack));
    CHECK(comesTo(runner, 55, 0, kHandedBack));
    runner.stop();
}

TEST_CASE("two rules tested on a lamp parked at nothing are seen together",
          "[output][dmx][release]") {
    // As most lamps are parked. The second TEST parked the lamp for itself, and what the first had
    // lit went: a dimmer came up over no colour, and a head went dark as its gobo turned.
    Transports::Config config;
    config.patch = {made("par", 3, 10), made("head", 6, 50), made("bare", 1, 70)};
    FakeBeatSource source;
    OutputRunner runner(source, config);
    runner.start();
    Rule::Config red = lighting("red", {"par", "bare"}, Role::Dimmer, 0);
    red.dmx.effect = EffectKind::Color;
    red.dmx.color.kind = takt4::trigger::GeneratorKind::Fixed;
    red.dmx.color.fixed = takt4::trigger::Value::ofText("#ff0000");
    Rule::Config blue = lighting("blue", {"par", "bare"}, Role::Blue, 90);
    runner.post(OutputCommand::rules(
        {red, blue, lighting("dim", {"par", "bare"}, Role::Dimmer, 180),
         lighting("up", {"head"}, Role::Dimmer, 200), lighting("gobo", {"head"}, Role::Gobo, 40)}));
    runner.setTracking(true);
    runner.setTracking(false);
    REQUIRE(runner.sync());
    SECTION("a colour, and then a dimmer") {
        runner.post(OutputCommand::testRule("red"));
        REQUIRE(comesTo(runner, 11, 255, 0.5));
        rest(1.5);
        runner.post(OutputCommand::testRule("dim"));
        CHECK(comesTo(runner, 10, 180, 0.5));
        CHECK(at(runner, 11) == 255);
        CHECK(comesTo(runner, 70, 180, 0.5)); // brightness and colour in one
        rest(2.0);                            // the first is over
        CHECK(at(runner, 10) == 180);
        CHECK(at(runner, 11) == 255);
        CHECK(at(runner, 70) == 180);
    }
    SECTION("a dimmer, and then a gobo") {
        runner.post(OutputCommand::testRule("up"));
        REQUIRE(comesTo(runner, 55, 200, 0.5));
        runner.post(OutputCommand::testRule("gobo"));
        CHECK(comesTo(runner, 61, 40, 0.5));
        rest(0.5);
        CHECK(at(runner, 55) == 200);
    }
    SECTION("a colour, and then another, which is not mixed with it") {
        runner.post(OutputCommand::testRule("red"));
        REQUIRE(comesTo(runner, 11, 255, 0.5));
        runner.post(OutputCommand::testRule("blue"));
        CHECK(comesTo(runner, 13, 90, 0.5));
        CHECK(at(runner, 11) == 0);
        CHECK(at(runner, 70) == 0);
        CHECK(at(runner, 72) == 90);
    }
    for (const int channel : {10, 11, 13, 55, 70, 72}) {
        INFO("channel " << channel);
        CHECK(comesTo(runner, channel, 0, 3.0 + kHandedBack));
    }
    rest(0.6);
    for (const int channel : {10, 11, 13, 55, 70, 72}) {
        INFO("channel " << channel);
        CHECK(at(runner, channel) == 0);
    }
    runner.stop();
}

TEST_CASE("MANUAL over another rule's TEST has the lamps it lights, and no others",
          "[output][dmx][release]") {
    Transports::Config config;
    config.patch = {made("bare", 1, 1), made("head", 6, 50)};
    config.patch[1].parked[5] = 230;
    FakeBeatSource source;
    OutputRunner runner(source, config);
    runner.start();
    runner.setTracking(true);
    Rule::Config look = lighting("look", {"bare"}, Role::Dimmer, 0);
    look.dmx.effect = EffectKind::Color;
    look.dmx.color.kind = takt4::trigger::GeneratorKind::Fixed;
    look.dmx.color.fixed = takt4::trigger::Value::ofText("#ff0000");
    Rule::Config strobe = lighting("strobe", {"head"}, Role::Strobe, 90);
    Rule::Config flash = lighting("flash", {"bare"}, Role::Dimmer, 255);
    flash.dmx.effect = EffectKind::Flash;
    flash.dmx.durationSeconds = 0.2;
    Rule::Config up = lighting("up", {"head"}, Role::Dimmer, 200);
    for (Rule::Config* const rule : {&flash, &up}) {
        rule->trigger = takt4::trigger::Trigger::Bar;
    }
    runner.post(OutputCommand::rules({look, strobe, flash, up}));
    runner.setTracking(false);
    REQUIRE(runner.sync());
    REQUIRE(at(runner, 1) == 0);
    REQUIRE(at(runner, 55) == 0);
    SECTION("a flash that rests dark, on a par whose brightness is its colour") {
        // The par's brightness stayed the flash's nothing, under the look and under every look
        // after it, through a START.
        runner.post(OutputCommand::testRule("flash"));
        REQUIRE(runner.sync());
        rest(GENERATE(0.1, 0.5));
        runner.post(OutputCommand::manual());
        CHECK(comesTo(runner, 1, 255, 0.5));
        rest(3.0 + kHandedBack);
        CHECK(at(runner, 1) == 255);
        runner.setTracking(true);
        REQUIRE(runner.sync());
        CHECK(at(runner, 1) == 255);
    }
    SECTION("a dimmer, on a head MANUAL only strobes") {
        // The dimmer went to the rule that never drives it, and stayed up.
        runner.post(OutputCommand::testRule("up"));
        REQUIRE(comesTo(runner, 55, 200, 0.5));
        runner.post(OutputCommand::manual());
        CHECK(comesTo(runner, 56, 90, 0.5));
        CHECK(comesTo(runner, 55, 0, 3.0 + kHandedBack));
        rest(0.6);
        CHECK(at(runner, 55) == 0);
        CHECK(at(runner, 56) == 90);
    }
    SECTION("the strobe itself, whose TEST put the head's dimmer up") {
        // And MANUAL's strobe went back with it, three seconds on.
        runner.post(OutputCommand::testRule("strobe"));
        REQUIRE(comesTo(runner, 55, 230, 0.5));
        runner.post(OutputCommand::manual());
        CHECK(comesTo(runner, 55, 0, 3.0 + kHandedBack));
        rest(3.0 + kHandedBack);
        CHECK(at(runner, 55) == 0);
        CHECK(at(runner, 56) == 90);
    }
    runner.stop();
}

TEST_CASE("MANUAL of a look leaves no lamp lit that the look cannot light",
          "[output][dmx][release]") {
    // A colour aimed at a par and at a spot with no colour to mix: its TEST had the spot's light
    // from another's, or from where it is parked, and MANUAL kept it, through START, until STOP.
    Fixture spot;
    spot.name = spot.id = "spot";
    spot.address = 30;
    spot.channels = {Role::Dimmer, Role::Gobo};
    const int parked = GENERATE(0, 230);
    spot.parked = {static_cast<std::uint8_t>(parked), 0};
    INFO("the spot parked at " << parked);
    Transports::Config config;
    config.patch = {made("par", 3, 10), spot}; // the par's dimmer 10, its red 11
    FakeBeatSource source;
    OutputRunner runner(source, config);
    runner.start();
    runner.setTracking(true);
    Rule::Config look = lighting("look", {"par", "spot"}, Role::Dimmer, 0);
    look.dmx.effect = EffectKind::Color;
    look.dmx.color.kind = takt4::trigger::GeneratorKind::Fixed;
    look.dmx.color.fixed = takt4::trigger::Value::ofText("#ff0000");
    Rule::Config up = lighting("up", {"spot"}, Role::Dimmer, 200);
    up.trigger = takt4::trigger::Trigger::Bar;
    runner.post(OutputCommand::rules({look, up}));
    runner.setTracking(false);
    REQUIRE(runner.sync());
    REQUIRE(at(runner, 30) == 0);
    runner.post(OutputCommand::testRule("up"));
    REQUIRE(comesTo(runner, 30, 200, 0.5));
    runner.post(OutputCommand::testRule("look"));
    REQUIRE(comesTo(runner, 11, 255, 0.5));
    REQUIRE(at(runner, 30) == std::max(200, parked));
    runner.post(OutputCommand::manual());
    CHECK(comesTo(runner, 30, 0, 2.0 + kHandedBack));
    rest(3.0 + kHandedBack);
    CHECK(at(runner, 30) == 0);
    CHECK(at(runner, 11) == 255);
    runner.setTracking(true);
    REQUIRE(runner.sync());
    CHECK(comesTo(runner, 30, parked, 1.0));
    runner.stop();
}

TEST_CASE("a TEST of a fade starts where the lamp is parked, every time it is pressed",
          "[output][dmx][release]") {
    // The second press began at the light the first had left, and showed nothing.
    Transports::Config config;
    config.patch = {made("head", 6, 50)}; // its dimmer 55
    FakeBeatSource source;
    OutputRunner runner(source, config);
    runner.start();
    Rule::Config fade = lighting("fade", {"head"}, Role::Dimmer, 255);
    fade.dmx.durationSeconds = 2.0;
    runner.post(OutputCommand::rules({fade, lighting("up", {"head"}, Role::Dimmer, 255)}));
    if (GENERATE(true, false)) { // after a STOP, and before the first START
        runner.setTracking(true);
        runner.setTracking(false);
    }
    const std::string first = GENERATE("fade", "up");
    INFO("after a TEST of " << first);
    runner.post(OutputCommand::testRule(first));
    REQUIRE(comesTo(runner, 55, 255, 3.0));
    runner.post(OutputCommand::testRule("fade"));
    REQUIRE(runner.sync());
    rest(0.3);
    CHECK(at(runner, 55) < 200);
    CHECK(comesTo(runner, 55, 255, 3.0));
    runner.stop();
}

TEST_CASE("a dimmer tested as a TEST's colour is going out comes up over it",
          "[output][dmx][release]") {
    // In the half second a colour takes to go back it is nobody's, and the dimmer had none.
    const bool bare = GENERATE(false, true);
    INFO((bare ? "a par whose brightness is its colour" : "a par with a dimmer"));
    Transports::Config config;
    config.patch = {bare ? made("lamp", 1, 10) : made("lamp", 3, 10)};
    const int red = bare ? 10 : 11;
    FakeBeatSource source;
    OutputRunner runner(source, config);
    runner.start();
    Rule::Config colour = lighting("colour", {"lamp"}, Role::Dimmer, 0);
    colour.dmx.effect = EffectKind::Color;
    colour.dmx.color.kind = takt4::trigger::GeneratorKind::Fixed;
    colour.dmx.color.fixed = takt4::trigger::Value::ofText("#ff0000");
    runner.post(
        OutputCommand::rules({colour, lighting("dim", {"lamp"}, Role::Dimmer, bare ? 255 : 180)}));
    runner.setTracking(true);
    runner.setTracking(false);
    runner.post(OutputCommand::testRule("colour"));
    REQUIRE(comesTo(runner, red, 255, 0.5));
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds{5};
    while (at(runner, red) == 255 && std::chrono::steady_clock::now() < until) {
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
    REQUIRE(at(runner, red) > 100); // going out, and not gone
    runner.post(OutputCommand::testRule("dim"));
    REQUIRE(runner.sync());
    rest(0.8);
    CHECK(at(runner, red) > 60);
    CHECK(at(runner, red + 1) == 0); // and only that colour
    if (!bare) {
        CHECK(at(runner, 10) == 180);
    }
    runner.stop();
}

TEST_CASE("what a TEST still had to come does not take the lamp back from the next",
          "[output][dmx][release]") {
    // The first rule's follow-up came under the second's TEST, or a look of MANUAL's, and the end
    // of the first put the lamp out.
    Transports::Config config;
    config.patch = {made("lamp", 0, 1), made("other", 0, 2)};
    FakeBeatSource source;
    OutputRunner runner(source, config);
    runner.start();
    Rule::Config first = lighting("first", {"lamp", "other"}, Role::Dimmer, 200);
    first.trigger = takt4::trigger::Trigger::Bar;
    takt4::trigger::FollowUp after;
    after.value = takt4::trigger::Value::ofInt(60);
    after.unit = takt4::trigger::DelayUnit::Milliseconds;
    after.delaySeconds = 1.0;
    first.followUps.push_back(after);
    runner.post(OutputCommand::rules({first, lighting("second", {"lamp"}, Role::Dimmer, 120)}));
    if (GENERATE(true, false)) { // after a STOP, and before the first START
        runner.setTracking(true);
        runner.setTracking(false);
    }
    runner.post(OutputCommand::testRule("first"));
    REQUIRE(comesTo(runner, 1, 200, 0.5));
    const bool manual = GENERATE(false, true);
    INFO((manual ? "MANUAL" : "a TEST"));
    runner.post(manual ? OutputCommand::manual() : OutputCommand::testRule("second"));
    REQUIRE(comesTo(runner, 1, 120, 0.5));
    CHECK(comesTo(runner, 2, 60, 2.0)); // the lamp that is still the first's
    CHECK(at(runner, 1) == 120);
    if (manual) {
        CHECK(comesTo(runner, 2, 0, 3.0 + kHandedBack));
        rest(0.6);
        CHECK(at(runner, 1) == 120);
    }
    runner.stop();
}

TEST_CASE("a lamp MANUAL lit is the show's, though its rule was tested just before",
          "[output][dmx][release]") {
    // Before the first START, and after a STOP, a TEST's lights are let go of when it is over: the
    // TEST's clock put out what MANUAL had lit since.
    Transports::Config config;
    config.patch = {made("a", 0, 1)};
    FakeBeatSource source;
    OutputRunner runner(source, config);
    runner.start();
    runner.post(OutputCommand::rules({lighting("full", {"a"}, Role::Dimmer, 255)}));
    runner.post(OutputCommand::testRule("full"));
    REQUIRE(runner.sync());
    REQUIRE(comesTo(runner, 1, 255, 0.5));
    const int then = GENERATE(0, 1, 2);
    INFO((then == 0 ? "left alone" : then == 1 ? "MANUAL pressed" : "MANUAL pressed, and muted"));
    if (then == 2) {
        runner.post(OutputCommand::ruleMuted("full", true));
        runner.post(OutputCommand::testRule("full")); // which a mute does not stop
        REQUIRE(runner.sync());
        REQUIRE(comesTo(runner, 1, 255, 0.5));
    }
    if (then != 0) {
        runner.post(OutputCommand::manual());
    }
    rest(3.0 + kHandedBack);
    CHECK(at(runner, 1) == (then == 1 ? 255 : 0));
    runner.stop();
}

TEST_CASE("a look MANUAL puts up over a TEST's light stays, before the first START as well",
          "[output][dmx][release]") {
    // The dimmer the TEST had put up went out under the look three seconds later: it was only the
    // look's after a STOP.
    Transports::Config config;
    config.patch = {made("par", 3, 10)}; // its dimmer 10, its red 11
    FakeBeatSource source;
    OutputRunner runner(source, config);
    runner.start();
    Rule::Config look = lighting("look", {"par"}, Role::Dimmer, 0);
    look.dmx.effect = EffectKind::Color;
    look.dmx.color.kind = takt4::trigger::GeneratorKind::Fixed;
    look.dmx.color.fixed = takt4::trigger::Value::ofText("#ff0000");
    Rule::Config up = lighting("up", {"par"}, Role::Dimmer, 200);
    up.trigger = takt4::trigger::Trigger::Bar;
    runner.post(OutputCommand::rules({look, up}));
    if (GENERATE(false, true)) {
        runner.setTracking(true);
        runner.setTracking(false);
    }
    runner.post(OutputCommand::testRule("up"));
    REQUIRE(comesTo(runner, 10, 200, 0.5));
    runner.post(OutputCommand::manual());
    REQUIRE(comesTo(runner, 11, 255, 0.5));
    rest(3.0 + kHandedBack);
    CHECK(at(runner, 10) == 200);
    CHECK(at(runner, 11) == 255);
    runner.stop();
}

TEST_CASE("a crash lets go of the rig as PANIC does, and that is the last thing sent",
          "[output][dmx][liberation][release]") {
    // A crash ended the process and told nobody: Liberation went on playing the last clip and a
    // note stayed on until somebody opened takt4 again. The lights are held, as PANIC holds them.
    LoopbackReceiver node;
    LoopbackReceiver monitor;
    auto desk = std::make_shared<Bytes>();
    auto clock = std::make_shared<Bytes>();
    Transports::Config config;
    config.patch = {zone("laser", 1), made("lamp", 0, 100), shutterLaser("beam", 110, true)};
    OutputTarget art;
    art.id = "o-0000node";
    art.kind = OutputTarget::Kind::ArtNet;
    art.host = "127.0.0.1";
    art.port = node.port();
    OutputTarget midi;
    midi.id = "o-0000desk";
    midi.kind = OutputTarget::Kind::Midi;
    midi.device = "desk";
    OutputTarget osc;
    osc.id = "o-0000mon0";
    osc.host = "127.0.0.1";
    osc.port = monitor.port();
    osc.sendsNamespace = true;
    config.outputs = {art, midi, osc};
    config.midiClockPort = "clock";
    config.openMidi = [desk, clock](const std::string& name) {
        return std::make_unique<takt4::output::MidiOutput>(
            name, std::make_unique<RecordingPort>(name == "desk" ? desk : clock));
    };
    FakeBeatSource source;
    OutputRunner runner(source, config);
    Rule::Config note;
    note.id = "note";
    note.trigger = takt4::trigger::Trigger::Manual;
    note.sendKind = takt4::trigger::Message::Kind::MidiNote;
    note.number = takt4::trigger::fixedNumber(60);
    note.value = takt4::trigger::fixedNumber(100);
    Rule::Config flash = lighting("flash", {"lamp"}, Role::Dimmer, 255);
    flash.trigger = takt4::trigger::Trigger::Beat;
    runner.post(OutputCommand::rules(
        {note, clipOn("clip", {"laser"}), lighting("lamp", {"lamp"}, Role::Dimmer, 180), flash}));
    runner.start();
    runner.setTracking(true);
    REQUIRE(source.push(lockedBeat(1, 1, 1))); // the clock's Start, and /locked 1
    REQUIRE(runner.sync());
    REQUIRE(comesTo(runner, 100, 255, 1.0)); // the beat's rule has fired: it is live
    runner.post(OutputCommand::manual());
    REQUIRE(runner.sync());
    REQUIRE(comesTo(runner, 1, 255, 1.0));
    REQUIRE(comesTo(runner, 100, 180, 1.0));
    REQUIRE(runner.holds().notes == 1);
    // The clock started, or it has nothing to stop: at its next tick, whenever that round comes.
    const auto started = [&] {
        return runner.inspect([&clock](const auto&, const Transports&, const auto&) {
            return std::find(clock->begin(), clock->end(), std::vector<unsigned char>{0xFA}) !=
                   clock->end();
        });
    };
    for (int i = 0; i < 1000 && !started(); ++i) {
        rest(0.002);
    }
    REQUIRE(started());

    const auto asked = std::chrono::steady_clock::now();
    runner.crashing();
    while (!runner.crashHandled()) {
        REQUIRE(std::chrono::steady_clock::now() - asked < std::chrono::milliseconds{190});
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
    // Nothing after it, whatever comes: a beat, a press, PANIC let go of.
    (void)source.push(lockedBeat(2, 2, 1));
    runner.post(OutputCommand::manual());
    runner.panic(false);
    rest(0.2);

    std::vector<std::vector<int>> frames;
    for (std::string datagram = node.receive(); !datagram.empty(); datagram = node.receive()) {
        if (std::vector<int> levels = artDmx(datagram); !levels.empty()) {
            frames.push_back(std::move(levels));
        }
    }
    REQUIRE(frames.size() > 3);
    for (std::size_t i = frames.size() - 3; i < frames.size(); ++i) {
        INFO("frame " << i << " of " << frames.size());
        CHECK(frames[i][0] == 0);    // the zone disarmed
        CHECK(frames[i][3] == 0);    // its clip off
        CHECK(frames[i][99] == 180); // the lamp held
        CHECK(frames[i][110] == 3);  // the beam shut
    }
    REQUIRE_FALSE(desk->empty());
    CHECK(desk->back() == std::vector<unsigned char>{0x80, 60, 0});
    REQUIRE_FALSE(clock->empty());
    CHECK(clock->back() == std::vector<unsigned char>{0xFC});
    int locked = -1;
    for (std::string datagram = monitor.receive(); !datagram.empty();
         datagram = monitor.receive()) {
        for (const takt4::testing::OscMsg& message : takt4::testing::oscMessagesIn(datagram)) {
            if (message.address == "/takt4/locked") {
                locked = message.args.at(0).i;
            }
        }
    }
    CHECK(locked == 0);
    runner.stop();
}

TEST_CASE("a crash with no output thread running is handled at once", "[output]") {
    FakeBeatSource source;
    OutputRunner runner(source, {});
    runner.crashing();
    CHECK(runner.crashHandled());
}

TEST_CASE("an input being reopened leaves no laser armed by the beats it calls on its way down, "
          "and the bars start again with the run that follows",
          "[output][dmx][liberation][release][bars]") {
    // The outputs were not told of a reopen a driver had asked for: a laser held its last clip
    // through it and the whole hunt after, and the bars went on from the old run's count.
    LoopbackReceiver monitor;
    Transports::Config config;
    config.patch = {zone("laser", 1)};
    OutputTarget osc;
    osc.host = "127.0.0.1";
    osc.port = monitor.port();
    osc.sendsNamespace = true;
    config.outputs = {osc};
    FakeBeatSource source;
    OutputRunner runner(source, config);
    Rule::Config clip = clipOn("clip", {"laser"});
    clip.trigger = takt4::trigger::Trigger::Beat;
    runner.post(OutputCommand::rules({clip}));
    runner.start();
    runner.setTracking(true);
    for (std::uint32_t beat = 0; beat < 9; ++beat) {
        REQUIRE(source.push(lockedBeat(beat % 4 + 1, beat + 1, beat / 4 + 1)));
        REQUIRE(runner.sync());
    }
    REQUIRE(comesTo(runner, 1, 255, 0.5));

    runner.post(OutputCommand::inputLost());
    REQUIRE(runner.sync());
    CHECK(at(runner, 1) == 0);
    // Its stream not stopped yet, the old run calls two more.
    REQUIRE(source.push(lockedBeat(2, 10, 3)));
    REQUIRE(source.push(lockedBeat(3, 11, 3)));
    REQUIRE(runner.sync());
    rest(0.05);
    CHECK(at(runner, 1) == 0);
    CHECK(runner.holds().zones == 0);

    while (!monitor.receive().empty()) {
    }
    source.start(); // reopened: a new run, counting from nothing
    REQUIRE(source.push(lockedBeat(3, 1, 0)));
    REQUIRE(source.push(lockedBeat(4, 2, 0)));
    REQUIRE(source.push(lockedBeat(1, 3, 1)));
    REQUIRE(runner.sync());
    CHECK(comesTo(runner, 1, 255, 0.5)); // locked again, and lit again
    std::vector<int> bars;
    for (std::string datagram = monitor.receive(); !datagram.empty();
         datagram = monitor.receive()) {
        for (const takt4::testing::OscMsg& message : takt4::testing::oscMessagesIn(datagram)) {
            if (message.address == "/takt4/bar") {
                bars.push_back(message.args.at(0).i);
            }
        }
    }
    CHECK(bars == std::vector<int>{1});
    runner.stop();
}

TEST_CASE("the run a lost input ended is that one, and no other source's or later one's",
          "[output][trigger][lost]") {
    // Runs are numbered by each source for itself, and the number kept for the dead one was looked
    // up when the loss was dealt with rather than when it happened.
    Transports::Config config;
    config.patch = {made("a", 0, 1)};
    FakeBeatSource tracker;
    FakeBeatSource followed;
    takt4::engine::BeatSourceSwitch source(tracker);
    OutputRunner runner(source, config);
    runner.start();
    runner.setTracking(true);
    Rule::Config beat = lighting("beat", {"a"}, Role::Dimmer, 200);
    beat.trigger = takt4::trigger::Trigger::Beat;
    runner.post(OutputCommand::rules({beat}));
    REQUIRE(runner.sync());
    tracker.start();
    tracker.start(); // the tracker's third run

    SECTION("a clock followed afterwards, on its own third run") {
        runner.post(OutputCommand::inputLost());
        REQUIRE(runner.sync());
        REQUIRE(tracker.push(lockedBeat(1, 1, 1)));
        rest(0.05);
        REQUIRE(at(runner, 1) == 0); // the dead run's
        followed.start();
        followed.start();
        runner.setTracking(false);
        source.select(followed);
        runner.setTracking(true);
        REQUIRE(runner.sync());
        REQUIRE(followed.push(lockedBeat(1, 1, 1)));
        CHECK(comesTo(runner, 1, 200, 0.5));
    }
    SECTION("the run the input is opened again on, begun before the loss was dealt with") {
        runner.inspect([&](const auto&, const Transports&, const auto&) {
            // The output thread waits for this to be done, so the loss is still on its queue.
            runner.post(OutputCommand::inputLost());
            tracker.start();
            return 0;
        });
        REQUIRE(runner.sync());
        REQUIRE(tracker.push(lockedBeat(1, 1, 1)));
        CHECK(comesTo(runner, 1, 200, 0.5));
    }
    runner.stop();
}

TEST_CASE("a hit heard as the input was lost fires nothing", "[output][trigger][lost]") {
    // The beats of a run that is over are dropped; its onsets were not, and an onset rule put a
    // light, or a laser, back on that had just been let go of.
    Transports::Config config;
    config.patch = {made("a", 0, 1)};
    FakeBeatSource source;
    OutputRunner runner(source, config);
    runner.start();
    runner.setTracking(true);
    Rule::Config onset = lighting("onset", {"a"}, Role::Dimmer, 200);
    onset.trigger = takt4::trigger::Trigger::Onset;
    runner.post(OutputCommand::rules({onset}));
    source.publish(lockedBeat(1, 1, 1).state);
    REQUIRE(runner.sync());
    const bool lost = GENERATE(false, true);
    INFO((lost ? "lost" : "still there"));
    if (lost) {
        runner.post(OutputCommand::inputLost());
        REQUIRE(runner.sync());
    }
    source.hit();
    CHECK(comesTo(runner, 1, 200, 0.2) == !lost);
    source.start(); // open again, and locked
    source.publish(lockedBeat(1, 1, 1).state);
    source.hit();
    CHECK(comesTo(runner, 1, 200, 0.5));
    runner.stop();
}

TEST_CASE("nothing said by a run whose input has gone fires a rule", "[output][trigger][lost]") {
    // Its last locked state stays published until the input is open again, a second at the least: a
    // tempo that moved in it, or a DOWNBEAT pressed on it, put a light back on after the rig had
    // been let go of.
    Transports::Config config;
    config.patch = {made("a", 0, 1)};
    FakeBeatSource source;
    OutputRunner runner(source, config);
    runner.start();
    runner.setTracking(true);
    Rule::Config rule = lighting("rule", {"a"}, Role::Dimmer, 200);
    const bool declared = GENERATE(false, true);
    rule.trigger = declared ? takt4::trigger::Trigger::Bar : takt4::trigger::Trigger::TempoChange;
    INFO((declared ? "a DOWNBEAT" : "the tempo"));
    takt4::tracking::TempoState state = lockedBeat(2, 2, 1).state;
    source.publish(state);
    runner.post(OutputCommand::rules({rule}));
    REQUIRE(runner.sync());
    rest(0.05);
    (void)runner.takeFired(); // the lock itself, which is a tempo rule's first change
    const auto says = [&] {
        if (declared) {
            ++state.barsDeclared;
            state.declaredBar = ++state.bars;
            state.beatInBar = 1;
        } else {
            state.bpm += 4.0;
            state.gridBpm = state.bpm;
        }
        source.publish(state);
        rest(0.1);
        return runner.takeFired().size();
    };
    const bool lost = GENERATE(false, true);
    INFO((lost ? "lost" : "still there"));
    if (lost) {
        runner.post(OutputCommand::inputLost());
        REQUIRE(runner.sync());
    }
    CHECK(says() == (lost ? 0u : 1u));
    CHECK(at(runner, 1) == (lost ? 0 : 200));
    source.start(); // open again
    rest(0.05);
    CHECK(runner.takeFired().empty()); // the last run's lock is not this one's
    source.publish(state);             // and locked
    rest(0.05);
    (void)runner.takeFired();
    CHECK(says() == 1u);
    runner.stop();
}
