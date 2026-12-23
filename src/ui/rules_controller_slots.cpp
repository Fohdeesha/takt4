// `RulesController`, the edits to a rule's slots: the generator behind each number and color,
// the color picker, and the palette. The rest of the edits are in `rules_controller.cpp`,
// what is drawn from them in `rules_controller_publish.cpp`.

#include "core/dmx/liberation.hpp"
#include "core/features/intensity.hpp"
#include "core/io/utf8.hpp"
#include "core/trigger/generator.hpp"
#include "ui/model_rows.hpp"
#include "ui/native_window.hpp"
#include "ui/rule_presets.hpp"
#include "ui/rule_text.hpp"
#include "ui/rules_controller.hpp"
#include "ui/rules_editor_support.hpp"
#include "ui/window_state.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <limits>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace takt4::ui {

using namespace rule_presets;
using namespace rule_text;
using namespace rules_detail;
using trigger::Generator;
using trigger::GeneratorKind;
using trigger::Rule;

bool RulesController::slotIsClip(int slot) const {
    const Rule::Config* rule = current();
    if (rule == nullptr || slot < 0) {
        return false;
    }
    const std::vector<trigger::Slot> layout = trigger::slotLayout(*rule);
    return static_cast<std::size_t>(slot) < layout.size() &&
           layout[static_cast<std::size_t>(slot)].role == trigger::SlotRole::Clip;
}

std::optional<trigger::SlotRole> RulesController::slotRoleOf(int slot) const {
    const Rule::Config* rule = current();
    if (rule == nullptr || slot < 0) {
        return std::nullopt;
    }
    const std::vector<trigger::Slot> layout = trigger::slotLayout(*rule);
    if (static_cast<std::size_t>(slot) >= layout.size()) {
        return std::nullopt;
    }
    return layout[static_cast<std::size_t>(slot)].role;
}

std::optional<std::string> RulesController::refusalFor(int slot, std::string_view entry) const {
    const Rule::Config* rule = current();
    const std::optional<trigger::SlotRole> role = slotRoleOf(slot);
    if (rule == nullptr || !role || *role == trigger::SlotRole::Clip) {
        return std::nullopt; // a clip has its own reading
    }
    const std::string typed(trim(entry));
    // A part of the address is what an address can hold: "front wash" went into the box, and every
    // fire was thrown away.
    if (*role == trigger::SlotRole::Segment) {
        std::string spelled;
        parseValue(typed).appendTo(spelled);
        const std::string why = trigger::notInAnAddress(spelled);
        return why.empty() ? std::nullopt : std::optional<std::string>(why + ".");
    }
    // An OSC message carries text as readily as a number.
    if (rule->sendKind == trigger::Message::Kind::Osc) {
        return std::nullopt;
    }
    // **Nothing typed is not a number.** It read as 0 — so a number typed into a rule still waiting
    // for one, and rubbed out again, armed it on note 0.
    if (typed.empty()) {
        return "Nothing typed: " + slotNoun(slot) + " is needed here.";
    }
    // A color nobody can read went out as white, and the box went on showing what was typed.
    if (*role == trigger::SlotRole::Color) {
        if (dmx::parseColor(typed)) {
            return std::nullopt;
        }
        return "\"" + typed +
               "\" is not a color. A color is #ff2040, ff2040, #f24, or 255, 32, 64.";
    }
    // Everything else goes out as a number — a MIDI byte, a bend, a DMX level, a pan — and text
    // there went out as 0: note 0 for "kick", without a word.
    const trigger::Value value = parseValue(typed);
    if (value.kind() != trigger::Value::Kind::Text) {
        return outOfRange(slot, value.kind() == trigger::Value::Kind::Int
                                    ? static_cast<double>(value.asInt())
                                    : static_cast<double>(value.asFloat()));
    }
    return "\"" + typed + "\" is not a number, and " + slotNoun(slot) + " has to be one.";
}

std::string RulesController::slotNoun(int slot) const {
    const Rule::Config* rule = current();
    const std::optional<trigger::SlotRole> role = slotRoleOf(slot);
    if (rule == nullptr || !role) {
        return "a value";
    }
    switch (*role) {
    case trigger::SlotRole::Number:
        return "a " + std::string(numberLabelOf(rule->sendKind)) + " number";
    case trigger::SlotRole::Value:
        return std::string("a ") + valueLabelOf(rule->sendKind);
    case trigger::SlotRole::Color:
        return "a color, like #ff2040,";
    case trigger::SlotRole::Red:
        return "a red level";
    case trigger::SlotRole::Green:
        return "a green level";
    case trigger::SlotRole::Blue:
        return "a blue level";
    case trigger::SlotRole::Pan:
        return "a pan";
    case trigger::SlotRole::Tilt:
        return "a tilt";
    default:
        return "a level";
    }
}

