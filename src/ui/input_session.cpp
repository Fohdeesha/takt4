#include "ui/input_session.hpp"

#include <algorithm>
#include <cmath>
#include <exception>
#include <utility>

namespace takt4::ui {

namespace {

/// The first try comes a moment after the input went, and the wait doubles from there.
constexpr double kFirstTrySeconds = 1.0;
constexpr double kRetrySeconds = 2.0;
constexpr double kLongestRetrySeconds = 30.0;
/// A look at the machine loads every ASIO driver on it: not within this long of the last.
constexpr double kLookSeconds = 10.0;
/// How soon after it came back a new outage goes on counting the last one's tries.
constexpr double kCarrySeconds = 30.0;

std::string whole(double value) {
    return std::to_string(std::llround(value));
}

} // namespace

double outageRetrySeconds(int tries) noexcept {
    const int doublings = std::clamp(tries - 1, 0, 4);
    return std::min(kLongestRetrySeconds, kRetrySeconds * static_cast<double>(1 << doublings));
}

std::string InputSession::name() const {
    return input_ ? input_->device.name : std::string("the input");
}

const audio::InputDevice* InputSession::found() const {
    if (!input_) {
        return nullptr;
    }
    // By name: a look at the machine renumbers every device, and the index the input had when it
    // was opened may now belong to something else.
    const std::vector<audio::InputDevice>& inputs = host_->inputs();
    const std::optional<std::size_t> at =
        audio::findInput(inputs, input_->device.name, input_->device.hostApiName);
    return at ? &inputs[*at] : nullptr;
}

void InputSession::enter(Phase phase, double now) {
    // **Everything a phase does not carry goes here**, once, whoever moves it on.
    const bool wasLost = lost();
    phase_ = phase;
    idleDeclared_ = false;
    if (phase != Phase::Restarting) {
        restartWhy_.clear();
    }
    if (phase != Phase::Lost && phase != Phase::Reopened) {
        asking_ = Asking::Nothing;
        openFailed_ = false;
        if (wasLost && phase == Phase::Running) {
            held_ = false; // what was said of it went with the outage: said again if it asks again
            endedAt_ = now;
            endedTries_ = tries_;
        }
        tries_ = 0;
        cause_.clear();
    }
    if (phase == Phase::Stopped) {
        input_.reset();
        endedAt_ = -1.0;
        restarts_.clear();
        held_ = false;
    }
}

void InputSession::started(double now) {
    // A START is the operator's word that the input is worth reopening again.
    enter(Phase::Stopped, now);
    enter(Phase::Running, now);
    input_ = tracker_->current();
    resyncs_ = 0;
    watchdog_.reset(tracker_->stream()->sampleRate(), now);
    // What the driver said while it was being opened belongs to that open, not to the stream it
    // made. Left for the next look, a driver that says anything as it starts was answered with
    // another reopen, and so on every time.
    (void)audio::takeAsioDriverEvents();
    host_->inputTrouble({}, {});
    host_->inputOpened();
}

void InputSession::stopped() {
    enter(Phase::Stopped, 0.0);
    host_->inputTrouble({}, {});
}

audio::InputWatchdog::Reading InputSession::watch(double now) {
    const audio::InputStream* const stream = tracker_->stream();
    if (lost() || stream == nullptr) {
        return {};
    }
    return watchdog_.observe(stream->counters(), now);
}

void InputSession::hold(const std::string& why, double now) {
    askedAt_ = now;
    if (std::exchange(held_, true)) {
        return; // said, with what it asked the first time: a clock that wanders is a new "why"
                // at every look
    }
    host_->inputTrouble(name() + " keeps asking to be reopened, so it is left as it is. Check its "
                                 "clock and sample rate.",
                        why + ": reopened " + std::to_string(kMostRestarts) +
                            " times in a minute. Left as it is until it settles, or START");
}

bool InputSession::restart(const std::string& why, double now) {
    std::erase_if(restarts_, [now](double at) { return now - at > kRestartWindowSeconds; });
    if (held_ || restarts_.size() >= kMostRestarts) {
        hold(why, now);
        return false;
    }
    restarts_.push_back(now);
    restartedAt_ = now;
    // **The rig let go of first**: nothing fires until the reopened input has locked, so a laser
    // held its last clip through the reopen — seconds, when a driver is slow — and the whole hunt
    // after.
    host_->letGoOfTheRig();
    // Waited for, up to `Limits::stop`; a driver that will not stop is let go of. The open after it
    // is not waited for.
    tracker_->stop();
    std::string error;
    const audio::InputDevice* const device = found();
    if (device == nullptr) {
        // **Not there is a failure, not a reason to use the old entry.** The old one's index
        // belongs to the PortAudio session before the last look, and opening it opened whatever now
        // has that number — and said "Audio is back".
        error = name() + " is not there";
    } else {
        try {
            tracker_->beginStart(*device, input_->selection);
            enter(Phase::Restarting, now);
            restartWhy_ = why;
            host_->inputSays(why + "; reopening it...");
            return true;
        } catch (const std::exception& e) {
            error = e.what();
        }
    }
    lose(why + ", and it would not open again (" + error + ")", now, now);
    return true;
}

void InputSession::pollRestart(double now) {
    std::string error;
    switch (tracker_->pollStart(error)) {
    case engine::LiveTracker::Progress::Pending:
        return;
    case engine::LiveTracker::Progress::Done: {
        const std::string why = restartWhy_;
        enter(Phase::Running, now);
        input_ = tracker_->current();
        const double rate = tracker_->stream()->sampleRate();
        resyncs_ = 0;
        watchdog_.reset(rate, now);
        (void)audio::takeAsioDriverEvents();
        host_->inputTrouble({}, {}); // that it was being left as it is, when it had been
        host_->inputOpened();
        // News and not trouble: it is fixed, and asks for nothing.
        host_->inputSays(why + "; reopened at " + whole(rate) + " Hz.\n" + host_->latencyFigures());
        host_->restarted(true, "reopened at " + whole(rate) + " Hz");
        return;
    }
    default:
        lose(restartWhy_ + ", and it would not open again (" +
                 (error.empty() ? std::string("nothing was being opened") : error) + ")",
             now, now);
        host_->restarted(false, "it would not open again, and takt4 is trying to bring it back");
        return;
    }
}

void InputSession::lose(const std::string& cause, double since, double now) {
    const int carried = endedAt_ >= 0.0 && now - endedAt_ < kCarrySeconds ? endedTries_ : 0;
    enter(Phase::Lost, now);
    cause_ = cause;
    since_ = since;
    tries_ = carried;
    nextTry_ = now + kFirstTrySeconds;
    // The outputs let go of the rig as they do when the input goes quiet: an interface unplugged
    // sends nothing at all, so the tracker never hears the silence that says so.
    host_->letGoOfTheRig();
    host_->meterSays("no audio");
    host_->inputTrouble("No audio from " + name() + ". Reopening it...", cause_);
}

void InputSession::open(double now) {
    std::string error;
    const audio::InputDevice* const device = found();
    if (device == nullptr) {
        error = name() + " is not there";
    } else {
        try {
            tracker_->beginStart(*device, input_->selection);
            asking_ = Asking::Open;
            return;
        } catch (const std::exception& e) {
            error = e.what();
        }
    }
    openFailed(error, now);
}

void InputSession::openFailed(const std::string& error, double now) {
    openFailed_ = true;
    const double wait = outageRetrySeconds(tries_);
    nextTry_ = now + wait;
    // **Now first, and short**: the line began with what had gone wrong first, for ever, and the
    // part that said what was so now, and when the next try was, was cut off the end of it.
    const bool there = found() != nullptr;
    std::string reason = cause_;
    if (there) {
        reason += "; the last try: " + error;
    }
    if (const std::string why = host_->whyMissing(name()); !why.empty()) {
        reason += "; " + why;
    }
    host_->inputTrouble("No audio for " + whole(now - since_) + " s: " + name() +
                            (there ? " would not open" : " is not there") + ". Trying again in " +
                            whole(wait) + " s.",
                        reason);
}

void InputSession::tryAgain(double now) {
    ++tries_;
    // The machine looked at again — an interface unplugged, or power-cycled, can come back under
    // another index or only be seen by a fresh enumeration — when the device is not in the list
    // there is, or the last open of it failed.
    if ((found() == nullptr || openFailed_) &&
        (lookedAt_ < 0.0 || now - lookedAt_ >= kLookSeconds)) {
        try {
            if (tracker_->beginRescan()) {
                asking_ = Asking::Rescan;
                return;
            }
        } catch (const std::exception&) {
            // The drivers are not answering: the open below says so.
        }
    }
    open(now);
}

void InputSession::pollLost(double now) {
    // **Nothing here waits for a driver.** An open and a look each held this thread — the window's,
    // PANIC's — for up to ten and thirty seconds, at every try while the interface was gone.
    std::string error;
    if (asking_ == Asking::Rescan) {
        if (tracker_->pollRescan(error) == engine::LiveTracker::Progress::Pending) {
            return;
        }
        // Looked at or not, the open goes ahead on the list there is.
        if (error.empty()) {
            host_->inputsLookedFor();
        }
        lookedAt_ = now;
        asking_ = Asking::Nothing;
        open(now);
        return;
    }
    if (asking_ == Asking::Open) {
        switch (tracker_->pollStart(error)) {
        case engine::LiveTracker::Progress::Pending:
            return;
        case engine::LiveTracker::Progress::Done:
            asking_ = Asking::Nothing;
            openFailed_ = false;
            phase_ = Phase::Reopened;
            input_ = tracker_->current();
            resyncs_ = 0;
            watchdog_.reset(tracker_->stream()->sampleRate(), now);
            (void)audio::takeAsioDriverEvents();
            host_->inputOpened();
            nextTry_ = now + outageRetrySeconds(tries_);
            host_->inputTrouble("No audio for " + whole(now - since_) + " s: " + name() +
                                    " is open again, and has sent nothing yet.",
                                cause_);
            return;
        default:
            asking_ = Asking::Nothing;
            openFailed(error, now);
            return;
        }
    }
    if (phase_ == Phase::Reopened) {
        const audio::InputStream* const stream = tracker_->stream();
        if (stream != nullptr && stream->counters().callbacks > 0) {
            const std::string lasted = whole(now - since_);
            enter(Phase::Running, now);
            host_->inputTrouble({}, {});
            host_->inputSays("Audio is back from " + name() + " after " + lasted +
                             " s without it; reopened at " + whole(stream->sampleRate()) +
                             " Hz.\n" + host_->latencyFigures());
            return;
        }
        if (now < nextTry_) {
            return;
        }
        if (stream != nullptr && input_ && input_->device.isLoopback && !stream->counters().ended) {
            // **A loopback that is open and sends nothing is one with nothing playing**, which is
            // where it is waited for: closed and opened again for as long as nothing played, it
            // said "no audio" and could miss the first beats of what did.
            enter(Phase::Running, now);
            host_->inputTrouble({}, {});
            return;
        }
        // Open, and nothing came: that was a try. Closed again for the next.
        tracker_->stop();
        phase_ = Phase::Lost;
    } else if (now < nextTry_) {
        return;
    }
    tryAgain(now);
}

void InputSession::supervise(const audio::InputWatchdog::Reading& reading,
                             const audio::AsioDriverEvents& events, double now) {
    if (phase_ == Phase::Stopped) {
        return;
    }
    if (phase_ == Phase::Restarting) {
        // Nothing else until it has come out: what the driver says meanwhile belongs to that open.
        pollRestart(now);
        return;
    }
    if (lost()) {
        pollLost(now);
        return;
    }

    // What the ASIO driver said. Each of these means the stream as opened no longer describes the
    // hardware — except a "new rate" that is the rate the stream already runs at. Drivers send that
    // for other news (the SDK's comment names S/PDIF status).
    const double runningAt = watchdog_.openedRate();
    const bool sameRate = events.sampleRateChange && !events.resetRequest &&
                          !events.bufferSizeChange && runningAt > 0.0 &&
                          std::abs(events.reportedRate / runningAt - 1.0) < 0.001;
    if (events.needsReopen() && !sameRate) {
        const char* what = events.resetRequest       ? "asked to be reset"
                           : events.sampleRateChange ? "changed its sample rate"
                                                     : "changed its buffer size";
        (void)restart("The driver for " + name() + " " + what, now);
        return;
    }
    if (events.resync) {
        ++resyncs_;
    }

    if (phase_ == Phase::Quiet && reading.verdict == audio::InputWatchdog::Verdict::Healthy) {
        enter(Phase::Running, now);
        host_->inputSays("Sound on " + name() + " again.");
    }

    switch (reading.verdict) {
    case audio::InputWatchdog::Verdict::Silent:
        // **A loopback's silence is nothing playing, not a dead input** — while its stream is still
        // there. The output it captures unplugged, or its format changed, ends the stream, which
        // reads the same from here and never comes back by itself.
        if (input_ && input_->device.isLoopback && !reading.ended) {
            if (phase_ != Phase::Quiet) {
                enter(Phase::Quiet, now);
                host_->meterSays("nothing playing");
                host_->inputSays(
                    "Nothing is playing on " + name() +
                    ". takt4 is listening, and follows it as soon as something plays.");
            }
            // **And as long as no signal takes, it is no signal.** The tracker counts silence in
            // the hops it is given, and a loopback sends none, so it stayed locked at the last
            // tempo and never let go of the rig.
            if (!idleDeclared_ &&
                reading.silentForSeconds >= tracker_->engine().noSignalSeconds()) {
                idleDeclared_ = tracker_->engine().post(engine::Command::inputIdle());
            }
            return;
        }
        lose(name() + (reading.ended ? " closed its stream" : " stopped sending"),
             now - reading.silentForSeconds, now);
        return;
    case audio::InputWatchdog::Verdict::RateChanged: {
        const double opened =
            tracker_->stream() != nullptr ? tracker_->stream()->sampleRate() : runningAt;
        // What an operator hears as "every tempo is slightly wrong": the resampler converting at
        // the old ratio from a clock another program has moved. Measured, not said, so it is acted
        // on even while the driver's word is not — once a minute.
        if (held_ && now - restartedAt_ > kRestartWindowSeconds) {
            held_ = false;
        }
        (void)restart("The clock of " + name() + " moved from " + whole(opened) + " Hz to about " +
                          whole(reading.measuredRate) + " Hz",
                      now);
        return;
    }
    case audio::InputWatchdog::Verdict::Starting:
    case audio::InputWatchdog::Verdict::Healthy:
        break;
    }
    if (held_ && now - askedAt_ >= kHoldSeconds) {
        held_ = false;
        restarts_.clear();
        host_->inputTrouble({}, {});
    }
}

void InputSession::loseForTests(const engine::LiveTracker::Running& input, double now) {
    tracker_->stop();
    enter(Phase::Stopped, now);
    input_ = input;
    lose(input.device.name + " stopped sending", now, now);
}

void InputSession::runForTests(const engine::LiveTracker::Running& input, double now) {
    enter(Phase::Stopped, now);
    enter(Phase::Running, now);
    input_ = input;
    resyncs_ = 0;
    watchdog_.reset(input.device.defaultSampleRate, now);
}

void InputSession::settledForTests(const engine::LiveTracker::Running& input, double now) {
    tracker_->stop();
    enter(Phase::Running, now);
    input_ = input;
    host_->inputTrouble({}, {});
}

} // namespace takt4::ui
