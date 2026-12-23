#include "core/output/osc_publisher.hpp"

#include "core/output/osc_message.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <exception>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace takt4::output {

namespace {

/// How many delayed datagrams may be waiting at once, across every target.
///
/// A second of delay at the fastest thing anyone sends — takt4's namespace is a handful per
/// beat, and a rule on 32nd notes at 215 BPM is 115 a second — is well under this. Past it
/// something upstream is wrong, and dropping the newest with a count is better than growing
/// a queue on the thread that has a MIDI clock to keep.
constexpr std::size_t kMaxPending = 512;

/// Below this a tempo or a confidence has not really moved, and resending it would only
/// add traffic. A hundredth of a BPM is finer than anything downstream can act on.
constexpr double kBpmEpsilon = 0.005;
constexpr double kConfidenceEpsilon = 0.005;

} // namespace

bool isValidOscPrefix(std::string_view prefix) {
    if (prefix.empty() || prefix.front() != '/' || prefix.back() == '/') {
        return false;
    }
    // The longest address built from it, which is the one most likely to be refused — and
    // every other one differs only in its last word.
    return OscMessage(std::string(prefix) + "/beat/timing").valid();
}

OscPublisher::OscPublisher(std::string prefix) : prefix_(std::move(prefix)) {
    if (prefix_.empty() || prefix_.front() != '/' || prefix_.back() == '/') {
        throw std::invalid_argument("OscPublisher: the prefix must start with '/' and not end "
                                    "with one, as in \"/takt4\"");
    }
    bpmAddress_ = prefix_ + "/bpm";
    beatAddress_ = prefix_ + "/beat";
    barAddress_ = prefix_ + "/beat/bar";
    downbeatAddress_ = prefix_ + "/downbeat";
    confidenceAddress_ = prefix_ + "/confidence";
    contrastAddress_ = prefix_ + "/contrast";
    lockedAddress_ = prefix_ + "/locked";
    meterAddress_ = prefix_ + "/meter";
    resyncAddress_ = prefix_ + "/resync";
    timingAddress_ = prefix_ + "/beat/timing";
    barNumberAddress_ = prefix_ + "/bar";
    phraseAddress_ = prefix_ + "/phrase";
    phraseBarsAddress_ = prefix_ + "/phrase_len";
    intensityAddress_ = prefix_ + "/intensity";
    // Every address is built from the prefix, so one bad prefix is caught here rather
    // than silently dropping messages later. The longest is the one most likely refused.
    if (!OscMessage(timingAddress_).valid()) {
        throw std::invalid_argument("OscPublisher: \"" + prefix_ +
                                    "\" does not make a legal OSC address");
    }
}

void OscPublisher::addTarget(std::string_view host, std::uint16_t port, std::size_t bit,
                             double delaySeconds) {
    // Past the mask's width a target cannot be named individually, so it has no bit at all: it
    // receives what goes everywhere, which is the default, and nothing routed — see `reaches`.
    // It used to be given every bit, so a rule routed to any output reached it too.
    const std::uint64_t selector = bit < kMaxRoutableTargets ? (std::uint64_t{1} << bit) : 0;
    const double delay =
        std::clamp(delaySeconds, kMinOutputDelaySeconds, kMaxOutputDelaySeconds);
    targets_.push_back(Target{std::make_unique<OscSender>(host, port), selector, delay, bit, {}});
}

