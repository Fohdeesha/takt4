#include "core/dmx/liberation.hpp"
#include "core/settings/settings.hpp"

#include "support/scoped_env.hpp"
#include "support/temp_dir.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include <nlohmann/json.hpp>

#include <array>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <random>
#include <set>
#include <string>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#endif

using Catch::Matchers::WithinAbs;
using takt4::settings::Settings;
using takt4::test::TempDir;

namespace {

Settings roundTrip(const Settings& in) {
    return takt4::settings::fromJson(takt4::settings::toJson(in));
}

void write(const std::filesystem::path& path, const std::string& text) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << text;
}

} // namespace

TEST_CASE("settings survive a round trip through the file's text", "[settings]") {
    Settings in;
    in.machine.deviceName = "MOTU Pro Audio";
    in.machine.hostApiName = "ASIO";
    in.machine.channel = 6;
    in.machine.inputGainDb = 12.0;
    in.machine.midiControlPort = "MOTU Pro Audio Midi In 1";
    in.machine.midiBindings = {"note 36 ch 10 -> tap", "cc 64 ch 1 -> lock",
                               "cc 21 ch 1 -> rule/drop/enable"};
    in.machine.oscControlEnabled = true;
    in.machine.oscControlPort = 7005;
    in.machine.oscControlLocalOnly = false;
    in.machine.oscRemoteSetup = true;
    in.machine.oscRemoteFrom = "192.168.1.60";
    in.machine.inputsFolded = true;
    in.machine.outputsFolded = true;
    in.preset.tempo.minBpm = 88.0;
    in.preset.tempo.maxBpm = 176.0;
    in.preset.tempo.octaveFold = false;
    in.preset.decoder = takt4::tracking::Decoder::ParticleFilter;
    in.preset.meters = {3, 4, 0, 0};
    in.preset.tempo.confidenceThreshold = 0.25;
    in.preset.tempo.latencyOffsetSeconds = -0.030;
    in.preset.tempo.keepOctaveShift = true;
    in.preset.oscPrefix = "/vj";
    in.preset.outputs = takt4::output::oscOutputs({{"192.168.1.40", 7000}, {"127.0.0.1", 7001}});
    // A named one, and a MIDI one, and one switched off — the three things a target can be
    // that an address pair could not say.
    in.preset.outputs.front().name = "wall";
    takt4::output::OutputTarget lights;
    lights.name = "lights";
    lights.kind = takt4::output::OutputTarget::Kind::Midi;
    lights.device = "MOTU Pro Audio Midi Out 1";
    in.preset.outputs.push_back(lights);
    takt4::output::OutputTarget spare;
    spare.name = "spare";
    spare.host = "10.0.0.9";
    spare.port = 9000;
    spare.enabled = false;
    in.preset.outputs.push_back(spare);
    // And the two that were settings of their own until 2026-09-25: Link, switched on and
    // late, and a MIDI clock, early.
    takt4::output::OutputTarget drums;
    drums.name = "drums";
    drums.kind = takt4::output::OutputTarget::Kind::MidiClock;
    drums.device = "Microsoft GS Wavetable Synth 0";
    drums.delaySeconds = -0.012;
    in.preset.outputs.push_back(drums);
    REQUIRE(takt4::output::ensureLinkOutput(in.preset.outputs, true));
    in.preset.outputs.front().delaySeconds = 0.025;
    takt4::output::ensureOutputIds(in.preset.outputs);

    const Settings out = roundTrip(in);
    CHECK(out.machine.deviceName == in.machine.deviceName);
    CHECK(out.machine.hostApiName == in.machine.hostApiName);
    CHECK(out.machine.channel == 6);
    CHECK_THAT(out.machine.inputGainDb, WithinAbs(12.0, 1e-9));
    CHECK_THAT(takt4::settings::fromJson(R"({"machine": {"inputGainDb": 99}})").machine.inputGainDb,
               WithinAbs(takt4::audio::kMaxInputGainDb, 1e-9));
    CHECK_THAT(
        takt4::settings::fromJson(R"({"machine": {"inputGainDb": -99}})").machine.inputGainDb,
        WithinAbs(takt4::audio::kMinInputGainDb, 1e-9));
    CHECK_THAT(takt4::settings::fromJson(R"({"machine": {}})").machine.inputGainDb,
               WithinAbs(0.0, 1e-9));
    CHECK(out.machine.midiClockPort.empty()); // a clock is an output now
    CHECK(out.machine.midiControlPort == in.machine.midiControlPort);
    CHECK(out.machine.midiBindings == in.machine.midiBindings);
    CHECK(out.machine.oscControlEnabled);
    CHECK(out.machine.oscControlPort == 7005);
    CHECK_FALSE(out.machine.oscControlLocalOnly);
    CHECK(out.machine.oscRemoteSetup);
    CHECK(out.machine.oscRemoteFrom == "192.168.1.60");
    CHECK(out.machine.inputsFolded);
    CHECK(out.machine.outputsFolded);
    // Each on its own, so neither is read from the other's key.
    Settings one;
    one.machine.inputsFolded = false;
    one.machine.outputsFolded = true;
    CHECK_FALSE(roundTrip(one).machine.inputsFolded);
    CHECK(roundTrip(one).machine.outputsFolded);
    one.machine.outputsFolded = false;
    one.machine.inputsFolded = true;
    CHECK(roundTrip(one).machine.inputsFolded);
    CHECK_FALSE(roundTrip(one).machine.outputsFolded);
    CHECK_THAT(out.preset.tempo.minBpm, WithinAbs(88.0, 1e-9));
    CHECK_THAT(out.preset.tempo.maxBpm, WithinAbs(176.0, 1e-9));
    CHECK_FALSE(out.preset.tempo.octaveFold);
    CHECK(out.preset.decoder == takt4::tracking::Decoder::ParticleFilter);
    // And the default is the forward filter, whatever a file says that is not "particle".
    CHECK(Settings{}.preset.decoder == takt4::tracking::Decoder::Forward);
    CHECK(takt4::settings::fromJson(R"({"preset": {"decoder": "banana"}})").preset.decoder ==
          takt4::tracking::Decoder::Forward);
    CHECK(takt4::settings::fromJson(R"({"preset": {"decoder": "forward"}})").preset.decoder ==
          takt4::tracking::Decoder::Forward);
    // The meters travel as a list, and the default is a bar of four alone.
    CHECK(out.preset.meters == std::array<std::uint8_t, 4>{3, 4, 0, 0});
    CHECK(Settings{}.preset.meters == std::array<std::uint8_t, 4>{4, 0, 0, 0});
    CHECK(takt4::settings::fromJson(R"({"preset": {"meters": [3, 4]}})").preset.meters ==
          std::array<std::uint8_t, 4>{3, 4, 0, 0});
    // A list the decoder could not be built from leaves the default standing.
    CHECK(takt4::settings::fromJson(R"({"preset": {"meters": []}})").preset.meters ==
          std::array<std::uint8_t, 4>{4, 0, 0, 0});
    CHECK(takt4::settings::fromJson(R"({"preset": {"meters": [0, 4]}})").preset.meters ==
          std::array<std::uint8_t, 4>{4, 0, 0, 0});
    CHECK(takt4::settings::fromJson(R"({"preset": {"meters": "4"}})").preset.meters ==
          std::array<std::uint8_t, 4>{4, 0, 0, 0});
    CHECK(takt4::settings::fromJson(R"({"preset": {"meters": [2, 3, 4, 6, 8]}})").preset.meters ==
          std::array<std::uint8_t, 4>{4, 0, 0, 0});
    CHECK_THAT(out.preset.tempo.confidenceThreshold, WithinAbs(0.25, 1e-9));
    CHECK_THAT(out.preset.tempo.latencyOffsetSeconds, WithinAbs(-0.030, 1e-9));
    // "Keep ÷2 / ×2 for the next track", and its default — drop them — for a file that
    // predates it.
    CHECK(out.preset.tempo.keepOctaveShift);
    CHECK_FALSE(Settings{}.preset.tempo.keepOctaveShift);
    CHECK_FALSE(takt4::settings::fromJson(R"({"preset": {"tempo": {}}})").preset.tempo.keepOctaveShift);
    CHECK(out.preset.oscPrefix == "/vj");
    // Every output as it went in, the Link output first, the clock among them.
    CHECK(out.preset.outputs == in.preset.outputs);
    REQUIRE(out.preset.outputs.size() == 6);
    CHECK(out.preset.outputs[0].kind == takt4::output::OutputTarget::Kind::Link);
    CHECK(out.preset.outputs[0].enabled);
    CHECK(out.preset.outputs[1].name == "wall");
    CHECK(out.preset.outputs[3].kind == takt4::output::OutputTarget::Kind::Midi);
    CHECK_FALSE(out.preset.outputs[4].enabled);
    CHECK(out.preset.outputs[5].kind == takt4::output::OutputTarget::Kind::MidiClock);
    CHECK(out.preset.outputs[5].device == "Microsoft GS Wavetable Synth 0");
    // And written where an older build reads them, so it keeps its Link and its clock.
    const std::string text = takt4::settings::toJson(in);
    CHECK(text.find(R"("link": true)") != std::string::npos);
    CHECK(text.find(R"("midiClockPort": "Microsoft GS Wavetable Synth 0")") != std::string::npos);
}

TEST_CASE("a file with Link and the MIDI clock as settings of their own loads them as outputs",
          "[settings]") {
    // What every file written before 2026-09-25 holds: a switch for Link and one port for the
    // clock. They become the Link output, first and switched on as it was, and a clock output.
    const Settings old = takt4::settings::fromJson(R"({
        "machine": {"midiClockPort": "TR-8S"},
        "preset": {"link": true, "outputs": ["deck = 127.0.0.1:7000"]}})");
    REQUIRE(old.preset.outputs.size() == 3);
    CHECK(old.preset.outputs[0].kind == takt4::output::OutputTarget::Kind::Link);
    CHECK(old.preset.outputs[0].enabled);
    CHECK(old.preset.outputs[0].name == "Link");
    CHECK(old.preset.outputs[1].name == "deck");
    CHECK(old.preset.outputs[2].kind == takt4::output::OutputTarget::Kind::MidiClock);
    CHECK(old.preset.outputs[2].device == "TR-8S");
    CHECK(old.preset.outputs[2].enabled);
    CHECK(old.machine.midiClockPort.empty());
    for (const takt4::output::OutputTarget& target : old.preset.outputs) {
        CHECK_FALSE(target.id.empty());
    }

    SECTION("Link switched off stays off, and no port is no clock") {
        const Settings off = takt4::settings::fromJson(R"({"preset": {"link": false}})");
        REQUIRE(off.preset.outputs.size() == 1);
        CHECK(off.preset.outputs[0].kind == takt4::output::OutputTarget::Kind::Link);
        CHECK_FALSE(off.preset.outputs[0].enabled);
    }

    SECTION("a file this build wrote is not given a second clock or a second Link") {
        const Settings again = roundTrip(old);
        CHECK(again.preset.outputs == old.preset.outputs);
    }

    SECTION(
        "a Link row the old switch disagrees with, or one with no switch, reads as the row says, "
        "and saves as it read") {
        // The switch held the file's own word, and a save wrote the row's into it: the settings
        // read and the settings saved were two different ones, and the next read a third.
        for (const char* file : {R"({"preset": {"link": false, "outputs": ["Link = link"]}})",
                                 R"({"preset": {"link": true, "outputs": ["off Link = link"]}})",
                                 R"({"preset": {"outputs": ["Link = link"]}})"}) {
            INFO(file);
            const Settings read = takt4::settings::fromJson(file);
            REQUIRE_FALSE(read.preset.outputs.empty());
            REQUIRE(read.preset.outputs[0].kind == takt4::output::OutputTarget::Kind::Link);
            CHECK(read.preset.link == read.preset.outputs[0].enabled);
            CHECK(roundTrip(read).preset == read.preset);
        }
    }
}

