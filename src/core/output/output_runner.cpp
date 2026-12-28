#include "core/output/output_runner.hpp"

#include "core/dmx/liberation.hpp"
#include "core/remote/status_messages.hpp"
#include "core/rt/thread_priority.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <exception>
#include <iterator>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <utility>

#if defined(_WIN32)
#include <windows.h>
// timeapi.h must follow windows.h.
#include <timeapi.h>
#pragma comment(lib, "winmm.lib")
#endif

namespace takt4::output {
namespace {

/// Whether a count the engine keeps has moved since `seen`, bringing `seen` up to date.
///
/// **A count lower than the one last seen is a new run**, not a count that moved: the engine
/// zeroes its counts every time the tracker starts, and this runner keeps going across a Stop
/// and a Start. Compared for plain inequality, the first round of every run after the first saw
/// the old count "move" to zero and fired every onset rule once for nothing. A new run counts
/// as moved only if it has already counted something.
bool countMoved(std::uint64_t now, std::uint64_t& seen) noexcept {
    const bool moved = now < seen ? now > 0 : now != seen;
    seen = now;
    return moved;
}

/// Where each output of `before` is in `after`, by `OutputTarget::id`: the new index, or -1
/// for one that is gone. See `trigger::remapBits`.
std::vector<int> movedOutputs(const std::vector<OutputTarget>& before,
                              const std::vector<OutputTarget>& after) {
    std::vector<int> moved(std::min(before.size(), kMaxRoutableTargets), -1);
    for (std::size_t i = 0; i < moved.size(); ++i) {
        for (std::size_t j = 0; j < after.size() && j < kMaxRoutableTargets; ++j) {
            if (!before[i].id.empty() && after[j].id == before[i].id) {
                moved[i] = static_cast<int>(j);
                break;
            }
        }
    }
    return moved;
}

/// The routing bits of the outputs in `before` that stop being where a rule's message went:
/// switched off, gone from `after`, or the same row pointed at another MIDI device, host or port.
/// Only MIDI and OSC — what is owed to an output is a rule's message, and only those two carry
/// one; lighting goes to fixtures.
std::uint64_t leavingOutputs(const std::vector<OutputTarget>& before,
                             const std::vector<OutputTarget>& after) {
    std::uint64_t leaving = 0;
    for (std::size_t i = 0; i < before.size() && i < kMaxRoutableTargets; ++i) {
        const OutputTarget& was = before[i];
        if (!was.enabled ||
            (was.kind != OutputTarget::Kind::Midi && was.kind != OutputTarget::Kind::Osc)) {
            continue;
        }
        const auto now = std::find_if(after.begin(), after.end(), [&](const OutputTarget& t) {
            return !was.id.empty() && t.id == was.id;
        });
        const bool stays =
            now != after.end() && now->enabled && now->kind == was.kind &&
            (was.kind == OutputTarget::Kind::Midi
                 ? now->device == was.device
                 : now->host == was.host && now->port == was.port);
        if (!stays) {
            leaving |= std::uint64_t{1} << i;
        }
    }
    return leaving;
}

/// The same for the patch, by `dmx::Fixture::id` — or by name for a fixture built in code with
/// no id, which is the one kind that can have none.
std::vector<int> movedFixtures(const std::vector<dmx::Fixture>& before,
                               const std::vector<dmx::Fixture>& after) {
    std::vector<int> moved(std::min(before.size(), dmx::kMaxRoutableFixtures), -1);
    for (std::size_t i = 0; i < moved.size(); ++i) {
        for (std::size_t j = 0; j < after.size() && j < dmx::kMaxRoutableFixtures; ++j) {
            const bool same = !before[i].id.empty() || !after[j].id.empty()
                                  ? before[i].id == after[j].id
                                  : before[i].name == after[j].name;
            if (same) {
                moved[i] = static_cast<int>(j);
                break;
            }
        }
    }
    return moved;
}

/// What a held zone is known by: its id, or its name for a fixture built in code with none —
/// the one kind that can have none, as `movedFixtures` says.
const std::string& fixtureKey(const dmx::Fixture& fixture) noexcept {
    return fixture.id.empty() ? fixture.name : fixture.id;
}

/// Whether a fixture is a laser zone — has the channel that arms it, or the one that picks its
/// clip. The same test `dmx::DmxEngine::disarm` makes.
bool armable(const dmx::Fixture& fixture) noexcept {
    return dmx::has(fixture, dmx::Role::Arm) || dmx::has(fixture, dmx::Role::ClipSelect);
}

/// Whether a rule configured as `now` still drives the channels it drove as `was`, on the fixtures
/// both name: the same kind of effect, on the same channel or the same heads where that is what the
/// effect is aimed by. Its level, colour, curve and length are not the question.
bool drivesTheSame(const trigger::DmxSend& was, const trigger::DmxSend& now) noexcept {
    return was.effect == now.effect && (!dmx::takesRole(was.effect) || was.role == now.role) &&
           (!dmx::takesMovement(was.effect) || was.heads == now.heads);
}

/// Whether `newer` makes `waiting`, the last command queued, pointless: the same whole thing
/// again — a rule set, a patch — or the same effect again on the same channels of the same
/// fixtures, which is what a colour picker dragged sends. **Not another effect on the same
/// fixtures**: IDENTIFY flashes the dimmer, the red, the green and the blue as four, and only the
/// last of them went. Never one somebody is waiting on (`OutputRunner::postAndWait`), which has
/// to be answered.
bool supersedes(const OutputCommand& waiting, const OutputCommand& newer) noexcept {
    if (waiting.ticket != 0 || waiting.kind != newer.kind) {
        return false;
    }
    switch (newer.kind) {
    case OutputCommand::Kind::Rules:
    case OutputCommand::Kind::Patch:
        return true;
    case OutputCommand::Kind::Effect:
        return waiting.fixtureMask == newer.fixtureMask &&
               waiting.payload.kind == newer.payload.kind &&
               waiting.payload.role == newer.payload.role &&
               waiting.payload.heads == newer.payload.heads;
    default:
        return false;
    }
}

/// Whether `command` may be refused when the queue is full: a press or a preview, which a
/// control surface can send a thousand of, and never a change to the rig's set-up, PANIC, STOP
/// or anything somebody is waiting on.
bool droppable(const OutputCommand& command) noexcept {
    if (command.ticket != 0) {
        return false;
    }
    switch (command.kind) {
    case OutputCommand::Kind::Manual:
    case OutputCommand::Kind::TestRule:
    case OutputCommand::Kind::RuleEnabled:
    case OutputCommand::Kind::RuleMuted:
    case OutputCommand::Kind::RuleRate:
    case OutputCommand::Kind::Effect:
    case OutputCommand::Kind::ChannelTest:
        return true;
    default:
        return false;
    }
}

/// Whether a command changes what `OutputRunner::Snapshot` holds — the outputs and their
/// delays, Link, the clock's port, the patch — or whether the clock is running.
bool changesSnapshot(OutputCommand::Kind kind) noexcept {
    switch (kind) {
    case OutputCommand::Kind::LinkEnabled:
    case OutputCommand::Kind::LinkFollowing:
    case OutputCommand::Kind::ClockInput:
    case OutputCommand::Kind::OscTargets:
    case OutputCommand::Kind::Outputs:
    case OutputCommand::Kind::MidiClockPort:
    case OutputCommand::Kind::Patch:
    case OutputCommand::Kind::OutputDelay:
    case OutputCommand::Kind::Tracking:
        return true;
    default:
        return false;
    }
}

/// How many rounds — milliseconds — between two looks at whether the output targets have found
/// their addresses. A name server answers in tens of milliseconds or not at all.
constexpr std::uint32_t kRefreshRounds = 250;

/// Windows' default timer granularity is 15.6 ms, and this loop wants 1 ms; without
/// raising it a `sleep_for(1ms)` is a `sleep_for(15.6ms)` and every MIDI tick inherits
/// that as jitter. Process-wide, reference-counted by the OS — so nesting inside a caller
/// that has already raised it is safe — and reverted when the runner stops.
bool raiseTimerResolution() noexcept {
#if defined(_WIN32)
    return ::timeBeginPeriod(1) == TIMERR_NOERROR;
#else
    return false;
#endif
}

void restoreTimerResolution(bool raised) noexcept {
#if defined(_WIN32)
    if (raised) {
        ::timeEndPeriod(1);
    }
#else
    (void)raised;
#endif
}

/// One message as a person reads it: the address for OSC, the target for MIDI.
///
/// The *sent* form, with every `{}` already filled in — the message as it went out: a card
/// showing the template would be showing what the operator typed back at them rather than
/// what happened.
std::string describeDmx(const trigger::Message& message) {
    const dmx::Payload& payload = message.payload;
    std::string text(dmx::labelOf(payload.kind));
    switch (payload.kind) {
    case dmx::EffectKind::Level:
    case dmx::EffectKind::Flash:
    case dmx::EffectKind::Pulse:
    case dmx::EffectKind::Strobe:
        text += ' ';
        text += dmx::labelOf(payload.role);
        text += " = " + std::to_string(static_cast<int>(payload.level));
        break;
    case dmx::EffectKind::Color:
    case dmx::EffectKind::HueSweep:
        text += ' ';
        text += dmx::formatColor(payload.color);
        break;
    case dmx::EffectKind::Position:
        // Percentages of each fixture's own window, which is what the operator typed and the
        // only form that means the same thing on two differently-rigged heads.
        text += " pan " + std::to_string(std::lround(static_cast<double>(payload.pan) * 100.0)) + "% tilt " +
                std::to_string(std::lround(static_cast<double>(payload.tilt) * 100.0)) + "%";
        break;
    case dmx::EffectKind::Path:
        text += ' ';
        text += dmx::labelOf(payload.shape);
        break;
    case dmx::EffectKind::Home:
    case dmx::EffectKind::Blackout:
        break;
    case dmx::EffectKind::Clip:
        // As Liberation names the clip, and "none" for the one that disarms.
        text += payload.clip == 0 ? std::string(" none")
                                  : " " + dmx::liberation::formatIndex(payload.clip - 1) + " at " +
                                        std::to_string(static_cast<int>(payload.level));
        break;
    }
    // Which heads, where it names some, and how far apart: the log line of a rule moving the left
    // yoke is not the line of one moving every head.
    if (dmx::takesMovement(payload.kind) && payload.heads != 0) {
        text += " " + dmx::describeHeads(payload.heads);
    }
    if (dmx::takesMovement(payload.kind) && payload.spread > 0.0f) {
        text += " spread " +
                std::to_string(std::lround(static_cast<double>(payload.spread) * 100.0)) + "%";
    }
    if (payload.durationSeconds > 0.0f) {
        // Milliseconds, whatever unit the rule spelled it in: by the time it is a message the
        // duration has been settled against the tempo that was playing, and showing "2 bars"
        // here would be showing the configuration rather than what happened.
        text += " over " + std::to_string(std::lround(static_cast<double>(payload.durationSeconds) * 1000.0)) + "ms";
    }
    return text;
}

std::string describe(const trigger::Message& message) {
    if (message.kind == trigger::Message::Kind::Osc) {
        std::string text = message.address;
        if (message.hasArgument) {
            text += ' ';
            message.argument.appendTo(text);
        }
        return text;
    }
    if (message.kind == trigger::Message::Kind::Dmx) {
        return describeDmx(message);
    }
    // Every kind by its own name. This said "note" for one of them and "cc" for the other
    // five, so a Note Off logged as a CC and the last-fired line, the one that turns a config
    // screen into an instrument, was describing a message that had not been sent.
    const std::string channel = " ch " + std::to_string(message.channel);
    switch (message.kind) {
    case trigger::Message::Kind::MidiNote:
        return "note on " + std::to_string(message.number) + channel + " = " +
               std::to_string(message.value);
    case trigger::Message::Kind::MidiNoteOff:
        return "note off " + std::to_string(message.number) + channel;
    case trigger::Message::Kind::MidiCc:
        return "cc " + std::to_string(message.number) + channel + " = " +
               std::to_string(message.value);
    case trigger::Message::Kind::MidiProgramChange:
        // Two bytes, and no value to print: printing one would say a number went out that
        // did not. See `Message::Kind`.
        return "program " + std::to_string(message.number) + channel;
    case trigger::Message::Kind::MidiPitchBend:
        // 14-bit, centre 8192, and no number at all.
        return "bend" + channel + " = " + std::to_string(message.value);
    case trigger::Message::Kind::Osc:
    case trigger::Message::Kind::Dmx:
        break; // both handled above
    }
    return {};
}

} // namespace

OutputRunner::OutputRunner(engine::BeatSource& source, const Transports::Config& config)
    : source_(source), transports_(config), sink_(transports_), triggers_(sink_) {
    // The last-fired line and event log. Copied out of the output thread and into a
    // buffer a UI drains, which is what keeps `TriggerEngine` single-threaded.
    triggers_.setFireObserver([this](std::string_view ruleId, const trigger::Message& message,
                                     bool followUp, std::span<const trigger::Value> slots,
                                     bool muted, bool taken) {
        // What it put on or took off — only if it went: a muted fire held nothing.
        if (!muted) {
            noteHolds(ruleId, message, taken);
        }
        Fired entry;
        entry.ruleId = ruleId;
        entry.message = describe(message);
        entry.when = elapsed();
        entry.followUp = followUp;
        entry.muted = muted;
        entry.unsendable = !muted && !taken && message.kind == trigger::Message::Kind::Osc;
        entry.slots.assign(slots.begin(), slots.end());
        const std::lock_guard<std::mutex> lock(firedMutex_);
        if (fired_.size() >= kFiredCapacity) {
            // The oldest goes. A log that stops recording when it is full stops being a
            // log, and what an operator wants is the last few seconds, not the first. Off
            // the front of a deque: off a vector's, it moved all 511 others every time.
            fired_.pop_front();
        }
        fired_.push_back(std::move(entry));
    });
    // Before anything else can read it, and on this thread, where nothing else is running.
    takeSnapshot();
}

void OutputRunner::takeSnapshot() {
    Snapshot taken;
    taken.outputs = transports_.outputs();
    taken.link = transports_.linkEnabled();
    taken.linkFollowing = transports_.linkFollowing();
    taken.midiClockPort = transports_.midiClockPort();
    taken.midiClockOpen = transports_.midiClock() != nullptr;
    taken.oscPrefix = transports_.oscPrefix();
    taken.patch = transports_.patch();
    taken.lostMidi = transports_.lostMidiDevices();
    lostInSnapshot_ = taken.lostMidi.size();
    taken.outputProblems = transports_.problems();
    taken.trouble = currentTrouble();
    const std::lock_guard<std::mutex> lock(snapshotMutex_);
    snapshot_ = std::move(taken);
    snapshotVersion_.fetch_add(1, std::memory_order_release);
}

bool OutputRunner::troubleMoved() const {
    const Snapshot::Trouble trouble = currentTrouble();
    const std::lock_guard<std::mutex> lock(snapshotMutex_);
    return trouble != snapshot_.trouble;
}

OutputRunner::Snapshot::Trouble OutputRunner::currentTrouble() const {
    Snapshot::Trouble trouble;
    trouble.roundErrors = errors_.load(std::memory_order_relaxed);
    trouble.lastRoundError = lastRoundError_;
    trouble.heldDropped = sink_.dropped() + transports_.osc().dropped();
    trouble.clockTicksSkipped = transports_.clockTicksSkipped();
    return trouble;
}

template <typename Stage>
void OutputRunner::guarded(const char* stage, Stage&& body) noexcept {
    try {
        std::forward<Stage>(body)();
    } catch (const std::exception& e) {
        noteRoundError(stage, e.what());
    } catch (...) {
        noteRoundError(stage, "something that is not a std::exception");
    }
}

void OutputRunner::noteRoundError(const char* stage, const char* what) noexcept {
    errors_.fetch_add(1, std::memory_order_relaxed);
    try {
        lastRoundError_ = std::string(stage) + ": " + what;
    } catch (...) {
        // No memory for the words. The count has moved, which is what says so.
    }
}

OutputRunner::Snapshot OutputRunner::snapshot() const {
    const std::lock_guard<std::mutex> lock(snapshotMutex_);
    return snapshot_;
}

void OutputRunner::publishLiveRules() {
    std::vector<LiveRule> rules;
    rules.reserve(triggers_.ruleCount());
    for (std::size_t i = 0; i < triggers_.ruleCount(); ++i) {
        const trigger::Rule& rule = triggers_.rule(i);
        rules.push_back(
            LiveRule{rule.id(), rule.config().name, rule.enabled(), rule.muted(), rule.rate()});
    }
    // All of it worked out before the lock: see `live_`.
    const bool changed = rules != *live_;
    const bool moved = !std::equal(rules.begin(), rules.end(), live_->begin(), live_->end(),
                                   [](const LiveRule& a, const LiveRule& b) {
                                       return a.id == b.id && a.enabled == b.enabled &&
                                              a.muted == b.muted && a.rate == b.rate;
                                   });
    std::shared_ptr<const std::vector<LiveRule>> next =
        changed ? std::make_shared<const std::vector<LiveRule>>(std::move(rules)) : live_;
    {
        const std::lock_guard<std::mutex> lock(liveMutex_);
        // Whichever set these came from, even when the switches read the same: that is what says
        // the set has been got to. See `liveRulesCurrent`.
        liveGeneration_ = rulesApplied_;
        live_.swap(next);
    }
    if (moved) {
        liveVersion_.fetch_add(1, std::memory_order_release);
    }
}

std::shared_ptr<const std::vector<OutputRunner::LiveRule>> OutputRunner::currentRules() const {
    const std::lock_guard<std::mutex> lock(liveMutex_);
    return live_;
}

bool OutputRunner::hasRule(std::string_view id) const {
    if (id == kAllRules || !liveRulesCurrent()) {
        return true;
    }
    const auto rules = currentRules();
    return std::any_of(rules->begin(), rules->end(),
                       [id](const LiveRule& rule) { return rule.id == id; });
}

std::vector<remote::RuleRow> OutputRunner::ruleRows() {
    // The orders before the question are queued, and the output thread up to a round away from
    // them: asked in one breath with a mute, the answer said the rule was not muted.
    OutputCommand nothing;
    nothing.kind = OutputCommand::Kind::Sync;
    (void)postAndWait(std::move(nothing), kWaitForRules);
    return liveRules();
}

std::vector<OutputRunner::LiveRule> OutputRunner::liveRules() const {
    return *currentRules();
}

bool OutputRunner::liveRulesCurrent() const {
    std::uint64_t posted = 0;
    {
        const std::lock_guard<std::mutex> lock(commandMutex_);
        posted = rulesPosted_;
    }
    const std::lock_guard<std::mutex> lock(liveMutex_);
    return liveGeneration_ == posted;
}

OutputRunner::Holds OutputRunner::holds() const {
    const std::lock_guard<std::mutex> owner(ownerMutex_);
    return Holds{heldNotes_.size(), heldZones_.size()};
}

void OutputRunner::noteHolds(std::string_view ruleId, const trigger::Message& message, bool taken) {
    using Kind = trigger::Message::Kind;
    // A note on with a velocity: held until a note off reaches the same note on the same
    // outputs. Velocity zero is a note off by convention, and every receiver reads it as one.
    //
    // **Held even when some of it was refused** — a note off owed to an output that never had
    // the note on is nothing — **and let go of only when the release was taken**: one a full
    // queue refused never goes, and the note it was for is still on.
    if (message.kind == Kind::MidiNote && message.value > 0) {
        // Struck again, so a Note Off an earlier one of it is still owed would cut this one.
        std::erase_if(heldNotes_, [&message](HeldNote& held) {
            if (held.refused == 0 || held.channel != message.channel ||
                held.number != message.number) {
                return false;
            }
            held.outputs &= ~(held.refused & message.outputs);
            held.refused &= ~message.outputs;
            return held.outputs == 0;
        });
        for (HeldNote& held : heldNotes_) {
            if (held.channel == message.channel && held.number == message.number &&
                held.outputs == message.outputs) {
                held.ruleId = ruleId; // struck again: whoever struck it last holds it
                held.moment = message.moment;
                return;
            }
        }
        heldNotes_.push_back(HeldNote{std::string(ruleId), message.outputs, message.channel,
                                      message.number, message.moment, 0});
        return;
    }
    if (message.kind == Kind::MidiNoteOff || message.kind == Kind::MidiNote) {
        if (!taken) {
            // Still on, and its release spent: `retryRefused` has another go.
            for (HeldNote& held : heldNotes_) {
                if (held.channel == message.channel && held.number == message.number) {
                    held.refused |= held.outputs & message.outputs;
                }
            }
            return;
        }
        // Let go of on the outputs it reached, and held still on any it did not.
        std::erase_if(heldNotes_, [&message](HeldNote& held) {
            if (held.channel != message.channel || held.number != message.number) {
                return false;
            }
            held.outputs &= ~message.outputs;
            held.refused &= ~message.outputs;
            return held.outputs == 0;
        });
        return;
    }
    if (message.kind != Kind::Dmx || message.payload.kind != dmx::EffectKind::Clip) {
        return;
    }
    // A clip arms the zones it reaches and no clip disarms them; whoever armed one last holds it.
    // No clip refused disarms nothing.
    if (message.payload.clip == 0 && !taken) {
        return;
    }
    const std::vector<dmx::Fixture>& patch = transports_.patch();
    for (std::size_t i = 0; i < patch.size() && i < dmx::kMaxRoutableFixtures; ++i) {
        if (!message.fixtures.test(i) || !armable(patch[i])) {
            continue;
        }
        const std::string& key = fixtureKey(patch[i]);
        std::erase_if(heldZones_, [&key](const HeldZone& held) { return held.fixture == key; });
        if (message.payload.clip != 0) {
            heldZones_.push_back(HeldZone{key, std::string(ruleId), message.moment});
        }
    }
}

void OutputRunner::releaseHolds(const std::function<bool(const std::string&)>& whose) {
    releaseMatching([&whose](const HeldNote& held) { return whose(held.ruleId); },
                    [&whose](const HeldZone& held) { return whose(held.ruleId); });
}

void OutputRunner::releaseMatching(const std::function<bool(const HeldNote&)>& notes,
                                   const std::function<bool(const HeldZone&)>& zones) {
    // Copied before sending: each release reaches `noteHolds` through the observer, which takes
    // what it lets go of out of the very lists being walked.
    std::vector<HeldNote> going;
    for (const HeldNote& held : heldNotes_) {
        if (notes(held)) {
            going.push_back(held);
        }
    }
    for (const HeldNote& held : going) {
        trigger::Message off;
        off.kind = trigger::Message::Kind::MidiNoteOff;
        off.outputs = held.outputs;
        off.channel = held.channel;
        off.number = held.number;
        off.value = 0;
        // **At its note on's own moment**: as soon as it can go without overtaking it — out with
        // it while a target's delay still holds the note on back, and at once when that is past.
        // It was `now` at the earliest, which the rig's offset and the target's delay then held
        // back as they hold a beat: a note left on a fifth of a second after its rule was muted.
        off.moment = held.moment;
        off.followUp = true;
        triggers_.sendRelease(held.ruleId, off);
    }

    // The zones, a message per rule, so the log says whose clip was taken off.
    std::vector<HeldZone> dark;
    std::erase_if(heldZones_, [&](const HeldZone& held) {
        if (!zones(held)) {
            return false;
        }
        dark.push_back(held);
        return true;
    });
    const std::vector<dmx::Fixture>& patch = transports_.patch();
    while (!dark.empty()) {
        const std::string owner = dark.front().ruleId;
        trigger::Message clear;
        clear.kind = trigger::Message::Kind::Dmx;
        clear.payload.kind = dmx::EffectKind::Clip;
        clear.payload.clip = 0;
        clear.followUp = true;
        // The latest moment the rule armed one at, as a note's release is timed: see above.
        clear.moment = dark.front().moment;
        for (const HeldZone& held : dark) {
            if (held.ruleId != owner) {
                continue;
            }
            clear.moment = std::max(clear.moment, held.moment);
            for (std::size_t i = 0; i < patch.size() && i < dmx::kMaxRoutableFixtures; ++i) {
                if (fixtureKey(patch[i]) == held.fixture) {
                    clear.fixtures.set(i);
                }
            }
        }
        std::erase_if(dark, [&owner](const HeldZone& held) { return held.ruleId == owner; });
        // A zone gone from the patch is dark already — the engine zeroes a channel nothing
        // covers — and is only forgotten.
        if (clear.fixtures.any()) {
            triggers_.sendRelease(owner, clear);
        }
    }
}

void OutputRunner::releaseNotesTo(std::uint64_t outputs) {
    std::vector<HeldNote> notes;
    for (const HeldNote& held : heldNotes_) {
        if ((held.outputs & outputs) != 0) {
            notes.push_back(held);
        }
    }
    for (const HeldNote& held : notes) {
        trigger::Message off;
        off.kind = trigger::Message::Kind::MidiNoteOff;
        off.outputs = held.outputs & outputs; // the going ones alone; the rest still hold it
        off.channel = held.channel;
        off.number = held.number;
        off.value = 0;
        off.moment = held.moment; // see `releaseMatching`
        off.followUp = true;
        triggers_.sendRelease(held.ruleId, off);
    }
}

void OutputRunner::releaseStale(bool fresh) {
    // Whether the rule that holds something could still let go of it itself: there, switched on,
    // not muted, and sending what it held to where it held it. Anything else is let go of now —
    // each hold on its own, so a rule taken off one zone keeps the other it still drives.
    const auto live = [this, fresh](const std::string& id) -> const trigger::Rule* {
        if (fresh) {
            return nullptr; // a loaded set is a new show, and nothing of the last one is its
        }
        const trigger::Rule* found = triggers_.find(id);
        return found != nullptr && found->enabled() && !found->muted() ? found : nullptr;
    };
    const std::vector<dmx::Fixture>& patch = transports_.patch();
    releaseMatching(
        [&live](const HeldNote& held) {
            const trigger::Rule* const owner = live(held.ruleId);
            return owner == nullptr ||
                   owner->config().sendKind != trigger::Message::Kind::MidiNote ||
                   owner->config().channel != held.channel ||
                   (held.outputs & ~owner->outputMask()) != 0;
        },
        [&live, &patch](const HeldZone& held) {
            const trigger::Rule* const owner = live(held.ruleId);
            if (owner == nullptr || owner->config().sendKind != trigger::Message::Kind::Dmx ||
                !dmx::takesClip(owner->config().dmx.effect)) {
                return true;
            }
            for (std::size_t i = 0; i < patch.size() && i < dmx::kMaxRoutableFixtures; ++i) {
                if (fixtureKey(patch[i]) == held.fixture) {
                    return !owner->fixtureMask().test(i);
                }
            }
            return true;
        });
}

void OutputRunner::letGoOfLighting(const std::function<bool(std::string_view)>& stale, double now) {
    triggers_.dropLighting(stale);
    sink_.letGoOfLighting(stale, now);
}

void OutputRunner::letGoOfFixtures(std::string_view ruleId, const dmx::FixtureSet& dropped,
                                   double now) {
    triggers_.narrowLighting(ruleId, dropped);
    sink_.letGoOfFixtures(ruleId, dropped, now);
}

void OutputRunner::noteTested(std::string_view ruleId) {
    const trigger::Rule* const rule = triggers_.find(ruleId);
    if (rule == nullptr || rule->config().sendKind != trigger::Message::Kind::Dmx ||
        dmx::takesClip(rule->config().dmx.effect)) {
        return; // a clip's TEST owes its own release: see `trigger::TriggerEngine::test`
    }
    std::erase_if(tested_, [ruleId](const TestedLights& one) { return one.ruleId == ruleId; });
    tested_.push_back(TestedLights{std::string(ruleId), -1.0});
}

bool OutputRunner::isTested(std::string_view ruleId) const noexcept {
    return std::any_of(tested_.begin(), tested_.end(),
                       [ruleId](const TestedLights& one) { return one.ruleId == ruleId; });
}

bool OutputRunner::parksForTests(const trigger::Rule& rule) const noexcept {
    // Not listening, stopped or not started yet. A clip's TEST owes its own release (`noteTested`).
    return !tracking_.load(std::memory_order_relaxed) &&
           rule.config().sendKind == trigger::Message::Kind::Dmx &&
           !dmx::takesClip(rule.config().dmx.effect);
}

void OutputRunner::takeFromTests(const trigger::Rule& rule, const dmx::FixtureSet& lamps) {
    const auto& aim = rule.config().dmx;
    transports_.dmx().parkForTest(lamps, rule.id(), aim.effect, aim.role,
                                  [this](std::string_view other) { return isTested(other); });
    for (const TestedLights& one : tested_) {
        if (one.ruleId != rule.id()) {
            triggers_.narrowLighting(one.ruleId, lamps);
            sink_.narrowLighting(one.ruleId, lamps);
        }
    }
}

void OutputRunner::letGoOfTested(double now, bool all) {
    if (tested_.empty()) {
        return;
    }
    std::vector<std::string> going;
    std::erase_if(tested_, [&](TestedLights& one) {
        const trigger::Rule* const rule = triggers_.find(one.ruleId);
        if (rule == nullptr) {
            return true; // deleted, and its lights let go of as it was
        }
        // Listening, not merely not stopped: before the first START of a session a rule that is
        // switched on fires nothing either, and its TEST left its lamps lit until there was one.
        if (rule->enabled() && !rule->muted() && tracking_.load(std::memory_order_relaxed)) {
            return true; // sending now, so they are the rule's own
        }
        if (!all) {
            // Until everything the TEST set going has been played: the effect, its follow-ups, and
            // whatever is still waiting out the rig's offset.
            if (triggers_.owesLighting(one.ruleId) || sink_.holdsLighting(one.ruleId) ||
                transports_.dmx().animating(one.ruleId)) {
                one.restedAt = -1.0;
                return false;
            }
            if (one.restedAt < 0.0) {
                one.restedAt = now;
            }
            if (now - one.restedAt < kTestedLightSeconds) {
                return false;
            }
        }
        going.push_back(one.ruleId);
        return true;
    });
    if (!going.empty()) {
        letGoOfLighting(
            [&going](std::string_view id) {
                return std::find(going.begin(), going.end(), id) != going.end();
            },
            now);
    }
}

void OutputRunner::holdUnsent() {
    for (const RuleSink::UnsentOff& off : sink_.takeUnsentOffs()) {
        if (off.target >= kMaxRoutableTargets) {
            continue;
        }
        const std::uint64_t bit = std::uint64_t{1} << off.target;
        const bool held =
            std::any_of(heldNotes_.begin(), heldNotes_.end(), [&](const HeldNote& note) {
                return note.channel == off.channel && note.number == off.number &&
                       (note.outputs & bit) != 0;
            });
        if (!held) {
            // Nobody's now: the rule that had it let go of it.
            heldNotes_.push_back(HeldNote{{}, bit, off.channel, off.number, off.moment, bit});
        }
    }
}

void OutputRunner::retryRefused(double now) {
    std::vector<HeldNote> going;
    for (const HeldNote& held : heldNotes_) {
        if (held.refused == 0) {
            continue;
        }
        std::uint64_t taking = 0;
        std::uint64_t failing = 0;
        for (std::size_t i = 0; i < transports_.outputs().size() && i < kMaxRoutableTargets; ++i) {
            const std::uint64_t bit = std::uint64_t{1} << i;
            if (const MidiOutput* const port = transports_.midiTarget(i);
                port != nullptr && (held.refused & bit) != 0) {
                (port->failing() ? failing : taking) |= bit;
            }
        }
        if (taking != 0) {
            going.push_back(held);
            // A rule sending everywhere names outputs there are none of: with no device still to
            // come back holding the note, nothing is.
            going.back().outputs = failing != 0 ? taking : held.refused;
        }
    }
    for (const HeldNote& held : going) {
        trigger::Message off;
        off.kind = trigger::Message::Kind::MidiNoteOff;
        off.outputs = held.outputs;
        off.channel = held.channel;
        off.number = held.number;
        off.value = 0;
        off.moment = std::min(held.moment, now);
        off.followUp = true;
        triggers_.sendRelease(held.ruleId, off);
    }
}

void OutputRunner::releaseReturned(double now) {
    const std::uint64_t back = transports_.takeMidiBack();
    if (back == 0) {
        return;
    }
    std::uint64_t elsewhere = 0; // the MIDI devices that were here all along
    for (std::size_t i = 0; i < transports_.outputs().size() && i < kMaxRoutableTargets; ++i) {
        if (transports_.midiTarget(i) != nullptr) {
            elsewhere |= std::uint64_t{1} << i;
        }
    }
    elsewhere &= ~back;
    std::vector<HeldNote> going;
    for (const HeldNote& held : heldNotes_) {
        if ((held.outputs & back) != 0) {
            going.push_back(held);
        }
    }
    for (const HeldNote& held : going) {
        trigger::Message off;
        off.kind = trigger::Message::Kind::MidiNoteOff;
        // A rule sending everywhere names outputs there are none of: with no other device left
        // holding the note, nothing is.
        off.outputs = (held.outputs & elsewhere) != 0 ? held.outputs & back : held.outputs;
        off.channel = held.channel;
        off.number = held.number;
        off.value = 0;
        // At once, unless its note on is still waiting out a delay.
        off.moment = std::min(held.moment, now);
        off.followUp = true;
        triggers_.sendRelease(held.ruleId, off);
    }
}

void OutputRunner::releaseRefused() {
    holdUnsent();
    if (heldNotes_.empty()) {
        return;
    }
    releaseMatching([](const HeldNote&) { return true; }, [](const HeldZone&) { return false; });
    sink_.flushQueued();
}

void OutputRunner::mirrorLevels(double now) {
    // Rate-limited, because the engine moves a thousand times a second and a screen does not.
    // Without this a fade would take a 512-byte copy and a lock every round for no reader.
    if (mirroredAt_ >= 0.0 && now - mirroredAt_ < 1.0 / kMirrorHz) {
        return;
    }
    mirroredAt_ = now;
    const dmx::DmxEngine& engine = transports_.dmx();
    const std::vector<dmx::PortAddress>& universes = engine.universes();
    const std::lock_guard<std::mutex> lock(levelsMutex_);
    levels_.resize(universes.size());
    for (std::size_t i = 0; i < universes.size(); ++i) {
        const std::span<const std::uint8_t> frame = engine.levels(universes[i]);
        levels_[i].universe = universes[i];
        levels_[i].levels.assign(frame.begin(), frame.end());
    }
}

std::vector<std::uint8_t> OutputRunner::levelsOf(dmx::PortAddress universe) const {
    const std::lock_guard<std::mutex> lock(levelsMutex_);
    for (const MirroredUniverse& mirrored : levels_) {
        if (mirrored.universe == universe) {
            return mirrored.levels;
        }
    }
    return {};
}

std::vector<OutputRunner::Fired> OutputRunner::takeFired() {
    std::deque<Fired> taken;
    {
        const std::lock_guard<std::mutex> lock(firedMutex_);
        taken.swap(fired_);
    }
    return {std::make_move_iterator(taken.begin()), std::make_move_iterator(taken.end())};
}

OutputRunner::~OutputRunner() {
    stop();
}

void OutputRunner::setBeatObserver(BeatObserver observer) {
    observer_ = std::move(observer);
}

double OutputRunner::elapsed() const noexcept {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - started_).count();
}

