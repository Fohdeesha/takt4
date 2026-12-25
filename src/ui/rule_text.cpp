#include "ui/rule_text.hpp"

#include "core/dmx/dmx_engine.hpp"
#include "core/dmx/effect.hpp"
#include "core/dmx/fixture.hpp"
#include "core/dmx/liberation.hpp"
#include "core/features/intensity.hpp"
#include "core/io/chars.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <limits>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace takt4::ui::rule_text {

std::string_view trim(std::string_view text) noexcept {
    while (!text.empty() && (std::isspace(static_cast<unsigned char>(text.front())) != 0)) {
        text.remove_prefix(1);
    }
    while (!text.empty() && (std::isspace(static_cast<unsigned char>(text.back())) != 0)) {
        text.remove_suffix(1);
    }
    return text;
}

std::vector<std::string_view> split(std::string_view text, std::string_view separators) {
    std::vector<std::string_view> parts;
    std::size_t at = 0;
    while (at <= text.size()) {
        const std::size_t next = text.find_first_of(separators, at);
        const std::string_view part = trim(
            text.substr(at, next == std::string_view::npos ? std::string_view::npos : next - at));
        if (!part.empty()) {
            parts.push_back(part);
        }
        if (next == std::string_view::npos) {
            break;
        }
        at = next + 1;
    }
    return parts;
}

std::optional<double> readNumber(std::string_view text) noexcept {
    double value = 0.0;
    const char* const begin = text.data();
    const char* const end = begin + text.size();
    const std::from_chars_result result = io::fromChars(begin, end, value);
    if (result.ec != std::errc{} || result.ptr != end || !std::isfinite(value)) {
        return std::nullopt;
    }
    return value;
}

std::optional<std::pair<double, double>> readRange(std::string_view text) noexcept {
    text = trim(text);
    const char* at = text.data();
    const char* const end = at + text.size();
    // A number where it begins, its sign its own: `from_chars` takes a leading minus.
    const auto number = [&at, end]() -> std::optional<double> {
        double value = 0.0;
        const std::from_chars_result read = io::fromChars(at, end, value);
        if (read.ec != std::errc{} || !std::isfinite(value)) {
            return std::nullopt;
        }
        at = read.ptr;
        return value;
    };
    const auto spaces = [&at, end] {
        while (at < end && std::isspace(static_cast<unsigned char>(*at)) != 0) {
            ++at;
        }
    };
    const std::optional<double> low = number();
    if (!low) {
        return std::nullopt;
    }
    // Between them: space, a dash, an en dash or "to" — one of them, with spaces about it.
    const char* const after = at;
    spaces();
    const std::string_view rest(at, static_cast<std::size_t>(end - at));
    if (rest.starts_with("\xE2\x80\x93")) { // –
        at += 3;
    } else if (rest.starts_with("-")) {
        at += 1;
    } else if (rest.size() >= 2 && (rest[0] == 't' || rest[0] == 'T') &&
               (rest[1] == 'o' || rest[1] == 'O')) {
        at += 2;
    } else if (at == after) {
        return std::nullopt; // two numbers run together
    }
    spaces();
    const std::optional<double> high = number();
    if (!high || at != end) {
        return std::nullopt;
    }
    return std::pair{*low, *high};
}

std::int32_t clampedInt(double value) noexcept {
    return static_cast<std::int32_t>(std::clamp(value, -2147483648.0, 2147483647.0));
}

std::optional<int> typedNumber(std::string_view text) noexcept {
    const std::optional<double> number = readNumber(trim(text));
    if (!number || !std::isfinite(*number)) {
        return std::nullopt;
    }
    return static_cast<int>(std::clamp(std::round(*number), -1.0e9, 1.0e9));
}