TEST_CASE("the bars of a phrase are kept, and a number that is not one is eight", "[settings]") {
    Settings in;
    in.preset.phraseBars = 16;
    CHECK(roundTrip(in).preset.phraseBars == 16);
    CHECK(Settings{}.preset.phraseBars == 8);
    for (const char* file :
         {R"({"preset": {"phraseBars": 0}})", R"({"preset": {"phraseBars": -4}})",
          R"({"preset": {"phraseBars": 257}})", R"({"preset": {"phraseBars": "16"}})",
          R"({"preset": {"phraseBars": 2.5}})", R"({"preset": {}})"}) {
        INFO(file);
        CHECK(takt4::settings::fromJson(file).preset.phraseBars == 8);
    }
    CHECK(takt4::settings::fromJson(R"({"preset": {"phraseBars": 256}})").preset.phraseBars == 256);
    CHECK(takt4::settings::fromJson(R"({"preset": {"phraseBars": 1}})").preset.phraseBars == 1);
}

TEST_CASE("the two layers stay apart in the file", "[settings]") {
    // The whole point of two layers: the portable half has to be liftable into a preset file
    // without a migration, which means it cannot be mixed in with the machine's own business.
    const std::string text = takt4::settings::toJson(Settings{});
    const std::size_t machine = text.find("\"machine\"");
    const std::size_t preset = text.find("\"preset\"");
    REQUIRE(machine != std::string::npos);
    REQUIRE(preset != std::string::npos);
    // Nothing device-shaped inside the portable half.
    CHECK(text.find("deviceName", preset) == std::string::npos);
    CHECK(text.find("midiClockPort", preset) == std::string::npos);
    // Nor the control surface: "note 36 is tap" is a fact about the box of buttons on
    // this desk, and carrying it to a machine with a different controller is worse than
    // carrying nothing.
    CHECK(text.find("midiControlPort", preset) == std::string::npos);
    CHECK(text.find("midiBindings", preset) == std::string::npos);
    // Nor the listening socket, and for a sharper reason than the rest: a preset carrying
    // "listen on 0.0.0.0:7001" to somebody else's laptop would open a port they never
    // asked for.
    CHECK(text.find("oscControlEnabled", preset) == std::string::npos);
    CHECK(text.find("oscControlPort", preset) == std::string::npos);
    CHECK(text.find("oscControlLocalOnly", preset) == std::string::npos);
    // And what a show controller may change over it, for the same reason.
    CHECK(text.find("oscRemoteSetup", preset) == std::string::npos);
    CHECK(text.find("oscRemoteFrom", preset) == std::string::npos);
    // Nor how the window was folded: what a desk's screen has room for.
    CHECK(text.find("inputsFolded") < preset);
    CHECK(text.find("outputsFolded") < preset);
    CHECK(text.find("Folded", preset) == std::string::npos);
    CHECK(text.find("version") != std::string::npos);
}

TEST_CASE("a file that cannot be understood gives the defaults", "[settings]") {
    // Settings that will not parse must never be the reason an app does not open.
    const Settings defaults;
    for (const char* text : {"", "   ", "not json at all", "[1, 2, 3]", "{", "null",
                             "{\"machine\": 7}", "{\"preset\": {\"tempo\": \"nope\"}}"}) {
        INFO("input: " << text);
        const Settings out = takt4::settings::fromJson(text);
        CHECK(out.machine.deviceName.empty());
        CHECK(out.machine.channel == 0);
        CHECK_THAT(out.preset.tempo.minBpm, WithinAbs(defaults.preset.tempo.minBpm, 1e-9));
        CHECK_THAT(out.preset.tempo.maxBpm, WithinAbs(defaults.preset.tempo.maxBpm, 1e-9));
    }
}

TEST_CASE("a field the file does not mention keeps its default", "[settings]") {
    // What makes a file written by an older build still load.
    const Settings defaults;
    const Settings out = takt4::settings::fromJson(R"({"machine": {"channel": 3}})");
    CHECK(out.machine.channel == 3);
    CHECK(out.machine.deviceName.empty());
    CHECK_THAT(out.preset.tempo.minBpm, WithinAbs(defaults.preset.tempo.minBpm, 1e-9));
    CHECK(out.preset.oscPrefix == defaults.preset.oscPrefix);
    // Nothing but the Link output every set has, switched off as a file with no switch meant.
    REQUIRE(out.preset.outputs.size() == 1);
    CHECK(out.preset.outputs[0].kind == takt4::output::OutputTarget::Kind::Link);
    CHECK_FALSE(out.preset.outputs[0].enabled);
    // The listening socket most of all: a build that did not have this field must not
    // load as one that opens a port.
    CHECK_FALSE(out.machine.oscControlEnabled);
    CHECK(out.machine.oscControlPort == defaults.machine.oscControlPort);
    CHECK(out.machine.oscControlLocalOnly);
    CHECK_FALSE(out.machine.oscRemoteSetup);
    CHECK(out.machine.oscRemoteFrom.empty());
    // A file from before folding opens as a fresh install does — Inputs folded, Outputs open —
    // and so does a fold that is not a yes or a no.
    CHECK(out.machine.inputsFolded);
    CHECK_FALSE(out.machine.outputsFolded);
    const Settings odd =
        takt4::settings::fromJson(R"({"machine": {"inputsFolded": 1, "outputsFolded": "yes"}})");
    CHECK(odd.machine.inputsFolded);
    CHECK_FALSE(odd.machine.outputsFolded);
}

TEST_CASE("where the beats come from is kept, with how each source is followed", "[settings]") {
    // The source and its port are the desk's; beats to the bar and each source's latency travel
    // with the preset, beside the tracker's own latency.
    Settings in;
    in.machine.timingSource = std::string(takt4::settings::kTimingMidiClock);
    in.machine.midiClockInPort = "DJM-A9 2";
    in.machine.midiClockObeyStartStop = true;
    in.machine.startListening = true;
    in.machine.eventLog = true;
    in.preset.externalBeatsPerBar = 3;
    in.preset.timingLatency.link = -0.012;
    in.preset.timingLatency.midiClock = 0.031;
    in.preset.tempo.latencyOffsetSeconds = -0.040;
    const Settings out = takt4::settings::fromJson(takt4::settings::toJson(in));
    CHECK(out.machine.timingSource == "midi-clock");
    CHECK(out.machine.midiClockInPort == "DJM-A9 2");
    CHECK(out.machine.midiClockObeyStartStop);
    CHECK(out.machine.startListening);
    CHECK(out.machine.eventLog);
    CHECK(out.preset.externalBeatsPerBar == 3);
    CHECK_THAT(out.preset.timingLatency.link, WithinAbs(-0.012, 1e-9));
    CHECK_THAT(out.preset.timingLatency.midiClock, WithinAbs(0.031, 1e-9));
    CHECK_THAT(out.preset.tempo.latencyOffsetSeconds, WithinAbs(-0.040, 1e-9));
    in.machine.timingSource = std::string(takt4::settings::kTimingLink);
    CHECK(takt4::settings::fromJson(takt4::settings::toJson(in)).machine.timingSource == "link");
    // The CDJs: the source, whom to follow, the card, and their own latency.
    in.machine.timingSource = std::string(takt4::settings::kTimingProLink);
    in.machine.proLinkFollow = 3;
    in.machine.proLinkInterface = "169.254.20.7";
    in.preset.timingLatency.proLink = -0.018;
    const Settings cdjs = takt4::settings::fromJson(takt4::settings::toJson(in));
    CHECK(cdjs.machine.timingSource == "prolink");
    CHECK(cdjs.machine.proLinkFollow == 3);
    CHECK(cdjs.machine.proLinkInterface == "169.254.20.7");
    CHECK_THAT(cdjs.preset.timingLatency.proLink, WithinAbs(-0.018, 1e-9));
    CHECK(takt4::settings::toJson(in).find(R"("proLinkFollow": "player 3")") != std::string::npos);
    in.machine.proLinkFollow = takt4::settings::kProLinkFollowMaster;
    CHECK(takt4::settings::toJson(in).find(R"("proLinkFollow": "master")") != std::string::npos);

    // A file from before there was a choice — or a fresh install — listens to the audio, opens
    // no clock and follows nothing.
    const Settings before = takt4::settings::fromJson(R"({"machine": {"channel": 3}})");
    CHECK(before.machine.timingSource == "audio");
    CHECK(Settings{}.machine.timingSource == "audio");
    CHECK(before.machine.midiClockInPort.empty());
    CHECK_FALSE(before.machine.midiClockObeyStartStop);
    CHECK_FALSE(before.machine.startListening);
    CHECK_FALSE(before.machine.eventLog);
    CHECK(before.preset.externalBeatsPerBar == 4);
    CHECK(before.preset.timingLatency == Settings{}.preset.timingLatency);
    CHECK(before.machine.proLinkFollow == takt4::settings::kProLinkFollowMaster);
    CHECK(before.machine.proLinkInterface.empty());

    // A source this build does not know is the audio; a meter that is no meter is four; a
    // latency past the slider's end is its end, and one of a second or more is no offset.
    const Settings odd = takt4::settings::fromJson(R"({
        "machine": {"timingSource": "timecode"},
        "preset": {"timing": {"beatsPerBar": 99, "latencySeconds": {"link": 0.4, "midiClock": 2.0}}}
    })");
    CHECK(odd.machine.timingSource == "audio");
    CHECK(odd.preset.externalBeatsPerBar == 4);
    CHECK_THAT(odd.preset.timingLatency.link, WithinAbs(0.25, 1e-9));
    CHECK_THAT(odd.preset.timingLatency.midiClock, WithinAbs(0.0, 1e-9));
    for (const char* meter : {R"(0)", R"(3.5)", R"("4")", R"(-3)"}) {
        INFO(meter);
        const std::string text =
            std::string(R"({"preset": {"timing": {"beatsPerBar": )") + meter + "}}}";
        CHECK(takt4::settings::fromJson(text).preset.externalBeatsPerBar == 4);
    }
    CHECK(takt4::settings::fromJson(R"({"preset": {"timing": {"beatsPerBar": 7}}})")
              .preset.externalBeatsPerBar == 7);
}

TEST_CASE("a control port a file could not have meant is refused", "[settings]") {
    // A hand-edited file is exactly where "port 99999" comes from, and reading it into a
    // uint16_t would take the low bits — 33465, a port nobody meant and nobody can guess.
    const auto portIn = [](const std::string& value) {
        return takt4::settings::fromJson(R"({"machine": {"oscControlPort": )" + value + "}}")
            .machine.oscControlPort;
    };

    for (const char* value : {"99999", "-1", "\"7001\"", "1.5", "null"}) {
        INFO("port: " << value);
        CHECK(portIn(value) == 7001); // the default, kept
    }

    // 0 is not out of range: it asks the platform for a free port, which `OscReceiver`
    // supports and the window reports back once it has one.
    CHECK(portIn("0") == 0);
    CHECK(portIn("65535") == 65535);
}

TEST_CASE("a setting a tracker could not honour is refused, not passed on", "[settings]") {
    // `TempoTracker::setOptions` is noexcept and trusts its caller, and an inverted fold
    // window makes `foldInto` return the tempo unfolded — which looks like the fold
    // quietly not working rather than like a file being wrong. A file is not a caller
    // worth trusting.
    const Settings defaults;

    const Settings inverted =
        takt4::settings::fromJson(R"({"preset": {"tempo": {"minBpm": 200, "maxBpm": 100}}})");
    CHECK_THAT(inverted.preset.tempo.minBpm, WithinAbs(defaults.preset.tempo.minBpm, 1e-9));
    CHECK_THAT(inverted.preset.tempo.maxBpm, WithinAbs(defaults.preset.tempo.maxBpm, 1e-9));

    const Settings absurd =
        takt4::settings::fromJson(R"({"preset": {"tempo": {"minBpm": 0, "maxBpm": 99999}}})");
    CHECK_THAT(absurd.preset.tempo.minBpm, WithinAbs(defaults.preset.tempo.minBpm, 1e-9));

    const Settings gate =
        takt4::settings::fromJson(R"({"preset": {"tempo": {"confidenceThreshold": 5}}})");
    CHECK_THAT(gate.preset.tempo.confidenceThreshold,
               WithinAbs(defaults.preset.tempo.confidenceThreshold, 1e-9));

    const Settings latency =
        takt4::settings::fromJson(R"({"preset": {"tempo": {"latencyOffsetSeconds": 90}}})");
    CHECK_THAT(latency.preset.tempo.latencyOffsetSeconds, WithinAbs(0.0, 1e-9));
    // And short of that, no further than the slider goes: 0.6 s ran 600 ms late behind a slider
    // showing 250, which a touch then snapped to 250.
    const auto latencyOf = [](const char* seconds) {
        return takt4::settings::fromJson(std::string(R"({"preset": {"tempo": {"latencyOffsetSeconds": )") +
                                         seconds + "}}}")
            .preset.tempo.latencyOffsetSeconds;
    };
    CHECK_THAT(latencyOf("0.6"), WithinAbs(takt4::settings::kMaxLatencyOffsetSeconds, 1e-12));
    CHECK_THAT(latencyOf("-0.4"), WithinAbs(-takt4::settings::kMaxLatencyOffsetSeconds, 1e-12));
    CHECK_THAT(latencyOf("0.1"), WithinAbs(0.1, 1e-12));
    CHECK_THAT(latencyOf("-0.25"), WithinAbs(-0.25, 1e-12));

    const Settings channel = takt4::settings::fromJson(R"({"machine": {"channel": -4}})");
    CHECK(channel.machine.channel == 0);

    // A target with no host, or a port outside the range, is left out rather than sent to.
    const Settings targets = takt4::settings::fromJson(
        R"({"preset": {"outputs": [" = :7000", "a:0", "b:99999", "good = 10.0.0.1:7000"]}})");
    REQUIRE(targets.preset.outputs.size() == 2); // the Link output, then the one good line
    CHECK(targets.preset.outputs[1].name == "good");
    CHECK(targets.preset.outputs[1].host == "10.0.0.1");
}