std::vector<std::pair<std::size_t, std::string>>
OscPublisher::setTargets(const std::vector<TargetSpec>& specs) {
    std::vector<std::pair<std::size_t, std::string>> failures;
    std::vector<Target> next;
    next.reserve(specs.size());
    // Where each old target went: its index in `next`, or nowhere.
    constexpr std::size_t kGone = static_cast<std::size_t>(-1);
    std::vector<std::size_t> moved(targets_.size(), kGone);
    bool added = false;
    for (const TargetSpec& spec : specs) {
        std::size_t was = kGone;
        for (std::size_t i = 0; i < targets_.size() && !spec.id.empty(); ++i) {
            if (moved[i] == kGone && targets_[i].id == spec.id) {
                was = i;
                break;
            }
        }
        Target target;
        // Past the 64th, no bit of its own: it is reached by what goes everywhere and nothing
        // else (`reaches`). It had every bit, so every rule routed anywhere reached it.
        target.bit = spec.bit < kMaxRoutableTargets ? (std::uint64_t{1} << spec.bit) : 0;
        target.output = spec.bit;
        target.id = spec.id;
        target.delaySeconds =
            std::clamp(spec.delaySeconds, kMinOutputDelaySeconds, kMaxOutputDelaySeconds);
        target.sendsNamespace = spec.sendsNamespace;
        // A target that has just started taking the namespace has never been told the state
        // either, any more than a new one.
        if (was != kGone && spec.sendsNamespace && !targets_[was].sendsNamespace) {
            added = true;
        }
        if (was != kGone && targets_[was].sender->host() == spec.host &&
            targets_[was].sender->port() == spec.port) {
            target.sender = std::move(targets_[was].sender);
        } else {
            try {
                target.sender = std::make_unique<OscSender>(spec.host, spec.port);
            } catch (const std::exception& e) {
                failures.emplace_back(spec.bit, e.what());
                continue;
            }
            added = true;
        }
        if (was != kGone) {
            moved[was] = next.size();
        }
        next.push_back(std::move(target));
    }
    // What is queued follows its target to where it went; what was queued for a target that
    // is gone goes nowhere, which is what deleting or switching one off asks for — and the
    // namespace's own messages go nowhere once their target has stopped taking it, or a receiver
    // told to hear only its rules would still hear the last second of beats.
    std::size_t kept = 0;
    for (std::size_t i = 0; i < pending_.size(); ++i) {
        Pending& item = pending_[i];
        if (item.target >= moved.size() || moved[item.target] == kGone ||
            (item.own && !next[moved[item.target]].sendsNamespace)) {
            // Asked for, and not a queue too full to take it: counted apart from `dropped_`,
            // which the window reads as "too many were waiting".
            ++discarded_;
            continue;
        }
        item.target = moved[item.target];
        if (kept != i) {
            pending_[kept] = std::move(item);
        }
        ++kept;
    }
    pending_.resize(kept);
    targets_ = std::move(next);
    if (added) {
        // A target that is new has never been told the state, and only a change is sent
        // between beats — see `clearTargets`. The others are told it again, which is harmless.
        forgetSentState();
    }
    return failures;
}

void OscPublisher::setDelay(std::size_t bit, double delaySeconds) noexcept {
    for (Target& target : targets_) {
        if (target.output == bit) {
            target.delaySeconds =
                std::clamp(delaySeconds, kMinOutputDelaySeconds, kMaxOutputDelaySeconds);
        }
    }
}

void OscPublisher::refresh() noexcept {
    for (Target& target : targets_) {
        target.sender->refresh();
    }
}

void OscPublisher::flushAll() {
    for (Pending& item : pending_) {
        sendItem(item);
    }
    pending_.clear();
}

void OscPublisher::flushRules() {
    for (Pending& item : pending_) {
        if (!item.own) {
            sendItem(item);
        }
    }
    std::erase_if(pending_, [](const Pending& item) { return !item.own; });
}

void OscPublisher::dropOwn() noexcept {
    if (std::erase_if(pending_, [](const Pending& item) { return item.own; }) == 0) {
        return;
    }
    // What was dropped was the newest of what the receivers have been told, so nothing remembered
    // as said may be taken as heard. The lock above all: a `/locked 0` still waiting out a delay
    // went with the rest, and was never said again.
    const bool told = lastLocked_ >= 0;
    forgetSentState();
    lastLocked_ = told ? 1 : -1; // said to be off again by the next `publishState`
}

void OscPublisher::dropPresses() noexcept {
    std::erase_if(pending_, [](const Pending& item) { return item.press; });
}