void OutputRunner::start() {
    if (running()) {
        return;
    }
    // **The clock is not restarted here, and that is the whole of a bug**: after a Stop and then
    // a Start on the main window, none of the triggers fired again.
    //
    // `started_` used to be taken here, so `elapsed()` — which is `Context::now` — went back
    // to zero on every Start while the state measured against it did not. `Rule::lastFired_`
    // still held the time of the last fire of the previous run, so the rules' cooldown test read
    // `now - lastFired < cooldown` as a large *negative* number, which is below even a zero
    // cooldown. Every rule that had ever fired was then blocked until the clock climbed back
    // past where it had been — five minutes of playing, for a rig stopped five minutes in.
    //
    // A clock that only goes forwards is the fix, and it is the fix for the whole class:
    // pending follow-ups, the log's timestamps and the last-fired line's "12s ago" were all
    // measured against it too. `started_` is taken once, at construction, and nothing writes it
    // again — which also takes the reader on the UI thread out of a race with `start()`.
    raisedTimer_ = raiseTimerResolution();
    // A count from the run that just ended means nothing to the run beginning: a source's start
    // zeroes its own (`BeatEngine::start`), so a stale one here made the first round after a
    // restart see a count that had "moved" and fire every onset rule once for nothing. (The
    // tracker also restarts under a runner that keeps going — see `countMoved`, which is what
    // handles that.)
    onsetsSeen_ = 0;
    barsDeclaredSeen_ = 0;
    // And nothing predicted from the last run's beats.
    forgetBeats();
    try {
        // Before the thread: startOutputs enables Link and starts the MIDI clock, and the
        // thread's first round must not find them half up. On the same clock the rounds use,
        // so the MIDI clock's tick spacing is measured from where the loop actually is.
        //
        // Under `ownerMutex_` like everything else that touches them: a control surface can
        // be inside `apply` on its own thread at this moment, and this is the transition
        // that would otherwise have no lock on either side of it.
        const std::lock_guard<std::mutex> owner(ownerMutex_);
        transports_.startOutputs(elapsed());
    } catch (...) {
        // A MIDI port that went away between one run and the next. Nothing is running, so
        // put back what was raised rather than leaving the platform timer held by a runner
        // that never started.
        restoreTimerResolution(raisedTimer_);
        raisedTimer_ = false;
        throw;
    }
    running_.store(true, std::memory_order_release);
    threadRaised_.store(false, std::memory_order_relaxed);
    preciseRounds_.store(false, std::memory_order_relaxed);
    lateness_.reset();
    try {
        worker_ = std::thread([this] { run(); });
    } catch (...) {
        // A thread that could not be created leaves the transports up and the flag set, and
        // `stop()` would return early on a worker that is not joinable — so nothing would
        // ever put them back. Wound all the way down instead, as the failed `startOutputs`
        // above is.
        running_.store(false, std::memory_order_release);
        const std::lock_guard<std::mutex> owner(ownerMutex_);
        transports_.stopOutputs();
        restoreTimerResolution(raisedTimer_);
        raisedTimer_ = false;
        throw;
    }
}

