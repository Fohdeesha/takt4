// A MIDI device that goes and comes back, or is not there yet: the note that was sounding when the
// cable was pulled, the cue after it is back, and an output whose device is switched on after
// takt4. And what STOP and PANIC do with the beats still waiting out the rig's latency.

#include "core/control/osc_parse.hpp"
#include "core/output/midi_ports.hpp"
#include "core/output/output_runner.hpp"
#include "core/output/rule_sink.hpp"
#include "core/output/transports.hpp"
#include "core/trigger/rule.hpp"

#include "support/fake_beat_source.hpp"
#include "support/loopback_receiver.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <memory>
#include <mutex>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using takt4::output::OutputCommand;
using takt4::output::OutputRunner;
using takt4::output::OutputTarget;
using takt4::output::RuleSink;
using takt4::output::Transports;
using takt4::tracking::TempoState;
using takt4::trigger::Message;
using takt4::trigger::Rule;

namespace {

/// A synth on the end of a USB cable: what is sounding on it, which a pulled cable does not change.
/// A handle opened before the cable was pulled is dead for good, as WinMM's is.
struct Synth {
    std::mutex mutex;
    bool plugged = true;
    bool held = false; ///< plugged in, and another program has it open
    int generation = 0;
    int opens = 0;
    std::set<int> sounding;
    std::vector<int> heard; ///< every note on, in order
    int refuse = 0;         ///< how many messages from here on it takes no notice of, and says so
    std::size_t clocks = 0;
    int starts = 0; ///< how often a clock told it to play

    void refuseNext(int messages) {
        const std::lock_guard<std::mutex> lock(mutex);
        refuse = messages;
    }
    int refusing() {
        const std::lock_guard<std::mutex> lock(mutex);
        return refuse;
    }
    void unplug() {
        const std::lock_guard<std::mutex> lock(mutex);
        plugged = false;
        ++generation;
    }
    void plug() {
        const std::lock_guard<std::mutex> lock(mutex);
        plugged = true;
        held = false;
    }
    std::set<int> notes() {
        const std::lock_guard<std::mutex> lock(mutex);
        return sounding;
    }
};

class SynthPort final : public takt4::output::MidiPort {
public:
    explicit SynthPort(std::shared_ptr<Synth> synth) : synth_(std::move(synth)) {}
    std::string open(std::string_view spec) override {
        const std::lock_guard<std::mutex> lock(synth_->mutex);
        ++synth_->opens;
        if (!synth_->plugged) {
            throw takt4::output::MidiPortMissing("MIDI output: no port matches \"" +
                                                 std::string(spec) + "\"");
        }
        if (synth_->held) {
            throw takt4::output::MidiPortBusy("MIDI output: ", std::string(spec), "in use");
        }
        opened_ = synth_->generation;
        return std::string(spec);
    }
    void close() noexcept override { opened_ = -1; }
    void send(std::span<const unsigned char> message) override {
        const std::lock_guard<std::mutex> lock(synth_->mutex);
        if (opened_ < 0) {
            return; // RtMidi's WinMM port, closed: nothing sent, nothing said
        }
        if (!synth_->plugged || opened_ != synth_->generation) {
            throw std::runtime_error("the device has gone");
        }
        if (message.size() == 1) {
            synth_->starts += message[0] == 0xFA ? 1 : 0;
            ++synth_->clocks;
            return;
        }
        if (synth_->refuse > 0) {
            --synth_->refuse;
            throw std::runtime_error("the driver is busy");
        }
        if (message.size() != 3) {
            return;
        }
        const int kind = message[0] & 0xF0;
        if (kind == 0x90 && message[2] > 0) {
            synth_->sounding.insert(message[1]);
            synth_->heard.push_back(message[1]);
        } else if (kind == 0x80 || kind == 0x90) {
            synth_->sounding.erase(message[1]);
        }
    }

private:
    std::shared_ptr<Synth> synth_;
    int opened_ = -1;
};

Transports::Config rigWith(const std::shared_ptr<Synth>& synth, OutputTarget::Kind kind,
                           double delay = 0.0) {
    Transports::Config config;
    OutputTarget desk;
    desk.id = "o-desk";
    desk.name = "desk";
    desk.kind = kind;
    desk.device = "Desk";
    desk.delaySeconds = delay;
    config.outputs = {desk};
    config.openMidi = [synth](const std::string& name) {
        return std::make_unique<takt4::output::MidiOutput>(name,
                                                           std::make_unique<SynthPort>(synth));
    };
    return config;
}

Rule::Config noteRule(int note, double releaseSeconds) {
    Rule::Config rule;
    rule.id = "note";
    rule.trigger = takt4::trigger::Trigger::Manual;
    rule.sendKind = Message::Kind::MidiNote;
    rule.number.kind = takt4::trigger::GeneratorKind::Fixed;
    rule.number.fixed = takt4::trigger::Value::ofInt(note);
    rule.value.kind = takt4::trigger::GeneratorKind::Fixed;
    rule.value.fixed = takt4::trigger::Value::ofInt(100);
    if (releaseSeconds > 0.0) {
        takt4::trigger::FollowUp off;
        off.unit = takt4::trigger::DelayUnit::Milliseconds;
        off.delaySeconds = releaseSeconds;
        rule.followUps.push_back(off);
    }
    return rule;
}

template <typename Done>
bool within(double seconds, Done&& done) {
    const auto until = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
    while (std::chrono::steady_clock::now() < until) {
        if (done()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{5});
    }
    return done();
}

} // namespace