std::optional<std::string> RulesController::outOfRange(int slot, double number) const {
    const Rule::Config* rule = current();
    const std::optional<trigger::SlotRole> role = slotRoleOf(slot);
    if (rule == nullptr || !role) {
        return std::nullopt;
    }
    const std::optional<int> most = trigger::slotCeiling(rule->sendKind, *role);
    if (!most || (number >= 0.0 && number <= *most && number == std::floor(number))) {
        return std::nullopt;
    }
    return spellNumber(number) + " cannot be sent: " + slotNoun(slot) +
           " is a whole number from 0 to " + std::to_string(*most) + ".";
}

std::vector<trigger::LiveSource> RulesController::liveChoices(const trigger::Slot& slot,
                                                              trigger::LiveSource on) const {
    const Rule::Config* rule = current();
    std::vector<trigger::LiveSource> choices;
    for (const trigger::LiveSource source : trigger::kLiveSources) {
        // The one it is on stays, however it got there: a list that left it out would show nothing.
        if (source == on || rule == nullptr ||
            trigger::liveSourceFits(source, rule->sendKind, slot.role)) {
            choices.push_back(source);
        }
    }
    return choices;
}

void RulesController::pickSlotShape(int slot, int shape) {
    Generator::Config* config = slotConfig(slot);
    if (config == nullptr || shape < 0 ||
        static_cast<std::size_t>(shape) >= trigger::kRampShapes.size()) {
        return;
    }
    config->shape = trigger::kRampShapes[static_cast<std::size_t>(shape)];
    commit();
}

void RulesController::setSlotRampBars(int slot, int bars) {
    typed(TypedIn::Slot, slot, 6);
    if (Generator::Config* config = slotConfig(slot)) {
        config->rampBars = static_cast<std::uint32_t>(std::max(1, bars));
        commit();
    }
}

void RulesController::setSlotRampFloat(int slot, bool asFloat) {
    if (Generator::Config* config = slotConfig(slot)) {
        config->rampFloat = asFloat;
        commit();
    }
}

