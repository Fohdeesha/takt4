#pragma once

#include "core/audio/asio_driver.hpp"
#include "core/audio/devices.hpp"
#include "core/audio/input_stream.hpp"
#include "core/audio/input_watchdog.hpp"
#include "core/engine/live_tracker.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace takt4::ui {

/// How long after try `tries` an input that is gone is tried again: 2, 4, 8, 16 and then every 30
/// seconds.
double outageRetrySeconds(int tries) noexcept;

/// **The audio input from START to STOP**: open and heard, quiet, being reopened, or gone and
/// looked for — one state, and one place that moves it on.
///
/// It was about seventeen members of the window, each a part of the answer to "what is the input
/// doing", which START, STOP, a restart and the end of an outage each put back by hand, their own
/// share of them. A restart of a loopback with nothing playing left two of them standing, and the
/// new run was never told its input was idle.
///
/// The window is a `Host`: what this needs of it — the list of inputs, somewhere to say things, the
/// outputs let go of — so a test can stand one up without a window. Everything runs on the window's
/// thread, and nothing here waits for a driver but `LiveTracker::stop`, which gives up in its own
/// time.
class InputSession {
public:
    enum class Phase : std::uint8_t {
        /// Nothing is wanted: before START, and after STOP.
        Stopped,
        /// Open, and sending.
        Running,
        /// A loopback, open, with nothing playing on the output it captures. Not a fault: Windows
        /// sends a loopback nothing at all then, and it is followed again as soon as something
        /// plays.
        Quiet,
        /// Being reopened: the driver asked, the clock moved, or a show controller did.
        Restarting,
        /// Gone, and tried again now and then until it comes back or STOP.
        Lost,
        /// Open again after that, with nothing heard from it yet. An input is back when it sends
        /// something, not when it opens.
        Reopened,
    };

    /// What it needs of the window.
    class Host {
    public:
        virtual ~Host() = default;
        /// The inputs as last listed.
        virtual const std::vector<audio::InputDevice>& inputs() const = 0;
        /// PortAudio has looked at the machine again: list them afresh.
        virtual void inputsLookedFor() = 0;
        /// A stream has just been opened: whatever is judged from what it sends starts again.
        virtual void inputOpened() = 0;
        /// Nothing fires until the next lock: the lasers and the notes held are let go of.
        virtual void letGoOfTheRig() = 0;
        /// There is no audio: the meter falls to nothing and reads `word`.
        virtual void meterSays(const std::string& word) = 0;
        /// News, for the status line.
        virtual void inputSays(const std::string& text) = 0;
        /// What is wrong with the input, for as long as it is: a short line of now, and under the
        /// meter the whole reason. Both empty when it is over.
        virtual void inputTrouble(const std::string& now, const std::string& reason) = 0;
        /// How a restart came out, for whoever asked for it.
        virtual void restarted(bool done, const std::string& note) = 0;
        /// The latency figures as the status line gives them.
        virtual std::string latencyFigures() const = 0;
        /// Why `device` is not in the list, or may not be: what its driver said when it would not
        /// start, or why the drivers could not be asked. Empty when there is nothing to say.
        virtual std::string whyMissing(const std::string& device) const = 0;

    protected:
        Host() = default;
        Host(const Host&) = default;
        Host& operator=(const Host&) = default;
    };

    InputSession(engine::LiveTracker& tracker, Host& host) noexcept
        : tracker_(&tracker), host_(&host) {}