TEST_CASE("the note sounding when a MIDI device is unplugged is let go of when it comes back",
          "[output][midi][release][lost]") {
    // Its Note Off was the first message to fail. A release was refused only once the port was
    // already known to be lost, three failures on — so that one was counted as taken, and the note
    // on the far side was the one takt4 had forgotten: PANIC released three that had never reached
    // it, and not the one still sounding.
    auto synth = std::make_shared<Synth>();
    // On the spot, and through the queue an output's delay puts it in.
    const double delay = GENERATE(0.0, 0.15);
    INFO("the output's delay " << delay);
    takt4::testing::FakeBeatSource source;
    OutputRunner runner(source, rigWith(synth, OutputTarget::Kind::Midi, delay));
    runner.post(OutputCommand::rules({noteRule(64, 0.2)}));
    runner.start();
    REQUIRE(runner.sync());
    runner.post(OutputCommand::manual());
    REQUIRE(within(1.0, [&] { return synth->notes().contains(64); }));
    synth->unplug();

    SECTION("back after the Note Off failed") {
        std::this_thread::sleep_for(std::chrono::milliseconds{500});
        CHECK(synth->notes().contains(64));
        CHECK(runner.holds().notes == 1); // known to be on over there
        synth->plug();
        CHECK(within(2.5, [&] { return synth->notes().empty(); }));
        CHECK(within(0.5, [&] { return runner.holds().notes == 0; }));
    }
    SECTION("back, and struck again before anybody looked") {
        std::this_thread::sleep_for(std::chrono::milliseconds{400});
        synth->plug();
        runner.post(OutputCommand::manual()); // on the old handle, and lost
        CHECK(within(3.0, [&] { return synth->notes().empty(); }));
    }
    SECTION("back in time for its Note Off, on the handle the cable killed") {
        synth->plug();
        CHECK(within(2.5, [&] { return synth->notes().empty(); }));
    }
    SECTION("PANIC while it is away, and it is let go of when it comes back") {
        runner.post(OutputCommand::panic(true));
        REQUIRE(runner.sync());
        CHECK(synth->notes().contains(64));
        synth->plug();
        CHECK(within(2.5, [&] { return synth->notes().empty(); }));
    }
    runner.stop();
}