TEST_CASE("an OSC prefix that is not an address falls back rather than stopping takt4",
          "[settings]") {
    // One more way a saved file could stop takt4 starting: `OscPublisher` throws on a prefix it
    // cannot build an address from, inside `Transports`' constructor, inside the window's — so a
    // hand-edited "vj" stopped the app opening at all. The file is not a caller worth trusting.
    const auto prefixOf = [](const std::string& value) {
        return takt4::settings::fromJson(R"({"preset": {"oscPrefix": )" + value + "}}")
            .preset.oscPrefix;
    };
    for (const char* bad : {R"("vj")", R"("/vj/")", R"("")", R"("/")", R"("/v j")", R"(7)"}) {
        INFO("prefix: " << bad);
        CHECK(prefixOf(bad) == "/takt4");
    }
    CHECK(prefixOf(R"("/vj")") == "/vj");
    CHECK(prefixOf(R"("/stage/left")") == "/stage/left");
}

TEST_CASE("a settings file written before targets had names still loads", "[settings]") {
    // The shape older builds wrote: an array of {host, port} objects under `oscTargets`.
    // Dropping it silently would cost an operator every target they had typed, which is the
    // one upgrade failure they would notice and could not diagnose.
    const Settings out = takt4::settings::fromJson(
        R"({"preset": {"oscTargets": [{"host": "192.168.1.40", "port": 7000},
                                      {"host": "", "port": 7000},
                                      {"host": "127.0.0.1", "port": 7001}]}})");
    REQUIRE(out.preset.outputs.size() == 3); // the Link output first
    CHECK(out.preset.outputs[1].host == "192.168.1.40");
    CHECK(out.preset.outputs[1].kind == takt4::output::OutputTarget::Kind::Osc);
    // Named after its own address, which is what an unnamed target has always been called.
    CHECK(out.preset.outputs[1].name == "192.168.1.40:7000");
    CHECK(out.preset.outputs[2].port == 7001);
}

TEST_CASE("settings write to a file and read back from it", "[settings]") {
    const TempDir dir;
    const std::filesystem::path path = dir.path() / "nested" / "settings.json";

    Settings in;
    in.machine.deviceName = "MOTU Pro Audio";
    in.machine.channel = 6;
    in.machine.inputGainDb = 12.0;
    in.preset.link = true;
    // The directory does not exist yet; saving makes it.
    REQUIRE(takt4::settings::save(in, path));
    REQUIRE(std::filesystem::exists(path));

    const Settings out = takt4::settings::load(path);
    CHECK(out.machine.deviceName == "MOTU Pro Audio");
    CHECK(out.machine.channel == 6);
    CHECK_THAT(out.machine.inputGainDb, WithinAbs(12.0, 1e-9));
    CHECK_THAT(takt4::settings::fromJson(R"({"machine": {"inputGainDb": 99}})").machine.inputGainDb,
               WithinAbs(takt4::audio::kMaxInputGainDb, 1e-9));
    CHECK_THAT(
        takt4::settings::fromJson(R"({"machine": {"inputGainDb": -99}})").machine.inputGainDb,
        WithinAbs(takt4::audio::kMinInputGainDb, 1e-9));
    CHECK_THAT(takt4::settings::fromJson(R"({"machine": {}})").machine.inputGainDb,
               WithinAbs(0.0, 1e-9));
    REQUIRE_FALSE(out.preset.outputs.empty());
    CHECK(out.preset.outputs.front().kind == takt4::output::OutputTarget::Kind::Link);
    CHECK(out.preset.outputs.front().enabled);
}

TEST_CASE("a missing or unreadable settings file is not an error", "[settings]") {
    const TempDir dir;
    const Settings missing = takt4::settings::load(dir.path() / "there-is-no-file.json");
    CHECK(missing.machine.deviceName.empty());
    CHECK(takt4::settings::loadChecked(dir.path() / "there-is-no-file.json").status ==
          takt4::settings::LoadStatus::Missing);

    // A directory where a file should be: openable as neither.
    CHECK(takt4::settings::load(dir.path()).machine.deviceName.empty());
    CHECK(takt4::settings::loadChecked(dir.path()).status ==
          takt4::settings::LoadStatus::Unreadable);
    CHECK(takt4::settings::load({}).machine.deviceName.empty());
    CHECK_FALSE(takt4::settings::save(Settings{}, {}));

    // Half a file, as a crash mid-write used to leave. `load` still opens on the defaults —
    // that is what keeps the app starting — but it is **not** the same answer as a missing
    // file any more, because the next thing that happened to one of these was a save of those
    // defaults over it. See "a damaged settings file is kept, never saved over".
    const std::filesystem::path truncated = dir.path() / "half.json";
    write(truncated, R"({"machine": {"deviceName": "MOTU)");
    CHECK(takt4::settings::load(truncated).machine.deviceName.empty());
    const takt4::settings::Loaded checked = takt4::settings::loadChecked(truncated);
    CHECK(checked.status == takt4::settings::LoadStatus::Corrupt);
    CHECK_FALSE(checked.problem.empty());

    // And the empty file a crash in the old truncate-then-write save produced, said plainly.
    const std::filesystem::path empty = dir.path() / "empty.json";
    write(empty, "");
    const takt4::settings::Loaded nothing = takt4::settings::loadChecked(empty);
    CHECK(nothing.status == takt4::settings::LoadStatus::Corrupt);
    CHECK(nothing.problem == "it is empty");
}

namespace {

std::string readBytes(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

/// Every file in `dir` whose name starts with `prefix`.
std::vector<std::filesystem::path> filesStarting(const std::filesystem::path& dir,
                                                 const std::string& prefix) {
    std::vector<std::filesystem::path> found;
    for (const auto& entry : std::filesystem::directory_iterator(dir)) {
        if (entry.path().filename().string().rfind(prefix, 0) == 0) {
            found.push_back(entry.path());
        }
    }
    return found;
}

} // namespace

TEST_CASE("a damaged settings file is kept, never saved over", "[settings]") {
    // The failure as it happened: a file that would not parse — a trailing comma from a
    // hand edit, or half a file from a crash — loaded as the **defaults** with no message, and
    // the save on the way out then wrote those defaults over it. A rig that was one comma away
    // from loading was gone.
    const TempDir dir;
    const std::filesystem::path file = dir.path() / "settings.json";
    const std::string damaged =
        R"({"machine": {"deviceName": "MOTU Pro Audio"}, "preset": {"link": true,}})";
    write(file, damaged);

    const takt4::settings::Startup startup = takt4::settings::openAtStartup(file, file);
    // Started, on the defaults — there is no backup to fall back to.
    CHECK(startup.settings.machine.deviceName.empty());
    CHECK(startup.writable);
    // Said, naming what happened and where the file went.
    CHECK(startup.notice.find("settings.json is damaged") != std::string::npos);
    CHECK(startup.notice.find("default settings") != std::string::npos);
    CHECK(startup.notice.find("settings.json.corrupt-") != std::string::npos);

    // And the damaged bytes are still on disk, byte for byte, under a name no save will use.
    CHECK_FALSE(std::filesystem::exists(file));
    const std::vector<std::filesystem::path> kept = filesStarting(dir.path(), "settings.json.corrupt-");
    REQUIRE(kept.size() == 1);
    CHECK(readBytes(kept.front()) == damaged);

    // A save now writes a fresh file and leaves the kept one alone.
    REQUIRE(takt4::settings::save(startup.settings, file));
    CHECK(readBytes(kept.front()) == damaged);
}

TEST_CASE("a damaged file falls back to the copy kept at the last good start", "[settings]") {
    const TempDir dir;
    const std::filesystem::path file = dir.path() / "settings.json";

    // A clean start: the settings load, and the file as it stands is kept beside it.
    Settings rig;
    rig.machine.deviceName = "MOTU Pro Audio";
    rig.preset.link = true;
    REQUIRE(takt4::settings::save(rig, file));
    const takt4::settings::Startup clean = takt4::settings::openAtStartup(file, file);
    CHECK(clean.notice.empty());
    CHECK(clean.settings.machine.deviceName == "MOTU Pro Audio");
    const std::filesystem::path backup = takt4::settings::backupFile(file);
    REQUIRE(std::filesystem::exists(backup));
    CHECK(readBytes(backup) == readBytes(file));

    // The session's own saves do not touch it: the copy worth going back to is the one from
    // before tonight's edits, not the last autosave.
    Settings edited = rig;
    edited.machine.deviceName = "something else";
    REQUIRE(takt4::settings::save(edited, file));
    CHECK(takt4::settings::load(backup).machine.deviceName == "MOTU Pro Audio");

    // Then the file is damaged, and the next start comes up on the kept copy rather than on
    // nothing — and says so.
    write(file, "{\"machine\": ");
    const takt4::settings::Startup recovered = takt4::settings::openAtStartup(file, file);
    CHECK(recovered.settings.machine.deviceName == "MOTU Pro Audio");
    REQUIRE_FALSE(recovered.settings.preset.outputs.empty());
    CHECK(recovered.settings.preset.outputs.front().enabled); // the Link output, switched on
    CHECK(recovered.notice.find("settings.json.bak") != std::string::npos);
    CHECK(filesStarting(dir.path(), "settings.json.corrupt-").size() == 1);
}

TEST_CASE("a settings file from a newer takt4 is read, and not saved over", "[settings]") {
    // What a takt4 does not know it leaves out of what it writes, so the first autosave of an
    // older one stripped a newer one's file — its timing source, its latencies, its CDJ settings —
    // and the next start replaced the backup with the stripped file too.
    const TempDir dir;
    const std::filesystem::path file = dir.path() / "settings.json";
    const std::string newer =
        R"({"version": 7, "machine": {"deviceName": "MOTU Pro Audio", "somethingNew": 7}})";
    write(file, newer);

    CHECK(takt4::settings::loadChecked(file).version == 7);
    const takt4::settings::Startup startup = takt4::settings::openAtStartup(file, file);
    // Read, as far as it is understood.
    CHECK(startup.settings.machine.deviceName == "MOTU Pro Audio");
    // Not written by takt4 without being asked, and said.
    CHECK_FALSE(startup.writable);
    INFO(startup.notice);
    // What it means first: the status line shows two lines of it.
    CHECK(
        startup.notice.find("settings.json is from a newer takt4, so changes here are not saved by "
                            "themselves.") == 0);
    CHECK(startup.notice.find("settings format 7") != std::string::npos);
    CHECK(startup.notice.find("SAVE saves them, and keeps that file beside the new one") !=
          std::string::npos);
    CHECK_FALSE(startup.bytes); // nothing known of it, so a SAVE does keep it
    CHECK(readBytes(file) == newer);
    // The copy kept at a good start is the file as it is, unknown fields and all.
    CHECK(readBytes(takt4::settings::backupFile(file)) == newer);
}

TEST_CASE("a start after a session that ended at once keeps the copy from the start before it",
          "[settings]") {
    // The copy taken at every good start is what to go back to — and a file that made takt4 fall
    // over at once still reads, so the next start replaced the copy with it.
    const TempDir dir;
    const std::filesystem::path file = dir.path() / "settings.json";
    Settings rig;
    rig.machine.deviceName = "the rig as it was";
    REQUIRE(takt4::settings::save(rig, file));
    (void)takt4::settings::openAtStartup(file, file);
    const std::filesystem::path backup = takt4::settings::backupFile(file);
    REQUIRE(takt4::settings::load(backup).machine.deviceName == "the rig as it was");

    rig.machine.deviceName = "what it fell over on";
    REQUIRE(takt4::settings::save(rig, file));
    const takt4::settings::Startup after = takt4::settings::openAtStartup(file, file, true);
    CHECK(after.settings.machine.deviceName == "what it fell over on");
    CHECK(takt4::settings::load(backup).machine.deviceName == "the rig as it was");
    // A start after one that settled takes the copy as usual.
    (void)takt4::settings::openAtStartup(file, file);
    CHECK(takt4::settings::load(backup).machine.deviceName == "what it fell over on");
}

TEST_CASE("two rules with one id in a file are given an id each", "[settings]") {
    // Kept as written, the second was a rule shown nowhere as a mistake: a mute or a control
    // surface aimed at it by id reached the first. The first keeps its id — what was aimed at it
    // found the first — and the second, or one with none, is given a fresh one.
    const Settings loaded = takt4::settings::fromJson(
        R"({"preset": {"rules": [{"id": "strobe", "name": "first"}, {"id": "strobe", "name": "second"},
                                 {"id": "", "name": "none"}, {"id": "wash", "name": "wash"}]}})");
    REQUIRE(loaded.preset.rules.size() == 4);
    CHECK(loaded.preset.rules[0].id == "strobe");
    CHECK(loaded.preset.rules[1].id != "strobe");
    CHECK(loaded.preset.rules[1].id.rfind("r-", 0) == 0);
    CHECK_FALSE(loaded.preset.rules[2].id.empty());
    CHECK(loaded.preset.rules[2].id != loaded.preset.rules[1].id);
    CHECK(loaded.preset.rules[3].id == "wash");
}