void RulesController::pickSlotKind(int slot, int kind) {
    Generator::Config* config = slotConfig(slot);
    if (config == nullptr || kind < 0 ||
        static_cast<std::size_t>(kind) >= trigger::kGeneratorKinds.size()) {
        return;
    }
    const GeneratorKind picked = trigger::kGeneratorKinds[static_cast<std::size_t>(kind)];
    if ((config == paletteConfig() || slotIsClip(slot)) && !trigger::handsBackValues(picked)) {
        return; // not offered there (`color-generator-kinds`); nothing else may set it either
    }
    const GeneratorKind before = config->kind;
    config->kind = picked;
    if (before == GeneratorKind::Live && picked != GeneratorKind::Live) {
        if (Rule::Config* const was = current(); was != nullptr &&
                                                 slotRoleOf(slot) == trigger::SlotRole::Number &&
                                                 numberByLive_.erase(was->id) != 0) {
            was->numberChosen = false;
        }
    }
    // **One clip, picked: the first of the range**, not the zero a fixed generator holds by
    // default — which is clip 0-0, a clip nobody chose. One already inside the range is kept.
    if (slotIsClip(slot) && picked == GeneratorKind::Fixed) {
        const int low = std::min(config->low, config->high);
        const int high = std::max(config->low, config->high);
        if (config->fixed.kind() != trigger::Value::Kind::Int || config->fixed.asInt() < low ||
            config->fixed.asInt() > high) {
            config->fixed = trigger::Value::ofInt(low);
        }
    }

    // **A color switched to shuffle gets a palette, not a range.**
    //
    // `Generator::Config` draws from the integers 1 to 8 by default, which is right for a clip
    // index. On a color it is nonsense in both directions: the draws are numbers `dmx::parseColor`
    // cannot read, so every fire fell back to white, and the editor drew a box saying "1 - 8" over
    // a generator whose values are `#ff2040`.
    //
    // So picking shuffle, random or cycle on the color chip seeds six colors the operator
    // can then edit, which is what picking them meant.
    // **And a DMX number switched to shuffle gets that number's range.** The same default,
    // the same nonsense: a level shuffled over 1 to 8 is a lamp between 0.4 % and 3 % of full,
    // and a pan over 1 to 8 is the extreme edge of the head's own window. Only when the range
    // is still the untouched 1-8 — a range the operator has narrowed on purpose is theirs.
    if (const auto natural = slotRange(slot)) {
        fitRange(*config, *natural, std::nullopt);
    }
    // **And weights start from what the slot had.** With nothing in it a weighted draw sends 0 —
    // clip 0, a dark lamp, a note off — under a box whose example read as something typed. A number
    // still to be chosen stays empty, and the rule waits for it.
    const Rule::Config* const rule = current();
    const std::optional<trigger::SlotRole> role = slotRoleOf(slot);
    const bool waiting =
        rule != nullptr && role == trigger::SlotRole::Number && !rule->numberChosen;
    if (picked == GeneratorKind::Weighted && config->choices.empty() && !waiting) {
        std::vector<trigger::Value> had;
        const std::int64_t span = std::int64_t{config->high} - config->low + 1;
        if (before == GeneratorKind::Fixed) {
            had = {config->fixed};
        } else if ((config->pool == trigger::Pool::List || role == trigger::SlotRole::Color) &&
                   !config->values.empty()) {
            had = config->values;
        } else if (role == trigger::SlotRole::Color) {
            had = trigger::defaultPalette();
        } else if (span > 0 && span <= 16) {
            for (std::int32_t value = config->low; value <= config->high; ++value) {
                had.push_back(trigger::Value::ofInt(value));
            }
        } else {
            had = {trigger::Value::ofInt(config->low), trigger::Value::ofInt(config->high)};
        }
        for (const trigger::Value& value : had) {
            config->choices.push_back(trigger::WeightedChoice{value, 1.0});
        }
        config->noRepeatWithin = 0; // see `setSlotWeights`
    }
    // Nor a live value that is no use where it goes (`trigger::liveSourceFits`): a tempo of 128 on
    // a controller. Its share of a range is.
    if (picked == GeneratorKind::Live && rule != nullptr && role &&
        !trigger::liveSourceFits(config->source, rule->sendKind, *role)) {
        config->source = trigger::LiveSource::BpmNormalised;
    }

    if (config == paletteConfig() && trigger::takesPool(config->kind)) {
        config->pool = trigger::Pool::List;
        if (config->values.empty()) {
            std::string text;
            config->fixed.appendTo(text);
            const std::optional<dmx::Color> was = dmx::parseColor(text);
            config->values = trigger::defaultPalette();
            if (was && *was != dmx::kWhite) {
                // The color they had stays, at the front — switching to a shuffle should add
                // colors rather than replace the one already chosen.
                config->values.insert(config->values.begin(),
                                      trigger::Value::ofText(dmx::formatColor(*was)));
            }
        }
        pickedPalette_.clear();
    }
    // **A kind is not a number.** Picking "shuffle" on a MIDI number nobody had chosen marked it
    // chosen and armed the rule over the generator's default range, so it fired CC 1 to 8 at
    // 100 before a range was typed — a number nobody chose, going out through another door. The
    // number is chosen when its numbers are entered; a live value's are its source's.
    if (picked == GeneratorKind::Live) {
        const bool byLive = rule != nullptr && role == trigger::SlotRole::Number &&
                            (before == GeneratorKind::Live ? numberByLive_.contains(rule->id)
                                                           : !rule->numberChosen);
        choseSlot(slot);
        if (byLive) {
            numberByLive_.insert(rule->id);
        }
    }
    commit();
    publishSelected();
}

void RulesController::setSlotPool(int slot, bool list) {
    Generator::Config* config = slotConfig(slot);
    if (config == nullptr) {
        return;
    }
    config->pool = list ? trigger::Pool::List : trigger::Pool::Range;
    // A list switched on with nothing in it is what an operator sees the moment they tick
    // the box, and an empty list sends zero. Seeding it from the range they already had is
    // what makes the switch show them their own values rather than a blank. **A clip range
    // whatever its size**: the deck is 105 clips, and the default range, 1-1 to 21-1, is 101 of
    // them — past the 64 a number list is seeded up to, so ticking "list" on a laser rule left it
    // empty, firing clip 0-0 until a list was typed.
    if (list && config->values.empty()) {
        const std::int64_t span = static_cast<std::int64_t>(config->high) - config->low + 1;
        if (span > 0 && (span <= 64 || slotIsClip(slot))) {
            for (std::int32_t value = config->low; value <= config->high; ++value) {
                config->values.push_back(trigger::Value::ofInt(value));
            }
        } else {
            // Too many to list: its two ends, which are what the box shows how to write.
            config->values = {trigger::Value::ofInt(config->low),
                              trigger::Value::ofInt(config->high)};
        }
    }
    // Nor is the tick a number: a list seeded from the default range is not one anybody chose.
    // Entering it is.
    commit();
}

