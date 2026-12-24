#include "core/output/rule_sink.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace takt4::output {

namespace {

/// MIDI status bytes. The low nibble is the channel, counted from zero on the wire and from
/// one by every person who has ever read a manual.
constexpr unsigned char kNoteOff = 0x80;
constexpr unsigned char kNoteOn = 0x90;
constexpr unsigned char kControlChange = 0xB0;
constexpr unsigned char kProgramChange = 0xC0;
constexpr unsigned char kPitchBend = 0xE0;

unsigned char sevenBits(int value) noexcept {
    return static_cast<unsigned char>(std::clamp(value, 0, 127));
}

/// Whether `message` takes off something a press put on — a Note Off, a Note On at velocity zero,
/// a laser zone given no clip — which is what a full queue refuses last. See `kMaxQueued`.
bool letsGo(const trigger::Message& message) noexcept {
    using Kind = trigger::Message::Kind;
    return message.kind == Kind::MidiNoteOff ||
           (message.kind == Kind::MidiNote && message.value == 0) ||
           (message.kind == Kind::Dmx && message.payload.kind == dmx::EffectKind::Clip &&
            message.payload.clip == 0);
}

/// How many may be waiting before `message` is refused.
std::size_t roomFor(const trigger::Message& message) noexcept {
    return letsGo(message) ? 2 * RuleSink::kMaxQueued : RuleSink::kMaxQueued;
}

/// Whether held MIDI bytes are a Note On with a velocity: a note put on.
bool notePutOn(const std::array<unsigned char, 3>& bytes, std::size_t length) noexcept {
    return length == 3 && (bytes[0] & 0xF0) == kNoteOn && bytes[2] > 0;
}

/// And whether they take one off: a Note Off, or a Note On at velocity zero.
bool noteTakenOff(const std::array<unsigned char, 3>& bytes, std::size_t length) noexcept {
    return length == 3 &&
           ((bytes[0] & 0xF0) == kNoteOff || ((bytes[0] & 0xF0) == kNoteOn && bytes[2] == 0));
}

} // namespace

unsigned char midiStatusFor(trigger::Message::Kind kind, int channel) noexcept {
    const auto wire = static_cast<unsigned char>(std::clamp(channel, 1, 16) - 1);
    unsigned char status = kNoteOn;
    switch (kind) {
    case trigger::Message::Kind::MidiNoteOff:
        status = kNoteOff;
        break;
    case trigger::Message::Kind::MidiCc:
        status = kControlChange;
        break;
    case trigger::Message::Kind::MidiProgramChange:
        status = kProgramChange;
        break;
    case trigger::Message::Kind::MidiPitchBend:
        status = kPitchBend;
        break;
    case trigger::Message::Kind::Osc:
    case trigger::Message::Kind::Dmx:
    case trigger::Message::Kind::MidiNote:
        break;
    }
    return static_cast<unsigned char>(status | wire);
}

std::size_t midiLengthFor(trigger::Message::Kind kind) noexcept {
    return kind == trigger::Message::Kind::MidiProgramChange ? 2 : 3;
}

RuleSink::RuleSink(Transports& transports) noexcept : transports_(transports) {}

void RuleSink::remap(const std::vector<int>& outputs, const std::vector<int>& fixtures) {
    if (!outputs.empty()) {
        std::erase_if(midiQueue_, [&outputs](HeldMidi& held) {
            if (held.target >= outputs.size() || outputs[held.target] < 0) {
                return true; // its output has gone, and so has everywhere to send it
            }
            held.target = static_cast<std::size_t>(outputs[held.target]);
            return false;
        });
    }
    if (!fixtures.empty()) {
        for (HeldDmx& held : dmxQueue_) {
            held.fixtures = trigger::remapBits(held.fixtures, fixtures);
        }
    }
}

void RuleSink::setNow(double now) noexcept {
    now_ = now;
    transports_.osc().setNow(now);
}

bool RuleSink::send(const trigger::Message& message) {
    return sendFrom(message, {});
}

bool RuleSink::sendFrom(const trigger::Message& message, std::string_view ruleId) {
    if (message.kind == trigger::Message::Kind::Osc) {
        return sendOsc(message);
    }
    if (message.kind == trigger::Message::Kind::Dmx) {
        return !lightingHeld_ && sendDmx(message, ruleId);
    }
    return sendMidi(message);
}