trigger::Value parseValue(std::string_view text) {
    const std::string_view trimmed = trim(text);
    if (trimmed.empty()) {
        return trigger::Value{};
    }
    if (trimmed == "true") {
        return trigger::Value::ofBool(true);
    }
    if (trimmed == "false") {
        return trigger::Value::ofBool(false);
    }
    if (const std::optional<double> number = readNumber(trimmed)) {
        // A whole number typed without a point is an int, because a clip index has to come
        // back as one. `3.0` is a float, which is what writing the point asked for.
        if (trimmed.find('.') == std::string_view::npos &&
            trimmed.find('e') == std::string_view::npos && *number >= -2147483648.0 &&
            *number <= 2147483647.0) {
            return trigger::Value::ofInt(static_cast<std::int32_t>(*number));
        }
        // Clamped to what a float holds, which converting past is undefined behaviour.
        const double most = static_cast<double>(std::numeric_limits<float>::max());
        return trigger::Value::ofFloat(static_cast<float>(std::clamp(*number, -most, most)));
    }
    return trigger::Value::ofText(trimmed);
}

std::string spellValues(const std::vector<trigger::Value>& values) {
    std::string text;
    for (const trigger::Value& value : values) {
        if (!text.empty()) {
            text += ", ";
        }
        value.appendTo(text);
    }
    return text;
}

std::string spellValue(const trigger::Value& value) {
    std::string text;
    value.appendTo(text);
    return text;
}

std::string spellClip(const trigger::Value& value) {
    if (value.kind() != trigger::Value::Kind::Int) {
        return spellValue(value); // not a clip at all: shown as what it is, never invented
    }
    return dmx::liberation::formatIndex(value.asInt());
}

std::string spellClips(const std::vector<trigger::Value>& values) {
    std::string text;
    for (const trigger::Value& value : values) {
        text += text.empty() ? "" : ", ";
        text += spellClip(value);
    }
    return text;
}

std::string spellClipWeights(const std::vector<trigger::WeightedChoice>& choices) {
    std::string text;
    for (const trigger::WeightedChoice& choice : choices) {
        text += text.empty() ? "" : ", ";
        text += spellClip(choice.value) + ":" + spellNumber(choice.weight);
    }
    return text;
}

std::optional<trigger::Value> parseClipValue(std::string_view text) {
    const std::optional<dmx::liberation::Clip> clip = dmx::liberation::parseClip(text);
    if (!clip) {
        return std::nullopt;
    }
    return trigger::Value::ofInt(dmx::liberation::indexOf(*clip));
}

std::string spellNumber(double value) {
    if (value == std::floor(value) && std::abs(value) < 1e15) {
        return std::to_string(static_cast<long long>(value));
    }
    std::string text = std::to_string(value);
    while (text.size() > 1 && text.back() == '0') {
        text.pop_back();
    }
    if (!text.empty() && text.back() == '.') {
        text.pop_back();
    }
    return text;
}

std::string spellWeights(const std::vector<trigger::WeightedChoice>& choices) {
    std::string text;
    for (const trigger::WeightedChoice& choice : choices) {
        if (!text.empty()) {
            text += ", ";
        }
        choice.value.appendTo(text);
        text += ":" + spellNumber(choice.weight);
    }
    return text;
}

std::uint32_t steppedEvery(const Rule::Config& rule, double rate) {
    // `Rule::effectiveEvery`, for a rule only this side holds.
    trigger::Rule live(rule);
    live.setRate(rate);
    return live.effectiveEvery();
}

std::string describeRate(const Rule::Config& rule, double rate) {
    if (!trigger::takesEvery(rule.trigger)) {
        return {};
    }
    const std::uint32_t now = steppedEvery(rule, rate);
    if (now == std::max<std::uint32_t>(1, rule.every)) {
        return {}; // a ÷2 on every one is every one
    }
    if (rule.trigger == trigger::Trigger::Euclid) {
        return "now " + std::to_string(rule.pulses) + " in " + std::to_string(now);
    }
    const char* const one = rule.trigger == trigger::Trigger::Bar ? "bar" : "beat";
    return now == 1 ? std::string("now every ") + one
                    : "now every " + std::to_string(now) + " " + one + "s";
}

std::string join(const std::vector<std::string>& names) {
    std::string text;
    for (const std::string& name : names) {
        if (!text.empty()) {
            text += ", ";
        }
        text += name;
    }
    return text;
}