TEST_CASE("a rule a newer takt4 wrote is said at the start, switched off", "[settings]") {
    const TempDir dir;
    const std::filesystem::path file = dir.path() / "settings.json";
    write(file, R"({"version": 2, "preset": {"rules": [{"id": "a", "trigger": "on-eclipse"},
                                                       {"id": "b"}]}})");
    const takt4::settings::Startup startup = takt4::settings::openAtStartup(file, file);
    INFO(startup.notice);
    CHECK(startup.writable);
    CHECK(startup.notice.find("A rule was written by a newer takt4") != std::string::npos);
    REQUIRE(startup.settings.preset.rules.size() == 2);
    CHECK_FALSE(startup.settings.preset.rules[0].enabled);
    CHECK(startup.settings.preset.rules[1].enabled);
}

TEST_CASE("a settings file nested deeper than any takt4 writes is damaged, not a crash",
          "[settings]") {
    // A couple of hundred kilobytes of brackets where the rules go. They parse — and the rules
    // were then written out as text to be read again, which goes down a level per call and ran
    // out of stack: IMPORT ended takt4, and as the rig's own file every launch did.
    const TempDir dir;
    const std::filesystem::path file = dir.path() / "settings.json";
    std::string deep = R"({"version": 2, "preset": {"rules": )";
    deep.append(100000, '[');
    deep.append(100000, ']');
    deep += "}}";
    write(file, deep);

    std::string problem;
    CHECK_FALSE(takt4::settings::parse(deep, problem).has_value());
    INFO(problem);
    CHECK(problem.find("nested more than 64 levels deep") != std::string::npos);
    const takt4::settings::Startup startup = takt4::settings::openAtStartup(file, file);
    INFO(startup.notice);
    CHECK(startup.notice.find("is damaged") != std::string::npos);
    CHECK(startup.notice.find("nested more than 64 levels deep") != std::string::npos);
    // And the most a file of takt4's own nests is well inside it.
    Settings rig;
    rig.preset.rules.push_back(takt4::trigger::Rule::Config{});
    CHECK(takt4::settings::parse(takt4::settings::toJson(rig), problem).has_value());
}

TEST_CASE("a settings file of this format or an older one opens to be saved as before",
          "[settings]") {
    const TempDir dir;
    const std::filesystem::path file = dir.path() / "settings.json";
    const auto opens = [&](const std::string& text, int version) {
        INFO(text);
        write(file, text);
        CHECK(takt4::settings::loadChecked(file).version == version);
        const takt4::settings::Startup startup = takt4::settings::openAtStartup(file, file);
        CHECK(startup.writable);
        CHECK(startup.notice.empty());
        CHECK(startup.settings.machine.deviceName == "MOTU Pro Audio");
    };
    opens(R"({"version": 4, "machine": {"deviceName": "MOTU Pro Audio"}})", 4);
    opens(R"({"version": 3, "machine": {"deviceName": "MOTU Pro Audio"}})", 3);
    opens(R"({"version": 2, "machine": {"deviceName": "MOTU Pro Audio"}})", 2);
    opens(R"({"version": 1, "machine": {"deviceName": "MOTU Pro Audio"}})", 1);
    // Every file before the version was read: some said 1, the oldest nothing.
    opens(R"({"machine": {"deviceName": "MOTU Pro Audio"}})", 1);
    // A version that is not a whole number says nothing.
    opens(R"({"version": "3", "machine": {"deviceName": "MOTU Pro Audio"}})", 1);
    opens(R"({"version": 3.5, "machine": {"deviceName": "MOTU Pro Audio"}})", 1);

    // And what is saved says the format it is in, so a takt4 older still can be told.
    REQUIRE(takt4::settings::save(Settings{}, file));
    CHECK(takt4::settings::loadChecked(file).version == takt4::settings::kFormatVersion);
    // 3 since the CDJs' card kept its hardware address and name, which a takt4 of format 2 would
    // leave out of what it saved; 4 since `phraseBars` and `ruleRemoteFolded`; 5 since
    // `startListening` and `eventLog`; 6 since `inputGainDb`.
    CHECK(takt4::settings::kFormatVersion == 6);
}

namespace {

/// Every key `node` holds, as a path: "machine.deviceName", "preset.rules[].id".
void keysOf(const nlohmann::json& node, const std::string& at, std::set<std::string>& keys) {
    if (node.is_object()) {
        for (const auto& [key, value] : node.items()) {
            const std::string path = at.empty() ? key : at + "." + key;
            keys.insert(path);
            keysOf(value, path, keys);
        }
    } else if (node.is_array()) {
        for (const nlohmann::json& element : node) {
            keysOf(element, at + "[]", keys);
        }
    }
}

} // namespace

TEST_CASE("every key the settings file holds is one its format number says", "[settings]") {
    // 1.8.0 added `phraseBars` and `ruleRemoteFolded` and the format stayed 3, so a 1.7 takt4 took
    // such a file for its own, and its save left them out. **A key added is a new format**: when
    // this fails, bump `kFormatVersion` and write the new key here with it.
    Settings settings;
    takt4::trigger::Rule::Config rule;
    rule.id = "r";
    rule.followUps.emplace_back();
    settings.preset.rules = {rule};
    takt4::dmx::Fixture par = takt4::dmx::fixtureFromMode("par", 1, 0, 1);
    par.id = "f";
    settings.preset.fixtures = {par};
    std::set<std::string> keys;
    keysOf(nlohmann::json::parse(takt4::settings::toJson(settings)), "", keys);
    REQUIRE(takt4::settings::kFormatVersion == 6);
    const std::set<std::string> format6 = {
        "machine",
        "machine.channel",
        "machine.deviceName",
        "machine.eventLog",
        "machine.hostApiName",
        "machine.inputGainDb",
        "machine.inputsFolded",
        "machine.midiBindings",
        "machine.midiClockInPort",
        "machine.midiClockObeyStartStop",
        "machine.midiClockPort",
        "machine.midiControlPort",
        "machine.mono",
        "machine.oscControlEnabled",
        "machine.oscControlLocalOnly",
        "machine.oscControlPort",
        "machine.oscRemoteFrom",
        "machine.oscRemoteSetup",
        "machine.outputsFolded",
        "machine.patchSectionsFolded",
        "machine.proLinkFollow",
        "machine.proLinkInterface",
        "machine.proLinkInterfaceMac",
        "machine.proLinkInterfaceName",
        "machine.ruleLogHeight",
        "machine.ruleLogOpen",
        "machine.ruleRemoteFolded",
        "machine.ruleSectionsFolded",
        "machine.startListening",
        "machine.timingSource",
        "preset",
        "preset.decoder",
        "preset.fixtures",
        "preset.fixtures[].address",
        "preset.fixtures[].channels",
        "preset.fixtures[].enabled",
        "preset.fixtures[].id",
        "preset.fixtures[].name",
        "preset.fixtures[].parked",
        "preset.fixtures[].universe",
        "preset.link",
        "preset.meters",
        "preset.oscPrefix",
        "preset.outputs",
        "preset.phraseBars",
        "preset.rules",
        "preset.rules[].address",
        "preset.rules[].conditions",
        "preset.rules[].conditions.cooldownSeconds",
        "preset.rules[].conditions.intensities",
        "preset.rules[].conditions.maxBpm",
        "preset.rules[].conditions.minBpm",
        "preset.rules[].conditions.minConfidence",
        "preset.rules[].conditions.probability",
        "preset.rules[].conditionsOn",
        "preset.rules[].cooldownSeconds",
        "preset.rules[].enabled",
        "preset.rules[].every",
        "preset.rules[].followUps",
        "preset.rules[].followUps[].delayBeats",
        "preset.rules[].followUps[].delaySeconds",
        "preset.rules[].followUps[].unit",
        "preset.rules[].followUps[].value",
        "preset.rules[].id",
        "preset.rules[].name",
        "preset.rules[].onBeat",
        "preset.rules[].seed",
        "preset.rules[].segments",
        "preset.rules[].send",
        "preset.rules[].sendValue",
        "preset.rules[].trigger",
        "preset.rules[].value",
        "preset.rules[].value.high",
        "preset.rules[].value.kind",
        "preset.rules[].value.low",
        "preset.rules[].value.noRepeatWithin",
        "preset.rules[].value.pool",
        "preset.rules[].value.seed",
        "preset.tempo",
        "preset.tempo.confidenceThreshold",
        "preset.tempo.keepOctaveShift",
        "preset.tempo.latencyOffsetSeconds",
        "preset.tempo.maxBpm",
        "preset.tempo.minBpm",
        "preset.tempo.octaveFold",
        "preset.timing",
        "preset.timing.beatsPerBar",
        "preset.timing.latencySeconds",
        "preset.timing.latencySeconds.link",
        "preset.timing.latencySeconds.midiClock",
        "preset.timing.latencySeconds.proLink",
        "version",
    };
    std::string written;
    for (const std::string& key : keys) {
        written += "        \"" + key + "\",\n";
    }
    INFO("the keys written:\n" << written);
    CHECK(keys == format6);
}