void OscPublisher::flushTo(std::uint64_t outputs) {
    std::size_t kept = 0;
    for (std::size_t i = 0; i < pending_.size(); ++i) {
        Pending& item = pending_[i];
        const bool going = item.target < targets_.size() &&
                           targets_[item.target].output < kMaxRoutableTargets &&
                           (outputs & (std::uint64_t{1} << targets_[item.target].output)) != 0;
        if (!going) {
            if (kept != i) {
                pending_[kept] = std::move(item);
            }
            ++kept;
            continue;
        }
        sendItem(item);
    }
    pending_.resize(kept);
}

double OscPublisher::dueOf(const Pending& item) const noexcept {
    const double delay = item.target < targets_.size() ? targets_[item.target].delaySeconds : 0.0;
    return item.moment + offsetSeconds_ + delay;
}

void OscPublisher::sendHeld(std::size_t index, double until) {
    std::erase_if(pending_, [&](Pending& item) {
        if (item.target != index || dueOf(item) > until) {
            return false;
        }
        if (item.timing) {
            item.packet = timingPacket(item.moment, *item.timing);
        }
        if (targets_[item.target].sender->send(item.packet)) {
            ++sent_;
        } else {
            ++failed_;
        }
        return true;
    });
}

void OscPublisher::flushDue() {
    if (pending_.empty()) {
        return;
    }
    // Per target, the last datagram held for it that is due now: anything held before it for
    // the same target, due within `kReleaseFirstSeconds` after it, goes with it and ahead of it.
    constexpr std::size_t kNone = static_cast<std::size_t>(-1);
    std::vector<std::size_t>& lastDue = lastDue_;
    lastDue.assign(targets_.size(), kNone);
    for (std::size_t i = 0; i < pending_.size(); ++i) {
        if (pending_[i].target < targets_.size() && dueOf(pending_[i]) <= now_) {
            lastDue[pending_[i].target] = i;
        }
    }
    // Everything due, in the order it was queued. Partitioned rather than scanned-and-erased
    // per item: one round can retire a whole beat's worth, and erasing from the front of a
    // vector once per message is the one way to make a queue this short expensive.
    std::size_t kept = 0;
    for (std::size_t i = 0; i < pending_.size(); ++i) {
        Pending& item = pending_[i];
        const double due = dueOf(item);
        const bool ahead = item.target < targets_.size() && lastDue[item.target] != kNone &&
                           i < lastDue[item.target] && due <= now_ + kReleaseFirstSeconds;
        if (due > now_ && !ahead) {
            if (kept != i) {
                pending_[kept] = std::move(item);
            }
            ++kept;
            continue;
        }
        // A target list replaced under a queued message leaves nothing to send it to. It is
        // dropped rather than sent somewhere else: the index it was queued against named a
        // socket that is gone, and guessing at a replacement would send a winch's cue to a
        // lighting desk.
        sendItem(item);
    }
    pending_.resize(kept);
}

void OscPublisher::clearTargets() noexcept {
    targets_.clear();
    // Whatever was waiting was waiting for a socket that no longer exists. See flushDue.
    pending_.clear();
    // Back to exactly what a freshly built publisher holds, so a target added after this
    // is told the same things a target present from the start would have been.
    forgetSentState();
}

void OscPublisher::forgetSentState() noexcept {
    lastBpm_ = -1.0;
    lastConfidence_ = -1.0;
    lastContrast_ = -1.0;
    lastLocked_ = -1;
    lastMeter_ = 0;
    lastPhraseBars_ = 0;
    lastIntensity_ = -1;
}

void OscPublisher::setPhraseBars(std::uint32_t bars) noexcept {
    phraseBars_ = std::clamp<std::uint32_t>(bars, 1, kMaxPhraseBars);
}

void OscPublisher::sendAddress(std::string_view address) {
    sendAddressTo(kAllOutputs, address);
}

void OscPublisher::sendAddress(std::string_view address, std::int32_t value) {
    sendAddressTo(kAllOutputs, address, value);
}

void OscPublisher::sendAddress(std::string_view address, float value) {
    sendAddressTo(kAllOutputs, address, value);
}

void OscPublisher::sendAddress(std::string_view address, std::string_view value) {
    sendAddressTo(kAllOutputs, address, value);
}