void OutputRunner::stop() noexcept {
    if (!worker_.joinable()) {
        return;
    }
    running_.store(false, std::memory_order_release);
    worker_.join();

    // Anything posted in the moments before the stop still meant something, and the
    // transports are this thread's now. (It takes `ownerMutex_` itself, so the block below
    // takes it again rather than one call holding it across both — two functions agreeing
    // about who locks is how a lock ends up held twice or not at all.)
    applyCommands();

    {
        const std::lock_guard<std::mutex> owner(ownerMutex_);
        // The last beats of a set are still beats: the engine may have called one between
        // the final round and the join. Safe on this thread now — the only other consumer of
        // that ring has been joined.
        try {
            // Not after a crash, which has let go of the rig already and holds its lights.
            if (!crashHandled_.load(std::memory_order_acquire)) {
                drainOnce(elapsed());
                letGo(LettingGo::Quit, elapsed());
                // That dark actually sent: Art-Net only goes out in `advance`, and there is no
                // round after this one. 70 ms on the way out.
                sendLastFrames();
            }
        } catch (const std::exception& e) {
            // Nothing useful to do while shutting down, and letting it out of a noexcept
            // function would call std::terminate.
            noteRoundError("stopping", e.what());
        } catch (...) {
            noteRoundError("stopping", "something that is not a std::exception");
        }
        transports_.stopOutputs();
    }
    restoreTimerResolution(raisedTimer_);
    raisedTimer_ = false;
}