TEST_CASE("a rig read from another folder is not given up for one that cannot be read there",
          "[settings]") {
    // A Mac app that has been moved reads the rig it kept in the per-user folder, once. Damaged or
    // in use there, takt4 looked for its copy beside the app, where there is none, and saved the
    // defaults beside the app at once: the real rig was never read again.
    const TempDir dir;
    const std::filesystem::path there = dir.path() / "library" / "settings.json";
    const std::filesystem::path here = dir.path() / "applications" / "settings.json";
    std::filesystem::create_directories(here.parent_path());
    takt4::settings::Settings rig;
    rig.preset.tempo.minBpm = 91.0;
    REQUIRE(takt4::settings::save(rig, there));

    SECTION("read: as it is, to be written here") {
        const takt4::settings::Startup startup = takt4::settings::openAtStartup(here, there);
        CHECK(startup.settings.preset.tempo.minBpm == 91.0);
        CHECK(startup.writable);
        CHECK(startup.notice.empty());
    }
    SECTION("damaged: the copy kept beside it") {
        REQUIRE(takt4::settings::save(rig, takt4::settings::backupFile(there)));
        std::ofstream(there, std::ios::trunc) << "{ \"version\": 5, ";
        const takt4::settings::Startup startup = takt4::settings::openAtStartup(here, there);
        INFO(startup.notice);
        CHECK(startup.settings.preset.tempo.minBpm == 91.0);
        CHECK(startup.recovered);
        CHECK(startup.notice.find("settings.json.bak") != std::string::npos);
    }
    SECTION("damaged, and copied beside the app only: that one") {
        REQUIRE(takt4::settings::save(rig, takt4::settings::backupFile(here)));
        std::ofstream(there, std::ios::trunc) << "{ \"version\": 5, ";
        CHECK(takt4::settings::openAtStartup(here, there).settings.preset.tempo.minBpm == 91.0);
    }
    SECTION("not to be opened: nothing is written here unasked") {
        // A folder of that name is a file nothing can open, on every system.
        std::filesystem::remove(there);
        std::filesystem::create_directories(there);
        REQUIRE(takt4::settings::save(rig, takt4::settings::backupFile(there)));
        const takt4::settings::Startup startup =
            takt4::settings::openAtStartup(here, there, false, std::chrono::milliseconds{0});
        INFO(startup.notice);
        CHECK_FALSE(startup.writable);
        CHECK(startup.settings.preset.tempo.minBpm == 91.0);
        CHECK(startup.notice.find("could not be opened") != std::string::npos);
        CHECK(startup.notice.find("leaves that file in") != std::string::npos);
        CHECK_FALSE(std::filesystem::exists(here));
    }
}

TEST_CASE("a launch rewrites the settings file only to keep a recovery", "[settings]") {
    // Any notice was taken for a recovery, and one about rules a newer takt4 wrote is said over a
    // file that read: the launch rewrote it with those rules switched off.
    const TempDir dir;
    const std::filesystem::path file = dir.path() / "settings.json";
    write(file, R"({"version": 4, "preset": {"rules": [{"id": "a", "trigger": "on-eclipse"}]}})");
    const takt4::settings::Startup read = takt4::settings::openAtStartup(file, file);
    REQUIRE_FALSE(read.notice.empty());
    CHECK_FALSE(read.recovered);
    write(file, R"({"version": 4, "machine": )");
    const takt4::settings::Startup damaged = takt4::settings::openAtStartup(file, file);
    CHECK(damaged.recovered);
}

TEST_CASE("the CDJs' network card is saved with its address, hardware address and name, and read "
          "back as it was written",
          "[settings]") {
    const TempDir dir;
    const std::filesystem::path file = dir.path() / "settings.json";
    Settings rig;
    rig.machine.proLinkInterface = "169.254.20.7";
    rig.machine.proLinkInterfaceMac = "00:1b:21:3a:4c:5d";
    // Whatever a name may hold once it is fit to show: emoji, quotes, a backslash, another
    // script, right-to-left text.
    rig.machine.proLinkInterfaceName = "\xF0\x9F\x8E\xA7 \"DJ\" \\ LAN \xD7\xA9\xD7\xA7\xD7\xA2 "
                                       "\xE3\x82\xA4\xE3\x83\xBC\xE3\x82\xB5";
    REQUIRE(takt4::settings::save(rig, file));
    const Settings back = takt4::settings::load(file);
    CHECK(back.machine.proLinkInterface == rig.machine.proLinkInterface);
    CHECK(back.machine.proLinkInterfaceMac == rig.machine.proLinkInterfaceMac);
    CHECK(back.machine.proLinkInterfaceName == rig.machine.proLinkInterfaceName);
    // In a format that has them: 3 or later.
    CHECK(takt4::settings::loadChecked(file).version >= 3);

    // Kept although it is no card here: the settings beside a takt4 on a shared drive are every
    // computer's that runs it, and the card is still on the one it was picked on.
    rig.machine.proLinkInterface = "10.9.9.9";
    REQUIRE(takt4::settings::save(rig, file));
    CHECK(takt4::settings::load(file).machine.proLinkInterface == "10.9.9.9");
}

TEST_CASE("a CDJ card written by hand is read as takt4 writes it, and what is not one is none",
          "[settings]") {
    const auto read = [](const std::string& address, const std::string& mac,
                         const std::string& name) {
        return takt4::settings::fromJson(R"({"version": 3, "machine": {"proLinkInterface": ")" +
                                         address + R"(", "proLinkInterfaceMac": ")" + mac +
                                         R"(", "proLinkInterfaceName": ")" + name + R"("}})")
            .machine;
    };
    // Leading zeros, which one system's parser reads and another's refuses: written plainly.
    auto machine = read("010.000.020.007", "00-1B-21-3A-4C-5D", "DJ LAN");
    CHECK(machine.proLinkInterface == "10.0.20.7");
    // A hardware address with dashes or in capitals: as takt4 writes one.
    CHECK(machine.proLinkInterfaceMac == "00:1b:21:3a:4c:5d");
    CHECK(machine.proLinkInterfaceName == "DJ LAN");
    // A hardware address that is not one, or all zeros: none — found by its address alone.
    machine = read("10.0.20.7", "00:1b:21:3a:4c", "DJ LAN");
    CHECK(machine.proLinkInterface == "10.0.20.7");
    CHECK(machine.proLinkInterfaceMac.empty());
    CHECK(read("10.0.20.7", "00:00:00:00:00:00", "").proLinkInterfaceMac.empty());
    CHECK(read("10.0.20.7", "zz:1b:21:3a:4c:5d", "").proLinkInterfaceMac.empty());
    // An address that is not one: no card picked at all — nor its hardware address or name.
    for (const char* bad : {"169.254.20", "169.254.20.7.1", "169.254.20.256", "eth0", "",
                            " 169.254.20.7", "169.254.20.7 ", "-1.0.0.0", "1..2.3"}) {
        INFO(bad);
        machine = read(bad, "00:1b:21:3a:4c:5d", "DJ LAN");
        CHECK(machine.proLinkInterface.empty());
        CHECK(machine.proLinkInterfaceMac.empty());
        CHECK(machine.proLinkInterfaceName.empty());
    }
    // A name holding what JSON can carry and a screen cannot is the window's to make fit, and
    // read as it is.
    CHECK(read("10.0.20.7", "", "DJ\\nLAN").proLinkInterfaceName == "DJ\nLAN");
    // A file from before the hardware address and name were kept: the card by its address.
    const Settings older = takt4::settings::fromJson(
        R"({"version": 2, "machine": {"proLinkInterface": "169.254.20.7"}})");
    CHECK(older.machine.proLinkInterface == "169.254.20.7");
    CHECK(older.machine.proLinkInterfaceMac.empty());
    CHECK(older.machine.proLinkInterfaceName.empty());
}

#if defined(_WIN32)
TEST_CASE("a settings file another program holds is not saved over", "[settings]") {
    // Locked, not damaged: a sync client or an editor with it open. The contents may be
    // perfectly good, so the startup must not replace them.
    const TempDir dir;
    const std::filesystem::path file = dir.path() / "settings.json";
    Settings rig;
    rig.machine.deviceName = "MOTU Pro Audio";
    REQUIRE(takt4::settings::save(rig, file));

    const HANDLE held = CreateFileW(file.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING,
                                    FILE_ATTRIBUTE_NORMAL, nullptr);
    REQUIRE(held != INVALID_HANDLE_VALUE);
    const takt4::settings::Startup startup = takt4::settings::openAtStartup(file, file);
    CHECK_FALSE(startup.writable);
    CHECK(startup.notice.find("could not be opened") != std::string::npos);
    CloseHandle(held);

    // Still there, still whole.
    CHECK(takt4::settings::load(file).machine.deviceName == "MOTU Pro Audio");
}
#endif

TEST_CASE("a save replaces the file whole and leaves nothing beside it", "[settings]") {
    const TempDir dir;
    const std::filesystem::path file = dir.path() / "settings.json";
    Settings first;
    first.machine.deviceName = "first";
    REQUIRE(takt4::settings::save(first, file));
    Settings second;
    second.machine.deviceName = "second";
    REQUIRE(takt4::settings::save(second, file));

    CHECK(takt4::settings::load(file).machine.deviceName == "second");
    // The temporary the bytes went to first has become the file; nothing is left over.
    CHECK_FALSE(std::filesystem::exists(dir.path() / "settings.json.tmp"));
    CHECK(filesStarting(dir.path(), "settings.json").size() == 1);
}

TEST_CASE("a save that cannot finish leaves the old file as it was", "[settings]") {
    // The failure the atomic save exists for, made to happen on purpose: the temporary cannot
    // be created (a folder is squatting on its name), so nothing is written. The old save
    // truncated the real file *first*, and any failure after that was an empty file.
    const TempDir dir;
    const std::filesystem::path file = dir.path() / "settings.json";
    Settings good;
    good.machine.deviceName = "MOTU Pro Audio";
    REQUIRE(takt4::settings::save(good, file));
    const std::string before = readBytes(file);

    std::filesystem::create_directories(dir.path() / "settings.json.tmp");
    Settings other;
    other.machine.deviceName = "never written";
    CHECK_FALSE(takt4::settings::save(other, file));
    CHECK(readBytes(file) == before);
}

#if defined(_WIN32)
namespace {

/// The environment variable that turns this test binary into the child of the test below.
constexpr const char* kSaveLoopVariable = "TAKT4_TEST_SAVE_LOOP";

/// A rig big enough that writing it takes long enough to be interrupted — a few hundred
/// kilobytes, as a show with every rule written out really is.
Settings bigRig(const std::string& name, std::size_t rules) {
    Settings rig;
    rig.machine.deviceName = name;
    for (std::size_t i = 0; i < rules; ++i) {
        takt4::trigger::Rule::Config rule;
        rule.id = name + "-" + std::to_string(i);
        rule.name = "rule " + std::to_string(i) + " of the rig called " + name;
        rule.address = "/composition/layers/" + std::to_string(i % 8 + 1) + "/clips/{}/connect";
        rig.preset.rules.push_back(rule);
    }
    return rig;
}

std::string environment(const char* name) {
    char* value = nullptr;
    std::size_t size = 0;
    if (_dupenv_s(&value, &size, name) != 0 || value == nullptr) {
        return {};
    }
    const std::string out(value);
    std::free(value);
    return out;
}

} // namespace

TEST_CASE("settings save loop child of the kill test", "[.child]") {
    // Hidden: only ever run by "a save killed half way through leaves a whole file", which
    // starts this binary again with the variable set and then kills it at random.
    const std::string where = environment(kSaveLoopVariable);
    if (where.empty()) {
        SKIP("run only as the child of the kill test");
    }
    const std::filesystem::path file(where);
    const std::string a = takt4::settings::toJson(bigRig("A", 600));
    const std::string b = takt4::settings::toJson(bigRig("B", 400));
    REQUIRE(takt4::settings::saveText(a, file));
    // Tells the parent the first save has landed, so a kill from here on is a kill mid-loop.
    write(file.parent_path() / "child-started", "1");
    for (;;) {
        (void)takt4::settings::saveText(b, file);
        (void)takt4::settings::saveText(a, file);
    }
}