bool OscPublisher::sendAddressTo(std::uint64_t outputs, std::string_view address,
                                 std::optional<double> moment, Gesture gesture, OwedOnBeat owed) {
    OscMessage message(address);
    return sendPacket(message, outputs, moment.value_or(now_), false, gesture == Gesture::Press,
                      owed);
}

bool OscPublisher::sendAddressTo(std::uint64_t outputs, std::string_view address,
                                 std::int32_t value, std::optional<double> moment, Gesture gesture,
                                 OwedOnBeat owed) {
    return sendInt(address, value, outputs, moment.value_or(now_), false, gesture == Gesture::Press,
                   owed);
}

bool OscPublisher::sendAddressTo(std::uint64_t outputs, std::string_view address, float value,
                                 std::optional<double> moment, Gesture gesture, OwedOnBeat owed) {
    return sendFloat(address, value, outputs, moment.value_or(now_), false,
                     gesture == Gesture::Press, owed);
}

bool OscPublisher::sendAddressTo(std::uint64_t outputs, std::string_view address,
                                 std::string_view value, std::optional<double> moment,
                                 Gesture gesture, OwedOnBeat owed) {
    OscMessage message(address);
    message.addString(value);
    return sendPacket(message, outputs, moment.value_or(now_), false, gesture == Gesture::Press,
                      owed);
}

void OscPublisher::bringForward(std::uint64_t beat, double moment) noexcept {
    for (Pending& item : pending_) {
        if (item.owed.beat != 0 && item.owed.beat <= beat && item.moment > moment) {
            item.moment = std::max(item.owed.pressMoment, moment);
        }
    }
}

namespace {

/// Whether a message for `outputs` goes to a target holding `bit`: everything that goes
/// everywhere does, and otherwise what is routed to its bit. A target past the 64th has none.
bool reaches(std::uint64_t bit, std::uint64_t outputs) noexcept {
    return outputs == kAllOutputs || (bit & outputs) != 0;
}

} // namespace

bool OscPublisher::anyTargetIn(std::uint64_t outputs) const noexcept {
    for (const Target& target : targets_) {
        if (reaches(target.bit, outputs)) {
            return true;
        }
    }
    return false;
}

bool OscPublisher::sendPacket(OscMessage& message, std::uint64_t outputs, double moment, bool own,
                              bool press, OwedOnBeat owed) {
    const auto packet = message.packet();
    // **A message that cannot be encoded goes nowhere**, and says so: it was an empty datagram
    // sent to every target and counted as sent by the rule that made it.
    if (packet.empty()) {
        ++failed_;
        return false;
    }
    for (std::size_t i = 0; i < targets_.size(); ++i) {
        const Target& target = targets_[i];
        if (!reaches(target.bit, outputs)) {
            continue; // routed away from this one
        }
        if (own && !target.sendsNamespace) {
            continue; // this one takes only the rules aimed at it
        }
        // The moment the message is about, moved by the rig's offset and then by this target's
        // own. Already gone is sent now: earlier than now is not a time anything can be sent at,
        // and a message about a beat that was only heard after its moment is as early as it can
        // be the moment it is sent.
        const double due = moment + offsetSeconds_ + target.delaySeconds;
        if (due <= now_) {
            // Whatever was held for it to go a hair after this goes first: see
            // `kReleaseFirstSeconds`.
            sendHeld(i, now_ + kReleaseFirstSeconds);
            if (target.sender->send(packet)) {
                ++sent_;
            } else {
                ++failed_;
            }
            continue;
        }
        // Held for this target and this target only. The others on the same message have
        // already gone, which is the point: one beat, several destinations, each hearing it
        // when the thing on the end of it needs to.
        if (pending_.size() >= kMaxPending) {
            ++dropped_;
            continue;
        }
        pending_.push_back(Pending{moment, i, std::vector<std::byte>(packet.begin(), packet.end()),
                                   own, std::nullopt, press, owed});
    }
    return true;
}