void OutputRunner::sendLastFrames() {
    for (int frame = 0; frame < kLastFrames; ++frame) {
        // One frame period after the last one sent, at most 23 ms of waiting: sent straight after
        // a round's own frame, a node that drops frames arriving faster than 44 Hz dropped this
        // one and kept the look before it.
        if (const double wait = transports_.artnet().secondsUntilPaced(elapsed()); wait > 0.0) {
            std::this_thread::sleep_for(std::chrono::duration<double>(wait));
        }
        (void)transports_.artnet().flush(transports_.dmx(), elapsed());
    }
}

void OutputRunner::letGo(LettingGo why, double now) {
    const bool holdsTheLook = why == LettingGo::Panic || why == LettingGo::Crash;
    // **Nothing fires from here on.** A press still waiting out an output's delay is forgotten
    // first, before any release goes and takes what was held ahead of it along: a press sent now
    // would be a rule firing after STOP or PANIC (`RuleSink::dropQueuedPresses`).
    sink_.dropQueuedPresses();
    transports_.osc().dropPresses();
    // What a TEST lit for a rule that is not sending is no part of the look: back to parked.
    letGoOfTested(now, true);
    // Every MIDI and OSC release owed goes now rather than at its time: a note on whose note off
    // had not yet come round is a laser still lit and a clip still held. Not the lighting's, which
    // would light a lamp again at its release level, or move one PANIC is about to freeze (see
    // `holdLighting`).
    sink_.holdLighting(true);
    if (holdsTheLook) {
        trigger::Context context;
        context.now = now;
        triggers_.panic(context); // the same, and latched: nothing fires until PANIC is let go
    } else {
        triggers_.flushFollowUps();
    }
    // And every note still on that nothing owed a release for — a rule that sends a note on and
    // leaves the off to something else (see `holds`). The zones are disarmed below.
    releaseHolds([](const std::string&) { return true; });
    sink_.holdLighting(false);
    if (why != LettingGo::Panic) {
        // The beats still waiting out the rig's latency are a run's that is over: sent now, a
        // `/downbeat` fired a show controller's cue after STOP. Under PANIC the tracker runs on,
        // and they go at their time.
        transports_.osc().dropOwn();
    }
    if (why == LettingGo::Quit || why == LettingGo::Crash) {
        // The lock gone with takt4, said as STOP says it (`OscPublisher::publishState`), so a
        // receiver is not left holding a `/locked 1` from a program that has gone.
        transports_.osc().publishState(tracking::TempoState{}, false);
    }
    // What is held for an output's offset goes now too — the releases, the presses having gone
    // above. Except the lighting: an effect started now would light a lamp going dark, or be
    // frozen on its first frame, and a flash frozen there is a lamp held at full.
    sink_.dropQueuedLighting();
    sink_.flushQueued();
    if (why == LettingGo::Panic) {
        transports_.osc().flushRules();
    } else {
        transports_.osc().flushAll();
    }
    // And a Note Off a full queue refused, now that the queue is empty.
    releaseRefused();
    if (holdsTheLook) {
        // The lights stop animating, but keep their levels and keep being sent. takt4 may be one
        // source among several on a rig, and a panic that blacked out the stage would take down
        // lights that were not takt4's to take. See `dmx::DmxEngine::cancelAll`.
        transports_.dmx().cancelAll();
        // **Except the lasers**: a frozen laser look is still a beam in the air, and PANIC is the
        // button pressed when something is wrong.
        transports_.dmx().disarm(now);
        transports_.dmx().closeShutters();
        // On every node at once: a delayed one was sent its last second of animation after the
        // freeze.
        transports_.artnet().forgetHistory();
    } else {
        // The lights go out and stay out, every laser zone disarmed with them.
        transports_.dmx().blackout();
    }
    forgetZones();
}