void RuleSink::letGoOfLighting(const std::function<bool(std::string_view)>& stale, double now) {
    std::erase_if(dmxQueue_,
                  [&stale](const HeldDmx& held) { return !held.rule.empty() && stale(held.rule); });
    transports_.dmx().release(stale, now);
    sayUpcomingCues();
}

void RuleSink::narrowLighting(std::string_view rule, const dmx::FixtureSet& dropped) {
    for (HeldDmx& held : dmxQueue_) {
        if (held.rule == rule) {
            held.fixtures &= ~dropped;
        }
    }
    std::erase_if(dmxQueue_, [rule](const HeldDmx& held) {
        return held.rule == rule && held.fixtures.none();
    });
    sayUpcomingCues();
}

void RuleSink::letGoOfFixtures(std::string_view rule, const dmx::FixtureSet& dropped, double now) {
    narrowLighting(rule, dropped);
    transports_.dmx().releaseOn(
        [rule, &dropped](std::string_view owner, std::size_t fixture) {
            return owner == rule && fixture < dropped.size() && dropped.test(fixture);
        },
        now);
}

void RuleSink::dropQueuedPresses() noexcept {
    std::erase_if(midiQueue_, [](const HeldMidi& held) { return held.press; });
    std::erase_if(dmxQueue_, [](const HeldDmx& held) { return held.press; });
}

void RuleSink::bringForward(std::uint64_t beat, double moment) {
    if (beat == 0) {
        return;
    }
    const auto onIt = [beat, moment](auto& held) {
        if (held.beat != 0 && held.beat <= beat && held.moment > moment) {
            held.moment = std::max(held.pressMoment, moment);
        }
    };
    std::for_each(midiQueue_.begin(), midiQueue_.end(), onIt);
    std::for_each(dmxQueue_.begin(), dmxQueue_.end(), onIt);
    transports_.osc().bringForward(beat, moment);
}

void RuleSink::sendHeld(const HeldMidi& held) {
    MidiOutput* const port = transports_.midiTarget(held.target);
    if (port == nullptr) {
        return;
    }
    if (!port->send(std::span<const unsigned char>(held.bytes.data(), held.length)) &&
        noteTakenOff(held.bytes, held.length)) {
        unsent_.push_back(
            UnsentOff{held.target, (held.bytes[0] & 0x0F) + 1, held.bytes[1], held.moment});
    }
}

void RuleSink::dropQueuedHolds() noexcept {
    std::erase_if(midiQueue_,
                  [](const HeldMidi& held) { return notePutOn(held.bytes, held.length); });
    std::erase_if(dmxQueue_, [](const HeldDmx& held) {
        return held.payload.kind == dmx::EffectKind::Clip && held.payload.clip != 0;
    });
}

void RuleSink::startDmx(const dmx::FixtureSet& fixtures, const dmx::Payload& payload, double at,
                        std::string_view rule) {
    // So "delivered" means something different for this kind than for the other two: it means
    // the effect reached at least one real channel, not that a datagram left. That is the
    // honest reading — a fade that reaches nothing is exactly as undeliverable as an OSC
    // message routed to a target that is switched off, and looks the same from outside.
    const std::uint64_t before = transports_.dmx().missed();
    // **At `at`**: an effect held for its moment runs from that moment, not from the round that
    // got to it a millisecond or so later.
    transports_.dmx().start(fixtures, payload, at, rule);
    if (transports_.dmx().missed() != before) {
        ++undeliverable_;
        return;
    }
    ++delivered_;
    // A node sent the lighting late sees this its lag on: the Art-Net side keeps it clear then.
    const std::vector<dmx::Fixture>& patch = transports_.patch();
    for (std::size_t i = 0; i < patch.size() && i < dmx::kMaxRoutableFixtures; ++i) {
        if (fixtures.test(i)) {
            transports_.artnet().cueStarted(patch[i].universe, at);
        }
    }
}