void RulesController::setSlotRange(int slot, const std::string& text) {
    typed(TypedIn::Slot, slot, 1);
    Generator::Config* config = slotConfig(slot);
    if (config == nullptr) {
        return;
    }
    // **A clip range is two clips**, "1-1 to 21-1" — the dash inside a clip's name is why it
    // cannot be split on one. Every clip between them in Liberation's deck order.
    if (slotIsClip(slot)) {
        const auto range = dmx::liberation::parseRange(text);
        if (!range) {
            setStatus("A clip range is two clips as Liberation names them, like 1-1 to 21-1: the "
                      "column, then the row (0 to 4).",
                      true);
            publishSelected();
            return;
        }
        const int from = dmx::liberation::indexOf(range->first);
        const int to = dmx::liberation::indexOf(range->second);
        config->low = std::min(from, to);
        config->high = std::max(from, to);
        choseSlot(slot);
        commit();
        return;
    }
    // A minus in front of a number is its sign (`readRange`): "-1 - 1" was 1 to 1.
    const std::optional<std::pair<double, double>> range = readRange(text);
    if (!range) {
        setStatus("A range is two numbers, like 1 - 12.", true);
        publishSelected();
        return;
    }
    // **Whole numbers**: the ends are, and "0.2 - 0.8" was taken as 0 - 0 without a word — a
    // ramp meant to sweep sent a constant nothing. A ramp's float sweeps between whole ends.
    if (range->first != std::floor(range->first) || range->second != std::floor(range->second)) {
        setStatus("A range is whole numbers, like 1 - 12 — a float ramp sweeps between them, as "
                  "0 - 1 does.",
                  true);
        publishSelected();
        return;
    }
    for (const double end : {range->first, range->second}) {
        if (const std::optional<std::string> refusal = outOfRange(slot, end)) {
            setStatus(*refusal, true);
            publishSelected();
            return;
        }
    }
    config->low = clampedInt(range->first);
    config->high = clampedInt(range->second);
    choseSlot(slot);
    commit();
}

void RulesController::setSlotValues(int slot, const std::string& text) {
    typed(TypedIn::Slot, slot, 2);
    Generator::Config* config = slotConfig(slot);
    if (config == nullptr) {
        return;
    }
    if (slotIsClip(slot)) {
        // Clips as Liberation names them, every one of them read or none: a list half-read
        // would shuffle clips the operator did not type.
        std::vector<trigger::Value> clips;
        for (const std::string_view part : split(text, ",;")) {
            if (trim(part).empty()) {
                continue;
            }
            const std::optional<trigger::Value> clip = parseClipValue(part);
            if (!clip) {
                setStatus("\"" + std::string(trim(part)) +
                              "\" is not a clip. Type them as Liberation names them, like 3-1, "
                              "7-2, 12-0.",
                          true);
                publishSelected();
                return;
            }
            clips.push_back(*clip);
        }
        // Nothing typed is no clip at all, which plays none — not a clip list to shuffle.
        if (clips.empty()) {
            setStatus("A clip list needs at least one clip, like 3-1, 7-2, 12-0 — or untick "
                      "\"list\" to play the range.",
                      true);
            publishSelected();
            return;
        }
        config->values = std::move(clips);
        config->pool = trigger::Pool::List;
        choseSlot(slot);
        commit();
        return;
    }
    // Every entry read or none, as clips are: one that cannot be sent refuses the list, rather
    // than going out as 0 or white among the ones that can.
    std::vector<trigger::Value> values;
    for (const std::string_view part : split(text, ",;")) {
        if (const std::optional<std::string> refusal = refusalFor(slot, part)) {
            setStatus(*refusal, true);
            publishSelected();
            return;
        }
        values.push_back(parseValue(part));
    }
    // A list of nothing draws 0, or white, and marked a number still to be chosen as chosen.
    if (values.empty()) {
        setStatus("A list needs at least one entry, with a comma between each.", true);
        publishSelected();
        return;
    }
    config->values = std::move(values);
    // Typing a list is saying the values come from a list, so the switch follows rather than
    // making the operator tick a box to make what they typed take effect.
    config->pool = trigger::Pool::List;
    choseSlot(slot);
    commit();
}

