#include "core/output/transports.hpp"

#include "core/output/midi_ports.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <exception>
#include <iterator>
#include <stdexcept>
#include <utility>

namespace takt4::output {
namespace {

/// Link is only told about a tempo that really moved. Below this the change is under a
/// hundredth of a BPM, which no peer can act on and which the refined tempo produces on
/// almost every beat.
constexpr double kLinkTempoEpsilon = 0.005;

/// A phase error in beats below which Link is sent the plain tempo and nothing is nudged. A
/// beat's stamp jitters by a few milliseconds, and nudging on that would put the jitter into
/// every peer's tempo display; 0.02 of a beat is 9 ms at 128 BPM.
constexpr double kLinkPhaseDeadband = 0.02;
/// How many beats a nudge spreads a phase error over. Eight: an eighth of what is left goes on
/// each beat, so a quarter-beat error is inside the deadband after about nineteen beats —
/// five bars — where the nudging stops, and no peer's tempo moves by more than the clamp.
constexpr double kLinkNudgeBeats = 8.0;
/// The most a nudge moves the tempo Link is sent, either way — 2.6 BPM at 128. Gentle enough
/// that a peer's own tempo display barely wavers, and a peer following Link's tempo — Resolume
/// scrubbing video to it — does not visibly speed up.
constexpr double kLinkMaxNudge = 0.02;

/// Seconds as whole microseconds; nothing for a number that is not one, whose conversion is
/// undefined.
std::int64_t toMicros(double seconds) noexcept {
    return std::isfinite(seconds) ? static_cast<std::int64_t>(seconds * 1e6) : 0;
}

/// How many of the clocks' beats go by in one published beat: one, or two or four under the
/// operator's ×2 — which doubles the tempo the clocks carry and cannot double the beats
/// (`TempoState::clockOctaves`).
std::uint32_t clockBeatsPerBeat(const tracking::BeatEvent& event) noexcept {
    return std::uint32_t{1} << std::clamp(event.clockOctaves, 0, 2);
}

/// The rate the published beats are going out at (`TempoState::gridBpm`), or the published tempo
/// for a beat that does not say — one built by hand.
double gridBpmOf(const tracking::BeatEvent& event) noexcept {
    return event.gridBpm > 0.0 ? event.gridBpm : event.bpm;
}

/// Why `device` would not open, in the words its row shows — from inside the `catch` that
/// caught what opening it threw. Not on the machine and held by another program are told apart:
/// they have different fixes, and the first used to be said of both.
std::string whyNotOpened(const std::string& device) {
    try {
        throw;
    } catch (const MidiPortBusy& e) {
        return e.reason();
    } catch (const MidiPortMissing&) {
        return "no MIDI device called \"" + device +
               "\" \xE2\x80\x94 plug it in, takt4 is looking for it";
    } catch (const std::exception& e) {
        return e.what();
    }
}

} // namespace

Transports::Transports(const Config& config)
    : openMidi_(config.openMidi), latencyMicros_(toMicros(config.latencySeconds)),
      link_(std::make_unique<LinkSession>(120.0)),
      osc_(std::make_unique<OscPublisher>(config.oscPrefix)),
      dmx_(std::make_unique<dmx::DmxEngine>()), artnet_(std::make_unique<dmx::ArtNetPublisher>()),
      oscPrefix_(config.oscPrefix) {
    // The patch first: every Art-Net node is fed the universes the patch uses.
    dmx_->setPatch(config.patch);
    std::vector<OutputTarget> outputs = config.outputs;
    if (config.link) {
        (void)ensureLinkOutput(outputs, true);
        outputs.front().enabled = true;
    }
    if (config.midiClockPort && !config.midiClockPort->empty()) {
        const bool named = std::any_of(outputs.begin(), outputs.end(), [&](const OutputTarget& t) {
            return t.kind == OutputTarget::Kind::MidiClock && t.device == *config.midiClockPort;
        });
        if (!named) {
            OutputTarget clock;
            clock.kind = OutputTarget::Kind::MidiClock;
            clock.device = *config.midiClockPort;
            clock.name = clock.device;
            clock.id = newOutputId(outputs);
            outputs.push_back(std::move(clock));
        }
    }
    setOutputs(outputs);
}

void Transports::setPatch(std::vector<dmx::Fixture> patch) {
    dmx_->setPatch(std::move(patch));
}

void Transports::startOutputs(double now) {
    started_ = true;
    lastNow_ = now;
    // A session joined now may already be somebody else's, with their phase; the first locked
    // beat has to put it under the music again. See `publishToLink`.
    linkSnapped_ = false;
    if (linkEnabled_ && !linkFollowing_) {
        link_->enable(true);
    }
}

void Transports::stopOutputs() noexcept {
    stopClock();
    started_ = false;
    link_->enable(false);
}

void Transports::startClock(double now) {
    clockRunning_ = true;
    lastNow_ = now;
    for (Clock& clock : clocks_) {
        // Ticks from the press, so a receiver has the tempo; Start waits for the first locked
        // downbeat. See `publishClocks`.
        clock.clock->startTicking(now);
    }
}

void Transports::stopClock() noexcept {
    if (clockRunning_) {
        for (Clock& clock : clocks_) {
            clock.clock->stop();
        }
    }
    clockRunning_ = false;
}

void Transports::setLinkEnabled(bool on) {
    for (OutputTarget& target : outputs_) {
        if (target.kind == OutputTarget::Kind::Link) {
            target.enabled = on;
        }
    }
    applyLinkEnabled(on);
}

void Transports::applyLinkEnabled(bool on) {
    linkEnabled_ = on;
    // Only actually joined while the outputs are running: switching Link on before Start
    // says what to do, not to do it now. And never while following Link, when the session is the
    // follower's to switch (`setLinkFollowing`): the switch is kept for when following stops.
    if (!linkFollowing_) {
        link_->enable(on && started_);
    }
    // A session joined or rejoined starts from nothing — or from a peer's timeline, which is
    // older than ours and wins on join — so the next locked beat snaps it and resends the tempo
    // rather than finding it unchanged.
    lastLinkBpm_ = -1.0;
    linkSnapped_ = false;
}

void Transports::setLinkFollowing(bool following) {
    if (following == linkFollowing_) {
        return;
    }
    linkFollowing_ = following;
    // The session changes hands either way: to the follower switched off, and back to the Link
    // output's switch.
    link_->enable(!following && linkEnabled_ && started_);
    // And leading again starts afresh, as a session joined does: the next locked beat snaps it
    // and sends the tempo, whatever the session did while it was followed.
    lastLinkBpm_ = -1.0;
    linkSnapped_ = false;
    linkPeers_ = 0;
    barsApart_ = 0;
}

void Transports::setClockInput(std::string_view port) {
    std::string device(midiPortBaseName(port));
    if (device == clockInput_) {
        return;
    }
    clockInput_ = std::move(device);
    // Which clocks may be opened has changed, and nothing else: every output keeps its place.
    const std::vector<OutputTarget> targets = outputs_;
    setOutputs(targets);
}

bool Transports::loopsBack(const OutputTarget& target) const noexcept {
    return target.kind == OutputTarget::Kind::MidiClock && !clockInput_.empty() &&
           midiPortBaseName(target.device) == clockInput_;
}

MidiClock* Transports::midiClock() const noexcept {
    return clocks_.empty() ? nullptr : clocks_.front().clock.get();
}

MidiOutput* Transports::midiPort() const noexcept {
    if (clocks_.empty()) {
        return nullptr;
    }
    const auto found = midiDevices_.find(clocks_.front().device);
    return found == midiDevices_.end() ? nullptr : found->second.get();
}

std::uint64_t Transports::clockTicksSkipped() const noexcept {
    std::uint64_t skipped = 0;
    for (const Clock& clock : clocks_) {
        skipped += clock.clock->ticksSkipped();
    }
    return skipped;
}

std::optional<std::string> Transports::midiClockPort() const {
    for (const OutputTarget& target : outputs_) {
        if (target.enabled && target.kind == OutputTarget::Kind::MidiClock) {
            return target.device;
        }
    }
    return std::nullopt;
}

MidiOutput* Transports::openDevice(const std::string& device) {
    if (device.empty()) {
        return nullptr;
    }
    // Opened once however many things name it: the MIDI clock and any number of rule targets
    // down one cable is the ordinary rig, and some drivers refuse a second open.
    const auto found = midiDevices_.find(device);
    if (found != midiDevices_.end()) {
        // One that has gone quiet is looked for again now rather than at the next second's
        // try: the outputs are posted again by RESCAN, which is an operator saying "it is
        // plugged back in".
        if (found->second->failing() && found->second->reconnect()) {
            reopened_.push_back(device);
        }
        return found->second.get();
    }
    // Throws if it is not on the machine.
    std::unique_ptr<MidiOutput> opened =
        openMidi_ ? openMidi_(device) : std::make_unique<MidiOutput>(device);
    MidiOutput* const port = opened.get();
    midiDevices_.emplace(device, std::move(opened));
    return port;
}

void Transports::closeUnusedDevices() noexcept {
    for (auto entry = midiDevices_.begin(); entry != midiDevices_.end();) {
        bool wanted = false;
        for (const OutputTarget& target : outputs_) {
            if (target.enabled &&
                (target.kind == OutputTarget::Kind::Midi ||
                 target.kind == OutputTarget::Kind::MidiClock) &&
                target.device == entry->first && !loopsBack(target)) {
                wanted = true;
                break;
            }
        }
        entry = wanted ? std::next(entry) : midiDevices_.erase(entry);
    }
}

void Transports::setOutputs(const std::vector<OutputTarget>& targets) {
    outputs_ = targets;
    outputPorts_.assign(outputs_.size(), nullptr);
    clockProblems_.clear();
    deviceProblems_.clear();
    std::vector<Clock> previous = std::move(clocks_);
    clocks_.clear();
    // Link's switch and delay come from the Link output — and a list with none leaves both as
    // they were, since a caller that never had one (`takt4-cli`, `setOscTargets`) switches Link
    // with `setLinkEnabled` and must not have it switched off by replacing its OSC targets.
    bool linkListed = false;
    bool linkOn = false;
    double linkDelay = linkDelay_;

    // The bit a rule's routing mask uses is the target's index in *this* list, so an OSC
    // publisher that only holds the OSC ones still has to be told which bit each is.
    std::string failures;
    const auto fail = [&failures](const std::string& name, const std::string& why) {
        // One target that will not open must not cost the others: a controller unplugged
        // since the preset was written is an ordinary state of the world, and the rest of
        // the rig should still be sending. Collected and raised once at the end so the
        // caller can say which.
        failures += failures.empty() ? "" : "; ";
        failures += name + ": " + why;
    };
    std::vector<OscPublisher::TargetSpec> osc;
    std::vector<dmx::ArtNetPublisher::TargetConfig> nodes;
    for (std::size_t i = 0; i < outputs_.size(); ++i) {
        const OutputTarget& target = outputs_[i];
        if (target.kind == OutputTarget::Kind::Link && !linkListed) {
            linkListed = true;
            linkDelay =
                std::clamp(target.delaySeconds, kMinOutputDelaySeconds, kMaxOutputDelaySeconds);
        }
        if (!target.enabled) {
            continue; // switched off sends nothing, of either kind
        }
        const double delay =
            std::clamp(target.delaySeconds, kMinOutputDelaySeconds, kMaxOutputDelaySeconds);
        switch (target.kind) {
        case OutputTarget::Kind::Osc:
            osc.push_back({target.id, target.host, target.port, i, delay, target.sendsNamespace});
            break;
        case OutputTarget::Kind::ArtNet: {
            dmx::ArtNetPublisher::TargetConfig node;
            node.host = target.host;
            node.port = target.port;
            node.delaySeconds = delay;
            node.bit = i;
            node.id = target.id;
            nodes.push_back(std::move(node));
            break;
        }
        case OutputTarget::Kind::Midi:
        case OutputTarget::Kind::MidiClock:
            try {
                openMidiRow(i, previous);
            } catch (const std::exception& e) {
                fail(target.name, e.what());
            }
            break;
        case OutputTarget::Kind::Link:
            linkOn = true;
            break;
        }
    }
    // A clock no row names any more is told to stop, so its receiver is not left playing.
    for (Clock& gone : previous) {
        if (gone.clock != nullptr) {
            gone.clock->stop();
        }
    }
    previous.clear(); // before `closeUnusedDevices` closes a device one of them sent down
    linkDelay_ = linkDelay;
    if (linkListed && linkOn != linkEnabled_) {
        applyLinkEnabled(linkOn);
    }
    for (const auto& [bit, why] : osc_->setTargets(osc)) {
        fail(outputs_[bit].name, why);
    }
    for (const auto& [bit, why] : artnet_->setTargets(nodes)) {
        fail(outputs_[bit].name, why);
    }
    closeUnusedDevices();
    noteReopened();
    if (!failures.empty()) {
        throw std::runtime_error(failures);
    }
}

void Transports::noteReopened() noexcept {
    for (const std::string& device : reopened_) {
        const auto found = midiDevices_.find(device);
        if (found == midiDevices_.end()) {
            continue;
        }
        // **A clock's receiver missed everything while it was gone** — the ticks, and any Start or
        // Song Position — and came back stopped, or off the beat and the bar by what it missed. It
        // is started again on the next downbeat (`MidiClock::receiverLost`).
        for (Clock& clock : clocks_) {
            if (clock.device == device && clock.clock) {
                clock.clock->receiverLost();
            }
        }
        for (std::size_t i = 0; i < outputPorts_.size() && i < kMaxRoutableTargets; ++i) {
            if (outputPorts_[i] == found->second.get()) {
                midiBack_ |= std::uint64_t{1} << i;
            }
        }
    }
    reopened_.clear();
}

void Transports::openMidiRow(std::size_t i, std::vector<Clock>& previous) {
    const OutputTarget& target = outputs_[i];
    const bool ticks = target.kind == OutputTarget::Kind::MidiClock;
    std::map<std::size_t, std::string>& problems = ticks ? clockProblems_ : deviceProblems_;
    problems.erase(i);
    if (ticks) {
        // Never to the device the clock is followed from (`setClockInput`).
        if (loopsBack(target)) {
            problems[i] = std::string(kClockLoopProblem);
            return;
        }
        // One clock a device: two would tick it twice as fast.
        const auto ticking = std::find_if(clocks_.begin(), clocks_.end(), [&](const Clock& c) {
            return c.device == target.device;
        });
        if (ticking != clocks_.end()) {
            problems[i] =
                "\"" + outputs_[ticking->output].name + "\" already sends the clock to that device";
            return;
        }
    }
    MidiOutput* port = nullptr;
    try {
        port = openDevice(target.device);
    } catch (const std::exception&) {
        problems[i] = whyNotOpened(target.device);
        throw;
    }
    if (port == nullptr) {
        problems[i] = "no MIDI device chosen";
        return;
    }
    if (!ticks) {
        outputPorts_[i] = port;
        return;
    }
    Clock clock;
    clock.output = i;
    clock.device = target.device;
    clock.delay = std::clamp(target.delaySeconds, kMinOutputDelaySeconds, kMaxOutputDelaySeconds);
    // The same device's clock carries on — its ticks, its tempo and whether its receiver has been
    // told to play — so an edit to another row, or to this one's delay or name, is not a Stop and a
    // Start at the far end.
    const auto kept = std::find_if(previous.begin(), previous.end(), [&](const Clock& c) {
        return c.clock != nullptr && c.device == target.device;
    });
    if (kept != previous.end()) {
        clock.clock = std::move(kept->clock);
    } else {
        clock.clock = std::make_unique<MidiClock>(*port, 120.0);
        if (clockRunning_) {
            // From now, not from when the clock started: `advance` would otherwise try to emit
            // every tick of the set so far. And started on the next locked downbeat, like any
            // other, rather than at the moment it was added.
            clock.clock->startTicking(lastNow_);
        }
    }
    clocks_.push_back(std::move(clock));
}

bool Transports::setOutputDelay(std::string_view id, double seconds) {
    // Not a number is no delay at all: clamped, it stays not a number, and an output held to a
    // moment that is not one is held for ever. Every caller refuses one first; this is the last
    // place it could get in.
    if (!std::isfinite(seconds)) {
        return false;
    }
    for (std::size_t i = 0; i < outputs_.size(); ++i) {
        if (id.empty() || outputs_[i].id != id) {
            continue;
        }
        const double delay = std::clamp(seconds, kMinOutputDelaySeconds, kMaxOutputDelaySeconds);
        outputs_[i].delaySeconds = delay;
        switch (outputs_[i].kind) {
        case OutputTarget::Kind::Osc:
            osc_->setDelay(i, delay);
            break;
        case OutputTarget::Kind::ArtNet:
            (void)artnet_->setDelay(i, delay);
            break;
        case OutputTarget::Kind::MidiClock:
            for (Clock& clock : clocks_) {
                if (clock.output == i) {
                    clock.delay = delay;
                }
            }
            break;
        case OutputTarget::Kind::Link:
            linkDelay_ = delay;
            break;
        case OutputTarget::Kind::Midi:
            break; // `RuleSink` reads it from `outputs()` as each message is held
        }
        return true;
    }
    return false;
}

std::vector<Transports::Problem> Transports::problems() const {
    // One per output, in the order the outputs are listed, so a status line built from these
    // reads in the order the rows do.
    std::vector<std::string> byOutput(outputs_.size());
    const auto note = [&](std::size_t bit, const std::string& why) {
        // Still being looked up is not a problem yet, and saying so would flash a warning on
        // every launch with a named target.
        if (why.empty() || why.rfind("looking up", 0) == 0 || bit >= outputs_.size()) {
            return;
        }
        byOutput[bit] = why;
    };
    for (std::size_t i = 0; i < osc_->targetCount(); ++i) {
        note(osc_->outputOf(i), osc_->target(i).problem());
    }
    for (std::size_t i = 0; i < artnet_->targetCount(); ++i) {
        note(artnet_->outputOf(i), artnet_->target(i).problem());
    }
    // And a MIDI output whose device would not open. It used to be said once, from the command
    // that opened it, and then written over by whatever the status line said next — a host
    // that would not resolve, most often, which is found out later.
    for (const auto& [row, why] : deviceProblems_) {
        if (row < outputs_.size() && row < outputPorts_.size() && outputs_[row].enabled &&
            outputPorts_[row] == nullptr) {
            byOutput[row] = why;
        }
    }
    // And a MIDI clock that could not be had: its device is not here, another program holds
    // it, or another clock already ticks it. Already in the words the row shows.
    for (const auto& [row, why] : clockProblems_) {
        if (row < outputs_.size()) {
            byOutput[row] = why;
        }
    }
    // Two Art-Net outputs to one node: the node is sent every universe twice, at twice the 44 Hz
    // it takes, with two runs of sequence numbers it reads as frames out of order. Said on the
    // second row, which is the one to take away.
    for (std::size_t j = 0; j < artnet_->targetCount(); ++j) {
        for (std::size_t i = 0; i < j; ++i) {
            const std::size_t row = artnet_->outputOf(j);
            const std::size_t first = artnet_->outputOf(i);
            if (dmx::sameNode(artnet_->target(i), artnet_->target(j)) && row < byOutput.size() &&
                first < outputs_.size() && byOutput[row].empty()) {
                const OutputTarget& other = outputs_[first];
                byOutput[row] = "sends to the same node as " +
                                (other.name.empty() ? "another Art-Net output" : other.name) +
                                " \xE2\x80\x94 the node is sent every frame twice";
                break;
            }
        }
    }
    std::vector<Problem> problems;
    for (std::size_t i = 0; i < byOutput.size(); ++i) {
        if (!byOutput[i].empty()) {
            problems.push_back(
                Problem{outputs_[i].id, outputs_[i].name + ": " + byOutput[i], byOutput[i]});
        }
    }
    return problems;
}

std::vector<std::string> Transports::outputProblems() const {
    std::vector<std::string> lines;
    for (Problem& problem : problems()) {
        lines.push_back(std::move(problem.text));
    }
    return lines;
}

void Transports::refreshTargets() noexcept {
    osc_->refresh();
    artnet_->refresh();
}

std::vector<Transports::OscTarget> Transports::oscTargets() const {
    std::vector<OscTarget> targets;
    for (const OutputTarget& target : outputs_) {
        if (target.kind == OutputTarget::Kind::Osc) {
            targets.emplace_back(target.host, target.port);
        }
    }
    return targets;
}

void Transports::setOscTargets(const std::vector<OscTarget>& targets) {
    setOutputs(oscOutputs(targets));
}

MidiOutput* Transports::midiTarget(std::size_t index) const noexcept {
    return index < outputPorts_.size() ? outputPorts_[index] : nullptr;
}

bool Transports::anyOutputIn(std::uint64_t outputs) const noexcept {
    if (osc_->anyTargetIn(outputs)) {
        return true;
    }
    for (std::size_t i = 0; i < outputPorts_.size() && i < kMaxRoutableTargets; ++i) {
        if (outputPorts_[i] != nullptr && (outputs & (std::uint64_t{1} << i)) != 0) {
            return true;
        }
    }
    return false;
}

void Transports::setMidiClockPort(const std::optional<std::string>& port) {
    const bool wanted = port && !port->empty();
    if (wanted && clocks_.size() == 1 && clocks_.front().device == *port) {
        // The same port again. Nothing to change — unless that device has gone, when picking
        // it again is the operator saying "try it now", and it used to be ignored because the
        // port was "already open".
        if (midiPort() != nullptr) {
            (void)openDevice(*port);
            noteReopened();
        }
        return;
    }
    if (wanted) {
        // Opened before anything is changed, so a port that will not open leaves the clock
        // that was working exactly where it was. `openDevice` shares it with any rule target
        // on the same cable rather than opening it twice.
        (void)openDevice(*port);
    }
    std::vector<OutputTarget> outputs;
    for (const OutputTarget& target : outputs_) {
        if (target.kind != OutputTarget::Kind::MidiClock) {
            outputs.push_back(target);
        }
    }
    if (wanted) {
        OutputTarget clock;
        clock.kind = OutputTarget::Kind::MidiClock;
        clock.device = *port;
        clock.name = *port;
        clock.id = newOutputId(outputs);
        outputs.push_back(std::move(clock));
    }
    setOutputs(outputs);
}

std::vector<std::string> Transports::lostMidiDevices() const {
    std::vector<std::string> lost;
    for (const auto& [name, device] : midiDevices_) {
        if (device->lost()) {
            lost.push_back(name);
        }
    }
    return lost;
}

std::size_t Transports::lostMidiCount() const noexcept {
    std::size_t lost = 0;
    for (const auto& entry : midiDevices_) {
        if (entry.second->lost()) {
            ++lost;
        }
    }
    return lost;
}

void Transports::maintainMidi(double now) noexcept {
    if (midiMaintainedAt_ >= 0.0 && now - midiMaintainedAt_ < kMidiReconnectSeconds) {
        return;
    }
    midiMaintainedAt_ = now;
    // Every device, not only the clock's: a lighting desk on a rule target unplugged and
    // plugged back in is the same failure and wants the same answer. The clock and every rule
    // hold the `MidiOutput` itself, never the port inside it, so the next tick simply goes out.
    try {
        for (auto& [name, device] : midiDevices_) {
            if (device->failing() && device->reconnect()) {
                reopened_.push_back(name);
            }
        }
    } catch (const std::exception&) {
        // Out of memory for a name: the device is open again, which is what mattered most.
    }
    noteReopened();
    // **And an output whose device was not there when it was set up**, or was another program's: a
    // desk switched on after takt4 stayed shut for the night, its row naming a RESCAN that is not
    // offered while takt4 listens.
    std::vector<Clock> none;
    for (std::size_t i = 0; i < outputs_.size() && i < outputPorts_.size(); ++i) {
        const OutputTarget& target = outputs_[i];
        const bool shut =
            (target.kind == OutputTarget::Kind::Midi && outputPorts_[i] == nullptr) ||
            (target.kind == OutputTarget::Kind::MidiClock && clockProblems_.contains(i));
        if (!target.enabled || target.device.empty() || !shut) {
            continue;
        }
        try {
            openMidiRow(i, none);
        } catch (const std::exception&) {
            // Not yet: its row says why, and the next look tries again.
        }
    }
}

void Transports::advance(double now, const tracking::TempoState& state, bool running,
                         std::optional<features::Intensity> intensity) {
    lastNow_ = now;
    maintainMidi(now);
    for (Clock& clock : clocks_) {
        (void)clock.clock->advance(now);
    }
    osc_->setNow(now);
    setOscOffset();
    // Before this round's state, so a message held from an earlier round goes out ahead of
    // one sent now.
    osc_->flushDue();
    osc_->setIntensity(intensity);
    osc_->publishState(state, running);

    // The lighting half, and the reason it is here rather than in `publish`: a fade is not
    // waiting for a beat, it is waiting for a clock. Every running effect is advanced and the
    // frames that are due go out — every universe 44 times a second, which `ArtNetPublisher`
    // paces.
    //
    // Ticked even with no Art-Net target configured. It costs nothing with no patch, and with
    // a patch and no node it keeps the levels a UI shows honest, so that an operator building
    // a rig can watch the numbers move before the node arrives.
    dmx_->tick(now);
    artnet_->publish(*dmx_, now);
}

void Transports::setOscOffset() noexcept {
    // The latency offset applies to OSC as well as to the two clock transports. It did not, for
    // most of this file's life, and that was a hole rather than a decision: an operator
    // pulling the slider back to put a media server's clip change on the beat moved Link and
    // the MIDI clock and left the OSC the media server actually listens to exactly where it
    // was. The three now agree about what the number means, and so does a rule's MIDI and
    // lighting — see `RuleSink`.
    osc_->setOffsetSeconds(latencySeconds());
}

double Transports::leadSeconds() const noexcept {
    // The earliest output of the kinds a beat's messages are held for: OSC and MIDI, and
    // Art-Net, whose lighting starts early by the earliest node's lead. A switched-off output
    // sends nothing, so its delay asks for nothing either; with none on, there is nothing to be
    // early for, and the beat is the rig's offset away like any other.
    bool any = false;
    double earliest = 0.0;
    for (const OutputTarget& target : outputs_) {
        if (target.enabled &&
            (target.kind == OutputTarget::Kind::Osc || target.kind == OutputTarget::Kind::Midi ||
             target.kind == OutputTarget::Kind::ArtNet)) {
            const double delay =
                std::clamp(target.delaySeconds, kMinOutputDelaySeconds, kMaxOutputDelaySeconds);
            earliest = any ? std::min(earliest, delay) : delay;
            any = true;
        }
    }
    const double slack = latencySeconds() + earliest;
    if (slack <= 0.0) {
        return slack; // ahead of the beat, on a prediction: as it always was
    }
    // **Positive: the measured beat is waited for.** Every output is that much behind the beat,
    // so a locked beat's messages can go out on the beat as it was heard rather than on the one
    // predicted from the beat before — which is what Link and the MIDI clock are given — and
    // lights, Link and the clocks then agree on a phase correction in the same beat. The
    // prediction stands by: if the heard beat is later than this, it fires, `kPredictionMargin`
    // before the earliest output needs it.
    return std::max(0.0, slack - kPredictionMargin);
}

double Transports::tailSeconds() const noexcept {
    double latest = 0.0;
    for (const OutputTarget& target : outputs_) {
        // Every kind a beat's messages are held for — Art-Net too: a node set late still wants
        // the lighting a beat heard late starts, and leaving its delay out made a beat stale on a
        // rig with a long Art-Net delay that every node still wanted.
        if (target.enabled &&
            (target.kind == OutputTarget::Kind::Osc || target.kind == OutputTarget::Kind::Midi ||
             target.kind == OutputTarget::Kind::ArtNet)) {
            latest = std::max(latest, std::clamp(target.delaySeconds, kMinOutputDelaySeconds,
                                                 kMaxOutputDelaySeconds));
        }
    }
    return std::max(0.0, latencySeconds() + latest);
}

void Transports::publishClocks(const tracking::BeatEvent& event, std::int64_t hostMicros,
                               double beatTime) {
    const std::int64_t latencyMicros = latencyMicros_.load(std::memory_order_relaxed);
    // **The beats going out, never the number blind** — `TempoState::gridBpm`. A number frozen at
    // 188 where a lost lock left it, over beats at 94, ticked a receiver at twice the music and
    // restarted it every bar, since its quarter notes and the tracker's beats then disagreed two
    // to one. The operator's ×2 alone runs the clock above the beats, which is what it is for.
    const double grid = gridBpmOf(event);
    const std::uint32_t perBeat = clockBeatsPerBeat(event);
    const double tempo = grid * static_cast<double>(perBeat);
    for (Clock& clock : clocks_) {
        MidiClock& midi = *clock.clock;
        midi.setTempo(tempo);
        // The beat's own time, not the round that drained it: the audio arrived a pipeline's
        // worth of time before the beat was called, and the clock used to be synced to when it
        // was *drained* — late by that pipeline, plus the latency offset. The clock steers
        // towards the beat rather than jumping to it; see `MidiClock::syncToBeat`. And this
        // clock's own delay on top, like every output's.
        const double heardAt = beatTime + static_cast<double>(latencyMicros) / 1e6 + clock.delay;
        midi.syncToBeat(heardAt);
        // A receiver's bar 1 is the first tick after Start, so Start waits for a locked beat to
        // say where the bars are, and then for the downbeat of the grid it sits on. Given again
        // on every locked beat until it has gone, so the grid follows the tempo meanwhile.
        //
        // **Only a beat whose place in the bar is known says where the bars are.** The tracker
        // publishes `beatInBar` 0 before it has found a bar, and that was read as beat 1 — so a
        // receiver's bar 1 could land on beat 2, 3 or 4 and stay there for the run. Link's path
        // already waited for this (`phased`, below).
        if (event.locked && grid > 0.0 && event.beatInBar > 0 && event.beatsPerBar > 0) {
            const double beat = 60.0 / grid;
            const std::uint32_t meter = event.beatsPerBar;
            const std::uint32_t inBar = std::clamp<std::uint32_t>(event.beatInBar, 1, meter);
            // The receiver counts its own quarter notes, `perBeat` of them to a published beat, and
            // its bars in those: the tracker's downbeat starts one of them, and this beat is the
            // start of the receiver's quarter note `(inBar - 1) * perBeat` from there.
            const std::uint32_t receiverBeat = ((inBar - 1) * perBeat) % meter + 1;
            if (midi.waitingToStart()) {
                // On the tracker's own downbeats, so the receiver's bar 1 is the music's even
                // where its bar is a part of the tracker's.
                midi.startOnDownbeat(heardAt - static_cast<double>(inBar - 1) * beat,
                                     static_cast<double>(meter) * beat);
            } else {
                // And once it has started, its bars follow the tracker's: a DOWNBEAT press, or a
                // bar found again elsewhere after a break, restarts the receiver on the new
                // downbeat — Song Position cannot move it while it plays.
                midi.followBar(heardAt, receiverBeat, meter);
            }
        }
    }
    if (linkEnabled_) {
        // The Link output's delay goes where the rig's latency does: under the beat's stamp.
        publishToLink(event, hostMicros, latencyMicros + toMicros(linkDelay_));
    }
}

void Transports::publishBeat(const tracking::BeatEvent& event, double moment, double now,
                             std::uint64_t count, std::uint64_t bar) {
    // A beat queued for a delayed target is due its delay after *this* beat's moment, not
    // after whenever the next round happens to run.
    osc_->setNow(now);
    setOscOffset();
    beats_.fetch_add(1, std::memory_order_relaxed);
    if (event.downbeat) {
        downbeats_.fetch_add(1, std::memory_order_relaxed);
    }
    osc_->publishBeat(event, moment, count, bar);
}

void Transports::publishBar(std::uint64_t bar, double now) {
    osc_->setNow(now);
    setOscOffset();
    downbeats_.fetch_add(1, std::memory_order_relaxed);
    osc_->publishBar(bar);
}

void Transports::publish(const tracking::BeatEvent& event, std::int64_t hostMicros,
                         double beatTime) {
    lastNow_ = beatTime;
    publishClocks(event, hostMicros, beatTime);
    publishBeat(event, beatTime, beatTime);
}

void Transports::setLatencySeconds(double seconds) noexcept {
    if (!std::isfinite(seconds)) {
        return; // as `setOutputDelay`: kept as it was
    }
    latencyMicros_.store(toMicros(seconds), std::memory_order_relaxed);
}

double Transports::latencySeconds() const noexcept {
    return static_cast<double>(latencyMicros_.load(std::memory_order_relaxed)) / 1e6;
}

void Transports::publishToLink(const tracking::BeatEvent& event, std::int64_t hostMicros,
                               std::int64_t latencyMicros) {
    // Following Link, the beats are Link's own: committing them back would be leading the session
    // being followed. See `setLinkFollowing`.
    if (linkFollowing_) {
        return;
    }
    // Without a host time source — the offline path — there is nothing meaningful to
    // align to, so Link is left alone.
    if (hostMicros == 0) {
        return;
    }
    // **Nothing while the tracker is hunting** — neither tempo nor phase. Before the first lock
    // the tempo is the hunt's, octave flips and all, and every Start used to overwrite
    // Resolume's tempo with it for a few seconds. And the next lock snaps again: whatever the
    // session did in between, it is put back under the music then.
    // The beats' rate, and the operator's ×2 over it: see `publishClocks`.
    const std::uint32_t perBeat = clockBeatsPerBeat(event);
    const double tempo = gridBpmOf(event) * static_cast<double>(perBeat);
    if (!event.locked || !(tempo > 0.0)) {
        linkSnapped_ = false;
        return;
    }
    // A peer joining can bring its own timeline — the older session wins on join — so a new
    // peer is a reason to snap again too. Cheap: one beat, one question.
    const std::size_t peers = link_->numPeers();
    if (peers > linkPeers_) {
        linkSnapped_ = false;
    }
    linkPeers_ = peers;
    // **And so is a move of the Link output's delay, or of the rig's latency, of more than the
    // deadband.** It used to be read on the next beat as a phase error and nudged out at an
    // eighth a beat: 100 ms took nine seconds to settle, with every peer's tempo up to 2.6 BPM
    // off meanwhile — slow, wobbling feedback for an operator dragging the delay to line
    // Resolume up. The delay is a place to put the beat, not drift.
    if (linkSnapped_ && std::abs(static_cast<double>(latencyMicros - linkSnappedOffset_)) / 1e6 *
                                tempo / 60.0 >
                            kLinkPhaseDeadband) {
        linkSnapped_ = false;
    }

    const std::chrono::microseconds at{hostMicros + latencyMicros};
    // Bar phase needs a bar: before the first downbeat only the tempo goes.
    const bool phased = event.beatInBar > 0 && event.beatsPerBar > 0;
    // The session's own beat this one falls on: `perBeat` of Link's beats to each published one,
    // its bar the tracker's meter of them — so under a ×2 the tracker's downbeat starts one of
    // Link's bars, and the beat after it is Link's beat 3.
    const double beat =
        phased ? static_cast<double>(((event.beatInBar - 1) * perBeat) % event.beatsPerBar) : 0.0;
    const double quantum = phased ? static_cast<double>(event.beatsPerBar) : 1.0;
    const auto sendTempo = [&](double bpm) {
        if (std::abs(bpm - lastLinkBpm_) > kLinkTempoEpsilon) {
            link_->setTempo(bpm, at);
            lastLinkBpm_ = bpm;
        }
    };

    // **Snap once, then nudge.**
    //
    // With a peer in the session, `requestBeatAtTime` does not move the session's phase at all:
    // Link's own header says the request is moved to "the next time value greater than the
    // given time with the same phase". This used to request on every beat, so with Resolume on
    // Link the bar sat wherever the session happened to be — measured, 180 ms off the music for
    // every beat of a 32-beat run and the bar position 1.6 beats wrong. So the first locked beat
    // *forces* the phase, and so does a DOWNBEAT (force was meant for that, and Link's
    // header names bridging an external clock as its legitimate use).
    if (phased && (!linkSnapped_ || event.snapped)) {
        link_->snap(tempo, beat, at, quantum);
        lastLinkBpm_ = tempo;
        linkSnapped_ = true;
        linkSnappedOffset_ = latencyMicros;
        barsApart_ = 0;
        return;
    }
    if (!phased) {
        sendTempo(tempo);
        return;
    }

    // Afterwards the phase is *measured* on every beat and pulled back with the tempo, a little
    // at a time, which peers follow smoothly — where a force on every beat would jerk every
    // peer's playhead by whatever the beat's stamp jittered.
    double apart = link_->phaseAtTime(at, quantum) - beat; // positive: the session is ahead
    apart -= quantum * std::floor(apart / quantum + 0.5);    // the nearer way round the bar
    const double wholeBeats = std::round(apart);
    const double error = apart - wholeBeats; // within a beat, -0.5 to 0.5
    if (wholeBeats != 0.0) {
        // The session is on a different beat of the bar from the one the tracker is counting —
        // the tracker changed its mind about where the bar starts, which is a musical event,
        // not drift. A tempo nudge would take a hundred beats over a whole beat, so a bar's
        // worth of disagreement in a row is answered the way a DOWNBEAT is.
        if (++barsApart_ >= event.beatsPerBar) {
            link_->snap(tempo, beat, at, quantum);
            lastLinkBpm_ = tempo;
            linkSnappedOffset_ = latencyMicros;
            barsApart_ = 0;
            return;
        }
    } else {
        barsApart_ = 0;
    }
    if (std::abs(error) < kLinkPhaseDeadband) {
        sendTempo(tempo);
        return;
    }
    // A session ahead is slowed and one behind is hurried, by the share of the error a beat
    // should take out. `setTempo` pins the beat at `at` and changes the tempo from there. So it
    // changes how fast the next beat arrives, and moves each peer's playhead only by the nudge's
    // share of however long ago `at` was — (now − at) × Δbpm / 60 beats, thousandths of a beat
    // when `at` is a beat's stamp plus a latency that has already gone by.
    const double nudge = std::clamp(error / kLinkNudgeBeats, -kLinkMaxNudge, kLinkMaxNudge);
    sendTempo(tempo * (1.0 - nudge));
}

} // namespace takt4::output