double RuleSink::dueOf(const HeldMidi& held) const noexcept {
    const std::vector<OutputTarget>& targets = transports_.outputs();
    const double delay =
        held.target < targets.size()
            ? std::clamp(targets[held.target].delaySeconds, kMinOutputDelaySeconds,
                         kMaxOutputDelaySeconds)
            : 0.0;
    return held.moment + transports_.latencySeconds() + delay;
}

double RuleSink::dueOf(const HeldDmx& held) const noexcept {
    return held.moment + transports_.latencySeconds() - transports_.lightingLeadSeconds();
}

void RuleSink::sendHeldMidi(std::size_t target, double until) {
    std::erase_if(midiQueue_, [&](const HeldMidi& held) {
        if (held.target != target || dueOf(held) > until) {
            return false;
        }
        sendHeld(held);
        return true;
    });
}

void RuleSink::startHeldDmx(double until) {
    std::vector<HeldDmx> going;
    std::erase_if(dmxQueue_, [&](const HeldDmx& held) {
        if (dueOf(held) > until) {
            return false;
        }
        going.push_back(held);
        return true;
    });
    for (const HeldDmx& held : going) {
        startDmx(held.fixtures, held.payload, std::min(now_, dueOf(held)), held.rule);
    }
}

void RuleSink::sayUpcomingCues() {
    // The earliest cue held for each universe it reaches. A handful of cues and of fixtures, so
    // the plain walk is the cheap one.
    upcoming_.clear();
    const std::vector<dmx::Fixture>& patch = transports_.patch();
    for (const HeldDmx& held : dmxQueue_) {
        const double due = dueOf(held);
        for (std::size_t i = 0; i < patch.size() && i < dmx::kMaxRoutableFixtures; ++i) {
            if (!held.fixtures.test(i)) {
                continue;
            }
            const auto known = std::find_if(upcoming_.begin(), upcoming_.end(), [&](const auto& cue) {
                return cue.first == patch[i].universe;
            });
            if (known == upcoming_.end()) {
                upcoming_.emplace_back(patch[i].universe, due);
            } else {
                known->second = std::min(known->second, due);
            }
        }
    }
    transports_.artnet().setUpcomingCues(upcoming_);
}

bool RuleSink::sendDmx(const trigger::Message& message, std::string_view rule) {
    // **Nothing goes on a wire here, and that is the whole shape of DMX.** The effect is
    // handed to the engine, which owns the universe buffers and spends the next two bars
    // turning "fade to full" into forty frames a second of slightly different levels.
    // `Transports::advance` is what puts those frames on the network.
    //
    // What can be held is the *start*: a beat fired ahead of time on a prediction starts its
    // fade on the beat plus the rig's offset — and early by the earliest Art-Net node's lead,
    // which each node's own delay then takes back from the frames it is sent (see
    // `OutputTarget::delaySeconds` and `dmx::ArtNetPublisher`). With no node set early that
    // lead is nothing, and the start is where it always was.
    HeldDmx held{message.moment,     message.fixtures,          message.payload,
                 std::string(rule),  trigger::isPress(message), message.beat,
                 message.pressMoment};
    if (dueOf(held) <= now_) {
        // Whatever was held to go a hair after this goes first: see `kReleaseFirstSeconds`.
        startHeldDmx(now_ + kReleaseFirstSeconds);
        startDmx(message.fixtures, message.payload, now_, rule);
        return true;
    }
    if (dmxQueue_.size() >= roomFor(message)) {
        ++dropped_;
        return false;
    }
    dmxQueue_.push_back(std::move(held));
    return true;
}