bool targetTakes(trigger::Message::Kind kind, const output::OutputTarget& target) noexcept {
    if (trigger::isDmx(kind)) {
        return false; // the patch routes these; the editor hides the list entirely
    }
    return trigger::isMidi(kind) ? target.kind == output::OutputTarget::Kind::Midi
                                 : target.kind == output::OutputTarget::Kind::Osc;
}

bool lightingGoesOut(const std::vector<output::OutputTarget>& outputs) noexcept {
    return std::any_of(outputs.begin(), outputs.end(), [](const output::OutputTarget& target) {
        return target.enabled && target.kind == output::OutputTarget::Kind::ArtNet;
    });
}

std::string reachesNothing(const trigger::Rule::Config& rule,
                           const std::vector<output::OutputTarget>& outputs,
                           const std::vector<dmx::Fixture>& patch) {
    if (!trigger::isDmx(rule.sendKind)) {
        bool anyOn = false;
        for (const output::OutputTarget& target : outputs) {
            if (!target.enabled || !targetTakes(rule.sendKind, target)) {
                continue;
            }
            anyOn = true;
            if (rule.outputs.empty() || std::find(rule.outputs.begin(), rule.outputs.end(),
                                                  target.id) != rule.outputs.end()) {
                return {};
            }
        }
        if (!anyOn) {
            return std::string("no ") + (trigger::isMidi(rule.sendKind) ? "MIDI" : "OSC") +
                   " output is on";
        }
        return "the outputs it sends to are off or gone";
    }
    if (!lightingGoesOut(outputs)) {
        return "no Art-Net output is on";
    }
    if (rule.dmx.fixtures.empty()) {
        return "no fixture is picked";
    }
    const dmx::FixtureSet aimed = dmx::resolveFixtures(patch, rule.dmx.fixtures);
    bool any = false;
    bool in = false;
    for (std::size_t i = 0; i < patch.size() && i < dmx::kMaxRoutableFixtures; ++i) {
        if (!aimed.test(i)) {
            continue;
        }
        any = true;
        if (!patch[i].enabled) {
            continue;
        }
        in = true;
        if (dmx::effectReaches(patch[i], rule.dmx.effect, rule.dmx.heads)) {
            return {};
        }
    }
    return !any                                  ? "its fixtures are not in the patch"
           : !in                                 ? "its fixtures are left out of the show"
           : dmx::takesMovement(rule.dmx.effect) ? "its fixtures cannot move"
                                                 : "its fixtures have no color channel";
}

std::string describeRouting(trigger::Message::Kind kind, const std::vector<std::string>& ids,
                            const std::vector<output::OutputTarget>& targets) {
    // Only what this kind can reach — the same filter the tick list uses, because a line
    // reading "every output: RDM10" over a MIDI rule names a node the rule can never send to.
    std::vector<const output::OutputTarget*> reachable;
    for (const output::OutputTarget& target : targets) {
        if (targetTakes(kind, target)) {
            reachable.push_back(&target);
        }
    }
    if (reachable.empty()) {
        return targets.empty()
                   ? "no outputs yet"
                   : std::string("no ") + (trigger::isMidi(kind) ? "MIDI" : "OSC") + " output yet";
    }
    std::string off;
    const auto noteOff = [&off](const output::OutputTarget& target) {
        off += off.empty() ? "" : ", ";
        off += target.name;
    };
    const auto switchedOff = [&off] {
        return off + (off.find(',') == std::string::npos ? " is" : " are") + " switched off";
    };
    if (ids.empty()) {
        std::string all;
        for (const output::OutputTarget* target : reachable) {
            if (!target->enabled) {
                noteOff(*target);
                continue;
            }
            all += all.empty() ? "" : ", ";
            all += target->name;
        }
        if (all.empty()) {
            return "every output: " + switchedOff();
        }
        return "every output: " + all + (off.empty() ? "" : "; " + switchedOff());
    }
    // Two ways a routed output can reach nothing, and they are different mistakes. One that
    // has been deleted is gone and can only be un-ticked. One this rig *has* on the wrong kind
    // of target — a MIDI rule still routed to an OSC feed after the send kind was changed — is
    // a routing the operator has to undo, and saying "gone" over an output plainly there would
    // read as a bug in takt4.
    std::size_t gone = 0;
    std::string wrongKind;
    std::size_t reached = 0;
    for (const std::string& id : ids) {
        const output::OutputTarget* const target = output::findTarget(targets, id);
        if (target != nullptr && targetTakes(kind, *target) && !target->enabled) {
            noteOff(*target);
        } else if (target != nullptr && targetTakes(kind, *target)) {
            ++reached;
        } else if (target != nullptr) {
            wrongKind += wrongKind.empty() ? "" : ", ";
            wrongKind += target->name;
        } else {
            ++gone;
        }
    }
    std::string trouble;
    if (gone > 0) {
        trouble = gone == 1 ? "1 output it was routed to is gone"
                            : std::to_string(gone) + " outputs it was routed to are gone";
    }
    if (!wrongKind.empty()) {
        trouble += trouble.empty() ? "" : "; ";
        trouble += wrongKind +
                   (wrongKind.find(',') == std::string::npos ? " is not " : " are not ") +
                   (trigger::isMidi(kind) ? "MIDI" : "OSC");
    }
    if (!off.empty()) {
        trouble += trouble.empty() ? "" : "; ";
        trouble += switchedOff();
    }
    if (trouble.empty()) {
        return "reaches " + std::to_string(reached) + (reached == 1 ? " output" : " outputs");
    }
    return reached == 0 ? trouble
                        : "reaches " + std::to_string(reached) +
                              (reached == 1 ? " output; " : " outputs; ") + trouble;
}