TEST_CASE("a note held on by its rule is let go of when its device comes back",
          "[output][midi][release][lost]") {
    // No Note Off is owed for it — the rule leaves that to something else — and nothing had failed
    // on the way: the cable was out and back between two messages.
    auto synth = std::make_shared<Synth>();
    takt4::testing::FakeBeatSource source;
    OutputRunner runner(source, rigWith(synth, OutputTarget::Kind::Midi));
    runner.post(OutputCommand::rules({noteRule(64, 0.0)}));
    runner.start();
    REQUIRE(runner.sync());
    runner.post(OutputCommand::manual());
    REQUIRE(within(1.0, [&] { return synth->notes().contains(64); }));
    REQUIRE(runner.holds().notes == 1);
    synth->unplug();
    synth->plug();
    // The next cue finds the handle dead; one is enough to have it opened again.
    runner.post(OutputCommand::rules({noteRule(65, 0.05)}));
    runner.post(OutputCommand::manual());
    CHECK(within(2.5, [&] { return !synth->notes().contains(64); }));
    runner.stop();
}

TEST_CASE("RESCAN brings a MIDI device back as the look for it does",
          "[output][midi][release][lost]") {
    // It opened the device again itself, a moment before the once-a-second look would have — which
    // then found nothing wrong with it, and did none of what a device coming back needs.
    auto synth = std::make_shared<Synth>();
    SECTION("the note still on over there is let go of") {
        takt4::testing::FakeBeatSource source;
        const Transports::Config config = rigWith(synth, OutputTarget::Kind::Midi);
        OutputRunner runner(source, config);
        Rule::Config other = noteRule(65, 0.05);
        other.id = "other";
        other.trigger = takt4::trigger::Trigger::Bar; // so MANUAL is not its
        runner.post(OutputCommand::rules({noteRule(64, 0.0), other}));
        runner.start();
        REQUIRE(runner.sync());
        runner.post(OutputCommand::testRule("other")); // so the look has just been
        runner.post(OutputCommand::manual());
        REQUIRE(within(1.0, [&] { return synth->notes().contains(64); }));
        synth->unplug();
        synth->plug();
        runner.post(OutputCommand::testRule("other")); // finds the handle dead
        runner.post(OutputCommand::outputs(config.outputs));
        REQUIRE(runner.sync());
        CHECK(within(0.3, [&] { return !synth->notes().contains(64); }));
        CHECK(within(0.3, [&] { return runner.holds().notes == 0; }));
        runner.stop();
    }
    SECTION("a clock's receiver is started again") {
        Transports transports(rigWith(synth, OutputTarget::Kind::MidiClock));
        const std::vector<OutputTarget> outputs = transports.outputs();
        transports.startOutputs(0.0);
        transports.startClock(0.0);
        const TempoState state;
        takt4::tracking::BeatEvent beat;
        beat.bpm = 120.0;
        beat.confidence = 0.9;
        beat.locked = true;
        beat.acquired = true;
        beat.beatsPerBar = 4;
        double now = 0.0;
        double rescanAt = -1.0;
        const auto play = [&](int beats) {
            for (int i = 0; i < beats; ++i) {
                beat.beatInBar = beat.beatInBar % 4 + 1;
                beat.downbeat = beat.beatInBar == 1;
                transports.publishClocks(beat, 0, now);
                for (int ms = 0; ms < 500; ++ms, now += 0.001) {
                    transports.advance(now, state);
                    if (rescanAt > 0.0 && now >= rescanAt) {
                        rescanAt = -1.0;
                        transports.setOutputs(outputs);
                    }
                }
            }
        };
        play(9);
        REQUIRE(synth->starts == 1);
        synth->unplug();
        synth->plug();
        rescanAt = now + 0.05; // a tick or two after the first that finds it dead
        play(9);
        CHECK(synth->starts == 2);
    }
}