void RuleSink::releaseDue(double now) {
    setNow(now);
    constexpr std::size_t kNone = static_cast<std::size_t>(-1);
    // Per target, the last message held for it that is due now: anything held before it for the
    // same target, due within `kReleaseFirstSeconds` after it, goes with it and ahead of it — a
    // release a hair after the next press — rather than a round after.
    std::array<std::size_t, kMaxRoutableTargets> lastDue{};
    lastDue.fill(kNone);
    for (std::size_t i = 0; i < midiQueue_.size(); ++i) {
        if (midiQueue_[i].target < kMaxRoutableTargets && dueOf(midiQueue_[i]) <= now) {
            lastDue[midiQueue_[i].target] = i;
        }
    }
    // Partitioned rather than erased one at a time, as `OscPublisher::flushDue` does and for
    // the same reason: a round can retire a whole beat's worth.
    std::size_t kept = 0;
    for (std::size_t i = 0; i < midiQueue_.size(); ++i) {
        HeldMidi& held = midiQueue_[i];
        const double due = dueOf(held);
        const bool ahead = held.target < kMaxRoutableTargets && lastDue[held.target] != kNone &&
                           i < lastDue[held.target] && due <= now + kReleaseFirstSeconds;
        if (due > now && !ahead) {
            if (kept != i) {
                midiQueue_[kept] = held;
            }
            ++kept;
            continue;
        }
        sendHeld(held);
    }
    midiQueue_.resize(kept);

    // The lighting likewise, one queue for the one engine. Started at its own moment's due time,
    // which this round has just passed.
    std::size_t lastLighting = kNone;
    for (std::size_t i = 0; i < dmxQueue_.size(); ++i) {
        if (dueOf(dmxQueue_[i]) <= now) {
            lastLighting = i;
        }
    }
    std::vector<HeldDmx> going;
    kept = 0;
    for (std::size_t i = 0; i < dmxQueue_.size(); ++i) {
        HeldDmx& held = dmxQueue_[i];
        const double due = dueOf(held);
        const bool ahead = lastLighting != kNone && i < lastLighting && due <= now + kReleaseFirstSeconds;
        if (due > now && !ahead) {
            if (kept != i) {
                dmxQueue_[kept] = std::move(held);
            }
            ++kept;
            continue;
        }
        going.push_back(std::move(held));
    }
    dmxQueue_.resize(kept);
    for (const HeldDmx& held : going) {
        startDmx(held.fixtures, held.payload, std::min(now, dueOf(held)), held.rule);
    }
    // And what is still held, for the Art-Net side to keep clear for.
    sayUpcomingCues();
}

void RuleSink::flushQueued() {
    for (const HeldMidi& held : midiQueue_) {
        sendHeld(held);
    }
    midiQueue_.clear();
    for (const HeldDmx& held : dmxQueue_) {
        startDmx(held.fixtures, held.payload, now_, held.rule);
    }
    dmxQueue_.clear();
}

void RuleSink::flushQueuedTo(std::uint64_t outputs) {
    std::erase_if(midiQueue_, [&](const HeldMidi& held) {
        if (held.target >= kMaxRoutableTargets ||
            (outputs & (std::uint64_t{1} << held.target)) == 0) {
            return false;
        }
        sendHeld(held);
        return true;
    });
}

bool RuleSink::sendOsc(const trigger::Message& message) {
    OscPublisher& osc = transports_.osc();
    // The rule's subset of the targets. A rule routed to a target that is switched off, or
    // named one this rig does not have, reaches nothing — which is *undeliverable* rather than
    // sent, and is the difference between "your routing is wrong" and "your rule never fired".
    if (!osc.anyTargetIn(message.outputs)) {
        ++undeliverable_;
        return true;
    }
    // Spelled as an optional so the overload is chosen by the argument before it, never by a
    // double quietly converting to the int one. The publisher holds each target to its own
    // offset from this moment.
    const std::optional<double> moment{message.moment};
    const Gesture press = trigger::isPress(message) ? Gesture::Press : Gesture::Release;
    const OwedOnBeat owed{message.beat, message.pressMoment};
    bool encoded = true;
    if (!message.hasArgument) {
        encoded = osc.sendAddressTo(message.outputs, message.address, moment, press, owed);
    } else {
        // The argument goes out as the type the generator produced. An operator who chose a
        // float generator meant a float: OSC is typed, and a host expecting one and given
        // the other ignores the message rather than guessing.
        switch (message.argument.kind()) {
        case trigger::Value::Kind::Float:
            encoded = osc.sendAddressTo(message.outputs, message.address,
                                        message.argument.asFloat(), moment, press, owed);
            break;
        case trigger::Value::Kind::Text:
            encoded = osc.sendAddressTo(message.outputs, message.address, message.argument.text(),
                                        moment, press, owed);
            break;
        case trigger::Value::Kind::Int:
        case trigger::Value::Kind::Bool:
            encoded = osc.sendAddressTo(message.outputs, message.address, message.argument.asInt(),
                                        moment, press, owed);
            break;
        }
    }
    // **A message OSC cannot carry reached nobody** — a text argument with a NUL in it, or too
    // long for a datagram — and was counted as delivered, the fired log showing it sent.
    if (!encoded) {
        ++undeliverable_;
        return false;
    }
    ++delivered_;
    // The publisher counts what its own full queue drops (`OscPublisher::dropped`). No OSC
    // message is a hold, so nothing waits on whether this one went.
    return true;
}