void OutputRunner::letGoForCrash() noexcept {
    guarded("letting go after a crash", [this] {
        const std::lock_guard<std::mutex> owner(ownerMutex_);
        const double now = elapsed();
        sink_.setNow(now);
        letGo(LettingGo::Crash, now);
        // The clock ends with the process: a Stop, so what follows it does not wait for a tick.
        transports_.stopClock();
        sendLastFrames();
    });
    crashHandled_.store(true, std::memory_order_release);
}

bool OutputRunner::post(OutputCommand command) {
    // **Queued first, always.** Applying it here would be a command that is lost if the
    // output thread starts between the test and the call, and applied twice if it stops;
    // on the queue it is taken exactly once, by whichever thread gets to it.
    {
        const std::lock_guard<std::mutex> lock(commandMutex_);
        if (command.kind == OutputCommand::Kind::InputLost) {
            command.count = static_cast<std::int64_t>(source_.runNumber());
        }
        // Numbered here, under the lock that orders the queue, so the numbers are the order in
        // which the sets will be applied. See `liveRulesCurrent`.
        if (command.kind == OutputCommand::Kind::Rules) {
            command.generation = ++rulesPosted_;
        }
        if (command.kind == OutputCommand::Kind::Panic) {
            panicPosted_.store(command.enabled, std::memory_order_release);
        }
        if (command.kind == OutputCommand::Kind::Tracking) {
            trackingPosted_.store(command.enabled, std::memory_order_release);
        }
        // **The newest of a run replaces it** — a whole rule set, a whole patch, a preview on the
        // same fixtures, each waiting at the end of the queue and nobody waiting on it. A slider
        // dragged in the rule editor posts the whole set a step, and the colour picker a preview
        // a pixel; each was applied in turn, and each took a copy of every output and the whole
        // patch, in the rounds of a set. A set loaded rather than edited stays one (`fresh`).
        if (!pending_.empty() && supersedes(pending_.back(), command)) {
            command.freshRules = command.freshRules || pending_.back().freshRules;
            pending_.back() = std::move(command);
        } else if (pending_.size() >= kMaxPendingCommands && droppable(command)) {
            commandsDropped_.fetch_add(1, std::memory_order_relaxed);
            return false;
        } else {
            pending_.push_back(std::move(command));
        }
    }
    if (running()) {
        return true; // the output thread takes it at the top of its next round, a millisecond off
    }
    // Nothing is draining it, so this thread is the one that applies it: there is no reason
    // to make an operator press Start before a setting takes, and this is how an app is
    // configured before it is running at all. Under `ownerMutex_` — see its declaration —
    // because there is more than one thread that can be here.
    applyCommands();
    return true;
}

std::string OutputRunner::lastError() const {
    const std::lock_guard<std::mutex> lock(errorMutex_);
    return lastError_;
}