void RulesController::setSlotNormalise(int slot, const std::string& text) {
    typed(TypedIn::Slot, slot, 4);
    Generator::Config* config = slotConfig(slot);
    if (config == nullptr) {
        return;
    }
    const std::optional<std::pair<double, double>> range = readRange(text);
    const std::optional<double> low =
        range ? std::optional<double>(range->first) : std::nullopt;
    const std::optional<double> high =
        range ? std::optional<double>(range->second) : std::nullopt;
    if (!low || !high || !(*high > *low)) {
        setStatus("A tempo range is two numbers, the lower first, like 20 - 500.", true);
        return;
    }
    config->normaliseLow = *low;
    config->normaliseHigh = *high;
    choseSlot(slot);
    commit();
}

void RulesController::setSlotWeights(int slot, const std::string& text) {
    typed(TypedIn::Slot, slot, 3);
    Generator::Config* config = slotConfig(slot);
    if (config == nullptr) {
        return;
    }
    std::vector<trigger::WeightedChoice> choices;
    for (const std::string_view part : split(text, ",;")) {
        const std::string_view entry = trim(part);
        if (entry.empty()) {
            continue;
        }
        trigger::WeightedChoice choice;
        const std::size_t colon = entry.rfind(':');
        if (const std::optional<std::string> refusal = refusalFor(
                slot, colon != std::string_view::npos ? entry.substr(0, colon) : entry)) {
            setStatus(*refusal, true);
            publishSelected();
            return;
        }
        if (colon != std::string_view::npos) {
            const std::optional<double> weight = readNumber(trim(entry.substr(colon + 1)));
            if (!weight || *weight < 0.0) {
                setStatus("A weight is a number of 0 or more, as in 7:3 — 7 three times as often.",
                          true);
                return;
            }
            choice.value = parseValue(trim(entry.substr(0, colon)));
            // Bounded, so a sum of them stays a number the draw can divide by.
            choice.weight = std::min(*weight, 1.0e9);
        } else {
            choice.value = parseValue(entry);
        }
        if (slotIsClip(slot)) {
            const std::string_view named =
                trim(colon != std::string_view::npos ? entry.substr(0, colon) : entry);
            const std::optional<trigger::Value> clip = parseClipValue(named);
            if (!clip) {
                setStatus("\"" + std::string(named) +
                              "\" is not a clip. Type them as Liberation names them, with a "
                              "weight after each: 3-1:3, 7-2:1.",
                          true);
                publishSelected();
                return;
            }
            choice.value = *clip;
        }
        choices.push_back(choice);
    }
    if (choices.empty()) {
        setStatus("Nothing typed: a weighted draw needs its values and how often each comes up, "
                  "like 7:3, 12:1.",
                  true);
        publishSelected();
        return;
    }
    config->choices = std::move(choices);
    // **No repeat guard on a weighted draw.** The guard refuses the last value and draws again,
    // so with two values it alternates them and the weights mean nothing — measured: 7:3, 12:1
    // came out 201 to 199. A weighted generator is asked how *often* each value comes up, and
    // this row has no "no repeat" box to turn the guard off with, so it is off.
    config->noRepeatWithin = 0;
    choseSlot(slot);
    commit();
}

void RulesController::setSlotNoRepeat(int slot, int within) {
    typed(TypedIn::Slot, slot, 5);
    Generator::Config* config = slotConfig(slot);
    if (config == nullptr) {
        return;
    }
    const GeneratorKind kind = config->kind;
    config->noRepeatWithin = static_cast<std::size_t>(std::max(0, within));
    commit();
    // **Said out loud, because it has been asked twice.** A number beside the word "no
    // repeat" does not say what it guards, and what it guards is different on the two kinds
    // an operator is choosing between. On shuffle it is *not* redundant — a bag of eight
    // cannot repeat inside itself, but the last draw of one bag and the first of the next are
    // independent, so it repeats at the seam one time in eight, and that is the repeat an
    // audience sees. See `Generator::Config::noRepeatWithin`.
    if (within <= 0) {
        setStatus("Repeats allowed — including the same value twice in a row.", false);
        return;
    }
    const std::string draws = std::to_string(within) + (within == 1 ? " draw" : " draws");
    setStatus(kind == GeneratorKind::Shuffle
                  ? "Never the same as the last " + draws +
                        ". A shuffle cannot repeat inside one pass of its values; this is what "
                        "closes the join between one pass and the next."
                  : "Never the same as the last " + draws + ".",
              false);
}