bool OscPublisher::sendInt(std::string_view address, std::int32_t value, std::uint64_t outputs,
                           double moment, bool own, bool press, OwedOnBeat owed) {
    OscMessage message(address);
    message.addInt(value);
    return sendPacket(message, outputs, moment, own, press, owed);
}

bool OscPublisher::sendFloat(std::string_view address, float value, std::uint64_t outputs,
                             double moment, bool own, bool press, OwedOnBeat owed) {
    OscMessage message(address);
    message.addFloat(value);
    return sendPacket(message, outputs, moment, own, press, owed);
}

void OscPublisher::sendChangedState(double bpm, double confidence, double contrast, bool locked,
                                    std::uint32_t meter, bool force, double moment) {
    if (force || std::abs(bpm - lastBpm_) > kBpmEpsilon) {
        sendFloat(bpmAddress_, static_cast<float>(bpm), kAllOutputs, moment, true);
        lastBpm_ = bpm;
    }
    if (force || std::abs(confidence - lastConfidence_) > kConfidenceEpsilon) {
        sendFloat(confidenceAddress_, static_cast<float>(confidence), kAllOutputs, moment, true);
        lastConfidence_ = confidence;
    }
    if (force || std::abs(contrast - lastContrast_) > kConfidenceEpsilon) {
        sendFloat(contrastAddress_, static_cast<float>(contrast), kAllOutputs, moment, true);
        lastContrast_ = contrast;
    }
    const int lockedNow = locked ? 1 : 0;
    // `/resync`, on the one moment it means: the tracker has found the beat again after
    // having said it had lost it. It used to be documented and never sent. Not on a first
    // state that is already locked — nothing was lost — and not when a target is added, which
    // starts this memory again at "never said".
    const bool refound = lockedNow == 1 && lastLocked_ == 0;
    if (force || lockedNow != lastLocked_) {
        sendInt(lockedAddress_, lockedNow, kAllOutputs, moment, true);
        lastLocked_ = lockedNow;
    }
    if (refound) {
        sendInt(resyncAddress_, 1, kAllOutputs, moment, true);
    }
    if (force || meter != lastMeter_) {
        sendInt(meterAddress_, static_cast<std::int32_t>(meter), kAllOutputs, moment, true);
        lastMeter_ = meter;
    }
    if (force || phraseBars_ != lastPhraseBars_) {
        sendInt(phraseBarsAddress_, static_cast<std::int32_t>(phraseBars_), kAllOutputs, moment,
                true);
        lastPhraseBars_ = phraseBars_;
    }
    if (intensity_) {
        const int level = static_cast<int>(*intensity_);
        if (force || level != lastIntensity_) {
            sendInt(intensityAddress_, level, kAllOutputs, moment, true);
            lastIntensity_ = level;
        }
    }
}

void OscPublisher::publishBeat(const tracking::BeatEvent& event, std::optional<double> moment,
                               std::uint64_t count, std::uint64_t bar) {
    const double at = moment.value_or(now_);
    // State first: a consumer that reads the beat and then looks at the tempo should see
    // the tempo of the beat it just got, not the one before it. Both at the beat's own moment,
    // so a target delayed or brought forward keeps them in that order.
    sendChangedState(event.bpm, event.confidence, event.contrast, event.locked, event.beatsPerBar,
                     true, at);
    // And which bar a downbeat starts before the downbeat: a receiver numbering bars from the
    // beat would otherwise number this one by the bar before.
    if (event.downbeat) {
        sendBarNumber(bar, at);
    }
    sendInt(beatAddress_, 1, kAllOutputs, at, true);
    if (event.beatInBar > 0) {
        sendInt(barAddress_, static_cast<std::int32_t>(event.beatInBar), kAllOutputs, at, true);
    }
    if (event.downbeat) {
        sendInt(downbeatAddress_, 1, kAllOutputs, at, true);
    }
    // The next beat comes at the rate the beats go out at (`BeatEvent::gridBpm`), not the number
    // on screen: under ×2 that said the next beat came in half the time it did, and a show
    // controller scheduling from it fired between the beats.
    const double rate = event.gridBpm > 0.0 ? event.gridBpm : event.bpm;
    if (rate > 0.0 && std::isfinite(rate)) {
        sendTiming(
            at, BeatTiming{60.0 / rate,
                           static_cast<std::int32_t>(std::min<std::uint64_t>(count, 0x7FFFFFFF))});
    }
}