void OutputRunner::apply(const OutputCommand& command) {
    // `Manual`, `TestRule` and `Panic` all fire rules from here rather than from `drainOnce`,
    // and a lighting effect needs to know when it started. Set once for every command rather
    // than on the three that need it, so a fourth cannot be added without one.
    //
    // **One reading of the clock for the whole command.** A rule's message is held until the
    // moment it is about, and a TEST fired with a context read a few microseconds after the
    // sink's "now" was a message about the future: held, and — with the thread stopped and
    // nothing flushing — never sent at all.
    const double now = elapsed();
    sink_.setNow(now);
    try {
        switch (command.kind) {
        case OutputCommand::Kind::LinkEnabled:
            transports_.setLinkEnabled(command.enabled);
            break;
        case OutputCommand::Kind::LinkFollowing:
            transports_.setLinkFollowing(command.enabled);
            break;
        case OutputCommand::Kind::ClockInput:
            transports_.setClockInput(command.port.value_or(""));
            break;
        case OutputCommand::Kind::OscTargets:
            setTargets(oscOutputs(command.targets));
            break;
        case OutputCommand::Kind::Outputs:
            setTargets(command.outputTargets);
            break;
        case OutputCommand::Kind::MidiClockPort:
            transports_.setMidiClockPort(command.port);
            break;
        case OutputCommand::Kind::Rules: {
            // The rules as they were, so that one deleted or switched off by this set lets
            // go of what it owes now rather than at its time — see `holds`. With what each sent
            // and where its lighting went: one that sends something else now, drives another
            // channel, or is aimed at other fixtures, lets go of the lights it no longer drives.
            // **Those that were not sending too**: a TEST lights the lamps of a rule switched off.
            struct Before {
                std::string id;
                bool sending;
                trigger::Message::Kind kind;
                trigger::DmxSend lighting;
                dmx::FixtureSet fixtures;
            };
            std::vector<Before> before;
            before.reserve(triggers_.ruleCount());
            for (std::size_t i = 0; i < triggers_.ruleCount(); ++i) {
                const trigger::Rule& rule = triggers_.rule(i);
                before.push_back({rule.id(), rule.enabled() && !rule.muted(),
                                  rule.config().sendKind, rule.config().dmx, rule.fixtureMask()});
            }
            triggers_.setRules(command.ruleConfigs, command.freshRules);
            rulesApplied_ = command.generation;
            resolveRouting();
            // The rules whose lights go: gone, stopped sending, or driving something else now.
            std::vector<std::string> unlit;
            // And lighting rules aimed elsewhere: the fixtures they no longer name.
            std::vector<std::pair<std::string, dmx::FixtureSet>> reaimed;
            if (!command.freshRules) {
                for (const Before& was : before) {
                    const trigger::Rule* const after = triggers_.find(was.id);
                    if (after == nullptr ||
                        (was.sending && (!after->enabled() || after->muted()))) {
                        triggers_.releaseRule(was.id, now);
                        unlit.push_back(was.id);
                        continue;
                    }
                    if (was.kind != trigger::Message::Kind::Dmx) {
                        continue;
                    }
                    if (after->config().sendKind != trigger::Message::Kind::Dmx ||
                        !drivesTheSame(was.lighting, after->config().dmx)) {
                        unlit.push_back(was.id);
                        continue;
                    }
                    const dmx::FixtureSet dropped = was.fixtures & ~after->fixtureMask();
                    if (dropped.any()) {
                        reaimed.emplace_back(was.id, dropped);
                    }
                }
            }
            // And whatever a rule holds that it can no longer let go of itself.
            releaseStale(command.freshRules);
            // The lights of every rule this set stopped — deleted, switched off or muted — or set
            // to drive something else, back where they are parked; and on a show loaded fresh,
            // everything the last one lit.
            letGoOfLighting(
                [&](std::string_view id) {
                    return command.freshRules ||
                           std::find(unlit.begin(), unlit.end(), id) != unlit.end();
                },
                now);
            for (const auto& [id, dropped] : reaimed) {
                letGoOfFixtures(id, dropped, now);
            }
            break;
        }
        case OutputCommand::Kind::Panic:
            if (command.enabled) {
                letGo(LettingGo::Panic, now);
            } else {
                triggers_.release();
                if (!quiet_) {
                    transports_.dmx().parkShutters(); // not under a STOP, which closed them too
                }
            }
            // After the engine, so a reader that sees the flag knows the halt has already
            // happened rather than being about to.
            panicked_.store(command.enabled, std::memory_order_relaxed);
            break;
        case OutputCommand::Kind::RuleEnabled:
        case OutputCommand::Kind::RuleMuted: {
            // **A rule that stops sending lets go of what it holds** (a laser went on playing
            // under a muted rule). Its clip was a state Liberation keeps,
            // and nothing would ever have taken it off: its owed releases go now, its held fires
            // go nowhere, and its notes and zones are let go of — see `holds`.
            const bool enabling = command.kind == OutputCommand::Kind::RuleEnabled;
            std::vector<std::string> quietened;
            // Its lights whether or not it was sending: a TEST lights them with the rule off.
            std::vector<std::string> unlit;
            forEachNamed(command.ruleId, [&](trigger::Rule& rule) {
                const bool sending = rule.enabled() && !rule.muted();
                if (enabling) {
                    rule.setEnabled(command.flip ? !rule.enabled() : command.enabled);
                } else {
                    rule.setMuted(command.enabled);
                }
                if (!rule.enabled() || rule.muted()) {
                    unlit.push_back(rule.id());
                    if (sending) {
                        quietened.push_back(rule.id());
                    }
                }
            });
            for (const std::string& id : quietened) {
                triggers_.releaseRule(id, now);
                releaseHolds([&id](const std::string& owner) { return owner == id; });
            }
            // **And its lights back where they are parked**: a DMX level is a state, and the
            // rule that set it was the only thing that would ever have moved it again.
            letGoOfLighting(
                [&unlit](std::string_view id) {
                    return std::find(unlit.begin(), unlit.end(), id) != unlit.end();
                },
                now);
            break;
        }
        case OutputCommand::Kind::RuleRate:
            forEachNamed(command.ruleId, [&](trigger::Rule& rule) {
                // Relative multiplies what the rule is already at, which is what lets a
                // "twice as often" button be pressed twice; absolute replaces it, which is
                // what a fader and a reset both want.
                if (command.relative) {
                    rule.nudgeRate(command.factor);
                } else {
                    rule.setRate(command.factor);
                }
            });
            break;
        case OutputCommand::Kind::Patch: {
            // A held effect's fixture mask, and a queued follow-up's, name fixtures by their
            // place in the patch — which is about to move. They follow their fixtures by id.
            const std::vector<dmx::Fixture> before = transports_.patch();
            transports_.setPatch(command.fixtures);
            const std::vector<int> moved = movedFixtures(before, transports_.patch());
            triggers_.remapPending({}, moved);
            sink_.remap({}, moved);
            // Where each rule was aimed, in the new patch's places.
            std::vector<dmx::FixtureSet> aimed;
            aimed.reserve(triggers_.ruleCount());
            for (std::size_t i = 0; i < triggers_.ruleCount(); ++i) {
                aimed.push_back(trigger::remapBits(triggers_.rule(i).fixtureMask(), moved));
            }
            resolveRouting();
            // **A fixture taken out of a rule's group is let go of by that rule**, as one the rule
            // was aimed away from is: the lamp kept the rule's last look, and a laser zone its
            // clip, with nothing left that would ever have moved either.
            for (std::size_t i = 0; i < triggers_.ruleCount(); ++i) {
                const dmx::FixtureSet dropped = aimed[i] & ~triggers_.rule(i).fixtureMask();
                if (dropped.any()) {
                    letGoOfFixtures(triggers_.rule(i).id(), dropped, now);
                }
            }
            // A zone gone from the patch, or switched off in it, is dark already — the engine
            // zeroes a channel nothing covers — and holds nothing any more.
            std::erase_if(heldZones_, [this](const HeldZone& held) {
                const std::vector<dmx::Fixture>& patch = transports_.patch();
                return std::none_of(patch.begin(), patch.end(), [&held](const dmx::Fixture& f) {
                    return f.enabled && fixtureKey(f) == held.fixture;
                });
            });
            releaseStale(false);
            if (panicked_.load(std::memory_order_relaxed)) {
                // A laser patched in, or patched again, under PANIC: parked, its shutter is open.
                transports_.dmx().closeShutters();
            }
            break;
        }
        case OutputCommand::Kind::OutputDelay:
            (void)transports_.setOutputDelay(command.ruleId, command.factor);
            break;
        case OutputCommand::Kind::Effect:
            // Straight to the engine, past the rules. `sink_.setNow` was called at the top of
            // `apply`, and this uses the same clock so that a hand-fired effect and a rule's
            // land on one timeline.
            //
            // **Not while PANIC is engaged.** It went past the rules, and so past the halt too: a
            // color-picker drag or an IDENTIFY lit fixtures in the middle of a panic. The editors
            // check `panicked()` and say why nothing happened.
            if (!panicked_.load(std::memory_order_relaxed)) {
                transports_.dmx().start(command.fixtureMask, command.payload, now);
            }
            break;
        case OutputCommand::Kind::ChannelTest:
            if (!panicked_.load(std::memory_order_relaxed)) { // not during PANIC, as above
                transports_.dmx().holdChannel(command.universe, command.channel, command.level,
                                              command.factor, now);
            }
            break;
        case OutputCommand::Kind::Tracking:
            if (command.enabled) {
                // A new run: nothing predicted from the last one's beats, and the clock ticking
                // from the press that starts listening — its Start waits for a locked downbeat.
                // What a TEST lit while takt4 was stopped goes first: it is no rule's look.
                letGoOfTested(now, true);
                quiet_ = false;
                overRun_ = kNoRun; // the run a lost input ended was another's: see `overRun_`
                triggers_.setListening(true);
                forgetBeats();
                transports_.startClock(now);
                // And Link put under the first locked beat again, not nudged onto it: see
                // `Transports::resnapLink`.
                transports_.resnapLink();
                // And the bars counted from its first locked downbeat: see `barShift_`.
                barsFromNextDownbeat_ = true;
                barShift_ = 0;
                // And the rig as it is parked, which the last STOP's blackout took to dark.
                transports_.dmx().parkUnowned();
                if (panicked_.load(std::memory_order_relaxed)) {
                    // Except the lasers PANIC has shut: START, or the PC waking up, is not RELEASE.
                    transports_.dmx().closeShutters();
                }
            } else {
                // **STOP: nothing fires after it.** Up to two predicted
                // beats went on firing their rules after the blackout, because nothing reset the
                // scheduler and nothing gated it — so a flash, a colour or a clip came back on
                // with takt4 stopped. Now: the predictions go, and so do the beats the tracker
                // called on its way down;
                quiet_ = true;
                triggers_.setListening(false);
                forgetBeats();
                engine::EngineBeat late;
                while (source_.popBeat(late)) {
                }
                // then the rig let go of, to dark — sent, because the outputs keep running.
                letGo(LettingGo::Stop, now);
                transports_.stopClock();
            }
            tracking_.store(command.enabled, std::memory_order_relaxed);
            break;
        case OutputCommand::Kind::Sync:
            break;
        case OutputCommand::Kind::InputLost:
            // **An outage is the input gone quiet.** An interface
            // unplugged delivers no frames at all, so the tracker never sees the silence that
            // says "no signal" — and the lasers held their last clip, and the notes stayed on,
            // for the whole of the outage.
            inputsLost_.fetch_add(1, std::memory_order_relaxed);
            letGoOfTheRig(now);
            // And nothing more from the run it was: see `overRun_`.
            overRun_ = static_cast<std::uint64_t>(command.count);
            break;
        case OutputCommand::Kind::Manual:
            triggers_.manual(contextAt(now), [this, now](std::string_view id) {
                // Pressed for the show: what it lit is not the TEST's to let go of any more.
                std::erase_if(tested_, [id](const TestedLights& one) { return one.ruleId == id; });
                const trigger::Rule* const rule = triggers_.find(id);
                if (rule == nullptr || !parksForTests(*rule)) {
                    return;
                }
                // The lamps it puts light on are its own from here, whatever a TEST lit there. One
                // it only turns, or opens the gobo of, stays the other TEST's, which goes out when
                // that is over — and what its own TEST put up there goes out now, or nobody would
                // do it.
                const dmx::FixtureSet lit = transports_.dmx().litBy(
                    rule->fixtureMask(), rule->config().dmx.effect, rule->config().dmx.role);
                transports_.dmx().releaseLights(id, rule->fixtureMask() & ~lit, now);
                if (lit.any()) {
                    takeFromTests(*rule, lit);
                }
            });
            break;
        case OutputCommand::Kind::Bar: {
            if (overRun()) {
                // Sent as the input went, about the run that ended with it. The next one counts its
                // bars afresh: numbered from where this had got to, it said no bar and fired no
                // "every 4 bars" until it had counted as many.
                break;
            }
            // "This bar is bar n": the bar of the last beat fired — or, before a downbeat has
            // been counted, the one the tracker is in — and the next downbeat starts n + 1.
            const std::int64_t n = std::clamp<std::int64_t>(command.count, 1, 0x7FFFFFFF);
            const std::uint64_t at = barsFromNextDownbeat_ ? scheduledBars(source_.state().bars)
                                                           : firedTrackerBars_;
            barShift_ = n - static_cast<std::int64_t>(at);
            barsFromNextDownbeat_ = false;
            break;
        }
        case OutputCommand::Kind::PhraseBars:
            transports_.osc().setPhraseBars(static_cast<std::uint32_t>(
                std::clamp<std::int64_t>(command.count, 1, OscPublisher::kMaxPhraseBars)));
            break;
        case OutputCommand::Kind::TestRule: {
            const trigger::Rule* const rule = triggers_.find(command.ruleId);
            const bool parks = rule != nullptr && parksForTests(*rule) &&
                               !panicked_.load(std::memory_order_relaxed);
            if (parks) {
                // The lamps as START would have them, or STOP's dark hides what the rule does.
                takeFromTests(*rule, rule->fixtureMask());
            }
            if (triggers_.test(command.ruleId, contextAt(now))) {
                noteTested(command.ruleId);
            } else if (parks) {
                letGoOfLighting([&command](std::string_view id) { return id == command.ruleId; },
                                now);
            }
            break;
        }
        }
        const std::lock_guard<std::mutex> lock(errorMutex_);
        lastError_.clear();
    } catch (const std::exception& e) {
        // A MIDI port that is not there. Transports leaves what was working alone, so the
        // failure is only that the change did not happen — which somebody has to be told.
        const std::lock_guard<std::mutex> lock(errorMutex_);
        lastError_ = e.what();
    }
    // A MIDI device this opened again — RESCAN, an output edited — lets go of what was sounding on
    // it before anything else goes to it.
    guarded("a MIDI device that came back", [&] { releaseReturned(now); });
    // Whether it worked or not: what a reader must see is what the transports are *now*, and
    // a command that threw part-way through has still changed some of them. **Only for a
    // command that changes what it holds**: every rule set posted by a drag in the editor took a
    // copy of every output and the whole patch, for a reader to find nothing new in them.
    // A press that reached nothing moves the trouble counts, and a reader is told that at once.
    commandsApplied_.fetch_add(1, std::memory_order_relaxed);
    if (changesSnapshot(command.kind) || troubleMoved()) {
        takeSnapshot();
    }
    switch (command.kind) {
    case OutputCommand::Kind::Rules:
    case OutputCommand::Kind::RuleEnabled:
    case OutputCommand::Kind::RuleMuted:
    case OutputCommand::Kind::RuleRate:
        publishLiveRules();
        break;
    default:
        break;
    }
    if (command.ticket != 0) {
        // Somebody is waiting on this one in `postAndWait`: its own answer, which the next
        // command could otherwise overwrite before the waiter wakes.
        std::string answer = lastError();
        {
            const std::lock_guard<std::mutex> lock(answerMutex_);
            // Bounded: a waiter that gave up never collects its answer.
            if (answers_.size() >= 16) {
                answers_.erase(answers_.begin());
            }
            answers_.emplace_back(command.ticket, std::move(answer));
        }
        answered_.notify_all();
    }
}

std::optional<std::string> OutputRunner::postAndWait(OutputCommand command,
                                                     std::chrono::milliseconds wait) {
    std::uint64_t ticket = 0;
    {
        const std::lock_guard<std::mutex> lock(answerMutex_);
        ticket = ++lastTicket_;
    }
    command.ticket = ticket;
    post(std::move(command));
    std::unique_lock<std::mutex> lock(answerMutex_);
    const auto mine = [this, ticket] {
        return std::find_if(answers_.begin(), answers_.end(),
                            [ticket](const auto& answer) { return answer.first == ticket; });
    };
    if (!answered_.wait_for(lock, wait, [&] { return mine() != answers_.end(); })) {
        // Not applied yet. Its answer goes uncollected when it comes, and out with the oldest of
        // sixteen — `lastError` still has it. Only its own: another thread's may be here, given a
        // moment ago and not yet taken.
        return std::nullopt;
    }
    const auto found = mine();
    std::string answer = std::move(found->second);
    answers_.erase(found);
    return answer;
}

void OutputRunner::setTargets(const std::vector<OutputTarget>& targets) {
    // What is held and what is owed names its output by its place in the list, which is about
    // to move — so each follows its output by id afterwards, rather than being flushed early
    // or sent to whatever takes its place.
    const std::vector<OutputTarget> before = transports_.outputs();
    // **But what is owed to an output that is going goes to it first**, while its port is still
    // open: switched off, deleted, or pointed somewhere else. A MIDI target switched off died at
    // once, so it never sent the note off and the device kept playing that note.
    // The same order as Stop — the rules' releases,
    // then what the sink holds for a MIDI target's delay, then the OSC publisher's — so a note
    // on still held for its delay goes before its own note off.
    if (const std::uint64_t leaving = leavingOutputs(before, targets); leaving != 0) {
        triggers_.flushFollowUpsTo(leaving);
        // And every note still on there that nothing owed a release for (see `holds`).
        releaseNotesTo(leaving);
        sink_.flushQueuedTo(leaving);
        transports_.osc().flushTo(leaving);
    }
    const auto follow = [&] {
        const std::vector<int> moved = movedOutputs(before, transports_.outputs());
        triggers_.remapPending(moved, {});
        sink_.remap(moved, {});
        // A held note follows its outputs too, and is forgotten where they have all gone.
        std::erase_if(heldNotes_, [&moved](HeldNote& held) {
            held.outputs = trigger::remapBits(held.outputs, moved);
            held.refused = trigger::remapBits(held.refused, moved);
            return held.outputs == 0;
        });
        resolveRouting();
    };
    // Either way — see the declaration. A target that would not open still took its place in
    // the list, so every bit below it has moved.
    try {
        transports_.setOutputs(targets);
    } catch (...) {
        follow();
        throw;
    }
    follow();
}