    Phase phase() const noexcept { return phase_; }
    /// Between START and STOP, whatever has become of the input.
    bool wanted() const noexcept { return phase_ != Phase::Stopped; }
    /// Gone, or open again with nothing heard yet.
    bool lost() const noexcept { return phase_ == Phase::Lost || phase_ == Phase::Reopened; }
    /// Reopened too often to be reopened again on its driver's word: see `kMostRestarts`.
    bool held() const noexcept { return held_; }
    /// With the drivers over something of its own: a look at the machine, or an open.
    bool asking() const noexcept { return asking_ != Asking::Nothing; }
    /// How many times an input that is gone has been tried.
    int tries() const noexcept { return tries_; }
    /// What was opened, by START or since: reopened by name.
    const std::optional<engine::LiveTracker::Running>& input() const noexcept { return input_; }
    /// The driver's own word that it lost its place, since the input was opened.
    std::uint64_t resyncs() const noexcept { return resyncs_; }

    /// START has opened what `LiveTracker::current` says.
    void started(double now);
    /// STOP. The tracker is the caller's to stop.
    void stopped();
    /// Has the input closed and opened again, saying `why`. False when it is left as it is
    /// (`held`); what came of it otherwise is `phase()`, now or later.
    bool restart(const std::string& why, double now);
    /// The input is gone, since `since`: `cause` in words that end a sentence.
    void lose(const std::string& cause, double since, double now);
    /// One look at it: what its watchdog makes of it, and what its driver has said.
    void supervise(const audio::InputWatchdog::Reading& reading,
                   const audio::AsioDriverEvents& events, double now);
    /// The watchdog's reading of an open stream, for `supervise`.
    audio::InputWatchdog::Reading watch(double now);

    /// For the tests, which have no interface to unplug: as if `input` had been opened, and had
    /// just gone, or was running.
    void loseForTests(const engine::LiveTracker::Running& input, double now);
    void runForTests(const engine::LiveTracker::Running& input, double now);
    /// As if a reopen had come back.
    void settledForTests(const engine::LiveTracker::Running& input, double now);
    void holdForTests(double now) { hold("asked to be reset", now); }

    /// A driver's own asks to be reopened — a reset, a new rate — taken at most this many times in
    /// this long. **Not for ever**: an interface on an external clock that misreports its rate was
    /// reopened every three seconds all night and never settled.
    static constexpr std::size_t kMostRestarts = 4;
    static constexpr double kRestartWindowSeconds = 60.0;
    /// And then left as it is until it has gone this long without asking, or START. It was until
    /// START alone: a busy minute on a Monday, and on the Thursday the clock moved, every tempo was
    /// 9 % out, and nothing was done or said.
    static constexpr double kHoldSeconds = 180.0;

private:
    /// What is with the drivers now, asked after at each look and never waited for.
    enum class Asking : std::uint8_t { Nothing, Rescan, Open };

    void enter(Phase phase, double now);
    void open(double now);
    void openFailed(const std::string& error, double now);
    void pollRestart(double now);
    void pollLost(double now);
    void tryAgain(double now);
    void hold(const std::string& why, double now);
    const audio::InputDevice* found() const;
    std::string name() const;

    engine::LiveTracker* tracker_;
    Host* host_;
    Phase phase_ = Phase::Stopped;
    std::optional<engine::LiveTracker::Running> input_;
    audio::InputWatchdog watchdog_;
    std::uint64_t resyncs_ = 0;

    /// `Quiet`: the engine has been told there is no signal, once a quiet spell.
    bool idleDeclared_ = false;

    /// `Restarting`: why.
    std::string restartWhy_;
    std::vector<double> restarts_;
    double restartedAt_ = 0.0;
    bool held_ = false;
    double askedAt_ = 0.0; ///< when its driver, or its clock, last asked

    /// `Lost` and `Reopened`.
    std::string cause_;
    double since_ = 0.0;
    double nextTry_ = 0.0;
    int tries_ = 0;
    bool openFailed_ = false;
    Asking asking_ = Asking::Nothing;
    double lookedAt_ = -1.0; ///< when PortAudio last looked at the machine; negative before
    /// When it last came back and how many tries that took: an input that is back for moments at a
    /// time is one outage, not many, and goes on counting.
    double endedAt_ = -1.0;
    int endedTries_ = 0;
};

} // namespace takt4::ui