void RulesController::setSlotFixed(int slot, const std::string& text) {
    typed(TypedIn::Slot, slot, 0);
    Generator::Config* config = slotConfig(slot);
    if (config == nullptr) {
        return;
    }
    trigger::Value value = parseValue(text);
    // One clip, as Liberation names it.
    if (slotIsClip(slot)) {
        const std::optional<trigger::Value> clip = parseClipValue(text);
        if (!clip) {
            setStatus("A clip is its column and its row as Liberation names it, like 21-1.", true);
            publishSelected();
            return;
        }
        value = *clip;
    }
    // A MIDI note or controller is a number. Text here would go out as note 0 — and, typed
    // into a number nobody has chosen yet, would arm the rule on it. So is every other value a
    // MIDI or DMX rule sends, and a color has to be one `dmx::parseColor` reads: "red" went
    // out as white.
    if (const std::optional<std::string> refusal = refusalFor(slot, text)) {
        setStatus(*refusal, true);
        publishSelected();
        return;
    }
    if (slotRoleOf(slot) == trigger::SlotRole::Color) {
        // Kept as the palette keeps its colors, so the box shows what will be sent.
        value = trigger::Value::ofText(dmx::formatColor(*dmx::parseColor(trim(text))));
    }
    config->fixed = value;
    // Typed, so a color's sliders follow what was typed, as the palette's do (`setPaletteHex`):
    // held, they kept the saturation and brightness the picker was last left at, and a hex
    // typed under them came back on the next drag as something else.
    pickedColors_.erase(slot);
    choseSlot(slot);
    commit();
}

void RulesController::setSlotColor(int slot, float hue, float saturation, float brightness) {
    // A picker over rows held for another set (`rowsHeld_`) is about those, not this one.
    Generator::Config* config = rowsHeld_ ? nullptr : slotConfig(slot);
    if (config == nullptr) {
        return;
    }
    const dmx::Color picked =
        dmx::fromHsv(static_cast<double>(hue), static_cast<double>(saturation) / 100.0,
                     static_cast<double>(brightness) / 100.0);
    config->fixed = trigger::Value::ofText(dmx::formatColor(picked));
    // The three numbers the picker moved, kept as they were moved rather than re-derived from
    // the color they produced. Dragging brightness to zero makes a black, and black has no
    // hue to read back — so a picker that re-derived would snap to red under the operator's
    // hand the moment they dimmed it, and again when they desaturated it.
    pickedColors_[slot] = Hsv{hue, saturation, brightness};
    // And out to the fixtures as it is dragged — see `previewColor`, which is the whole
    // difference between choosing a color and choosing a swatch.
    previewColor(picked);
    // Published in place, so the picker this drag is inside — a popup belonging to this very row
    // — stands: the crash of 2026-09-16 was that row being built again under the slider.
    commit();
}

void RulesController::setPickerOpen(bool open) {
    pickerOpen_ = open;
    if (open) {
        return;
    }
    // Rows held under it (`rowsHeld_`): what was typed in its hex box was for them, not for the
    // set loaded since, and goes with them. The rows are built for what is here now.
    if (std::exchange(rowsHeld_, false)) {
        typing_.reset();
        publishAll();
        return;
    }
    // A swatch's hex box lives in its picker, and a click outside drops the picker with the box
    // in it — before the box can say it lost the focus. What was typed there is committed now.
    commitTyping();
}

bool RulesController::holdUnderPicker(bool destroys) noexcept {
    if (!pickerOpen_ || !destroys) {
        return false;
    }
    rowsHeld_ = true;
    return true;
}