TEST_CASE("a save killed half way through leaves a whole file", "[settings]") {
    // **The effect, not the mechanism.** A real process saving a real rig in a loop, killed
    // with TerminateProcess at a random moment, twenty times — and after every one the file
    // must parse and be one of the two rigs, whole. The old truncate-and-rewrite save fails
    // this within the first few kills: a kill mid-write leaves a prefix of the JSON, which is
    // exactly what a power cut while saving would do.
    const TempDir dir;
    const std::filesystem::path file = dir.path() / "settings.json";
    const std::filesystem::path started = dir.path() / "child-started";

    wchar_t self[MAX_PATH] = {};
    REQUIRE(GetModuleFileNameW(nullptr, self, MAX_PATH) > 0);
    std::wstring command = L"\"" + std::wstring(self) +
                           L"\" \"settings save loop child of the kill test\"";
    REQUIRE(SetEnvironmentVariableA(kSaveLoopVariable, file.string().c_str()) != 0);

    std::mt19937 random(20260923);
    std::uniform_int_distribution<int> delayMs(0, 40);
    int killedMidLoop = 0;
    for (int round = 0; round < 20; ++round) {
        std::error_code ignored;
        std::filesystem::remove(started, ignored);
        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        PROCESS_INFORMATION child{};
        std::wstring mutableCommand = command;
        REQUIRE(CreateProcessW(nullptr, mutableCommand.data(), nullptr, nullptr, FALSE,
                               CREATE_NO_WINDOW, nullptr, nullptr, &startup, &child) != 0);
        // Up to ten seconds for the child to come up and make its first save.
        for (int wait = 0; wait < 1000 && !std::filesystem::exists(started); ++wait) {
            Sleep(10);
        }
        const bool running = std::filesystem::exists(started);
        if (running) {
            Sleep(static_cast<DWORD>(delayMs(random)));
            ++killedMidLoop;
        }
        TerminateProcess(child.hProcess, 1);
        WaitForSingleObject(child.hProcess, INFINITE);
        CloseHandle(child.hThread);
        CloseHandle(child.hProcess);
        REQUIRE(running);

        INFO("round " << round);
        const takt4::settings::Loaded loaded = takt4::settings::loadChecked(file);
        REQUIRE(loaded.status == takt4::settings::LoadStatus::Loaded);
        const std::size_t rules = loaded.settings.preset.rules.size();
        CHECK((rules == 600 || rules == 400));
        CHECK(loaded.settings.machine.deviceName == (rules == 600 ? "A" : "B"));
    }
    SetEnvironmentVariableA(kSaveLoopVariable, nullptr);
    CHECK(killedMidLoop == 20);
}
#endif

namespace {

/// Clears `TAKT4_SETTINGS_DIR` for as long as it lives, and puts it back. Every test process
/// is given one (tests/support/crt_dialogs.cpp); the two tests below are about where the
/// program itself keeps its settings, so they ask with it gone.
class NoSettingsFolder {
public:
    NoSettingsFolder() {
#if defined(_WIN32)
        wchar_t* value = nullptr;
        std::size_t size = 0;
        if (_wdupenv_s(&value, &size, L"TAKT4_SETTINGS_DIR") == 0 && value != nullptr) {
            saved_ = value;
            std::free(value);
        }
        _wputenv_s(L"TAKT4_SETTINGS_DIR", L"");
#else
        // Linux too: it did nothing here, so the process's own test folder stayed named and the
        // test below asked after a folder nobody had made (the first linux-tsan run to reach it,
        // 2026-09-30).
        if (const char* value = std::getenv("TAKT4_SETTINGS_DIR"); value != nullptr) {
            saved_ = value;
            had_ = true;
        }
        ::unsetenv("TAKT4_SETTINGS_DIR");
#endif
    }
    ~NoSettingsFolder() {
#if defined(_WIN32)
        if (!saved_.empty()) {
            _wputenv_s(L"TAKT4_SETTINGS_DIR", saved_.c_str());
        }
#else
        if (had_) {
            ::setenv("TAKT4_SETTINGS_DIR", saved_.c_str(), 1);
        }
#endif
    }
    NoSettingsFolder(const NoSettingsFolder&) = delete;
    NoSettingsFolder& operator=(const NoSettingsFolder&) = delete;

private:
#if defined(_WIN32)
    std::wstring saved_;
#else
    std::string saved_;
    bool had_ = false;
#endif
};

} // namespace

TEST_CASE("the settings file lives beside the program", "[settings]") {
    // What makes takt4 something an operator can copy onto a stick: the settings travel
    // with the executable rather than staying in a profile on one machine.
    const NoSettingsFolder programs;
    const std::filesystem::path file = takt4::settings::settingsFile();
    if (file.empty()) {
        SKIP("this environment names neither an executable nor a config directory");
    }
    CHECK(file.is_absolute());
    CHECK(file.filename() == "settings.json");
    CHECK(file.parent_path() == takt4::settings::settingsDirectory());

    // This test binary is the program, so its own directory is the answer — and finding an
    // executable in there is what shows the path came from the running program rather than
    // from an environment variable, which is the whole change.
    std::error_code code;
    const std::filesystem::path directory = takt4::settings::settingsDirectory();
    REQUIRE(std::filesystem::is_directory(directory, code));
    bool foundAnExecutable = false;
    for (const auto& entry : std::filesystem::directory_iterator(directory, code)) {
        // Named rather than extension-matched, so this reads the same on a platform where an
        // executable has no extension at all.
        if (entry.path().stem().string().starts_with("takt4")) {
            foundAnExecutable = true;
            break;
        }
    }
    CHECK(foundAnExecutable);
}

TEST_CASE("a macOS app counts as being in the folder its bundle is in", "[settings]") {
    // On a Mac takt4 is takt4.app, and the executable sits three folders inside it. The folder
    // the operator put the app in is the one beside it; inside the bundle is not theirs to keep
    // a rig in, and writing there breaks the app's signature.
    using takt4::settings::programFolder;
    const std::filesystem::path stick = std::filesystem::path("Volumes") / "SHOW";
    CHECK(programFolder(stick / "takt4.app" / "Contents" / "MacOS" / "takt4") == stick);
    // Anything else is its own folder: a bare executable, and a folder that only looks partly
    // like a bundle.
    CHECK(programFolder(stick / "takt4") == stick);
    CHECK(programFolder(stick / "takt4.app" / "MacOS" / "takt4") == stick / "takt4.app" / "MacOS");
    CHECK(programFolder(stick / "takt4" / "Contents" / "MacOS" / "takt4") ==
          stick / "takt4" / "Contents" / "MacOS");
}

#if defined(_WIN32)
TEST_CASE("a folder named for the settings holds them, and the texts ABOUT opens", "[settings]") {
    // What every test process relies on to keep off the show's settings.json — and set the way
    // a test sets a variable, through `ScopedVariable`, which used to write only the process's
    // block: `_wdupenv_s` reads the C runtime's copy and went on seeing the old folder. And the
    // texts ABOUT writes out go inside that folder rather than to the `%TEMP%\takt4` the real
    // takt4 uses.
    const TempDir folder;
    const takt4::test::ScopedVariable named("TAKT4_SETTINGS_DIR", folder.path().string().c_str());
    CHECK(takt4::settings::settingsDirectory() == folder.path());
    CHECK(takt4::settings::settingsFile() == folder.path() / "settings.json");
    CHECK(takt4::settings::existingSettingsFile() == folder.path() / "settings.json");
    CHECK(takt4::settings::scratchDirectory() == folder.path() / "texts");
}

TEST_CASE("with no folder named, the texts go to takt4's own temp folder", "[settings]") {
    const NoSettingsFolder programs;
    std::error_code code;
    const std::filesystem::path temp = std::filesystem::temp_directory_path(code);
    REQUIRE_FALSE(code);
    CHECK(takt4::settings::scratchDirectory() == temp / "takt4");
}
#endif

TEST_CASE("a copy in a new folder starts from the defaults, whatever the profile holds",
          "[settings]") {
    // The per-user location is where settings were kept before 2026-09-07, and a file left
    // there was read by every copy started in a folder with none of its own — so each fresh
    // build met that September's rig, "keep BPM in" on among it (2026-10-08). Only the file
    // beside the program is read now. On a machine with an old profile file, as the rig has,
    // this is that case; elsewhere it is the plain one.
    const NoSettingsFolder programs;
    const std::filesystem::path beside = takt4::settings::settingsFile();
    if (beside.empty()) {
        SKIP("this environment names no executable");
    }
    CHECK(takt4::settings::existingSettingsFile() == beside);
    std::error_code code;
    if (!std::filesystem::exists(beside, code)) {
        // Nothing there: the defaults, and "keep BPM in" off among them.
        const takt4::settings::Settings loaded =
            takt4::settings::load(takt4::settings::existingSettingsFile());
        CHECK(loaded.machine.deviceName.empty());
        CHECK_FALSE(loaded.preset.tempo.octaveFold);
    }
}

TEST_CASE("a name this program did not choose cannot stop the file being written", "[settings]") {
    // **The whole of a crash on Stop.** nlohmann refuses to write a string that is not valid
    // UTF-8 by throwing, and half the strings in this file are names takt4 was handed rather
    // than names it made: PortAudio gives a device name as the driver spelled it, RtMidi a
    // port name as the platform did, and neither promises UTF-8. The throw came out of
    // `settings::save` into `ui::run`'s save on the way out, where nothing catches it — so
    // the process died and the operator's whole configuration went with it.
    //
    // `error_handler_t::replace` is the fix: the byte nothing can decode becomes U+FFFD and
    // every other setting in the file survives. 0xB5 is 'µ' in Latin-1 and is not a legal
    // UTF-8 byte on its own; a driver with it in its name is all it took.
    Settings in;
    in.machine.deviceName = "Focusrite \xB5 Interface";
    in.machine.midiClockPort = "Bad \xFF Port";
    in.preset.oscPrefix = "/takt4";

    std::string json;
    REQUIRE_NOTHROW(json = takt4::settings::toJson(in));
    CHECK_FALSE(json.empty());

    // And it is still a settings file: what round-trips is everything but the bytes that
    // could not be decoded.
    const Settings back = takt4::settings::fromJson(json);
    CHECK(back.machine.deviceName.find("Focusrite") != std::string::npos);
    CHECK(back.machine.deviceName.find("Interface") != std::string::npos);
    CHECK(back.preset.oscPrefix == "/takt4");

    SECTION("and it really reaches the disk") {
        const TempDir dir;
        const std::filesystem::path path = dir.path() / "settings.json";
        CHECK(takt4::settings::save(in, path));
        CHECK(std::filesystem::exists(path));
    }

    SECTION("the same for a rule carrying one") {
        // A text value is cut to `Value::kTextCapacity`, and a cut through the middle of a
        // character used to make the same throw from the other end. `Value::ofText` cuts on
        // a boundary now; this holds the two halves of that together.
        Settings withRule;
        takt4::trigger::Rule::Config rule;
        rule.id = "r";
        rule.address = "/deck/{name}";
        takt4::trigger::Generator::Config segment;
        segment.kind = takt4::trigger::GeneratorKind::Fixed;
        segment.fixed = takt4::trigger::Value::ofText(std::string(46, 'a') + "\xC3\xA9");
        rule.segments.push_back(segment);
        withRule.preset.rules.push_back(rule);

        std::string text;
        REQUIRE_NOTHROW(text = takt4::settings::toJson(withRule));
        const Settings read = takt4::settings::fromJson(text);
        REQUIRE(read.preset.rules.size() == 1);
        REQUIRE(read.preset.rules.front().segments.size() == 1);
        // The accented character was the one thing that did not fit, so what comes back is
        // the 46 that did — not a replacement character, because nothing was ever malformed.
        CHECK(read.preset.rules.front().segments.front().fixed.text() == std::string(46, 'a'));
    }
}

TEST_CASE("save reports a failure rather than raising one", "[settings]") {
    // The header promises "false when it could not be written", and both callers depend on
    // it literally: `ui::run` saves after the event loop has returned, where an exception
    // has nowhere to go, and `WindowController::saveNow` is a Slint callback, where one
    // crossing back into the toolkit takes the process with it.
    const Settings in;
    CHECK_FALSE(takt4::settings::save(in, {}));
    // A directory where a file should be: `create_directories` makes the parent, the open
    // then fails, and nothing is raised.
    const TempDir dir;
    const std::filesystem::path occupied = dir.path() / "settings.json";
    std::filesystem::create_directories(occupied);
    CHECK_FALSE(takt4::settings::save(in, occupied));
}