void OutputRunner::resolveRouting() noexcept {
    // The one place a rule's output and fixture *names* become the bits its messages carry.
    // Neither `Rule` nor `TriggerEngine` knows what an output or a fixture is, and neither
    // `Transports` nor `DmxEngine` knows what a rule is; this owns all of them and is where
    // they meet.
    const std::vector<OutputTarget>& targets = transports_.outputs();
    const std::vector<dmx::Fixture>& patch = transports_.patch();
    for (std::size_t i = 0; i < triggers_.ruleCount(); ++i) {
        trigger::Rule& rule = triggers_.rule(i);
        rule.setOutputMask(resolveOutputs(rule.config().outputs, targets));
        rule.setFixtureMask(dmx::resolveFixtures(patch, rule.config().dmx.fixtures));
    }
}

void OutputRunner::forEachNamed(std::string_view id,
                                const std::function<void(trigger::Rule&)>& act) {
    // "all" is a reserved id meaning every rule — see `kAllRules`. A name that matches nothing
    // acts on nothing and is not an error: a control surface holding a button for a rule the
    // current preset no longer has is an ordinary state of the world (`RuleControl`).
    if (id == kAllRules) {
        for (std::size_t i = 0; i < triggers_.ruleCount(); ++i) {
            act(triggers_.rule(i));
        }
        return;
    }
    if (trigger::Rule* rule = triggers_.find(id)) {
        act(*rule);
    }
}

void OutputRunner::applyCommands() noexcept {
    // `applying_` is a member reused across calls, and `apply` touches the transports and
    // the rules, so both want `ownerMutex_` rather than only the queue's own lock.
    const std::lock_guard<std::mutex> owner(ownerMutex_);
    {
        const std::lock_guard<std::mutex> lock(commandMutex_);
        if (pending_.empty()) {
            return;
        }
        applying_.swap(pending_);
    }
    for (const OutputCommand& command : applying_) {
        apply(command);
    }
    applying_.clear();
}

void OutputRunner::run() noexcept {
    // Ahead of the window's drawing: a round that waits behind a redraw is a late MIDI tick and
    // a late cue. See rt/thread_priority.hpp.
    const rt::PriorityScope priority(rt::ThreadWork::Output);
    threadRaised_.store(priority.raised(), std::memory_order_release);
    // A millisecond between rounds that is a millisecond, minimised or not — see `rt::RoundTimer`.
    rt::RoundTimer timer(&lateness_);
    preciseRounds_.store(timer.precise(), std::memory_order_release);
    while (running_.load(std::memory_order_acquire)) {
        if (crashing_.load(std::memory_order_acquire)) {
            letGoForCrash();
            return; // the process is about to be ended, and this look is the one to leave it on
        }
        applyCommands();
        {
            const std::lock_guard<std::mutex> owner(ownerMutex_);
            // Each stage has its own guard — see `drainOnce`. This one is for what is left
            // between them, which is reading the engine's state.
            guarded("the output round", [this] { drainOnce(elapsed()); });
        }
        rounds_.fetch_add(1, std::memory_order_relaxed);
        timer.wait(kPeriod);
    }
}

trigger::Context OutputRunner::contextAt(double now) const {
    // Before the state: a run that begins between the two has cleared the last one's by now
    // (`BeatEngine::start`), and the other way round the last one's lock was the new run's.
    const bool over = overRun();
    const tracking::TempoState state = source_.state();
    const engine::EngineIntensity intensity = source_.intensity();
    trigger::Context context;
    context.bpm = state.bpm;
    context.beatSeconds = state.gridBpm > 0.0 ? 60.0 / state.gridBpm : 0.0;
    context.confidence = state.confidence;
    context.locked = state.locked;
    // Nothing a rule watches fires before a lock has been earned — see `Context::acquired` — and
    // a run whose input has gone has none: see `overRun_`.
    context.acquired = state.acquired && !over;
    context.locksEarned = state.locksEarned;
    context.barsPlaced = state.barsPlaced;
    context.meter = state.beatsPerBar;
    context.beatInBar = state.beatInBar;
    context.beats = state.beats;
    context.bars = barsCounted(scheduledBars(state.bars));
    context.intensity = intensity.level;
    context.now = now;
    return context;
}

std::uint64_t OutputRunner::barsCounted(std::uint64_t bars) const noexcept {
    if (barsFromNextDownbeat_) {
        return 0;
    }
    const std::int64_t counted = static_cast<std::int64_t>(bars) + barShift_;
    return counted > 0 ? static_cast<std::uint64_t>(counted) : 0;
}

std::uint64_t OutputRunner::scheduledBars(std::uint64_t trackerBars) const noexcept {
    const std::uint64_t lag = scheduler_.barLag();
    return trackerBars > lag ? trackerBars - lag : 0;
}

void OutputRunner::fireBeat(const ScheduledBeat& beat, double now) {
    // The first locked downbeat after START or no signal is bar 1: see `barShift_`.
    if (barsFromNextDownbeat_ && beat.event.downbeat) {
        barShift_ = 1 - static_cast<std::int64_t>(beat.bars);
        barsFromNextDownbeat_ = false;
    }
    firedTrackerBars_ = beat.bars;
    const std::uint64_t bars = barsCounted(beat.bars);
    // The releases owed about this beat first, and those owed a hair after it: see
    // `kReleaseFirstSeconds`.
    triggers_.sendFollowUpsAbout(beat.moment + kReleaseFirstSeconds, beat.beats, beat.moment);
    transports_.publishBeat(beat.event, beat.moment, now, beat.beats, bars);
    // For the window's dots: when the rig plays this beat (see `shownBeat`).
    shown_.publish(ShownBeat{beat.moment, beat.moment + transports_.latencySeconds(),
                             beat.event.beatInBar, bars, ++shownSerial_});
    // The rules' beat-counting triggers, off the state *at this beat* rather than off the engine's
    // newest: a round can fire several beats, and a rule counting bars has to see each of them
    // where it happened. And *about* the beat's own moment, which every message it sends is
    // then held to — see `trigger::Message::moment`.
    trigger::Context context = contextAt(now);
    context.bpm = beat.event.bpm;
    context.beatSeconds = beat.event.gridBpm > 0.0 ? 60.0 / beat.event.gridBpm : 0.0;
    context.confidence = beat.event.confidence;
    context.locked = beat.event.locked;
    context.acquired = beat.event.acquired;
    context.locksEarned = beat.event.locksEarned;
    context.barsPlaced = beat.event.barsPlaced;
    context.meter = beat.event.beatsPerBar;
    context.beatInBar = beat.event.beatInBar;
    context.beats = beat.beats;
    context.bars = bars;
    context.repeatsPlace = beat.repeatsPlace;
    context.moment = beat.moment;
    triggers_.onBeat(context);
}

void OutputRunner::declareBar(std::uint64_t trackerBar, double now) {
    const std::optional<std::uint64_t> bar = scheduler_.declare(trackerBar);
    if (!bar) {
        return; // said already, on a beat fired ahead of the press
    }
    // A bar the press started is a downbeat the rig counts, the first of them included.
    if (barsFromNextDownbeat_) {
        barShift_ = 1 - static_cast<std::int64_t>(*bar);
        barsFromNextDownbeat_ = false;
    }
    firedTrackerBars_ = *bar;
    trigger::Context declared = contextAt(now);
    declared.beatInBar = 1;
    declared.bars = barsCounted(*bar);
    // The number before the rules' own messages, as on a beat (`fireBeat`).
    transports_.publishBar(declared.bars, now);
    triggers_.onBarDeclared(declared);
}

void OutputRunner::letGoOfTheRig(double now) {
    // Link snaps under the first locked beat after it, as after a START, and the bars are
    // counted from its first locked downbeat (`barShift_`).
    transports_.resnapLink();
    barsFromNextDownbeat_ = true;
    // **Nothing still on its way may put a hold back on.** The
    // tracker calls beats until the moment it says "no signal", so the last beat's clip was often
    // still waiting out the latency here, and armed its zone straight after the disarm below —
    // with nothing left to take it off until STOP or PANIC. So: the clips and the note ons still
    // waiting for their moment, unsent; every fire still held for its rule's delay; and every
    // follow-up that is a gesture of its own, which would go out into the silence as a new note
    // held on. A note on is a Liberation clip too, on a rig that drives it by MIDI.
    sink_.dropQueuedHolds();
    triggers_.dropHeldFires();
    triggers_.dropOwedGestures();
    // And every beat still on the ring. The silence's state is published after them, so whatever
    // is there was called before it — by a tracker calling beats through a silence it had not yet
    // declared — and would otherwise be fired by the next round, after the rig was let go of. The
    // ring's one consumer is whoever applies this: the output thread, or the caller while it is
    // stopped, as at STOP.
    engine::EngineBeat late;
    while (source_.popBeat(late)) {
        beatsUnsent_.fetch_add(1, std::memory_order_relaxed);
    }
    // Then every note and zone a rule holds, let go of — **before** the zones are forgotten, so a
    // zone's release is made, and queued behind anything of its own still on the way.
    releaseHolds([](const std::string&) { return true; });
    transports_.dmx().disarm(now);
    forgetZones();
    // And no beat predicted from the last ones heard: an input that is gone says nothing about
    // where the next beat is, and the engine's last locked state stays published through it.
    forgetBeats();
}

void OutputRunner::forgetBeats() noexcept {
    scheduler_.reset();
    line_.reset();
}