TEST_CASE("a Note Off a device refuses once is sent again, though nothing was unplugged",
          "[output][midi][release][lost]") {
    // The next message went through, so the device was never opened again — and that was the only
    // thing that had the note let go of.
    auto synth = std::make_shared<Synth>();
    takt4::testing::FakeBeatSource source;
    OutputRunner runner(source, rigWith(synth, OutputTarget::Kind::Midi));
    Rule::Config other = noteRule(65, 0.05);
    other.id = "other";
    other.trigger = takt4::trigger::Trigger::Bar; // so MANUAL is not its
    Rule::Config held = noteRule(64, 0.6);
    runner.post(OutputCommand::rules({held, other}));
    runner.start();
    REQUIRE(runner.sync());
    runner.post(OutputCommand::manual());
    REQUIRE(within(0.4, [&] { return synth->notes().contains(64); }));
    synth->refuseNext(1);
    REQUIRE(within(1.0, [&] { return synth->refusing() == 0; }));
    CHECK(synth->notes().contains(64));
    SECTION("the next message goes through") {
        runner.post(OutputCommand::testRule("other"));
        CHECK(within(0.5, [&] { return synth->notes().empty(); }));
        CHECK(within(0.5, [&] { return runner.holds().notes == 0; }));
    }
    SECTION("the next is the same note struck again, which it does not cut") {
        runner.post(OutputCommand::manual());
        std::this_thread::sleep_for(std::chrono::milliseconds{250});
        CHECK(synth->notes().contains(64));
        CHECK(within(1.5, [&] { return synth->notes().empty(); }));
    }
    runner.stop();
}

TEST_CASE("a note is let go of only on the device that refused it",
          "[output][midi][release][lost]") {
    // Two devices held one note between them. One was unplugged and its output tidied away, and the
    // note stopped on the other, where the show was still playing.
    auto here = std::make_shared<Synth>();
    auto gone = std::make_shared<Synth>();
    Transports::Config config = rigWith(here, OutputTarget::Kind::Midi);
    OutputTarget second = config.outputs.front();
    second.id = "o-stage";
    second.name = "stage";
    second.device = "Stage";
    config.outputs.push_back(second);
    config.openMidi = [here, gone](const std::string& name) {
        return std::make_unique<takt4::output::MidiOutput>(
            name, std::make_unique<SynthPort>(name == "Stage" ? gone : here));
    };
    takt4::testing::FakeBeatSource source;
    OutputRunner runner(source, config);
    runner.post(OutputCommand::rules({noteRule(64, 0.0)})); // to every output, and held
    runner.start();
    REQUIRE(runner.sync());
    runner.post(OutputCommand::manual());
    REQUIRE(within(1.0, [&] { return here->notes().contains(64) && gone->notes().contains(64); }));
    gone->unplug();
    std::vector<OutputTarget> outputs = config.outputs;
    SECTION("its output deleted") {
        outputs.pop_back();
    }
    SECTION("its output deleted, and it was the first of the two") {
        std::swap(outputs[0], outputs[1]);
        runner.post(OutputCommand::outputs(outputs));
        REQUIRE(runner.sync());
        outputs.erase(outputs.begin());
    }
    SECTION("its output switched off") {
        outputs.back().enabled = false;
    }
    runner.post(OutputCommand::outputs(outputs));
    REQUIRE(runner.sync());
    CHECK_FALSE(within(0.4, [&] { return !here->notes().contains(64); }));
    CHECK(runner.holds().notes == 1);
    // And the one still holding it is let go of as ever.
    runner.post(OutputCommand::ruleMuted("note", true));
    CHECK(within(0.5, [&] { return here->notes().empty(); }));
    runner.stop();
}