std::string releaseLabelOf(trigger::Message::Kind sent) {
    switch (sent) {
    case trigger::Message::Kind::MidiNote:
    case trigger::Message::Kind::MidiNoteOff:
        return "release (same note)";
    case trigger::Message::Kind::MidiCc:
        return "release (same cc)";
    case trigger::Message::Kind::MidiProgramChange:
        return "release (same program)";
    case trigger::Message::Kind::MidiPitchBend:
        return "release (centre)";
    case trigger::Message::Kind::Dmx:
        return "release (same fixtures)";
    case trigger::Message::Kind::Osc:
        break;
    }
    return "release (same address)";
}

std::string describeDmxRelease(const trigger::DmxSend& send) {
    if (dmx::takesClip(send.effect)) {
        return "the clip taken off and the zone disarmed, same lasers";
    }
    if (dmx::takesMovement(send.effect)) {
        return "nothing — a move has no release, so this row sends nothing";
    }
    if (dmx::takesColor(send.effect)) {
        return "the same color at this level, same fixtures";
    }
    return std::string(dmx::labelOf(send.role)) + " to this level, same fixtures";
}

std::string describeFollowUp(const trigger::FollowUp& entry, const Rule::Config& rule) {
    if (entry.kind) {
        if (!trigger::followUpFits(*entry.kind, rule.sendKind)) {
            return "not sent — " + std::string(trigger::labelOf(*entry.kind)) + " cannot follow " +
                   std::string(trigger::labelOf(rule.sendKind));
        }
        const bool releasesTheSameThing = (rule.sendKind == trigger::Message::Kind::MidiNote &&
                                           *entry.kind == trigger::Message::Kind::MidiNoteOff) ||
                                          *entry.kind == rule.sendKind;
        // Only worth saying where the number moves. A fixed note followed by a fixed note off
        // is two spellings of the same thing and neither is wrong.
        if (releasesTheSameThing && trigger::sendsNumber(*entry.kind) &&
            rule.number.kind != trigger::GeneratorKind::Fixed) {
            return "fixed " + std::string(numberLabelOf(*entry.kind)) + " " +
                   std::to_string(entry.number) + " — the trigger sends a different one each " +
                   "time. Pick \"release\" to follow it.";
        }
        return {};
    }
    switch (rule.sendKind) {
    case trigger::Message::Kind::MidiNote:
        return "note off, same note, channel " + std::to_string(rule.channel);
    case trigger::Message::Kind::MidiNoteOff:
        return "note off again, same note";
    case trigger::Message::Kind::MidiCc:
        return "the same CC, channel " + std::to_string(rule.channel);
    case trigger::Message::Kind::MidiProgramChange:
        return "the same program — nothing to release";
    case trigger::Message::Kind::MidiPitchBend:
        return "pitch bend, channel " + std::to_string(rule.channel);
    case trigger::Message::Kind::Dmx:
        if (entry.dmx) {
            // An effect of its own, which only a file gives (`FollowUp::dmx`) and this row has
            // no control for: said, so it can be seen, and how to be rid of it.
            return std::string(dmx::labelOf(entry.dmx->effect)) +
                   ", same fixtures, as the file set it; remove the row for a plain release";
        }
        return describeDmxRelease(rule.dmx);
    case trigger::Message::Kind::Osc:
        break;
    }
    return "the same address";
}