void OscPublisher::publishBar(std::uint64_t bar) {
    sendBarNumber(bar, now_);
    sendInt(downbeatAddress_, 1, kAllOutputs, now_, true);
}

void OscPublisher::sendBarNumber(std::uint64_t bar, double at) {
    if (bar == 0) {
        return;
    }
    const std::uint64_t phrase = (bar - 1) % phraseBars_ + 1;
    sendInt(barNumberAddress_, static_cast<std::int32_t>(std::min<std::uint64_t>(bar, 0x7FFFFFFF)),
            kAllOutputs, at, true);
    sendInt(phraseAddress_, static_cast<std::int32_t>(std::min<std::uint64_t>(phrase, 0x7FFFFFFF)),
            kAllOutputs, at, true);
}

void OscPublisher::sendNow(std::span<const std::byte> packet) {
    if (packet.empty()) {
        return;
    }
    for (Target& target : targets_) {
        if (!target.sendsNamespace) {
            continue;
        }
        if (target.sender->send(packet)) {
            ++sent_;
        } else {
            ++failed_;
        }
    }
}

std::vector<std::byte> OscPublisher::timingPacket(double moment, const BeatTiming& timing) const {
    // The beat as the operator means it to land: its moment and the rig's latency.
    const double beat = moment + offsetSeconds_;
    OscMessage message(timingAddress_);
    message.addFloat(static_cast<float>((now_ - beat) * 1000.0));
    message.addFloat(static_cast<float>((beat + timing.period - now_) * 1000.0));
    message.addInt(timing.count);
    const std::span<const std::byte> bytes = message.packet();
    return {bytes.begin(), bytes.end()};
}

void OscPublisher::sendTiming(double moment, const BeatTiming& timing) {
    for (std::size_t i = 0; i < targets_.size(); ++i) {
        const Target& target = targets_[i];
        if (!target.sendsNamespace) {
            continue;
        }
        if (moment + offsetSeconds_ + target.delaySeconds <= now_) {
            sendHeld(i, now_ + kReleaseFirstSeconds);
            if (target.sender->send(timingPacket(moment, timing))) {
                ++sent_;
            } else {
                ++failed_;
            }
            continue;
        }
        if (pending_.size() >= kMaxPending) {
            ++dropped_;
            continue;
        }
        pending_.push_back(Pending{moment, i, {}, true, timing, false, {}});
    }
}

void OscPublisher::sendItem(Pending& item) {
    if (item.target >= targets_.size()) {
        ++failed_;
        return;
    }
    if (item.timing) {
        item.packet = timingPacket(item.moment, *item.timing);
    }
    if (targets_[item.target].sender->send(item.packet)) {
        ++sent_;
    } else {
        ++failed_;
    }
}

void OscPublisher::publishState(const tracking::TempoState& state, bool running) {
    if (!running || !state.locked) {
        // Said once, and only after a lock was: a run that never locked never said it had one.
        if (lastLocked_ == 1) {
            // **About no earlier a moment than anything of the namespace's still waiting**: a beat
            // fired ahead on a prediction is held for its moment with its forced `/locked 1`, and a
            // `/locked 0` about now overtook it — the receiver left reading "locked" until the
            // next beat heard. Each target keeps the two in that order this way.
            double at = now_;
            for (const Pending& item : pending_) {
                if (item.own) {
                    at = std::max(at, item.moment);
                }
            }
            sendInt(lockedAddress_, 0, kAllOutputs, at, true);
            lastLocked_ = 0;
        }
        return;
    }
    sendChangedState(state.bpm, state.confidence, state.contrast, state.locked, state.beatsPerBar,
                     false, now_);
}

void OscPublisher::publishResync() {
    sendInt(resyncAddress_, 1, kAllOutputs, now_, true);
}

} // namespace takt4::output