TEST_CASE("the lighting patch survives the round trip", "[settings][dmx]") {
    Settings in;
    takt4::dmx::Fixture wash = takt4::dmx::fixtureFromMode("wash L", 1, 0, 1);
    wash.id = "f-0000000a";
    wash.group = "washes";
    takt4::dmx::Fixture head = takt4::dmx::fixtureFromMode("head 1", 6, 4, 100);
    head.id = "f-0000000b";
    head.group = "heads";
    // Aimed at the floor and away from the audience, which is the whole reason the window
    // exists and the one part of a patch that must not be lost in a file.
    head.panMin = 0.2;
    head.panMax = 0.8;
    head.tiltMin = 0.45;
    head.tiltMax = 0.65;
    head.enabled = false;
    in.preset.fixtures = {wash, head};

    const Settings out = roundTrip(in);
    REQUIRE(out.preset.fixtures.size() == 2);
    CHECK(out.preset.fixtures[0] == wash);
    CHECK(out.preset.fixtures[1] == head);

    SECTION("an unknown role keeps its channel rather than re-addressing everything below it") {
        // Dropping it would move every channel after it up one, silently re-patching the
        // fixture. `Unused` keeps the footprint honest.
        const std::string text = R"({"preset":{"fixtures":[
            {"name":"x","universe":0,"address":1,
             "channels":["red","iris-from-the-future","blue"]}]}})";
        const Settings read = takt4::settings::fromJson(text);
        REQUIRE(read.preset.fixtures.size() == 1);
        REQUIRE(read.preset.fixtures[0].channels.size() == 3);
        CHECK(read.preset.fixtures[0].channels[1] == takt4::dmx::Role::Unused);
        CHECK(takt4::dmx::channelOf(read.preset.fixtures[0], takt4::dmx::Role::Blue) == 3);
    }

    SECTION("a hand-edited address out of range is clamped, not a file that will not open") {
        const std::string text =
            R"({"preset":{"fixtures":[{"name":"x","universe":99999,"address":900,
                "channels":["red"]}]}})";
        const Settings read = takt4::settings::fromJson(text);
        REQUIRE(read.preset.fixtures.size() == 1);
        CHECK(read.preset.fixtures[0].address == 512);
        CHECK(read.preset.fixtures[0].universe == 32767);
    }
}

TEST_CASE("a DMX rule survives the round trip", "[settings][dmx]") {
    Settings in;
    takt4::trigger::Rule::Config rule;
    rule.id = "drop-swing";
    rule.name = "heads on the drop";
    rule.sendKind = takt4::trigger::Message::Kind::Dmx;
    rule.dmx.fixtures = {"heads", "wash L"};
    rule.dmx.effect = takt4::dmx::EffectKind::Position;
    rule.dmx.curve = takt4::dmx::Curve::EaseInOut;
    rule.dmx.unit = takt4::trigger::DelayUnit::Bars;
    rule.dmx.durationBeats = 4.0;
    rule.dmx.pan.kind = takt4::trigger::GeneratorKind::Random;
    rule.dmx.pan.low = 20;
    rule.dmx.pan.high = 80;
    rule.dmx.tilt.kind = takt4::trigger::GeneratorKind::Fixed;
    rule.dmx.tilt.fixed = takt4::trigger::Value::ofInt(40);

    // A fade out two bars later.
    takt4::trigger::FollowUp down;
    down.unit = takt4::trigger::DelayUnit::Bars;
    down.delayBeats = 2.0;
    takt4::trigger::DmxFollow fade;
    fade.effect = takt4::dmx::EffectKind::Blackout;
    fade.color = takt4::dmx::Color{16, 32, 48};
    fade.unit = takt4::trigger::DelayUnit::Beats;
    fade.durationBeats = 2.0;
    down.dmx = fade;
    rule.followUps.push_back(down);
    in.preset.rules.push_back(rule);

    const Settings out = roundTrip(in);
    REQUIRE(out.preset.rules.size() == 1);
    const takt4::trigger::Rule::Config& back = out.preset.rules[0];
    CHECK(back.sendKind == takt4::trigger::Message::Kind::Dmx);
    CHECK(back.dmx.fixtures == rule.dmx.fixtures);
    CHECK(back.dmx.effect == takt4::dmx::EffectKind::Position);
    CHECK(back.dmx.curve == takt4::dmx::Curve::EaseInOut);
    CHECK(back.dmx.unit == takt4::trigger::DelayUnit::Bars);
    CHECK(back.dmx.durationBeats == 4.0);
    CHECK(back.dmx.pan.kind == takt4::trigger::GeneratorKind::Random);
    CHECK(back.dmx.pan.low == 20);
    CHECK(back.dmx.pan.high == 80);
    CHECK(back.dmx.tilt.fixed.asInt() == 40);
    REQUIRE(back.followUps.size() == 1);
    REQUIRE(back.followUps[0].dmx.has_value());
    CHECK(back.followUps[0].dmx->effect == takt4::dmx::EffectKind::Blackout);
    CHECK(back.followUps[0].dmx->color == fade.color);
    CHECK(back.followUps[0].dmx->durationBeats == 2.0);

    SECTION("a color palette is a shuffle over a list of hex strings, and nothing more") {
        // The point of reusing the generator machinery: "a random color from my palette,
        // never the same one twice" needed no code of its own, and the file says so.
        Settings palette;
        takt4::trigger::Rule::Config colorful;
        colorful.id = "colors";
        colorful.sendKind = takt4::trigger::Message::Kind::Dmx;
        colorful.dmx.fixtures = {"washes"};
        colorful.dmx.effect = takt4::dmx::EffectKind::Color;
        colorful.dmx.color.kind = takt4::trigger::GeneratorKind::Shuffle;
        colorful.dmx.color.pool = takt4::trigger::Pool::List;
        colorful.dmx.color.values = {takt4::trigger::Value::ofText("#ff2040"),
                                       takt4::trigger::Value::ofText("#20ff80"),
                                       takt4::trigger::Value::ofText("#2040ff")};
        palette.preset.rules.push_back(colorful);

        const std::string text = takt4::settings::toJson(palette);
        CHECK(text.find("#20ff80") != std::string::npos);
        const Settings read = takt4::settings::fromJson(text);
        REQUIRE(read.preset.rules.size() == 1);
        REQUIRE(read.preset.rules[0].dmx.color.values.size() == 3);
        CHECK(read.preset.rules[0].dmx.color.values[1].text() == "#20ff80");
    }
}

TEST_CASE("an Art-Net output survives the round trip through its own text line",
          "[settings][dmx]") {
    Settings in;
    takt4::output::OutputTarget node;
    node.id = "o-000000cc";
    node.name = "truss";
    node.kind = takt4::output::OutputTarget::Kind::ArtNet;
    node.host = "10.0.0.20";
    node.port = takt4::dmx::kArtNetPort;
    node.delaySeconds = 0.04;
    in.preset.outputs.push_back(node);

    const std::string text = takt4::settings::toJson(in);
    CHECK(text.find("truss = artnet 10.0.0.20:6454 +40ms #o-000000cc") != std::string::npos);

    // After the Link output, which every loaded set has first.
    const Settings out = roundTrip(in);
    REQUIRE(out.preset.outputs.size() == 2);
    CHECK(out.preset.outputs[0].kind == takt4::output::OutputTarget::Kind::Link);
    CHECK(out.preset.outputs[1] == node);

    SECTION("a universe list an older build wrote is read and left out") {
        // Every node is fed every universe since 2026-09-25; a file with a list still loads,
        // and the next save writes none.
        const Settings old = takt4::settings::fromJson(
            R"({"version":1,"preset":{"outputs":["truss = artnet 10.0.0.20:6454 u0,1,4 #o-000000cc"]}})");
        REQUIRE(old.preset.outputs.size() == 2);
        CHECK(old.preset.outputs[1].kind == takt4::output::OutputTarget::Kind::ArtNet);
        CHECK(old.preset.outputs[1].host == "10.0.0.20");
        CHECK(takt4::settings::toJson(old).find(" u0") == std::string::npos);
    }
}

TEST_CASE("an OSC output sent takt4's own messages is saved so, and an older file's are not",
          "[settings]") {
    // `OutputTarget::sendsNamespace`, off until asked for: in the
    // output's own line, and off unless that line says otherwise — the dev rig's own file, as it
    // was written, gets none.
    const Settings old = takt4::settings::fromJson(
        R"({"version":1,"preset":{"outputs":["off Link = link #o-57f1d0a7",
            "127.0.0.1:6454 = 127.0.0.1:9000 #o-45c7d6b9"]}})");
    REQUIRE(old.preset.outputs.size() == 2);
    CHECK(old.preset.outputs[1].kind == takt4::output::OutputTarget::Kind::Osc);
    CHECK_FALSE(old.preset.outputs[1].sendsNamespace);
    CHECK(takt4::settings::toJson(old).find("global") == std::string::npos);

    Settings in = old;
    in.preset.outputs[1].sendsNamespace = true;
    CHECK(takt4::settings::toJson(in).find("127.0.0.1:6454 = 127.0.0.1:9000 global #o-45c7d6b9") !=
          std::string::npos);
    const Settings out = roundTrip(in);
    REQUIRE(out.preset.outputs.size() == 2);
    CHECK(out.preset.outputs[1] == in.preset.outputs[1]);

    SECTION("a file from the day it was the other way round keeps its output, and sends it none") {
        const Settings day = takt4::settings::fromJson(
            R"({"version":1,"preset":{"outputs":["winch = 127.0.0.1:9000 rules-only #o-45c7d6b9"]}})");
        REQUIRE(day.preset.outputs.size() == 2); // the Link output first
        CHECK(day.preset.outputs[1].name == "winch");
        CHECK_FALSE(day.preset.outputs[1].sendsNamespace);
        CHECK(takt4::settings::toJson(day).find("rules-only") == std::string::npos);
    }
}

TEST_CASE("a preset written with the British spelling still loads", "[settings][dmx]") {
    // takt4 said "colour" everywhere until 2026-09-16.
    // Three things in a saved preset carried that word — the effect name, a channel's role,
    // and the generator's own key — and a name that does not read back does not fail loudly:
    // it silently becomes the default. A colour rule would have come back as a *fade*, and a
    // fixture's colour wheel as an unused channel. This is the file a rig actually had.
    const TempDir dir;
    const std::filesystem::path path = dir.path() / "settings.json";
    {
        std::ofstream out(path);
        out << R"({
  "version": 1,
  "preset": {
    "fixtures": [
      { "name": "Bedroom RGB", "universe": 5, "address": 70,
        "channels": ["red", "green", "blue", "colour-wheel"],
        "parked": [0, 0, 0, 0], "enabled": true }
    ],
    "rules": [
      { "id": "rule1", "name": "bedroom rgb", "send": "dmx", "trigger": "bar",
        "dmx": { "effect": "colour", "fixtures": ["Bedroom RGB"], "unit": "bars",
                 "durationBeats": 2.0,
                 "colour": { "kind": "fixed", "fixed": "#ff2040", "seed": 1 } } }
    ]
  }
})";
    }

    const takt4::settings::Settings loaded = takt4::settings::load(path);
    REQUIRE(loaded.preset.fixtures.size() == 1);
    CHECK(loaded.preset.fixtures.front().channels.size() == 4);
    CHECK(loaded.preset.fixtures.front().channels.back() == takt4::dmx::Role::ColorWheel);

    REQUIRE(loaded.preset.rules.size() == 1);
    const takt4::trigger::DmxSend& send = loaded.preset.rules.front().dmx;
    CHECK(send.effect == takt4::dmx::EffectKind::Color);
    CHECK(send.color.kind == takt4::trigger::GeneratorKind::Fixed);
    CHECK(send.color.fixed.text() == "#ff2040");

    SECTION("and saving it writes the spelling this build uses") {
        const std::filesystem::path again = dir.path() / "again.json";
        REQUIRE(takt4::settings::save(loaded, again));
        std::ifstream in(again);
        const std::string text((std::istreambuf_iterator<char>(in)),
                               std::istreambuf_iterator<char>());
        CHECK(text.find("colour") == std::string::npos);
        CHECK(text.find("\"color\"") != std::string::npos);
        // And it round-trips, which is the half a spelling check cannot say.
        const takt4::settings::Settings twice = takt4::settings::load(again);
        REQUIRE(twice.preset.rules.size() == 1);
        CHECK(twice.preset.rules.front().dmx.effect == takt4::dmx::EffectKind::Color);
        CHECK(twice.preset.fixtures.front().channels.back() == takt4::dmx::Role::ColorWheel);
    }
}