std::string spellEuclid(const Rule::Config& rule, double rate) {
    if (!trigger::takesPulses(rule.trigger)) {
        return {};
    }
    const std::uint32_t steps = steppedEvery(rule, rate);
    if (steps > 64) {
        return std::to_string(rule.pulses) + " in " + std::to_string(steps);
    }
    std::string pattern;
    pattern.reserve(steps);
    for (std::uint32_t step = 0; step < steps; ++step) {
        pattern += trigger::euclidHit(step, rule.pulses, steps) ? 'x' : '.';
    }
    return pattern;
}

namespace {

/// Whether a wait of `amount` beats or bars can come to more than takt4 waits at a tempo people
/// play at (`trigger::kMaxFireDelaySeconds`): at 60 BPM, a beat a second.
bool longerThanAWait(trigger::DelayUnit unit, double amount) {
    const double beats = unit == trigger::DelayUnit::Bars    ? amount * 4.0
                         : unit == trigger::DelayUnit::Beats ? amount
                                                             : 0.0;
    return beats > trigger::kMaxFireDelaySeconds;
}

/// "4 bars", "1 beat": a count and its unit, singular where it is one.
std::string counted(double count, const char* one, const char* many) {
    return spellNumber(count) + " " + (count == 1.0 ? one : many);
}

/// Where a rule's routing goes, by the names the rig has now.
std::string routedTo(const Rule::Config& rule, const std::vector<output::OutputTarget>& targets) {
    if (rule.outputs.empty()) {
        return "every output";
    }
    std::vector<std::string> names;
    for (const std::string& id : rule.outputs) {
        const output::OutputTarget* const target = output::findTarget(targets, id);
        names.push_back(target != nullptr ? target->name : std::string("an output that is gone"));
    }
    return join(names);
}

} // namespace

