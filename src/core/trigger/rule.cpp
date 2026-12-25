#include "core/trigger/rule.hpp"

#include "core/output/osc_message.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <random>
#include <string>
#include <unordered_set>
#include <utility>

namespace takt4::trigger {

namespace {

/// MIDI note numbers, controller numbers, velocities and controller values are all seven
/// bits. A generator can produce anything, so what it produces is clamped rather than
/// wrapped: a note wrapped from 130 to 2 is a note nobody asked for, and the top of the
/// range is at least the note the operator was reaching towards.
constexpr int kMidiMax = 127;
constexpr int kMidiChannels = 16;

/// One splitmix64 round, to turn a rule's seed and the role of one of its generators into a
/// stream unrelated to its neighbours'. Adding the role to the seed would do nearly as well
/// — `Xoshiro256pp::reseed` runs splitmix64 over whatever it is given — but two rules whose
/// seeds are a few apart would then share streams between their different roles.
std::uint64_t mixSeed(std::uint64_t seed, std::uint64_t role) noexcept {
    std::uint64_t z = seed + role * 0x9E3779B97F4A7C15ull;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}

/// Which generator of a rule is which, for `mixSeed`. Segments take the numbers from
/// `kSegmentRole` up, so a rule may have as many as an address can hold.
constexpr std::uint64_t kValueRole = 1;
constexpr std::uint64_t kNumberRole = 2;
constexpr std::uint64_t kProbabilityRole = 3;
constexpr std::uint64_t kDmxLevelRole = 4;
constexpr std::uint64_t kDmxColorRole = 5;
constexpr std::uint64_t kDmxPanRole = 6;
constexpr std::uint64_t kDmxTiltRole = 7;
/// `ColorMode::Mix`'s three. Distinct streams, or "a random color" would send a grey every
/// time: three generators sharing a seed draw the same number, and r == g == b is white.
constexpr std::uint64_t kDmxRedRole = 8;
constexpr std::uint64_t kDmxGreenRole = 9;
constexpr std::uint64_t kDmxBlueRole = 10;
constexpr std::uint64_t kDmxClipRole = 11;
constexpr std::uint64_t kSegmentRole = 16;

/// A DMX channel is a byte, so everything a generator offers one is clamped to it — wrapped
/// would turn a level of 300 into 44, which is a fixture that goes almost dark at the moment
/// an operator asked for more than full.
constexpr int kDmxMax = 255;

/// A `DmxSend`'s pan and tilt are percentages of the fixture's own window, so a generator over
/// 0 to 100 is what an operator types and this is what it is read as.
constexpr double kPercent = 100.0;

Generator::Config seeded(Generator::Config config, std::uint64_t seed, std::uint64_t role) {
    config.seed = mixSeed(seed, role);
    return config;
}

/// The longest effect a `dmx::Payload` is given: a day. Converting a double past a float's
/// range is undefined behaviour, and a rule's numbers can be anything a settings file edited
/// by hand holds.
constexpr double kMaxEffectSeconds = 86400.0;

/// A duration as a payload holds it: not negative, at most `kMaxEffectSeconds`, 0 for NaN.
float effectSeconds(double seconds) noexcept {
    return std::isnan(seconds) ? 0.0f
                               : static_cast<float>(std::clamp(seconds, 0.0, kMaxEffectSeconds));
}

/// A hue sweep's end as a payload holds it: the editor's ±3600 degrees, 0 for NaN, which
/// `dmx::fromHsv` would otherwise be handed.
float hueOf(double degrees) noexcept {
    return std::isnan(degrees) ? 0.0f : static_cast<float>(std::clamp(degrees, -3600.0, 3600.0));
}

} // namespace

std::string_view labelOf(Trigger trigger) noexcept {
    switch (trigger) {
    case Trigger::Beat:
        return "beats";
    case Trigger::Bar:
        return "bars";
    case Trigger::Downbeat:
        return "downbeat";
    case Trigger::TempoChange:
        return "tempo change";
    case Trigger::LockChange:
        return "lock or unlock";
    case Trigger::IntensityChange:
        return "intensity change";
    case Trigger::Onset:
        return "onset";
    case Trigger::Manual:
        // Which key, said where the trigger is picked: the M key was taught nowhere on screen,
        // and "hotkey" alone asks which one.
        return "manual (M key)";
    case Trigger::Euclid:
        return "euclidean pattern";
    case Trigger::LockDownbeat:
        return "beat 1 after a lock or DOWNBEAT";
    }
    return "";
}

std::string_view nameOf(Trigger trigger) noexcept {
    switch (trigger) {
    case Trigger::Beat:
        return "beat";
    case Trigger::Bar:
        return "bar";
    case Trigger::Downbeat:
        return "downbeat";
    case Trigger::TempoChange:
        return "tempo-change";
    case Trigger::LockChange:
        return "lock-change";
    case Trigger::IntensityChange:
        return "intensity-change";
    case Trigger::Onset:
        return "onset";
    case Trigger::Manual:
        return "manual";
    case Trigger::Euclid:
        return "euclid";
    case Trigger::LockDownbeat:
        return "lock-downbeat";
    }
    return "";
}

std::optional<Trigger> triggerOf(std::string_view name) noexcept {
    for (const Trigger trigger : kTriggers) {
        if (nameOf(trigger) == name) {
            return trigger;
        }
    }
    return std::nullopt;
}

bool takesEvery(Trigger trigger) noexcept {
    return trigger == Trigger::Beat || trigger == Trigger::Bar || trigger == Trigger::Euclid;
}

bool takesPulses(Trigger trigger) noexcept {
    return trigger == Trigger::Euclid;
}

bool takesBeatOfBar(Trigger trigger) noexcept {
    return trigger == Trigger::Beat || trigger == Trigger::Bar;
}

bool takesCooldown(Trigger trigger) noexcept {
    switch (trigger) {
    case Trigger::TempoChange:
    case Trigger::LockChange:
    case Trigger::IntensityChange:
    case Trigger::Onset:
    case Trigger::Manual:
        return true;
    case Trigger::Beat:
    case Trigger::Bar:
    case Trigger::Downbeat:
    case Trigger::Euclid:
    case Trigger::LockDownbeat: // once a lock or a press already
        return false;
    }
    return false;
}

std::string_view labelOf(DelayUnit unit) noexcept {
    switch (unit) {
    case DelayUnit::Milliseconds:
        return "ms";
    case DelayUnit::Beats:
        return "beats";
    case DelayUnit::Bars:
        return "bars";
    }
    return "";
}

std::string_view nameOf(DelayUnit unit) noexcept {
    switch (unit) {
    case DelayUnit::Milliseconds:
        return "ms";
    case DelayUnit::Beats:
        return "beats";
    case DelayUnit::Bars:
        return "bars";
    }
    return "";
}

std::optional<DelayUnit> delayUnitOf(std::string_view name) noexcept {
    for (const DelayUnit unit : kDelayUnits) {
        if (nameOf(unit) == name) {
            return unit;
        }
    }
    return std::nullopt;
}

std::string_view labelOf(ColorMode mode) noexcept {
    // What the dropdown says, and it says what the mode *does* rather than what it is called
    // in here: "palette" and "mix" are jargon until you have used both.
    switch (mode) {
    case ColorMode::Palette:
        return "pick colors";
    case ColorMode::Mix:
        return "mix red, green, blue";
    }
    return "";
}

std::string_view nameOf(ColorMode mode) noexcept {
    switch (mode) {
    case ColorMode::Palette:
        return "palette";
    case ColorMode::Mix:
        return "mix";
    }
    return "";
}

std::optional<ColorMode> colorModeOf(std::string_view name) noexcept {
    for (const ColorMode mode : kColorModes) {
        if (nameOf(mode) == name) {
            return mode;
        }
    }
    return std::nullopt;
}

Generator::Config paletteOf(dmx::Color color) noexcept {
    Generator::Config config;
    config.kind = GeneratorKind::Fixed;
    config.fixed = Value::ofText(dmx::formatColor(color));
    return config;
}

std::vector<Value> defaultPalette() {
    // Six that read as six on a wall: the primaries, the secondaries, and no near-neighbours
    // — a palette whose entries an audience cannot tell apart is a shuffle that looks broken.
    return {
        Value::ofText("#ff2040"), Value::ofText("#ff8000"), Value::ofText("#ffe000"),
        Value::ofText("#20ff80"), Value::ofText("#2080ff"), Value::ofText("#a040ff"),
    };
}

Generator::Config fixedNumber(int value) noexcept {
    Generator::Config config;
    config.kind = GeneratorKind::Fixed;
    config.fixed = Value::ofInt(value);
    return config;
}

Generator::Config clipShuffle(dmx::liberation::Clip from, dmx::liberation::Clip to) noexcept {
    Generator::Config config;
    config.kind = GeneratorKind::Shuffle;
    config.pool = Pool::Range;
    config.low = dmx::liberation::indexOf(from);
    config.high = dmx::liberation::indexOf(to);
    return config;
}

Generator::Config componentMix() noexcept {
    Generator::Config config;
    config.kind = GeneratorKind::Random;
    config.pool = Pool::Range;
    config.low = 0;
    config.high = kDmxMax;
    // No seam guard: on a range of 256 it costs a draw and buys nothing an eye can see, and
    // `Random`'s own note says a rule that stalls is worse than a rule that repeats.
    config.noRepeatWithin = 0;
    return config;
}

bool euclidHit(std::uint32_t step, std::uint32_t pulses, std::uint32_t steps) noexcept {
    if (steps == 0 || pulses == 0) {
        return false; // no pattern, or a pattern of rests
    }
    if (pulses >= steps) {
        return true; // more hits than places to put them: every step
    }
    // The Bresenham construction: step *k* is a hit when `(k * pulses) mod steps` is below
    // `pulses`. That gives exactly `pulses` hits, spaced as evenly as whole steps allow — the
    // definition of a Euclidean rhythm — and, unlike the "count the hits due so far" form,
    // **it always puts a hit on step 0**. That is not a detail: a pattern is counted from the
    // downbeat, and one that started with a rest would be the same rhythm heard in the wrong
    // place.
    //
    // The rotation this produces is not always the one Toussaint's paper prints — E(3,8) is
    // the tresillo either way, E(5,8) comes out as a rotation of the cinquillo — and every
    // rotation of a Euclidean rhythm is a Euclidean rhythm. Starting on the beat is the
    // property worth fixing; which rotation of the remainder is a convention.
    //
    // 64-bit throughout: `step * pulses` overflows 32 bits at a pattern nobody would write,
    // and a wrong answer there would be a rhythm that quietly stopped making sense.
    return (static_cast<std::uint64_t>(step) * pulses) % steps < pulses;
}

std::string_view labelOf(Message::Kind kind) noexcept {
    switch (kind) {
    case Message::Kind::Osc:
        return "OSC address";
    case Message::Kind::MidiNote:
        return "MIDI note";
    case Message::Kind::MidiNoteOff:
        return "MIDI note off";
    case Message::Kind::MidiCc:
        return "MIDI CC";
    case Message::Kind::MidiProgramChange:
        return "MIDI program";
    case Message::Kind::MidiPitchBend:
        return "MIDI pitch bend";
    case Message::Kind::Dmx:
        return "DMX / Art-Net";
    }
    return "";
}

std::string_view nameOf(Message::Kind kind) noexcept {
    switch (kind) {
    case Message::Kind::Osc:
        return "osc";
    case Message::Kind::MidiNote:
        return "midi-note";
    case Message::Kind::MidiNoteOff:
        return "midi-note-off";
    case Message::Kind::MidiCc:
        return "midi-cc";
    case Message::Kind::MidiProgramChange:
        return "midi-program";
    case Message::Kind::MidiPitchBend:
        return "midi-pitch-bend";
    case Message::Kind::Dmx:
        return "dmx";
    }
    return "";
}

double musicalSeconds(const Context& context, DelayUnit unit, double clockSeconds,
                      double beats) noexcept {
    const double fixed = std::max(0.0, clockSeconds);
    if (unit == DelayUnit::Milliseconds) {
        return fixed;
    }
    // The beats going out, not sixty over the number on screen: see `Context::beatSeconds`.
    const double beat = secondsPerBeat(context);
    if (!(beat > 0.0)) {
        return fixed; // nothing tracked to count beats of; see the header
    }
    double counted = std::max(0.0, beats);
    if (unit == DelayUnit::Bars) {
        // The meter the tracker is reporting, never four. Before it has an opinion a bar is
        // one beat, which is short rather than wrong — the alternative is assuming a meter and
        // holding a clip for four beats of a waltz.
        counted *= static_cast<double>(std::max<std::uint32_t>(1, context.meter));
    }
    return counted * beat;
}

std::optional<Message::Kind> messageKindOf(std::string_view name) noexcept {
    for (const Message::Kind kind : kMessageKinds) {
        if (nameOf(kind) == name) {
            return kind;
        }
    }
    return std::nullopt;
}

std::size_t countPlaceholders(std::string_view address) noexcept {
    std::size_t count = 0;
    for (std::size_t at = 0; at < address.size();) {
        const std::size_t open = address.find('{', at);
        if (open == std::string_view::npos) {
            break;
        }
        const std::size_t close = address.find('}', open + 1);
        if (close == std::string_view::npos) {
            break; // an unclosed brace is not a placeholder; see fillAddress
        }
        ++count;
        at = close + 1;
    }
    return count;
}

std::vector<std::string> placeholderNames(std::string_view address) {
    std::vector<std::string> names;
    for (std::size_t at = 0; at < address.size();) {
        const std::size_t open = address.find('{', at);
        if (open == std::string_view::npos) {
            break;
        }
        const std::size_t close = address.find('}', open + 1);
        if (close == std::string_view::npos) {
            break; // as `countPlaceholders`
        }
        names.emplace_back(address.substr(open, close - open + 1));
        at = close + 1;
    }
    return names;
}

bool fillAddress(std::string_view address, const Value* values, std::size_t count,
                 std::string& out) {
    if (countPlaceholders(address) != count) {
        return false;
    }
    std::string built;
    built.reserve(address.size() + count * 4);
    std::size_t at = 0;
    std::size_t taken = 0;
    while (at < address.size()) {
        const std::size_t open = address.find('{', at);
        if (open == std::string_view::npos) {
            break;
        }
        const std::size_t close = address.find('}', open + 1);
        if (close == std::string_view::npos) {
            break;
        }
        built.append(address, at, open - at);
        const std::size_t filled = built.size();
        values[taken++].appendTo(built);
        // A placeholder is one *segment*. A value holding a '/' would pass every OSC rule —
        // a slash is what separates segments, so `/deck/a/b` is a perfectly legal address —
        // and quietly send the message somewhere other than where the template says. That
        // is a change to the address's shape rather than its content, and it is exactly the
        // failure that arrives at a lighting desk looking like a takt4 bug.
        if (built.find('/', filled) != std::string::npos) {
            return false;
        }
        at = close + 1;
    }
    built.append(address, at, address.size() - at);
    // A template is not itself a legal address — '{' and '}' are reserved in OSC 1.0 — so
    // this catches an unbalanced brace for free: whatever was left of it survives into the
    // result and is rejected here. It also catches a generator that produced a '/' or a
    // space, which is the one failure no amount of validating the template can rule out.
    if (!output::addressIsLegal(built)) {
        return false;
    }
    out = std::move(built);
    return true;
}

std::string notInAnAddress(const std::string& text) {
    if (text.find('/') == std::string::npos && output::addressIsLegal("/" + text)) {
        return {};
    }
    return "\"" + text +
           "\" cannot go in an address: plain letters, digits, - and _ do, and a space, a comma or "
           "any of / # * ? [ ] { } does not";
}

namespace {

/// What `segment` can draw of values it was given, spelled as an address spells them. Nothing for
/// one that makes its own: a range, a ramp and a live value are numbers, and a number always fits.
std::vector<std::string> textsOf(const Generator::Config& segment) {
    std::vector<std::string> texts;
    const auto add = [&texts](const Value& value) { value.appendTo(texts.emplace_back()); };
    if (segment.kind == GeneratorKind::Fixed) {
        add(segment.fixed);
    } else if (segment.kind == GeneratorKind::Weighted) {
        for (const WeightedChoice& choice : segment.choices) {
            add(choice.value);
        }
    } else if (takesPool(segment.kind) && segment.pool == Pool::List) {
        for (const Value& value : segment.values) {
            add(value);
        }
    }
    return texts;
}

/// The number a slot that goes out as 0 to `full` sends. **A live value that is a part of a whole
/// is spread over the slot**: "BPM normalised" and "confidence" run from 0 to 1, which rounded to a
/// whole number was 0 at every tempo below the middle — a controller following the tempo stood at 0
/// all night. The intensity's three steps too, where the slot is an amount (`isAmount`) rather than
/// which note or program.
int drawNumber(Generator& generator, const Context& context, int full, bool isAmount = true) {
    const Value drawn = generator.next(context);
    const Generator::Config& config = generator.config();
    if (config.kind == GeneratorKind::Live) {
        const bool part =
            config.source == LiveSource::BpmNormalised || config.source == LiveSource::Confidence;
        const bool step = isAmount && config.source == LiveSource::Intensity;
        if (part || step) {
            const double whole = step ? static_cast<double>(features::Intensity::Intense) : 1.0;
            const double share = static_cast<double>(drawn.asFloat()) / whole;
            return static_cast<int>(std::lround(std::clamp(share, 0.0, 1.0) * full));
        }
    }
    return std::clamp(drawn.asInt(), 0, full);
}

} // namespace

std::string badSegment(const Generator::Config& segment) {
    for (const std::string& text : textsOf(segment)) {
        if (std::string why = notInAnAddress(text); !why.empty()) {
            return why;
        }
    }
    return {};
}

std::optional<int> slotCeiling(Message::Kind kind, SlotRole role) noexcept {
    switch (role) {
    case SlotRole::Number:
        return kMidiMax;
    case SlotRole::Value:
        return isMidi(kind) ? std::optional<int>(valueCeiling(kind)) : std::nullopt;
    case SlotRole::Level:
    case SlotRole::Red:
    case SlotRole::Green:
    case SlotRole::Blue:
        return kDmxMax;
    case SlotRole::Pan:
    case SlotRole::Tilt:
        return 100;
    case SlotRole::Segment:
    case SlotRole::Color:
    case SlotRole::Clip:
        break;
    }
    return std::nullopt;
}

bool liveSourceFits(LiveSource source, Message::Kind kind, SlotRole role) noexcept {
    const std::optional<int> ceiling = slotCeiling(kind, role);
    if (!ceiling) {
        return true;
    }
    switch (source) {
    case LiveSource::Bpm:
        return *ceiling >= kDmxMax;
    case LiveSource::Beat:
    case LiveSource::Bar:
        return *ceiling > kDmxMax;
    case LiveSource::BeatInBar:
    case LiveSource::Meter:
        return isMidi(kind);
    case LiveSource::BpmNormalised:
    case LiveSource::Confidence:
    case LiveSource::Intensity:
        break;
    }
    return true;
}

Rule::Rule(Config config)
    : config_(std::move(config)), enabled_(config_.enabled),
      value_(seeded(config_.value, config_.seed, kValueRole)),
      number_(seeded(config_.number, config_.seed, kNumberRole)),
      dmxLevel_(seeded(config_.dmx.level, config_.seed, kDmxLevelRole)),
      dmxColor_(seeded(config_.dmx.color, config_.seed, kDmxColorRole)),
      dmxRed_(seeded(config_.dmx.red, config_.seed, kDmxRedRole)),
      dmxGreen_(seeded(config_.dmx.green, config_.seed, kDmxGreenRole)),
      dmxBlue_(seeded(config_.dmx.blue, config_.seed, kDmxBlueRole)),
      dmxPan_(seeded(config_.dmx.pan, config_.seed, kDmxPanRole)),
      dmxTilt_(seeded(config_.dmx.tilt, config_.seed, kDmxTiltRole)),
      dmxClip_(seeded(config_.dmx.clip, config_.seed, kDmxClipRole)),
      probability_(mixSeed(config_.seed, kProbabilityRole)) {
    segments_.reserve(config_.segments.size());
    for (std::size_t i = 0; i < config_.segments.size(); ++i) {
        segments_.emplace_back(seeded(config_.segments[i], config_.seed, kSegmentRole + i));
    }
    segmentValues_.reserve(config_.segments.size());
    if (config_.every == 0) {
        config_.every = 1; // "every nothing" is "every one", not a rule that never fires
    }
    validate();
}

std::string Rule::newId(const std::vector<Config>& rules) {
    static thread_local std::mt19937_64 random{std::random_device{}()};
    for (;;) {
        char text[16] = {};
        std::snprintf(text, sizeof text, "r-%08x", static_cast<unsigned int>(random()));
        const std::string id(text);
        if (std::none_of(rules.begin(), rules.end(),
                         [&id](const Config& other) { return other.id == id; })) {
            return id;
        }
    }
}

void Rule::ensureIds(std::vector<Config>& rules) {
    std::unordered_set<std::string> seen;
    for (Config& rule : rules) {
        if (rule.id.empty() || !seen.insert(rule.id).second) {
            rule.id = newId(rules);
            seen.insert(rule.id);
        }
    }
}

void Rule::validate() {
    problem_.clear();
    if (config_.id.empty()) {
        problem_ = "a rule needs an id";
        return;
    }
    // OSC control addresses a rule as `/<prefix>/ctl/rule/<id>/enable`, so the id has to
    // survive being a segment of that: legal OSC characters, and no '/' of its own to split it.
    if (config_.id.find('/') != std::string::npos || !output::addressIsLegal("/" + config_.id)) {
        problem_ = "a rule id must be usable in an OSC address: " + config_.id;
        return;
    }
    if (!config_.unknown.empty() && !config_.enabled) {
        problem_ = "written by a newer takt4: " + config_.unknown +
                   " is not one this takt4 has, and reads as the default here. Switch the rule "
                   "on in the rule editor to fire it as it reads.";
        return;
    }
    if (config_.sendKind == Message::Kind::Dmx) {
        // A DMX rule that names no fixture reaches nothing, and saying so is the point. An
        // empty output list means *every* output because sending a clip change twice is
        // harmless; an empty fixture list cannot mean every fixture, because that would swing
        // the whole rig the first time somebody added a rule. So it is a problem the editor
        // shows, which is a rule that visibly does not work rather than a rig that visibly
        // does the wrong thing.
        if (config_.dmx.fixtures.empty()) {
            problem_ = "a DMX rule needs at least one fixture or group to aim at";
        }
        return;
    }
    if (config_.sendKind != Message::Kind::Osc) {
        if (config_.channel < 1 || config_.channel > kMidiChannels) {
            problem_ = "a MIDI channel is 1 to 16";
            return;
        }
        // Worded as what to do, because this is the first thing a new MIDI rule says.
        if (sendsNumber(config_.sendKind) && !config_.numberChosen) {
            problem_ = config_.sendKind == Message::Kind::MidiCc ? "choose a controller number"
                       : config_.sendKind == Message::Kind::MidiProgramChange
                           ? "choose a program number"
                           : "choose a note number";
        }
        return;
    }
    if (config_.address.empty()) {
        problem_ = "an OSC rule needs an address";
        return;
    }
    const std::size_t placeholders = countPlaceholders(config_.address);
    if (placeholders != config_.segments.size()) {
        // In the editor's words: a `{name}` in the address is a slot, and each has a row of its own.
        problem_ = "the address has " + std::to_string(placeholders) +
                   (placeholders == 1 ? " {slot}" : " {slots}") + " and the rule fills " +
                   std::to_string(config_.segments.size());
        return;
    }
    // Fill it once with zeroes. That proves the fixed part of the template is a legal
    // address and that its braces are balanced — everything about the address that does not
    // depend on what the generators will produce.
    std::vector<Value> zeroes(placeholders, Value::ofInt(0));
    std::string trial;
    if (!fillAddress(config_.address, zeroes.data(), zeroes.size(), trial)) {
        problem_ = "not a legal OSC address once filled in: " + config_.address;
        return;
    }
    // And a slot with nothing it can fill the address with never fires: "front wash" typed as a
    // name looked healthy, with its count at zero. One such among others in a list is only skipped.
    for (const Generator::Config& segment : config_.segments) {
        const std::vector<std::string> texts = textsOf(segment);
        if (!texts.empty() && std::all_of(texts.begin(), texts.end(), [](const std::string& text) {
                return !notInAnAddress(text).empty();
            })) {
            problem_ = notInAnAddress(texts.front());
            return;
        }
    }
}

std::uint64_t remapBits(std::uint64_t mask, const std::vector<int>& moved) noexcept {
    if (mask == ~std::uint64_t{0}) {
        return mask;
    }
    std::uint64_t out = 0;
    for (std::size_t i = 0; i < moved.size() && i < 64; ++i) {
        if ((mask & (std::uint64_t{1} << i)) != 0 && moved[i] >= 0 && moved[i] < 64) {
            out |= std::uint64_t{1} << moved[i];
        }
    }
    return out;
}

dmx::FixtureSet remapBits(const dmx::FixtureSet& mask, const std::vector<int>& moved) noexcept {
    dmx::FixtureSet out;
    for (std::size_t i = 0; i < moved.size() && i < mask.size(); ++i) {
        if (mask.test(i) && moved[i] >= 0 && static_cast<std::size_t>(moved[i]) < out.size()) {
            out.set(static_cast<std::size_t>(moved[i]));
        }
    }
    return out;
}

bool releasesFired(const Message& fired, const Message& follow) noexcept {
    if (!isMidi(fired.kind) || !isMidi(follow.kind)) {
        return false;
    }
    if (fired.kind == Message::Kind::MidiNote) {
        // A note's release is its Note Off. A Note On again with a velocity is a strike, not one.
        const bool off = follow.kind == Message::Kind::MidiNoteOff ||
                         (follow.kind == Message::Kind::MidiNote && follow.value == 0);
        return off && follow.number == fired.number;
    }
    // Everything else lets go as itself, with a new value: the controller back to its rest, the
    // bend back to centre, the same program again.
    return follow.kind == fired.kind &&
           (!sendsNumber(follow.kind) || follow.number == fired.number);
}

void Rule::carryFrom(const Rule& previous) {
    // A generator is kept whole when its accepted configuration — the seed included — is the
    // one it had, which is exactly when it would have drawn the same sequence from scratch.
    const auto keep = [](Generator& mine, const Generator& theirs) {
        if (mine.config() == theirs.config()) {
            mine = theirs;
        }
    };
    const std::size_t shared = std::min(segments_.size(), previous.segments_.size());
    for (std::size_t i = 0; i < shared; ++i) {
        keep(segments_[i], previous.segments_[i]);
    }
    keep(value_, previous.value_);
    keep(number_, previous.number_);
    keep(dmxLevel_, previous.dmxLevel_);
    keep(dmxColor_, previous.dmxColor_);
    keep(dmxRed_, previous.dmxRed_);
    keep(dmxGreen_, previous.dmxGreen_);
    keep(dmxBlue_, previous.dmxBlue_);
    keep(dmxPan_, previous.dmxPan_);
    keep(dmxTilt_, previous.dmxTilt_);
    keep(dmxClip_, previous.dmxClip_);
    if (config_.seed == previous.config_.seed) {
        probability_ = previous.probability_;
    }

    if (config_.enabled == previous.config_.enabled) {
        enabled_ = previous.enabled_;
    }
    muted_ = previous.muted_;
    rate_ = previous.rate_;
    // What a change trigger last saw, **only while it is the same trigger**. One switched to a
    // beat and back watched nothing meanwhile, and the tempo it remembered from before was a
    // change the moment it came back: it fired on the edit. A fresh memory takes the first look
    // as where things are.
    if (config_.trigger == previous.config_.trigger) {
        lastBpmSeen_ = previous.lastBpmSeen_;
        lastBpmMuted_ = previous.lastBpmMuted_;
        lastLockedSeen_ = previous.lastLockedSeen_;
        locksSeen_ = previous.locksSeen_;
        lockWaiting_ = previous.lockWaiting_;
        lastIntensitySeen_ = previous.lastIntensitySeen_;
    }
    lastFired_ = previous.lastFired_;
    fires_ = previous.fires_;
    outputMask_ = previous.outputMask_;
    fixtureMask_ = previous.fixtureMask_;
}

void Rule::reset() noexcept {
    for (Generator& generator : segments_) {
        generator.reset();
    }
    value_.reset();
    number_.reset();
    dmxLevel_.reset();
    dmxColor_.reset();
    dmxRed_.reset();
    dmxGreen_.reset();
    dmxBlue_.reset();
    dmxPan_.reset();
    dmxTilt_.reset();
    dmxClip_.reset();
    probability_.reseed(mixSeed(config_.seed, kProbabilityRole));
    lastBpmSeen_ = -1.0;
    lastLockedSeen_ = -1;
    locksSeen_.reset();
    lockWaiting_ = false;
    lastIntensitySeen_ = -1;
    lastFired_ = -1.0;
    fires_ = 0;
    // The live gestures go back too: a preset load is "here is the show", not "here is the
    // show as somebody left it half way through a set".
    muted_ = false;
    rate_ = 1.0;
}

void Rule::nudgeRate(double factor) noexcept {
    if (factor < 1.0 && takesEvery(config_.trigger) && effectiveEvery() == 1) {
        return;
    }
    setRate(rate_ * factor);
}

void Rule::setRate(double rate) noexcept {
    // Not a number is not a rate, and is refused outright: `std::clamp` hands a NaN straight
    // back, and a NaN interval cast to an integer is undefined — it came out as zero, a rule on
    // every beat. One OSC message, `/ctl/rule/x/rate nan`, was enough. An infinity is refused
    // with it rather than clamped: it is a broken sender, not a request for the slowest rate
    // there is.
    if (!std::isfinite(rate)) {
        return;
    }
    // A rate of zero or less would be a rule that fires every zero bars, which is either a
    // division by nothing or a rule that fires constantly depending on where the arithmetic
    // lands. Both are worse than refusing to go below a sixteenth of the written interval.
    rate_ = std::clamp(rate, 0.0625, 64.0);
}

std::uint32_t Rule::effectiveEvery() const noexcept {
    const std::uint32_t written = std::max<std::uint32_t>(1, config_.every);
    if (rate_ == 1.0) {
        return written;
    }
    const double scaled = std::round(static_cast<double>(written) * rate_);
    // Floored at one: halving a rule that is already on every beat leaves it on every beat,
    // rather than on every zero beats — which would be a rule that stopped firing, and an
    // operator pressing "twice as often" would have turned it off.
    return static_cast<std::uint32_t>(std::clamp(scaled, 1.0, 65536.0));
}

bool Rule::seesChange(const Context& context) noexcept {
    switch (config_.trigger) {
    case Trigger::TempoChange: {
        // Before a lock nothing tracked is the music's tempo: the hunt's are not watched, and the
        // lock earned after it is the first change (see the header) — zero says one was hunted.
        if (!context.acquired) {
            lastBpmSeen_ = 0.0;
            return false;
        }
        if (!(context.bpm > 0.0)) {
            return false; // nothing tracked is not a tempo, and moving off it is not a change
        }
        if (lastBpmSeen_ < 0.0) {
            // Nothing seen at all — a rule added or loaded with the lock already held — is where
            // things are, and fires nothing for existing.
            lastBpmSeen_ = context.bpm;
            return false;
        }
        const auto movedFrom = [&](double last) {
            // Zero: the lock, after the hunt, is a change.
            return !(last > 0.0) ||
                   std::abs(context.bpm - last) > std::abs(config_.tempoChangeTolerance) * last;
        };
        return movedFrom(lastBpmSeen_) && (!muted_ || movedFrom(lastBpmMuted_));
    }
    case Trigger::LockChange: {
        const int locked = context.locked ? 1 : 0;
        const bool changed = lastLockedSeen_ >= 0 && locked != lastLockedSeen_;
        lastLockedSeen_ = locked;
        return changed;
    }
    case Trigger::IntensityChange: {
        const auto intensity = static_cast<int>(context.intensity);
        const bool changed = lastIntensitySeen_ >= 0 && intensity != lastIntensitySeen_;
        lastIntensitySeen_ = intensity;
        return changed;
    }
    default:
        return false;
    }
}

void Rule::takeChange(const Context& context) noexcept {
    if (config_.trigger == Trigger::TempoChange) {
        (muted_ ? lastBpmMuted_ : lastBpmSeen_) = context.bpm;
    }
    lockWaiting_ = false;
}

void Rule::changeNotSent() noexcept {
    if (config_.trigger == Trigger::TempoChange) {
        lastBpmSeen_ = 0.0;
    } else if (config_.trigger == Trigger::LockDownbeat && !muted_) {
        lockWaiting_ = true;
    }
}

void Rule::watchLock(const Context& context) noexcept {
    const std::uint64_t count = context.locksEarned + context.barsPlaced;
    if (!context.acquired) {
        // Hunting: nothing earned yet, and what comes will be one more than this.
        locksSeen_ = count;
        lockWaiting_ = false;
        return;
    }
    // Only upwards: the beat a lock is earned on carries the count from before it, and may reach
    // the rules a round after the state that says so.
    if (locksSeen_ && count > *locksSeen_) {
        lockWaiting_ = true;
    }
    locksSeen_ = std::max(locksSeen_.value_or(count), count);
}

bool Rule::lockWaitsFor(const Context& context) const noexcept {
    return lockWaiting_ && context.locked && context.beatInBar == 1 &&
           context.locksEarned + context.barsPlaced >= locksSeen_.value_or(0);
}

void Rule::forgetLock() noexcept {
    locksSeen_ = 0;
    lockWaiting_ = false;
}

bool Rule::conditionsHold(const Context& context) noexcept {
    // The cooldown first: it is the trigger's, and applies whether or not B is switched on — but
    // only to a trigger that can come in bursts. On a beat or a bar the control is shown switched
    // off, and a control shown switched off must do nothing.
    if (takesCooldown(config_.trigger) && lastFired_ >= 0.0 &&
        context.now - lastFired_ < config_.cooldownSeconds) {
        return false;
    }
    if (!config_.conditionsOn) {
        return true;
    }
    const Conditions& only = config_.conditions;
    if (context.confidence < only.minConfidence) {
        return false;
    }
    if (!only.allows(context.intensity)) {
        return false;
    }
    if (context.bpm < only.minBpm || context.bpm > only.maxBpm) {
        return false;
    }
    // Last, and only when it can exclude anything. See the header.
    if (only.probability < 1.0 && probability_.nextDouble() >= only.probability) {
        takeChange(context); // drawn for once, not every round until it comes up
        return false;
    }
    return true;
}

std::optional<Message> Rule::fire(const Context& context) {
    Message message;
    message.kind = config_.sendKind;
    // The rule's routing, carried on the message rather than looked up later: a follow-up
    // is sent after the rule set may have been replaced, and it has to go where the press
    // went. `outputMask_` is set by whoever knows what the outputs are — see `outputMask`.
    message.outputs = outputMask_;
    // Rebuilt from scratch each fire, in the order `lastSlots` documents. Cleared first so a
    // fire that cannot build its address leaves nothing behind: the editor would otherwise
    // go on showing the values of the last fire that worked, beside a rule that is failing.
    lastSlots_.clear();
    if (config_.sendKind == Message::Kind::Dmx) {
        // Routing by fixture rather than by output: a fixture already names its universe and
        // an Art-Net target already says which universes it carries, so there is no second
        // routing decision to make and `message.outputs` means nothing here.
        message.fixtures = fixtureMask_;
        message.payload = buildPayload(context);
    } else if (config_.sendKind == Message::Kind::Osc) {
        segmentValues_.clear();
        for (Generator& generator : segments_) {
            segmentValues_.push_back(generator.next(context));
        }
        if (!fillAddress(config_.address, segmentValues_.data(), segmentValues_.size(), address_)) {
            return std::nullopt;
        }
        message.address = address_;
        message.hasArgument = config_.sendValue;
        lastSlots_.assign(segmentValues_.begin(), segmentValues_.end());
        if (config_.sendValue) {
            message.argument = value_.next(context);
            lastSlots_.push_back(message.argument);
        }
    } else {
        message.channel = std::clamp(config_.channel, 1, kMidiChannels);
        // **Only the fields the kind actually puts on the wire**, and in the order
        // `lastSlots` documents — `slotLayout`, which the rule editor draws its chips from and
        // finds each chip's generator by, and which a test holds to this. A pitch bend has no
        // number and a program change no value, so neither has a chip; recording one anyway
        // paired every chip with the wrong generator. Measured: a bend of 12000 read as 9 on
        // screen, because slot 0 held the number generator nothing had sent.
        //
        // Not drawn either, for the same reason: a generator whose value never leaves should
        // not be spending a shuffle's bag on it.
        if (sendsNumber(config_.sendKind)) {
            // The clamped number, not what the generator offered: what went on the wire is
            // what the chip beside the generator should say, or a note pushed back into
            // range would read on screen as the note that was sent.
            message.number = drawNumber(number_, context, kMidiMax, /*isAmount=*/false);
            lastSlots_.push_back(Value::ofInt(message.number));
        }
        if (sendsValue(config_.sendKind)) {
            // Pitch bend is 14-bit and everything else is a data byte, so the ceiling is the
            // kind's rather than a constant — clamping a bend to 127 would pin it hard left.
            message.value = drawNumber(value_, context, valueCeiling(config_.sendKind));
            lastSlots_.push_back(Value::ofInt(message.value));
        }
    }
    ++fires_;
    lastFired_ = context.now;
    return message;
}

dmx::Payload Rule::buildPayload(const Context& context) {
    const DmxSend& send = config_.dmx;
    dmx::Payload payload;
    payload.kind = send.effect;
    payload.role = send.role;
    payload.curve = send.curve;
    payload.shape = send.shape;
    payload.base = static_cast<std::uint8_t>(std::clamp(send.base, 0, kDmxMax));
    payload.cycles = static_cast<float>(std::clamp(send.cycles, 0.0, 1024.0));
    payload.duty = static_cast<float>(std::clamp(send.duty, 0.0, 1.0));
    payload.hueFrom = hueOf(send.hueFrom);
    payload.hueTo = hueOf(send.hueTo);
    payload.size = static_cast<float>(std::clamp(send.size, 0.0, 1.0));
    payload.heads = send.heads;
    payload.spread =
        static_cast<float>(std::isfinite(send.spread) ? std::clamp(send.spread, 0.0, 1.0) : 0.0);
    // None for a clip, which is a switch: a duration left over from the effect the rule was
    // before it would only show in a log as one that does nothing.
    payload.durationSeconds =
        dmx::takesDuration(send.effect)
            ? effectSeconds(
                  musicalSeconds(context, send.unit, send.durationSeconds, send.durationBeats))
            : 0.0f;

    // **Only the generators this effect actually uses are drawn**, and in the order
    // `lastSlots` documents — `slotLayout`, which the rule editor draws its chips from and a
    // test holds to this. The reasoning is the one the MIDI branch
    // already gives: a generator whose value never leaves should not be spending a shuffle's
    // bag on it, and recording one anyway pairs every chip after it with the wrong generator.
    if (dmx::takesRole(send.effect)) {
        const int level = drawNumber(dmxLevel_, context, kDmxMax);
        payload.level = static_cast<std::uint8_t>(level);
        lastSlots_.push_back(Value::ofInt(level));
    }
    if (dmx::takesColor(send.effect)) {
        if (send.colorMode == ColorMode::Mix) {
            // Three numbers, one per component — the value generators doing color work. The
            // *drawn* values go into `lastSlots`, clamped, so each chip's readout is the byte
            // that went on the wire and the three of them add up to the swatch beside them.
            const auto component = [&context](Generator& generator) {
                return static_cast<std::uint8_t>(drawNumber(generator, context, kDmxMax));
            };
            payload.color.r = component(dmxRed_);
            payload.color.g = component(dmxGreen_);
            payload.color.b = component(dmxBlue_);
            lastSlots_.push_back(Value::ofInt(payload.color.r));
            lastSlots_.push_back(Value::ofInt(payload.color.g));
            lastSlots_.push_back(Value::ofInt(payload.color.b));
        } else {
            const Value drawn = dmxColor_.next(context);
            // A generator can produce anything; a color that will not parse falls back to
            // white rather than to black, because black is indistinguishable from the effect
            // not having fired and white is visibly wrong. `lastSlots` records what was
            // *used*, so the editor shows the operator the color that went out rather than
            // the text that did not work.
            std::string text;
            drawn.appendTo(text);
            payload.color = dmx::parseColor(text).value_or(dmx::kWhite);
            lastSlots_.push_back(Value::ofText(dmx::formatColor(payload.color)));
        }
    }
    if (dmx::takesClip(send.effect)) {
        // The clip, then its intensity. Recorded as Liberation names the clip — "21-1" — which
        // is what the chip beside the generator should say it sent, not its place in deck order.
        //
        // **A clip list with nothing in it plays no clip**: an empty pool draws integer 0, which
        // is the deck's first clip, so ticking "list" before typing one armed the zone on 0-0 at
        // every fire. It sends no clip — the zone disarmed — until there is one to draw.
        const GeneratorKind clipKind = dmxClip_.config().kind;
        const bool drawsNothing = (takesPool(clipKind) || clipKind == GeneratorKind::Weighted) &&
                                  dmxClip_.choiceCount() == 0;
        const int index = std::clamp(dmxClip_.next(context).asInt(), 0, dmx::liberation::kMaxIndex);
        payload.clip = drawsNothing ? std::uint16_t{0} : static_cast<std::uint16_t>(index + 1);
        lastSlots_.push_back(Value::ofText(drawsNothing ? std::string("no clip")
                                                        : dmx::liberation::formatIndex(index)));
        const int level = drawNumber(dmxLevel_, context, kDmxMax);
        payload.level = static_cast<std::uint8_t>(level);
        lastSlots_.push_back(Value::ofInt(level));
    }
    if (send.effect == dmx::EffectKind::Position) {
        const int pan = drawNumber(dmxPan_, context, 100);
        const int tilt = drawNumber(dmxTilt_, context, 100);
        payload.pan = static_cast<float>(pan / kPercent);
        payload.tilt = static_cast<float>(tilt / kPercent);
        lastSlots_.push_back(Value::ofInt(pan));
        lastSlots_.push_back(Value::ofInt(tilt));
    }
    return payload;
}

void Rule::followUpsFor(const Context& context, const Message& fired,
                        std::vector<std::pair<std::size_t, Message>>& out) const {
    const std::size_t many = std::min(config_.followUps.size(), kMaxFollowUps);
    for (std::size_t i = 0; i < many; ++i) {
        const FollowUp& owed = config_.followUps[i];
        // A kind on the wrong side of the OSC/MIDI divide has nothing to inherit — no address
        // one way, no channel or note the other — so it is skipped rather than sent as
        // whatever the defaults happen to be. The editor does not offer one; a hand-edited
        // preset can still hold one, and silence beats a note on channel 1 nobody asked for.
        if (owed.kind && !followUpFits(*owed.kind, fired.kind)) {
            continue;
        }
        // The same address and the same MIDI target: a release is the press again with a
        // different value, which is what makes it a release rather than a second event. An
        // entry that names a kind changes that one field and keeps the rest, so "note on then
        // CC" still goes to the channel and the outputs the note went to.
        Message follow = fired;
        follow.gesture = owed.kind.has_value();
        if (owed.kind) {
            follow.kind = *owed.kind;
        } else if (fired.kind == Message::Kind::MidiNote) {
            // **A note's release is a real Note Off**, not the same Note On with velocity
            // zero. The velocity-zero convention is widely understood and not universal: a
            // laser controller holds its clip until `0x80` arrives, so the rig
            // never released. See the note on `Message::Kind`. The configured value rides
            // along as the *release* velocity, which is a real field of Note Off.
            follow.kind = Message::Kind::MidiNoteOff;
        }
        if (follow.kind == Message::Kind::Dmx) {
            if (owed.dmx) {
                // A follow-up with an effect of its own: a fade out after a fade in, a
                // blackout after a strobe. It keeps the rule's fixtures, which is what makes
                // it a follow-*up* rather than a second rule.
                const DmxFollow& next = *owed.dmx;
                follow.payload.kind = next.effect;
                follow.payload.curve = next.curve;
                follow.payload.color = next.color;
                follow.payload.durationSeconds = effectSeconds(
                    musicalSeconds(context, next.unit, next.durationSeconds, next.durationBeats));
                follow.payload.level =
                    static_cast<std::uint8_t>(std::clamp(owed.value.asInt(), 0, kDmxMax));
                // A clip follow-up has no clip of its own to select: it is the one that takes
                // the clip off. The fired clip again would be a press, not a follow-up.
                follow.payload.clip = 0;
            } else if (dmx::takesClip(fired.payload.kind)) {
                // **The release of a clip is no clip** — the zone disarmed, as a note's release
                // is its Note Off. A clip held for two beats is a press and this.
                follow.payload.clip = 0;
            } else if (dmx::takesMovement(fired.payload.kind)) {
                // There is no "let go" of a pan. See `FollowUp::dmx`.
                continue;
            } else {
                // The release: the fired effect again, dimmed to `value`. For a color that
                // means the same color at that brightness — so a release at zero is a fade to
                // black and a release at half is the light still lit, which is what an
                // operator means by letting go of a lamp rather than of a note.
                const auto level =
                    static_cast<std::uint8_t>(std::clamp(owed.value.asInt(), 0, kDmxMax));
                follow.payload.level = level;
                if (dmx::takesColor(fired.payload.kind)) {
                    follow.payload.kind = dmx::EffectKind::Color;
                    follow.payload.color = dmx::scale(fired.payload.color, level / 255.0);
                } else {
                    // A flash, a pulse or a strobe releases as a plain level: re-firing the
                    // flash would be a second flash, which is not a release of the first.
                    follow.payload.kind = dmx::EffectKind::Level;
                }
            }
        } else if (follow.kind == Message::Kind::Osc) {
            follow.argument = owed.value;
            follow.hasArgument = true;
        } else {
            // Only an explicit kind brings its own number. A release inherits the fired
            // message's, which is the whole point of one: the note to let go of is the note
            // that was drawn, and a shuffled rule draws a different one every time.
            if (owed.kind && sendsNumber(*owed.kind)) {
                follow.number = std::clamp(owed.number, 0, kMidiMax);
            }
            follow.value = std::clamp(owed.value.asInt(), 0, valueCeiling(follow.kind));
            // A kind of its own that lets go of what fired is the release, spelled out: sent by
            // PANIC, STOP and a mute like one, not dropped as a second gesture. Judged on this
            // fire's own number, since a drawn note may or may not be the one the row names.
            if (follow.gesture && releasesFired(fired, follow)) {
                follow.gesture = false;
            }
        }
        out.emplace_back(i, std::move(follow));
    }
}

double Rule::followUpDelay(const Context& context, std::size_t index) const noexcept {
    if (index >= config_.followUps.size()) {
        return 0.0;
    }
    const FollowUp& owed = config_.followUps[index];
    // **No longer than a fire may wait** (`kMaxFireDelaySeconds`), as the fire's own delay is held
    // to: "1000 bars" typed for "10" kept thousands owed, each scanned every round, and the note or
    // clip on for half an hour.
    const double wait = musicalSeconds(context, owed.unit, owed.delaySeconds, owed.delayBeats);
    return std::isfinite(wait) ? std::clamp(wait, 0.0, kMaxFireDelaySeconds) : 0.0;
}

std::uint64_t Rule::followUpBeat(const Context& context, std::size_t index) const noexcept {
    if (index >= config_.followUps.size() || !context.moment || context.beats == 0) {
        return 0;
    }
    const FollowUp& owed = config_.followUps[index];
    if (owed.unit == DelayUnit::Milliseconds || !std::isfinite(owed.delayBeats) ||
        owed.delayBeats < 1.0 || owed.delayBeats > 1e6 ||
        std::floor(owed.delayBeats) != owed.delayBeats) {
        return 0;
    }
    auto beats = static_cast<std::uint64_t>(owed.delayBeats);
    if (owed.unit == DelayUnit::Bars) {
        if (context.meter == 0) {
            return 0;
        }
        beats *= context.meter;
    }
    return context.beats + beats;
}

double Rule::fireDelay(const Context& context) const noexcept {
    if (!config_.delayOn) {
        return 0.0;
    }
    const double wait =
        musicalSeconds(context, config_.delayUnit, config_.delaySeconds, config_.delayBeats);
    // Not a number is no wait: `std::clamp` hands a NaN straight back (see `Rule::setRate`).
    return std::isfinite(wait) ? std::clamp(wait, 0.0, kMaxFireDelaySeconds) : 0.0;
}

std::vector<Slot> slotLayout(const Rule::Config& config) {
    // The conditions `fire` and `buildPayload` draw under, in the order they draw.
    std::vector<Slot> slots;
    if (config.sendKind == Message::Kind::Osc) {
        for (std::size_t i = 0; i < config.segments.size(); ++i) {
            slots.push_back(Slot{SlotRole::Segment, i});
        }
        if (config.sendValue) {
            slots.push_back(Slot{SlotRole::Value});
        }
    } else if (config.sendKind == Message::Kind::Dmx) {
        const DmxSend& send = config.dmx;
        if (dmx::takesRole(send.effect)) {
            slots.push_back(Slot{SlotRole::Level});
        }
        if (dmx::takesColor(send.effect)) {
            if (send.colorMode == ColorMode::Mix) {
                slots.push_back(Slot{SlotRole::Red});
                slots.push_back(Slot{SlotRole::Green});
                slots.push_back(Slot{SlotRole::Blue});
            } else {
                slots.push_back(Slot{SlotRole::Color});
            }
        }
        if (dmx::takesClip(send.effect)) {
            slots.push_back(Slot{SlotRole::Clip});
            slots.push_back(Slot{SlotRole::Level});
        }
        if (send.effect == dmx::EffectKind::Position) {
            slots.push_back(Slot{SlotRole::Pan});
            slots.push_back(Slot{SlotRole::Tilt});
        }
    } else {
        if (sendsNumber(config.sendKind)) {
            slots.push_back(Slot{SlotRole::Number});
        }
        if (sendsValue(config.sendKind)) {
            slots.push_back(Slot{SlotRole::Value});
        }
    }
    return slots;
}

Generator::Config& slotGenerator(Rule::Config& config, const Slot& slot) noexcept {
    switch (slot.role) {
    case SlotRole::Segment:
        return config.segments[slot.segment];
    case SlotRole::Number:
        return config.number;
    case SlotRole::Level:
        return config.dmx.level;
    case SlotRole::Color:
        return config.dmx.color;
    case SlotRole::Red:
        return config.dmx.red;
    case SlotRole::Green:
        return config.dmx.green;
    case SlotRole::Blue:
        return config.dmx.blue;
    case SlotRole::Pan:
        return config.dmx.pan;
    case SlotRole::Tilt:
        return config.dmx.tilt;
    case SlotRole::Clip:
        return config.dmx.clip;
    case SlotRole::Value:
        break;
    }
    return config.value;
}

const Generator::Config& slotGenerator(const Rule::Config& config, const Slot& slot) noexcept {
    return slotGenerator(const_cast<Rule::Config&>(config), slot);
}

bool needsBeatDetection(const Rule::Config& config) noexcept {
    if ((config.trigger == Trigger::Onset || config.trigger == Trigger::IntensityChange)) {
        return true;
    }
    return config.conditionsOn && !config.conditions.allows(features::Intensity::Normal);
}

} // namespace takt4::trigger