bool RuleSink::sendMidi(const trigger::Message& message) {
    // Configurable note or CC messages on beat and downbeat, for MIDI-learn targets. Down
    // whichever of the targets the rule named, which may be several cables — a rig with a
    // lighting desk and a hardware sequencer on it is two — and which may be the same device
    // the 24 PPQN clock uses. `Transports` opens each device once.
    //
    // **Not every message is three bytes**, which is why this builds a length rather than a
    // fixed array. Program change is two. And the release half of a rule's press-then-release
    // is a real Note Off: this file used to claim "a note with velocity zero is a note-off on
    // every device made since 1983", and a laser controller is the counter example that cost
    // a show — it holds the clip until `0x80` arrives. See
    // `trigger::Message::Kind`.
    std::array<unsigned char, 3> bytes{midiStatusFor(message.kind, message.channel), 0, 0};
    const std::size_t length = midiLengthFor(message.kind);
    if (message.kind == trigger::Message::Kind::MidiProgramChange) {
        bytes[1] = sevenBits(message.number);
    } else if (message.kind == trigger::Message::Kind::MidiPitchBend) {
        // 14 bits, low seven first. 8192 is centre; the generator's range is the operator's.
        const int bend = std::clamp(message.value, 0, 16383);
        bytes[1] = static_cast<unsigned char>(bend & 0x7F);
        bytes[2] = static_cast<unsigned char>((bend >> 7) & 0x7F);
    } else {
        bytes[1] = sevenBits(message.number);
        bytes[2] = sevenBits(message.value);
    }
    bool sent = false;
    bool refused = false;
    const std::vector<OutputTarget>& targets = transports_.outputs();
    const double latency = transports_.latencySeconds();
    for (std::size_t i = 0; i < targets.size() && i < kMaxRoutableTargets; ++i) {
        if ((message.outputs & (std::uint64_t{1} << i)) == 0) {
            continue; // routed away from this one
        }
        MidiOutput* const port = transports_.midiTarget(i);
        if (port == nullptr) {
            continue;
        }
        sent = true;

        // A MIDI target's own delay, which the window has always offered on its row and which
        // nothing used to apply: the desk on the end of a MIDI cable has a lag of its own
        // exactly as a media server on OSC does.
        const double delay =
            std::clamp(targets[i].delaySeconds, kMinOutputDelaySeconds, kMaxOutputDelaySeconds);
        const double due = message.moment + latency + delay;
        if (due <= now_) {
            // Whatever was held for this target to go a hair after this goes first: see
            // `kReleaseFirstSeconds`.
            sendHeldMidi(i, now_ + kReleaseFirstSeconds);
            // **A release that did not go lets nothing go**: counted as taken, the note it was for
            // was forgotten — and a clip or laser note on the far side, back when the device was,
            // stayed on with nothing that knew to release it. By whether this one went: judged by
            // the sends before it, the Note Off that found the cable out was the one that was lost.
            // Refused, so the hold stays, for when the device is back.
            if (!port->send(std::span<const unsigned char>(bytes.data(), length)) &&
                letsGo(message)) {
                refused = true;
            }
            continue;
        }
        if (midiQueue_.size() >= roomFor(message)) {
            ++dropped_;
            refused = true;
            continue;
        }
        midiQueue_.push_back(HeldMidi{message.moment, i, bytes, length, trigger::isPress(message),
                                      message.beat, message.pressMoment});
    }
    if (sent) {
        ++delivered_;
    } else {
        // No MIDI target on this rig, or none the rule is routed to. Counted rather than
        // silent: a rule firing into nothing looks exactly like a rule that never fires.
        ++undeliverable_;
    }
    return !refused;
}

} // namespace takt4::output