std::string describeWhen(const Rule::Config& rule, double rate) {
    const auto every = static_cast<double>(std::max<std::uint32_t>(1, rule.every));
    std::string text;
    const std::string beat = std::to_string(rule.onBeat);
    switch (rule.trigger) {
    case trigger::Trigger::Beat:
        // Laid on the bar from the beat it names: every 2 from beat 2 is the backbeat.
        text = every == 1 ? "every beat"
                          : "every " + counted(every, "beat", "beats") + " from beat " + beat +
                                " of the bar";
        break;
    case trigger::Trigger::Bar:
        text = every == 1 ? "every bar" : "every " + counted(every, "bar", "bars");
        if (rule.onBeat != 1) {
            text += ", on beat " + beat;
        }
        if (every != 1) {
            text += ", counting from the first";
        }
        break;
    case trigger::Trigger::Downbeat:
        text = "every downbeat";
        break;
    case trigger::Trigger::LockDownbeat:
        text = "once after each lock or DOWNBEAT press, on the next beat 1";
        break;
    case trigger::Trigger::Euclid:
        text = std::to_string(rule.pulses) + " in " + counted(every, "beat", "beats") + " · " +
               spellEuclid(rule);
        break;
    case trigger::Trigger::TempoChange:
        // How far it has to move — it appeared nowhere — and that a lock is the first.
        text = "on the lock, and when the tempo moves more than " +
               spellNumber(std::round(std::abs(rule.tempoChangeTolerance) * 1000.0) / 10.0) +
               " %" + " · " +
               (rule.cooldownSeconds > 0.0
                    ? "at most once every " +
                          spellNumber(std::round(rule.cooldownSeconds * 1000.0)) + " ms"
                    : std::string("no limit"));
        break;
    default:
        // The ones that come in bursts, whose cooldown is what spaces them out — said either way,
        // since "no limit" is as much worth knowing about an onset rule as a limit is.
        text = std::string(trigger::labelOf(rule.trigger)) + " · " +
               (rule.cooldownSeconds > 0.0
                    ? "at most once every " + spellNumber(std::round(rule.cooldownSeconds * 1000.0)) + " ms"
                    : std::string("no limit"));
        break;
    }
    if (const std::string now = describeRate(rule, rate); !now.empty()) {
        text += " · " + now;
        // Every beat, made every 2 by a live rate: which two is the beat of the bar the words
        // above leave out when every is 1 (`Rule::effectiveEvery`, `TriggerEngine::beatSatisfies`).
        if (rule.trigger == trigger::Trigger::Beat && every == 1) {
            text += " from beat " + beat + " of the bar";
        }
        // And what a pattern's fewer or more steps sound like: the same hits, another rhythm.
        if (rule.trigger == trigger::Trigger::Euclid) {
            text += " · " + spellEuclid(rule, rate);
        }
    }
    // And the wait, in the unit it was set in: "sent 0.5 beats later", "sent 120 ms later".
    if (rule.delayOn) {
        text += " · sent " +
                (rule.delayUnit == trigger::DelayUnit::Milliseconds
                     ? spellNumber(std::round(rule.delaySeconds * 1000.0)) + " ms"
                 : rule.delayUnit == trigger::DelayUnit::Bars
                     ? counted(rule.delayBeats, "bar", "bars")
                     : counted(rule.delayBeats, "beat", "beats")) +
                " later" +
                (longerThanAWait(rule.delayUnit, rule.delayBeats) ? ", 5 minutes at most" : "");
    }
    return text;
}

std::string describeOnlyIf(const Rule::Config& rule) {
    if (!rule.conditionsOn) {
        return "off — fires every time A comes round";
    }
    const trigger::Conditions& only = rule.conditions;
    std::vector<std::string> parts;
    if (only.minConfidence > 0.0) {
        parts.push_back("confidence over " + spellNumber(std::round(only.minConfidence * 100.0) / 100.0));
    }
    if (only.probability < 1.0) {
        parts.push_back(spellNumber(std::round(only.probability * 100.0)) + "%");
    }
    if (!only.intensities[0] || !only.intensities[1] || !only.intensities[2]) {
        std::vector<std::string> allowed;
        for (const features::Intensity intensity : features::kIntensities) {
            if (only.allows(intensity)) {
                allowed.emplace_back(features::labelOf(intensity));
            }
        }
        parts.push_back(allowed.empty() ? "no intensity ticked, so never" : join(allowed));
    }
    if (only.minBpm > 0.0 || only.maxBpm < 1000.0) {
        parts.push_back(spellNumber(only.minBpm) + " - " + spellNumber(only.maxBpm) + " BPM");
    }
    if (parts.empty()) {
        return "on — nothing set yet, so it fires every time A comes round";
    }
    std::string text;
    for (const std::string& part : parts) {
        text += text.empty() ? "" : " · ";
        text += part;
    }
    return text;
}