TEST_CASE("a MIDI device sent little is opened again after one message fails, not three",
          "[output][midi][lost]") {
    // One cue every eight bars: unplugged and back, it took three of them — a minute of music — to
    // be called lost and opened again, and the window said nothing meanwhile.
    auto synth = std::make_shared<Synth>();
    Transports transports(rigWith(synth, OutputTarget::Kind::Midi));
    RuleSink sink(transports);
    const TempoState state;
    double now = 0.0;
    const auto runFor = [&](double seconds) {
        for (const double until = now + seconds; now < until; now += 0.001) {
            transports.advance(now, state);
            sink.setNow(now);
        }
    };
    const auto cue = [&](int note) {
        Message message;
        message.kind = Message::Kind::MidiNote;
        message.number = note;
        message.value = 100;
        message.moment = now;
        sink.setNow(now);
        (void)sink.send(message);
    };
    runFor(0.5);
    cue(60);
    synth->unplug();
    synth->plug();
    cue(61); // on the dead handle
    CHECK(synth->heard == std::vector<int>{60});
    runFor(1.5);
    cue(62);
    CHECK(synth->heard == std::vector<int>{60, 62});

    SECTION("and one that is still away is said to be") {
        synth->unplug();
        cue(63);
        runFor(1.5);
        CHECK(transports.lostMidiDevices() == std::vector<std::string>{"Desk"});
        synth->plug();
        runFor(1.5);
        CHECK(transports.lostMidiDevices().empty());
        cue(64);
        CHECK(synth->heard == std::vector<int>{60, 62, 64});
    }
}

TEST_CASE("a MIDI output whose device is switched on after takt4 opens by itself",
          "[output][midi][lost]") {
    // Only a device that had opened once was looked for again. One that was off, or another
    // program's, when the output was set up stayed shut, and its row said to press a RESCAN that is
    // not there while takt4 listens.
    const auto kind = GENERATE(OutputTarget::Kind::Midi, OutputTarget::Kind::MidiClock);
    const bool busy = GENERATE(false, true);
    INFO((kind == OutputTarget::Kind::Midi ? "notes" : "a clock")
         << (busy ? ", another program's" : ", not there"));
    auto synth = std::make_shared<Synth>();
    synth->plugged = busy;
    synth->held = busy;
    // An output that will not open is said, and is no reason not to have the rest.
    Transports::Config config = rigWith(synth, kind);
    const std::vector<OutputTarget> outputs = std::exchange(config.outputs, {});
    Transports transports(config);
    transports.startOutputs(0.0);
    transports.startClock(0.0);
    CHECK_THROWS(transports.setOutputs(outputs));
    REQUIRE(transports.problems().size() == 1);
    CHECK(transports.problems().front().why.find("RESCAN") == std::string::npos);

    TempoState state;
    double now = 0.0;
    const auto runFor = [&](double seconds) {
        for (const double until = now + seconds; now < until; now += 0.001) {
            transports.advance(now, state);
        }
    };
    const int before = synth->opens;
    runFor(3.0);
    REQUIRE(transports.problems().size() == 1);
    CHECK(synth->opens - before <= 4); // looked for once a second, not once a round
    synth->plug();
    runFor(1.5);
    CHECK(transports.problems().empty());
    if (kind == OutputTarget::Kind::Midi) {
        REQUIRE(transports.midiTarget(0) != nullptr);
        CHECK(transports.midiTarget(0)->send(std::vector<unsigned char>{0x90, 60, 100}));
        CHECK(synth->notes().contains(60));
    } else {
        CHECK(synth->clocks > 0);
        // And one clock, however often it was looked for.
        const std::size_t from = synth->clocks;
        runFor(1.0);
        CHECK(synth->clocks - from <= 49); // 24 a beat at 120
    }

    SECTION("but not one switched off meanwhile") {
        std::vector<OutputTarget> off = outputs;
        off.front().enabled = false;
        transports.setOutputs(off);
        const int opens = synth->opens;
        runFor(2.5);
        CHECK(synth->opens == opens);
    }
}

