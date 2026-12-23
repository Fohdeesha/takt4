#include "core/audio/asio_driver.hpp"
#include "core/audio/devices.hpp"
#include "core/audio/input_watchdog.hpp"
#include "core/engine/live_tracker.hpp"
#include "ui/input_session.hpp"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <filesystem>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using takt4::audio::AsioDriverEvents;
using takt4::audio::ChannelSelection;
using takt4::audio::HostApiKind;
using takt4::audio::InputDevice;
using takt4::engine::LiveTracker;
using takt4::ui::InputSession;
using Phase = takt4::ui::InputSession::Phase;
using Reading = takt4::audio::InputWatchdog::Reading;
using Verdict = takt4::audio::InputWatchdog::Verdict;

// The audio input from START to STOP as one state, driven without a window: what it is told of the
// stream and the driver, and what it says and does about it. Nothing is opened — the tests' sandbox
// refuses every device, which is how a dead interface's reopen fails.

namespace {

const std::filesystem::path kWeights = std::filesystem::path(TAKT4_WEIGHTS_DIR) / "generic.bin";
const std::filesystem::path kStateSpace =
    std::filesystem::path(TAKT4_STATESPACE_DIR) / "default.bin";

InputDevice interfaceAt(int index) {
    InputDevice made;
    made.index = index;
    made.name = "Studio Interface";
    made.hostApi = HostApiKind::Asio;
    made.hostApiName = "ASIO";
    made.maxInputChannels = 8;
    made.defaultSampleRate = 48000.0;
    return made;
}

InputDevice loopback() {
    InputDevice made;
    made.index = 0;
    made.name = "Speakers [Loopback]";
    made.hostApi = HostApiKind::Wasapi;
    made.hostApiName = "Windows WASAPI";
    made.maxInputChannels = 2;
    made.defaultSampleRate = 48000.0;
    made.isLoopback = true;
    return made;
}

/// What the session asks of the window, written down.
struct Desk final : InputSession::Host {
    std::vector<InputDevice> list;
    std::vector<std::string> said;
    std::string trouble;
    std::string reason;
    std::string meter;
    std::string missing;
    int looked = 0;
    int opened = 0;
    int troubles = 0;
    int letGo = 0;
    std::vector<std::pair<bool, std::string>> answers;

    const std::vector<InputDevice>& inputs() const override { return list; }
    void inputsLookedFor() override { ++looked; }
    void inputOpened() override { ++opened; }
    void letGoOfTheRig() override { ++letGo; }
    void meterSays(const std::string& word) override { meter = word; }
    void inputSays(const std::string& text) override { said.push_back(text); }
    void inputTrouble(const std::string& now, const std::string& why) override {
        ++troubles;
        trouble = now;
        reason = why;
    }
    void restarted(bool done, const std::string& note) override {
        answers.emplace_back(done, note);
    }
    std::string latencyFigures() const override { return "figures"; }
    std::string whyMissing(const std::string&) const override { return missing; }
};

struct Rig {
    LiveTracker tracker{kWeights, kStateSpace};
    Desk desk;
    InputSession session{tracker, desk};