std::string describeSend(const Rule::Config& rule, const std::vector<output::OutputTarget>& targets,
                         const std::vector<dmx::Fixture>& patch) {
    if (rule.sendKind == trigger::Message::Kind::Osc) {
        return "OSC to " + routedTo(rule, targets) + " · " +
               (rule.address.empty() ? std::string("no address yet") : rule.address);
    }
    if (rule.sendKind == trigger::Message::Kind::Dmx) {
        std::vector<std::string> names;
        for (const std::string& key : rule.dmx.fixtures) {
            const dmx::Fixture* const fixture = dmx::findFixture(patch, key);
            names.push_back(fixture != nullptr ? fixture->name
                            : key.rfind("f-", 0) == 0 ? std::string("a fixture that is gone")
                                                      : key);
        }
        // And which heads, where it names some: "position on spot 1 · head 2".
        const std::string head =
            dmx::takesMovement(rule.dmx.effect) && rule.dmx.heads != 0 && !names.empty()
                ? " · " + dmx::describeHeads(rule.dmx.heads)
                : std::string();
        // And which clips: "Liberation clip on laser 1 · 1-1 to 21-1".
        std::string clips;
        if (dmx::takesClip(rule.dmx.effect) && !names.empty()) {
            const trigger::Generator::Config& clip = rule.dmx.clip;
            clips = clip.kind == trigger::GeneratorKind::Fixed ? " · " + spellClip(clip.fixed)
                    : trigger::takesPool(clip.kind) && clip.pool == trigger::Pool::Range
                        ? " · " + dmx::liberation::formatRange(std::min(clip.low, clip.high),
                                                               std::max(clip.low, clip.high))
                        : std::string();
        }
        return std::string(dmx::labelOf(rule.dmx.effect)) + " on " +
               (names.empty() ? std::string("no fixtures — it sends nowhere") : join(names)) +
               head + clips;
    }
    return std::string(trigger::labelOf(rule.sendKind)) + " channel " +
           std::to_string(rule.channel) + " to " + routedTo(rule, targets);
}

std::string describeThen(const Rule::Config& rule) {
    // **A note is held until something lets go of it**, and a rule with no release never does.
    const bool held =
        rule.sendKind == trigger::Message::Kind::MidiNote &&
        std::none_of(rule.followUps.begin(), rule.followUps.end(),
                     [&rule](const trigger::FollowUp& f) {
                         // A release of what was fired — or a note off of the number the rule
                         // sends, and not of some other note, which leaves this one on.
                         return !f.kind || (*f.kind == trigger::Message::Kind::MidiNoteOff &&
                                            rule.number.kind == trigger::GeneratorKind::Fixed &&
                                            f.number == rule.number.fixed.asInt());
                     });
    if (rule.followUps.empty()) {
        return held ? "nothing — the note stays on until stop: + adds a release"
                    : "nothing — this trigger sends once and is done";
    }
    std::string text;
    for (const trigger::FollowUp& entry : rule.followUps) {
        std::string what = "release";
        if (entry.kind) {
            what = std::string(trigger::labelOf(*entry.kind));
            if (trigger::sendsNumber(*entry.kind)) {
                what += " " + std::to_string(entry.number);
            }
        }
        // A lighting follow-up is what `Rule::followUpsFor` makes of it, which is not always a
        // release of the fired effect.
        const bool lights = entry.kind ? *entry.kind == trigger::Message::Kind::Dmx
                                       : rule.sendKind == trigger::Message::Kind::Dmx;
        if (lights && entry.dmx) {
            // An effect of its own, which only a file can give it: the row shows a release, so
            // it is said here, where it can be seen.
            what = "release as " + std::string(dmx::labelOf(entry.dmx->effect));
        } else if (lights && !dmx::takesClip(rule.dmx.effect) &&
                   dmx::takesMovement(rule.dmx.effect)) {
            // There is no letting go of a pan, so none is sent.
            text += text.empty() ? "" : " · ";
            text += "no release: a movement stays where it went";
            continue;
        }
        std::string when;
        switch (entry.unit) {
        case trigger::DelayUnit::Milliseconds:
            when = spellNumber(std::round(entry.delaySeconds * 1000.0)) + " ms";
            break;
        case trigger::DelayUnit::Beats:
            when = counted(entry.delayBeats, "beat", "beats");
            break;
        case trigger::DelayUnit::Bars:
            when = counted(entry.delayBeats, "bar", "bars");
            break;
        }
        text += text.empty() ? "" : " · ";
        text += what + " after " + when;
        if (longerThanAWait(entry.unit, entry.delayBeats)) {
            text += ", 5 minutes at most";
        }
    }
    if (held) {
        text += " · the note stays on until stop";
    }
    return text;
}

} // namespace takt4::ui::rule_text