TEST_CASE("STOP forgets the beats still waiting out the latency, and PANIC leaves them their time",
          "[output][osc][release][lost]") {
    // Both sent them there and then: a show controller that fires a cue on `/downbeat` fired it
    // after STOP, and under PANIC up to the whole latency early.
    takt4::testing::LoopbackReceiver monitor;
    Transports::Config config;
    OutputTarget target;
    target.id = "o-monitor";
    target.name = "monitor";
    target.host = "127.0.0.1";
    target.port = monitor.port();
    target.delaySeconds = 0.5;
    target.sendsNamespace = true;
    config.outputs = {target};
    takt4::testing::FakeBeatSource source;
    OutputRunner runner(source, config);
    runner.start();
    runner.setTracking(true);
    REQUIRE(runner.sync());
    /// The addresses that come within `seconds`, but for the state the monitor is told.
    const auto heard = [&](double seconds) {
        std::vector<std::string> out;
        const auto until =
            std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
        while (std::chrono::steady_clock::now() < until) {
            if (!monitor.ready(10)) {
                continue;
            }
            const std::string datagram = monitor.receive();
            const auto view = takt4::control::parseOsc(std::span<const std::byte>(
                reinterpret_cast<const std::byte*>(datagram.data()), datagram.size()));
            REQUIRE(view.has_value());
            const std::string address(view->address());
            if (address == "/takt4/downbeat" || address == "/takt4/beat" ||
                address == "/takt4/bar" || address == "/takt4/phrase") {
                out.push_back(address.substr(7));
            } else if (address == "/takt4/locked") {
                out.push_back(view->number(0).value_or(-1.0) > 0.0 ? "locked" : "unlocked");
            }
        }
        return out;
    };

    takt4::engine::EngineBeat beat;
    beat.event.bpm = 120.0;
    beat.event.confidence = 0.9;
    beat.event.locked = true;
    beat.event.acquired = true;
    beat.event.beatsPerBar = 4;
    beat.event.beatInBar = 1;
    beat.event.downbeat = true;
    beat.state.bpm = 120.0;
    beat.state.confidence = 0.9;
    beat.state.locked = true;
    beat.state.acquired = true;
    beat.state.beatsPerBar = 4;
    beat.state.beatInBar = 1;
    beat.state.beats = 1;
    beat.state.bars = 1;
    REQUIRE(source.push(beat));
    REQUIRE(runner.sync());
    const auto has = [](const std::vector<std::string>& all, const std::string& one) {
        return std::find(all.begin(), all.end(), one) != all.end();
    };

    SECTION("STOP") {
        runner.setTracking(false);
        const std::vector<std::string> after = heard(0.9);
        CHECK_FALSE(has(after, "downbeat"));
        CHECK_FALSE(has(after, "beat"));
        CHECK_FALSE(has(after, "bar"));
        CHECK(has(after, "unlocked"));
    }
    SECTION("STOP just after the lock has gone, before that has been said either") {
        // `/locked 0` was waiting out the same delay, went with the beats, and was never said
        // again: the receiver read "locked" from a takt4 that had stopped.
        CHECK(has(heard(0.8), "locked"));
        source.publish(TempoState{});
        REQUIRE(runner.sync());
        runner.setTracking(false);
        const std::vector<std::string> after = heard(0.9);
        CHECK(after == std::vector<std::string>{"unlocked"});
    }
    SECTION("quitting") {
        runner.stop();
        const std::vector<std::string> after = heard(0.3);
        CHECK_FALSE(has(after, "downbeat"));
        CHECK_FALSE(has(after, "beat"));
        CHECK(has(after, "unlocked"));
    }
    SECTION("PANIC") {
        runner.post(OutputCommand::panic(true));
        CHECK_FALSE(has(heard(0.25), "downbeat"));
        const std::vector<std::string> later = heard(0.6);
        CHECK(has(later, "downbeat"));
        CHECK(has(later, "bar"));
    }
    runner.stop();
}