TEST_CASE("a file routed by name loads routed by id, and a rename afterwards moves nothing",
          "[settings][trigger]") {
    // Every settings file written before outputs and fixtures had ids routes rules by their
    // *names* — and renaming an output broke every rule
    // on it. Such a file has to load exactly as routed as it was, and stop depending on names.
    const std::string text = R"({"preset":{
        "outputs":["deck = 127.0.0.1:7000", "wall = 127.0.0.1:7001"],
        "fixtures":[{"name":"wash L","group":"washes","universe":0,"address":1,
                     "channels":["red","green","blue"]}],
        "rules":[
          {"id":"clips","send":"osc","address":"/clip","outputs":["wall"]},
          {"id":"fade","send":"dmx","dmx":{"fixtures":["wash L","washes"]}}]}})";
    takt4::settings::Settings loaded = takt4::settings::fromJson(text);
    REQUIRE(loaded.preset.outputs.size() == 3); // the Link output, deck, wall
    REQUIRE(loaded.preset.fixtures.size() == 1);
    REQUIRE(loaded.preset.rules.size() == 2);

    const std::string wall = loaded.preset.outputs[2].id;
    const std::string washL = loaded.preset.fixtures[0].id;
    REQUIRE_FALSE(wall.empty());
    REQUIRE_FALSE(washL.empty());
    CHECK(loaded.preset.outputs[1].id != wall);
    CHECK(loaded.preset.rules[0].outputs == std::vector<std::string>{wall});
    CHECK(loaded.preset.rules[1].dmx.fixtures == std::vector<std::string>{washL, "washes"});
    CHECK(takt4::output::resolveOutputs(loaded.preset.rules[0].outputs, loaded.preset.outputs) ==
          0b100);

    // Renamed, the same rules still reach the same things.
    loaded.preset.outputs[2].name = "back wall";
    loaded.preset.fixtures[0].name = "front wash";
    CHECK(takt4::output::resolveOutputs(loaded.preset.rules[0].outputs, loaded.preset.outputs) ==
          0b100);
    CHECK(takt4::dmx::resolveFixtures(loaded.preset.fixtures,
                                      loaded.preset.rules[1].dmx.fixtures) == 0b1);

    SECTION("and the ids are written down, so the next load is the same rig") {
        const takt4::settings::Settings again =
            takt4::settings::fromJson(takt4::settings::toJson(loaded));
        CHECK(again.preset.outputs[2].id == wall);
        CHECK(again.preset.fixtures[0].id == washL);
        CHECK(again.preset.rules[0].outputs == std::vector<std::string>{wall});
    }
}

TEST_CASE("a name in a rule is looked for only among what the file gave no id",
          "[settings][trigger]") {
    // A file this build wrote holds ids everywhere, and its rules point at them; only a file from
    // before ids, or a line typed by hand, names things. Names were looked for on every load: a
    // fixture renamed to a group's label joined that group's rules after a restart, and a rule
    // still naming a deleted output found the next output given that name.
    const std::string text = R"({"preset":{
        "outputs":["deck = 127.0.0.1:7000"],
        "fixtures":[{"name":"wash L","group":"washes","universe":0,"address":1,"channels":["red"]},
                    {"name":"wash R","group":"washes","universe":0,"address":2,"channels":["red"]},
                    {"name":"spot","universe":0,"address":3,"channels":["red"]}],
        "rules":[
          {"id":"clips","send":"osc","address":"/clip","outputs":["wall"]},
          {"id":"fade","send":"dmx","dmx":{"fixtures":["washes"]}}]}})";
    takt4::settings::Settings session = takt4::settings::fromJson(text);
    REQUIRE(session.preset.fixtures.size() == 3);
    // During the session: the spot renamed to the group's label, and an output called "wall"
    // added — the name the first rule was left holding when the old "wall" went.
    session.preset.fixtures[2].name = "washes";
    takt4::output::OutputTarget wall;
    wall.name = "wall";
    wall.host = "127.0.0.1";
    wall.port = 7001;
    wall.id = takt4::output::newOutputId(session.preset.outputs);
    session.preset.outputs.push_back(wall);

    const takt4::settings::Settings again =
        takt4::settings::fromJson(takt4::settings::toJson(session));
    REQUIRE(again.preset.rules.size() == 2);
    CHECK(again.preset.rules[1].dmx.fixtures == std::vector<std::string>{"washes"});
    CHECK(takt4::dmx::resolveFixtures(again.preset.fixtures, again.preset.rules[1].dmx.fixtures) ==
          0b011);
    CHECK(again.preset.rules[0].outputs == std::vector<std::string>{"wall"});
    CHECK(takt4::output::resolveOutputs(again.preset.rules[0].outputs, again.preset.outputs) == 0);
}

TEST_CASE("a file from before the mono tick is heard as the stereo pair its input is in",
          "[settings]") {
    // 2026-09-28: stereo unless asked otherwise, and a file written before there was a choice
    // listened to one input only because that was all there was. It is read as the pair that
    // input is in, and marked so the window can say so; a file that says what it wants keeps it.
    const Settings old = takt4::settings::fromJson(
        R"({"machine": {"deviceName": "MOTU Pro Audio", "hostApiName": "ASIO", "channel": 10}})");
    CHECK(old.machine.channel == 10);
    CHECK_FALSE(old.machine.mono);
    CHECK(old.machine.stereoFromMono);

    const Settings mono = takt4::settings::fromJson(R"({"machine": {"channel": 10, "mono": true}})");
    CHECK(mono.machine.mono);
    CHECK_FALSE(mono.machine.stereoFromMono);

    // A fresh file is stereo, with nothing to say about it.
    const Settings fresh = takt4::settings::fromJson("{}");
    CHECK_FALSE(fresh.machine.mono);
    CHECK_FALSE(fresh.machine.stereoFromMono);

    // And the choice is written, so the next launch has one.
    Settings chosen;
    chosen.machine.channel = 3;
    chosen.machine.mono = true;
    const Settings again = roundTrip(chosen);
    CHECK(again.machine.mono);
    CHECK(again.machine.channel == 3);
    CHECK_FALSE(again.machine.stereoFromMono);
    Settings paired;
    paired.machine.channel = 3;
    CHECK_FALSE(roundTrip(paired).machine.mono);
    CHECK_FALSE(roundTrip(paired).machine.stereoFromMono);
}

TEST_CASE("the rule editor's folds and its log are remembered on this machine", "[settings]") {
    // Which of A to D were folded, whether the event log was open and how tall it was dragged come
    // back as they were left. The machine's, as the main window's folds are.
    Settings in;
    in.machine.ruleSectionsFolded = {true, false, true, false};
    in.machine.ruleLogOpen = true;
    in.machine.ruleLogHeight = 162.0;
    const Settings out = roundTrip(in);
    CHECK(out.machine.ruleSectionsFolded == std::array<bool, 4>{true, false, true, false});
    CHECK(out.machine.ruleLogOpen);
    CHECK_THAT(out.machine.ruleLogHeight, WithinAbs(162.0, 1e-9));
    // Each fold on its own, so none is read from its neighbour's place.
    for (std::size_t i = 0; i < 4; ++i) {
        INFO("section " << i);
        Settings one;
        one.machine.ruleSectionsFolded = {false, false, false, false};
        one.machine.ruleSectionsFolded[i] = true;
        CHECK(roundTrip(one).machine.ruleSectionsFolded == one.machine.ruleSectionsFolded);
    }
    const std::string text = takt4::settings::toJson(in);
    const std::size_t preset = text.find("\"preset\"");
    CHECK(text.find("ruleSectionsFolded") < preset);
    CHECK(text.find("ruleLogOpen") < preset);
    CHECK(text.find("ruleLogHeight") < preset);

    // A file from before: B folded as a new rule's is, the rest open, the log shut at five lines.
    const Settings old = takt4::settings::fromJson(R"({"machine": {"channel": 3}})");
    CHECK(old.machine.ruleSectionsFolded == std::array<bool, 4>{false, true, false, false});
    // E, remote control, came later, kept apart from A to D: folded in a file from before it.
    CHECK(old.machine.ruleRemoteFolded);
    Settings open;
    open.machine.ruleRemoteFolded = false;
    CHECK_FALSE(roundTrip(open).machine.ruleRemoteFolded);
    CHECK(roundTrip(open).machine.ruleSectionsFolded == open.machine.ruleSectionsFolded);
    CHECK_FALSE(old.machine.ruleLogOpen);
    CHECK_THAT(old.machine.ruleLogHeight, WithinAbs(90.0, 1e-9));

    // And what a hand could have typed. A list of folds that is not four long is not read; a fold
    // that is not a yes or a no keeps its own default and the others are read.
    const auto folds = [](const std::string& value) {
        return takt4::settings::fromJson(R"({"machine": {"ruleSectionsFolded": )" + value + "}}")
            .machine.ruleSectionsFolded;
    };
    CHECK(folds("[true, true]") == std::array<bool, 4>{false, true, false, false});
    CHECK(folds("[true, false, true, true, true]") == std::array<bool, 4>{false, true, false, false});
    CHECK(folds("\"all\"") == std::array<bool, 4>{false, true, false, false});
    CHECK(folds("[true, 0, true, \"no\"]") == std::array<bool, 4>{true, true, true, false});
    // A height from a line to half a large screen: none at all, or one that pushes the editor off
    // the window, is held to the nearest end; one that is not a number, or too big to be one,
    // is the default.
    const auto height = [](const std::string& value) {
        return takt4::settings::fromJson(R"({"machine": {"ruleLogHeight": )" + value + "}}")
            .machine.ruleLogHeight;
    };
    CHECK_THAT(height("0"), WithinAbs(18.0, 1e-9));
    CHECK_THAT(height("-40"), WithinAbs(18.0, 1e-9));
    CHECK_THAT(height("1000000"), WithinAbs(800.0, 1e-9));
    CHECK_THAT(height("1e999"), WithinAbs(90.0, 1e-9));
    CHECK_THAT(height("\"tall\""), WithinAbs(90.0, 1e-9));
    CHECK_THAT(height("144"), WithinAbs(144.0, 1e-9));
}

TEST_CASE("the patch editor's folds are remembered on this machine", "[settings]") {
    // The same for the patch editor's A, B and C since its redesign (2026-09-30): each on its own,
    // in the machine half, all open in a file from before, and what a hand could have typed.
    for (std::size_t i = 0; i < 3; ++i) {
        INFO("section " << i);
        Settings one;
        one.machine.patchSectionsFolded[i] = true;
        CHECK(roundTrip(one).machine.patchSectionsFolded == one.machine.patchSectionsFolded);
    }
    Settings in;
    in.machine.patchSectionsFolded = {true, false, true};
    const std::string text = takt4::settings::toJson(in);
    CHECK(text.find("patchSectionsFolded") < text.find("\"preset\""));
    CHECK(roundTrip(in).machine.patchSectionsFolded == std::array<bool, 3>{true, false, true});

    const Settings old = takt4::settings::fromJson(R"({"machine": {"channel": 3}})");
    CHECK(old.machine.patchSectionsFolded == std::array<bool, 3>{false, false, false});
    const auto folds = [](const std::string& value) {
        return takt4::settings::fromJson(R"({"machine": {"patchSectionsFolded": )" + value + "}}")
            .machine.patchSectionsFolded;
    };
    CHECK(folds("[true, true]") == std::array<bool, 3>{false, false, false});
    CHECK(folds("[true, true, true, true]") == std::array<bool, 3>{false, false, false});
    CHECK(folds("{\"a\": true}") == std::array<bool, 3>{false, false, false});
    CHECK(folds("[true, \"no\", true]") == std::array<bool, 3>{true, false, true});
}

TEST_CASE("a Liberation zone comes back from the file as the zone it was",
          "[settings][liberation]") {
    // Its roles by their new names, its channels named as Liberation names them, its parked levels
    // and the movement window the preset narrowed — anything lost and the zone either renders
    // nothing (a scale of 0) or is no longer one the next preset recognises and reuses.
    Settings in;
    takt4::dmx::Fixture zone = takt4::dmx::liberation::zone("laser 1", 3, 33);
    zone.id = "f-laser";
    zone.group = "lasers";
    zone.panMin = zone.tiltMin = 0.375;
    zone.panMax = zone.tiltMax = 0.625;
    in.preset.fixtures = {zone};
    const Settings out = roundTrip(in);
    REQUIRE(out.preset.fixtures.size() == 1);
    CHECK(out.preset.fixtures[0] == zone);
    CHECK(takt4::dmx::liberation::isZone(out.preset.fixtures[0]));
}