void RulesController::previewColor(dmx::Color color) {
    // **The color goes to the lamp while it is being chosen.**
    //
    // The reason is one nobody who has programmed lights will
    // argue with: `#20ff80` on a screen and `#20ff80` out of a fixture are not the same
    // color. Three LEDs, a diffuser and a wall between them, and what an operator is
    // choosing is what comes out of the *fixture* — so the picker sends it as they drag and
    // they pick against the real thing rather than against a swatch.
    //
    // The same fixtures the rule names, so the preview lands where the rule will. A rule that
    // names none is a rule that reaches nothing, which the editor already says beside the
    // fixture picker; there is nothing to preview on and nothing is sent.
    //
    // A snap, not a fade: a preview that took two bars to arrive would be a preview of
    // whatever the slider was doing two bars ago. And it is **left showing** afterwards, which
    // is what programming a light means — the next rule to fire on those fixtures takes them
    // back, and Stop's blackout clears it. PANIC does not: it freezes the lights where they
    // are, the preview with them (`DmxEngine::cancelAll`).
    const Rule::Config* rule = current();
    if (rule == nullptr || rule->sendKind != trigger::Message::Kind::Dmx) {
        return;
    }
    // And none while PANIC is engaged — the runner drops it then, so the editor says why the
    // fixtures are not following the picker.
    if (runner_.panicked()) {
        setStatus("PANIC is engaged, so the preview is not sent to the lights. Press RELEASE, "
                  "above the preset menu, first.",
                  true);
        return;
    }
    const dmx::FixtureSet mask = dmx::resolveFixtures(patch_, rule->dmx.fixtures);
    if (mask.none()) {
        return;
    }
    dmx::Payload payload;
    payload.kind = dmx::EffectKind::Color;
    payload.color = color;
    payload.durationSeconds = 0.0f;
    runner_.post(output::OutputCommand::effect(mask, payload));
}

void RulesController::pickColorMode(int index) {
    Rule::Config* rule = current();
    if (rule == nullptr || index < 0 ||
        static_cast<std::size_t>(index) >= trigger::kColorModes.size()) {
        return;
    }
    rule->dmx.colorMode = trigger::kColorModes[static_cast<std::size_t>(index)];
    commit();
    publishSelected();
}

std::optional<std::pair<int, int>> RulesController::slotRange(int slot) {
    // What the whole of this slot's range *is*, for the slots where that is a fact rather than
    // a preference: a DMX level is a byte and a pan is a percentage of the fixture's own
    // window, a velocity a byte that is a note off at 0. Nothing for an OSC message or for which
    // note, where the operator's range is the only one that means anything.
    Rule::Config* rule = current();
    if (rule == nullptr || rule->sendKind == trigger::Message::Kind::Osc || slot < 0) {
        return std::nullopt;
    }
    // By the slot's role in the one walk of the slots (`trigger::slotLayout`), rather than a walk
    // of its own beside it that had to be kept in step by hand.
    const std::vector<trigger::Slot> layout = trigger::slotLayout(*rule);
    const auto index = static_cast<std::size_t>(slot);
    if (index >= layout.size()) {
        return std::nullopt;
    }
    return naturalRange(rule->sendKind, layout[index].role);
}

std::optional<std::pair<int, int>> RulesController::naturalRange(trigger::Message::Kind kind,
                                                                 trigger::SlotRole role) noexcept {
    // None for a palette, which is a list of colors, nor for a clip, whose range is the operator's.
    const std::optional<int> most = trigger::slotCeiling(kind, role);
    if (!most || role == trigger::SlotRole::Number) {
        return std::nullopt;
    }
    return std::pair{kind == trigger::Message::Kind::MidiNote ? 1 : 0, *most};
}

void RulesController::fitRange(Generator::Config& config, std::pair<int, int> natural,
                               const std::optional<std::pair<int, int>>& was) {
    if (!trigger::takesPool(config.kind) && config.kind != GeneratorKind::Ramp &&
        config.kind != GeneratorKind::Weighted) {
        return;
    }
    // A shuffle holds a bag of every value, and a bend has more than it can: the ones around
    // its rest, rather than the first 4096, which are all of it bent nearly right down.
    const auto held = [](std::pair<int, int> range) {
        if (std::int64_t{range.second} - range.first < Generator::kMaxRangeSize) {
            return range;
        }
        const auto middle =
            static_cast<std::int32_t>((std::int64_t{range.first} + range.second + 1) / 2);
        const std::int32_t low = middle - Generator::kMaxRangeSize / 2;
        return std::pair{low, low + Generator::kMaxRangeSize - 1};
    };
    std::pair<int, int> range{config.low, config.high};
    if (range == std::pair{1, 8} || (was && (range == *was || range == held(*was)))) {
        range = natural;
    }
    if (config.kind == GeneratorKind::Shuffle) {
        range = held(range);
    }
    config.low = range.first;
    config.high = range.second;
}

trigger::Generator::Config* RulesController::paletteConfig() noexcept {
    Rule::Config* rule = current();
    if (rule == nullptr || rule->sendKind != trigger::Message::Kind::Dmx ||
        !dmx::takesColor(rule->dmx.effect) || rule->dmx.colorMode != trigger::ColorMode::Palette) {
        return nullptr;
    }
    return &rule->dmx.color;
}