    /// Whatever it is with the driver over, asked after until it has its answer.
    void answered(double now) {
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while ((session.asking() || session.phase() == Phase::Restarting) &&
               std::chrono::steady_clock::now() < until) {
            session.supervise({}, {}, now);
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        REQUIRE_FALSE(session.asking());
        REQUIRE(session.phase() != Phase::Restarting);
    }
};

Reading silentFor(double seconds, bool ended = false) {
    Reading reading;
    reading.verdict = Verdict::Silent;
    reading.silentForSeconds = seconds;
    reading.ended = ended;
    return reading;
}

Reading healthy() {
    Reading reading;
    reading.verdict = Verdict::Healthy;
    return reading;
}

Reading movedTo(double rate) {
    Reading reading;
    reading.verdict = Verdict::RateChanged;
    reading.measuredRate = rate;
    return reading;
}

} // namespace

TEST_CASE("a loopback with nothing playing is waited for, and one whose stream is over is not",
          "[session]") {
    // The output a loopback captures unplugged, switched off or given another format ends its
    // stream. That read as "nothing playing", and was waited for for ever: the window went on
    // saying it was listening, and heard nothing when the music came back.
    Rig rig;
    rig.desk.list = {loopback()};
    rig.session.runForTests({loopback(), ChannelSelection::pair(0, 1)}, 100.0);
    rig.session.supervise(silentFor(0.6), {}, 100.6);
    CHECK(rig.session.phase() == Phase::Quiet);
    CHECK(rig.desk.meter == "nothing playing");
    CHECK(rig.desk.trouble.empty());
    rig.session.supervise(silentFor(3000.0), {}, 3100.0);
    CHECK(rig.session.phase() == Phase::Quiet);
    CHECK(rig.desk.letGo == 0);

    SECTION("something plays again") {
        rig.session.supervise(healthy(), {}, 3101.0);
        CHECK(rig.session.phase() == Phase::Running);
        CHECK(rig.desk.said.back() == "Sound on Speakers [Loopback] again.");
    }
    SECTION("its output goes while it is quiet") {
        rig.session.supervise(silentFor(3001.0, true), {}, 3101.0);
        CHECK(rig.session.phase() == Phase::Lost);
        CHECK(rig.desk.trouble == "No audio from Speakers [Loopback]. Reopening it...");
        CHECK(rig.desk.reason == "Speakers [Loopback] closed its stream");
        CHECK(rig.desk.letGo == 1);
        // And it is tried.
        rig.session.supervise({}, {}, 3102.1);
        rig.answered(3102.1);
        CHECK(rig.session.tries() == 1);
    }
    SECTION("its output goes while it plays") {
        rig.session.supervise(healthy(), {}, 3101.0);
        rig.session.supervise(silentFor(0.6, true), {}, 3102.0);
        CHECK(rig.session.phase() == Phase::Lost);
    }
}

TEST_CASE("a quiet loopback restarted is told it is quiet again, and its tracker that it is idle",
          "[session]") {
    // Two of the members that made up "quiet" were left standing by a restart, so the new run was
    // never told that nothing was playing: it stayed locked at the last tempo, the rig held.
    Rig rig;
    rig.desk.list = {loopback()};
    rig.tracker.engine().start();
    rig.session.runForTests({loopback(), ChannelSelection::pair(0, 1)}, 100.0);
    const double idle = rig.tracker.engine().noSignalSeconds() + 0.1;
    rig.session.supervise(silentFor(idle), {}, 110.0);
    REQUIRE(rig.session.phase() == Phase::Quiet);
    // As a reopen that came back leaves it.
    rig.session.settledForTests({loopback(), ChannelSelection::pair(0, 1)}, 111.0);
    CHECK(rig.session.phase() == Phase::Running);
    const std::size_t before = rig.desk.said.size();
    rig.session.supervise(silentFor(idle), {}, 120.0);
    CHECK(rig.session.phase() == Phase::Quiet);
    REQUIRE(rig.desk.said.size() == before + 1);
    CHECK(rig.desk.said.back().find("Nothing is playing on Speakers [Loopback]") == 0);
    rig.tracker.engine().stop();
}

TEST_CASE("an input left as it is after too many reopens is taken up again once it has settled",
          "[session]") {
    // Five resets in a busy minute on a Monday, and it was left alone until START. On the Thursday
    // its clock went from 44.1 to 48 kHz: every tempo 9 % out, and nothing done or said.
    Rig rig;
    rig.desk.list = {interfaceAt(3)};
    const auto running = [&rig](double now) {
        // What a reopen that came back leaves, which the sandbox lets none do.
        rig.session.settledForTests({interfaceAt(3), ChannelSelection::single(0)}, now);
    };
    rig.session.runForTests({interfaceAt(3), ChannelSelection::single(0)}, 100.0);
    AsioDriverEvents reset;
    reset.resetRequest = true;
    for (std::size_t i = 0; i < InputSession::kMostRestarts; ++i) {
        const double now = 100.0 + static_cast<double>(i);
        rig.session.supervise(healthy(), reset, now);
        rig.answered(now);
        running(now);
    }
    REQUIRE_FALSE(rig.session.held());
    const int opens = rig.desk.letGo;
    rig.session.supervise(healthy(), reset, 105.0);
    REQUIRE(rig.session.held());
    CHECK(rig.session.phase() == Phase::Running);
    CHECK(rig.desk.trouble ==
          "Studio Interface keeps asking to be reopened, so it is left as it is. "
          "Check its clock and sample rate.");
    CHECK(rig.desk.reason.find("reopened 4 times in a minute") != std::string::npos);
    CHECK(rig.desk.letGo == opens); // nothing let go of, and nothing reopened

    SECTION("said for as long as it lasts, and over once it has gone quiet") {
        rig.session.supervise(healthy(), {}, 105.0 + InputSession::kHoldSeconds - 1.0);
        CHECK(rig.session.held());
        CHECK_FALSE(rig.desk.trouble.empty());
        rig.session.supervise(healthy(), {}, 105.0 + InputSession::kHoldSeconds + 0.1);
        CHECK_FALSE(rig.session.held());
        CHECK(rig.desk.trouble.empty());
        // And its driver's next word is taken.
        rig.session.supervise(healthy(), reset, 1000.0);
        CHECK(rig.desk.letGo == opens + 1);
    }
    SECTION("and said again if it goes on asking after the audio has been gone and come back") {
        // What was said went with the outage, and the asking after it was ignored without a word.
        rig.session.supervise(silentFor(3.0), {}, 108.0);
        REQUIRE(rig.session.lost());
        running(110.0);
        REQUIRE(rig.desk.trouble.empty());
        rig.session.supervise(healthy(), reset, 112.0);
        CHECK(rig.session.held());
        CHECK(rig.desk.trouble.find("keeps asking to be reopened") != std::string::npos);
    }
    SECTION("asking again starts the wait again") {
        rig.session.supervise(healthy(), reset, 105.0 + InputSession::kHoldSeconds - 1.0);
        rig.session.supervise(healthy(), {}, 105.0 + InputSession::kHoldSeconds + 100.0);
        CHECK(rig.session.held());
        CHECK(rig.desk.letGo == opens);
    }
    SECTION("one that goes on, its clock a little different every time, is said once") {
        // Its rate is in the reason, so each look at a clock that wanders was another line in the
        // log, all night.
        const std::string why = rig.desk.reason;
        const int told = rig.desk.troubles;
        for (int i = 0; i < 20; ++i) {
            rig.session.supervise(movedTo(48000.0 + i), {}, 106.0 + i);
        }
        CHECK(rig.session.held());
        CHECK(rig.desk.troubles == told);
        CHECK(rig.desk.reason == why);
    }
    SECTION("a clock that has moved is measured, not said, and is acted on") {
        // Once a minute at the most: it was reopened a moment ago.
        rig.session.supervise(movedTo(48000.0), {}, 110.0);
        CHECK(rig.desk.letGo == opens);
        CHECK(rig.session.held());
        rig.session.supervise(movedTo(48000.0), {}, 170.0);
        CHECK(rig.desk.letGo == opens + 1);
        CHECK(rig.session.phase() == Phase::Restarting);
        CHECK(rig.desk.said.back().find("The clock of Studio Interface moved from") == 0);
        rig.answered(170.0);
    }
    SECTION("STOP and START clear it") {
        rig.session.stopped();
        CHECK_FALSE(rig.session.held());
        CHECK(rig.desk.trouble.empty());
        CHECK(rig.desk.reason.empty());
        rig.session.runForTests({interfaceAt(3), ChannelSelection::single(0)}, 107.0);
        rig.session.supervise(healthy(), reset, 108.0);
        CHECK(rig.desk.letGo == opens + 1);
    }
}

TEST_CASE("an outage says what is so now first, and keeps the whole reason apart", "[session]") {
    // The line began with what had gone wrong first, for ever, and put the present after it: on
    // the show PC the first message and the one a minute later looked the same.
    Rig rig;
    rig.desk.list = {interfaceAt(3)};
    rig.session.runForTests({interfaceAt(3), ChannelSelection::single(4)}, 100.0);
    AsioDriverEvents reset;
    reset.resetRequest = true;
    rig.session.supervise(healthy(), reset, 101.0);
    rig.answered(101.0);
    REQUIRE(rig.session.phase() == Phase::Lost);
    CHECK(rig.desk.meter == "no audio");
    CHECK(rig.desk.trouble == "No audio from Studio Interface. Reopening it...");
    CHECK(
        rig.desk.reason.find("The driver for Studio Interface asked to be reset, and it would not "
                             "open again (") == 0);
    REQUIRE(rig.desk.answers.size() == 1); // whoever asked for the restart is told
    CHECK_FALSE(rig.desk.answers[0].first);

    // There, and it would not open: the last try's own words beside the first's.
    rig.session.supervise({}, {}, 102.1);
    rig.answered(102.1);
    CHECK(rig.desk.trouble ==
          "No audio for 1 s: Studio Interface would not open. Trying again in 2 s.");
    CHECK(rig.desk.reason.find("; the last try: ") != std::string::npos);

    // Gone from the list: looked for, and why it is not there when the drivers have said.
    rig.desk.list.clear();
    rig.desk.missing = "its driver would not start: Hardware not found";
    rig.session.supervise({}, {}, 105.0);
    rig.answered(105.0);
    CHECK(rig.desk.looked == 1);
    CHECK(rig.desk.trouble ==
          "No audio for 4 s: Studio Interface is not there. Trying again in 4 s.");
    CHECK(rig.desk.reason.find("asked to be reset") != std::string::npos);
    CHECK(rig.desk.reason.find("its driver would not start: Hardware not found") !=
          std::string::npos);

    // Listed again by a scan of the others that failed: tried, not given up on.
    rig.desk.list = {interfaceAt(0)};
    rig.desk.missing = "An ASIO driver did not answer within 20 seconds";
    rig.session.supervise({}, {}, 116.0);
    rig.answered(116.0);
    CHECK(rig.desk.trouble.find("Studio Interface would not open") != std::string::npos);
    CHECK(rig.desk.reason.find("An ASIO driver did not answer within 20 seconds") !=
          std::string::npos);

    // STOP: nothing is tried any more, and nothing says it is.
    rig.session.stopped();
    CHECK(rig.desk.trouble.empty());
    CHECK(rig.desk.reason.empty());
    CHECK_FALSE(rig.session.wanted());
    CHECK_FALSE(rig.session.input().has_value());
    const int tries = rig.session.tries();
    rig.session.supervise({}, {}, 1000.0);
    CHECK(rig.session.tries() == tries);
    CHECK_FALSE(rig.session.asking());
}

TEST_CASE("an interface no longer in the list is not opened by its old number", "[session]") {
    // Two looks after it went, its index belonged to another device, which was opened and called
    // healthy.
    Rig rig;
    InputDevice other = interfaceAt(3);
    other.name = "Another interface";
    rig.desk.list = {other};
    rig.session.runForTests({interfaceAt(3), ChannelSelection::single(0)}, 100.0);
    CHECK(rig.session.restart("Restarted from here", 101.0));
    CHECK(rig.session.phase() == Phase::Lost);
    CHECK(rig.desk.reason ==
          "Restarted from here, and it would not open again (Studio Interface is not there)");
}