void OutputRunner::drainOnce(double now) {
    // Before any rule is evaluated: a lighting effect starts at an instant and runs for a
    // duration, so the sink has to know where on this clock the round is. See
    // `RuleSink::setNow`.
    sink_.setNow(now);
    // Link's clock and this one read together, which is what turns a beat's host-clock stamp — the
    // moment it was in the audio, on Link's clock — into a moment on the clock the rounds run on.
    const std::int64_t linkNow = transports_.link().now().count();
    const double lead = transports_.leadSeconds();
    // How late a beat may be heard and still be worth firing: as late as the latest output
    // wants it, plus the pipeline and some. See `kStaleSeconds`.
    const double staleAfter = transports_.tailSeconds() + kStaleSeconds;
    // **Every stage on its own, and every beat through each.** One try round the whole round
    // meant a stage that threw once skipped every stage after it, and one that threw every round
    // switched them all off, silently: a clock throwing on each beat would have taken the rules,
    // the lighting and the held releases with it. A stage that throws is counted and named now —
    // `Snapshot::Trouble` — and the round carries on past it.
    engine::EngineBeat beat;
    while (source_.popBeat(beat)) {
        if (quiet_) {
            continue; // stopped: see `Tracking` in `apply`
        }
        // A beat the last run left in the ring, which a source's start no longer drains from
        // the UI thread (`BeatEngine::start`): from a run that is over.
        if (beat.run != source_.runNumber() || beat.run == overRun_) {
            continue;
        }
        // Offline, and in the tests that feed audio faster than it plays, there is no host
        // clock and no timeline: such a beat fires as it arrives. See `BeatScheduler::heard`.
        std::optional<double> moment;
        if (beat.hostMicros != 0) {
            moment = now - static_cast<double>(linkNow - beat.hostMicros) / 1e6;
        }
        // **Nothing reaches the rig until a lock has been earned** (`TempoState::acquired`).
        // Before one, a beat is the hunt's: a tempo that flips octaves, or
        // one read off beatless sound. Link already waited for a lock; the MIDI clock's Start did
        // and its tempo did not, and OSC and the rules fired from the first beat called.
        if (!beat.event.acquired) {
            beatsUnsent_.fetch_add(1, std::memory_order_relaxed);
        } else {
            // The two clocks, on every beat heard: they are grids running on from the last beat
            // and want every one, fired already or not.
            guarded("the clocks", [&] {
                transports_.publishClocks(beat.event, beat.hostMicros, moment.value_or(now));
            });
            guarded("a beat's rules", [&] {
                // Put on the line through the beats before it, for the rules; the clocks above have
                // smoothing of their own, made for the beats as they are heard.
                std::optional<double> placed = moment;
                if (moment && !source_.beatsOnTime()) {
                    placed = line_.place(*moment, beatSeconds(beat.state, beat.event.bpm),
                                         beat.state.locked);
                }
                if (const std::optional<ScheduledBeat> late =
                        scheduler_.heard(beat, placed, now, staleAfter)) {
                    fireBeat(*late, now);
                }
            });
        }
        if (observer_) {
            guarded("the beat observer", [&] { observer_(beat); });
        }
    }
    // A bar a DOWNBEAT press started on a beat that had already gone out as another: its bar and
    // downbeat rules fire now, as that bar's, and `/bar` says it. Pressed before the tracker had
    // called the beat it names, or after. Before the next beat is predicted, which counts from it.
    guarded("a declared bar's rules", [&] {
        const std::optional<std::uint64_t> pressed = scheduler_.takePressed();
        const bool over = overRun(); // before the state: see `contextAt`
        const tracking::TempoState state = source_.state();
        // Seen whether or not it fires, and fired only once a lock has been earned, as a beat is.
        const bool late = countMoved(state.barsDeclared, barsDeclaredSeen_);
        if (quiet_ || !state.acquired || over) {
            return;
        }
        if (pressed) {
            declareBar(*pressed, now);
        }
        if (late) {
            declareBar(state.declaredBar, now);
        }
    });
    // And the beats that are due before they are heard. See `BeatScheduler`.
    // None while stopped: the engine's last locked state stays published, and the scheduler
    // would go on predicting from it.
    guarded("a predicted beat's rules", [&] {
        if (quiet_) {
            return;
        }
        scheduler_.restate(source_.state());
        // A source whose beats arrive on their moment needs no prediction to be on time, and
        // gets one only for an output that wants its beat early. Predicted for nothing earlier
        // than the beat's own moment, it races the beat itself — and wins whenever the beat
        // comes a moment late, as a CDJ's packet does on its 3 ms step, carrying the bar the
        // grid expected rather than the one the DJ's hot cue jumped to.
        if (lead >= 0.0 && source_.beatsOnTime()) {
            return;
        }
        while (const std::optional<ScheduledBeat> next = scheduler_.due(now, lead, staleAfter)) {
            fireBeat(*next, now);
        }
    });
    // What the sink held for now — its MIDI, and the start of its lighting — before this round's
    // Art-Net frames are made from the lighting: a cue held for its moment used to start a round
    // after it, and went out with the frame after that.
    guarded("the held messages", [&] {
        sink_.releaseDue(now);
        holdUnsent();
    });
    // Every round, beat or no beat: the MIDI clock's 24 PPQN does not wait for one, and
    // OSC's state addresses are how a peer learns the tempo drifted.
    // The global state goes out only for a run that is going: stopped, `source_.state()` is the
    // last run's, or another source's after the picker was flipped.
    guarded("the outputs",
            [&] { transports_.advance(now, source_.state(), !quiet_, source_.intensity().level); });
    guarded("a MIDI device that came back", [&] {
        releaseReturned(now);
        retryRefused(now);
    });

    const trigger::Context context = contextAt(now);
    // The output thread never sees a frame, so an onset reaches it as a count that moved.
    // Coalesced to one call however far it moved: two onsets inside one millisecond would
    // be one hit as far as anything downstream is concerned, and the classifier's own
    // minimum gap is sixty.
    // Not from a run whose input has gone, as its beats are not: see `overRun_`.
    if (countMoved(source_.intensity().onsets, onsetsSeen_) && !quiet_ && !overRun()) {
        guarded("the onset rules", [&] { triggers_.onOnset(context); });
    }
    // **The input gone quiet disarms the lasers.** Nothing fires until
    // the next lock, so a laser zone would otherwise hold its last clip through the silence — a
    // beam nobody is driving. Once, as it goes quiet: the next clip a rule fires arms it again.
    const tracking::TempoState state = source_.state();
    if (state.noSignal != noSignalSeen_) {
        noSignalSeen_ = state.noSignal;
        if (state.noSignal) {
            guarded("letting go of the rig", [&] { letGoOfTheRig(now); });
        }
    }

    // Last: the triggers that do not wait for a beat, and any follow-up now due. A message they
    // send with nothing to wait for goes at once; one held for a later moment is released by a
    // later round, before its frames are made.
    guarded("the rules", [&] { triggers_.advance(context); });
    guarded("a tested rule's lights", [&] { letGoOfTested(now, false); });
    // And a copy of the lighting frames for anything watching at redraw rate. After the
    // triggers, so a fade started this round is in the very frame that is mirrored.
    guarded("the lighting readout", [&] { mirrorLevels(now); });
    guarded("the window's copy", [&] {
        // A MIDI device went lost or came back this round — neither is a command, so nothing
        // else would refresh what a reader sees. Only when the count moves: a snapshot copies
        // the targets and the patch, which is nothing to do a thousand times a second.
        bool retake = transports_.lostMidiCount() != lostInSnapshot_;
        // And now and then, the targets are let find their addresses — a name looked up on a
        // thread of its own answers whenever it answers — and anything that changed is
        // reported, the round's own trouble included.
        if (++sinceRefresh_ >= kRefreshRounds) {
            sinceRefresh_ = 0;
            transports_.refreshTargets();
            std::vector<Transports::Problem> problems = transports_.problems();
            const Snapshot::Trouble trouble = currentTrouble();
            const std::lock_guard<std::mutex> lock(snapshotMutex_);
            retake = retake || problems != snapshot_.outputProblems || trouble != snapshot_.trouble;
        }
        if (retake) {
            takeSnapshot();
        }
    });
    guarded("the remote status", [&] { sendRemoteStatus(now); });
}

void OutputRunner::sendRemoteStatus(double now) {
    if (board_ == nullptr || now < nextStatusLook_) {
        return;
    }
    nextStatusLook_ = now + kStatusLookSeconds;
    OscPublisher& osc = transports_.osc();
    const std::string& prefix = transports_.oscPrefix();
    // Never waiting on the window: one that holds the board is writing it, and the next look has
    // what it wrote.
    remote::Status status;
    remote::StatusBoard::Clock::time_point at{};
    if (board_->tryRead(status, at) && at != remote::StatusBoard::Clock::time_point{}) {
        if (now >= nextHeartbeat_) {
            // A second's grid from the first heartbeat — not from this clock's nought, which put
            // the second heartbeat less than a second after the first — and started again rather
            // than caught up with after a stall.
            nextHeartbeat_ = !statusSent_ || now - nextHeartbeat_ > kHeartbeatSeconds
                                 ? now + kHeartbeatSeconds
                                 : nextHeartbeat_ + kHeartbeatSeconds;
            ++alive_;
            const auto age = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 remote::StatusBoard::Clock::now() - at)
                                 .count();
            std::vector<remote::Packet> messages{remote::aliveMessage(prefix, alive_)};
            for (remote::Packet& message :
                 remote::statusMessages(prefix, status, status.uptimeSeconds, age)) {
                messages.push_back(std::move(message));
            }
            osc.sendNow(remote::bundleOf(messages));
            heartbeats_.fetch_add(1, std::memory_order_relaxed);
            allRulesDue_ = true;
        } else if (statusSent_) {
            for (const remote::Packet& message :
                 remote::changedMessages(prefix, sentStatus_, status)) {
                osc.sendNow(message);
            }
        }
        sentStatus_ = std::move(status);
        statusSent_ = true;
        sendRuleStates();
    }
    if (logs_ != nullptr) {
        if (now - logWindowStart_ >= 1.0) {
            logWindowStart_ = now;
            logLinesInWindow_ = 0;
        }
        const auto room = static_cast<std::size_t>(kLogLinesPerSecond - logLinesInWindow_);
        for (const remote::LogLine& line : logs_->tryTake(room)) {
            ++logLinesInWindow_;
            osc.sendNow(remote::logMessage(prefix, line));
        }
    }
}

void OutputRunner::sendRuleStates() {
    if (!allRulesDue_ && live_ == sentRules_) {
        return; // the very same list, not one like it: nothing has replaced it
    }
    const std::vector<LiveRule>& rules = *live_;
    const std::vector<LiveRule>& before = *sentRules_;
    OscPublisher& osc = transports_.osc();
    const std::string& prefix = transports_.oscPrefix();
    const bool sameRules =
        std::equal(rules.begin(), rules.end(), before.begin(), before.end(),
                   [](const LiveRule& a, const LiveRule& b) { return a.id == b.id; });
    if (allRulesDue_ || !sameRules) {
        for (const remote::Packet& bundle : remote::ruleStateBundles(prefix, rules)) {
            osc.sendNow(bundle);
        }
        allRulesDue_ = false;
    } else {
        for (std::size_t i = 0; i < rules.size(); ++i) {
            for (const remote::Packet& message :
                 remote::ruleStateMessages(prefix, rules[i], &before[i])) {
                osc.sendNow(message);
            }
        }
    }
    sentRules_ = live_;
}

} // namespace takt4::output