void RulesController::addPaletteColor() {
    Generator::Config* config = paletteConfig();
    if (config == nullptr) {
        return;
    }
    // Adding a color is saying the color comes from a list, so the pool follows — the same
    // reasoning `setSlotValues` gives, and without it the first + on a fixed color would add
    // an entry to a list nothing draws from.
    config->pool = trigger::Pool::List;
    if (config->kind == GeneratorKind::Fixed) {
        // The color that was showing becomes the palette's first entry rather than being
        // thrown away, and the kind becomes the one an operator adding a second color means.
        config->values.clear();
        std::string text;
        config->fixed.appendTo(text);
        if (const auto parsed = dmx::parseColor(text)) {
            config->values.push_back(trigger::Value::ofText(dmx::formatColor(*parsed)));
        }
        config->kind = GeneratorKind::Shuffle;
    }
    if (config->values.empty()) {
        config->values = trigger::defaultPalette();
    } else {
        // A new swatch is white, which is unmistakably "I have not picked this yet" — a
        // duplicate of the last one would look like the + had done nothing.
        config->values.push_back(trigger::Value::ofText(dmx::formatColor(dmx::kWhite)));
    }
    commit();
    publishSelected();
}

void RulesController::removePaletteColor(int index) {
    Generator::Config* config = rowsHeld_ ? nullptr : paletteConfig(); // see `setSlotColor`
    if (config == nullptr || index < 0 ||
        static_cast<std::size_t>(index) >= config->values.size()) {
        return;
    }
    config->values.erase(config->values.begin() + index);
    rowRemoved(TypedIn::Palette, index);
    pickedPalette_.clear(); // every entry after this one has moved
    // **No picker is open now**, whichever swatch this was. REMOVE is inside the picker and
    // closes it first, and any other click would have closed an open one on its way in. The
    // swatch's own watcher says so for every swatch but the last: the last one's element goes
    // at once, the watcher with it, and the editor held every rebuild for good.
    pickerOpen_ = false;
    commit();
    publishSelected();
}

void RulesController::setPaletteColor(int index, float hue, float saturation, float brightness) {
    Generator::Config* config = rowsHeld_ ? nullptr : paletteConfig(); // see `setSlotColor`
    if (config == nullptr || index < 0 ||
        static_cast<std::size_t>(index) >= config->values.size()) {
        return;
    }
    const dmx::Color picked =
        dmx::fromHsv(static_cast<double>(hue), static_cast<double>(saturation) / 100.0,
                     static_cast<double>(brightness) / 100.0);
    config->values[static_cast<std::size_t>(index)] =
        trigger::Value::ofText(dmx::formatColor(picked));
    // The sliders as they were dragged, for the reason `setSlotColor` gives at length: a
    // black has no hue to read back, so re-deriving them would snap the picker to red.
    pickedPalette_[index] = Hsv{hue, saturation, brightness};
    previewColor(picked);
    // In place, as in `setSlotColor`: a row a slider is driving is a row whose element must
    // survive, and a popup inside it with it.
    commit();
    publishSelected();
}

void RulesController::setPaletteHex(int index, const std::string& text) {
    typed(TypedIn::Palette, index, 0);
    Generator::Config* config = rowsHeld_ ? nullptr : paletteConfig(); // see `setSlotColor`
    if (config == nullptr || index < 0 ||
        static_cast<std::size_t>(index) >= config->values.size()) {
        return;
    }
    const std::optional<dmx::Color> parsed = dmx::parseColor(text);
    if (!parsed) {
        setStatus("A color is #ff2040, ff2040, #f24, or 255, 32, 64.", true);
        publishSelected();
        return;
    }
    config->values[static_cast<std::size_t>(index)] =
        trigger::Value::ofText(dmx::formatColor(*parsed));
    pickedPalette_.erase(index); // typed, so the sliders should follow what was typed
    commit();
    publishSelected();
}

void RulesController::pickSlotLive(int slot, int source) {
    Generator::Config* config = slotConfig(slot);
    const Rule::Config* rule = current();
    if (config == nullptr || rule == nullptr || source < 0) {
        return;
    }
    const std::vector<trigger::LiveSource> choices =
        liveChoices(trigger::slotLayout(*rule)[static_cast<std::size_t>(slot)], config->source);
    if (static_cast<std::size_t>(source) >= choices.size()) {
        return;
    }
    config->source = choices[static_cast<std::size_t>(source)];
    choseSlot(slot);
    commit();
}

} // namespace takt4::ui
