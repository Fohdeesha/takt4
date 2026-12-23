// `RulesController`, the half that draws: what the window shows of the rule list, the rule
// picked, its slots, follow-ups, routing, lighting and firing. The edits are in
// `rules_controller.cpp` and `rules_controller_slots.cpp`.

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
#include <bit>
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

void RulesController::publishPalette() {
    if (rowsHeld_) {
        return; // under an open picker, until it closes
    }
    const Generator::Config* config = paletteConfig();
    if (config == nullptr || !trigger::takesPool(config->kind)) {
        // Hiding the palette takes its swatches, and the picker one of them owns, away.
        if (holdUnderPicker(paletteRows_.model()->row_count() > 0)) {
            return;
        }
        // A fixed color has its own swatch on the slot row; there is no palette to show.
        paletteRows_.clear();
        window_->set_palette_shown(false);
        return;
    }
    window_->set_palette_shown(true);

    std::vector<PaletteEntry> rows;
    rows.reserve(config->values.size());
    for (std::size_t i = 0; i < config->values.size(); ++i) {
        std::string text;
        config->values[i].appendTo(text);
        // What could not be read is shown as white and says so in its own box, which is the
        // same answer `Rule::buildPayload` gives the wire — the editor must not show a color
        // the fire would not send.
        const dmx::Color color = dmx::parseColor(text).value_or(dmx::kWhite);
        PaletteEntry row{};
        row.swatch = slint::Color::from_rgb_uint8(color.r, color.g, color.b);
        row.hex = shared(dmx::formatColor(color));
        const auto held = pickedPalette_.find(static_cast<int>(i));
        if (held != pickedPalette_.end()) {
            row.hue = held->second.hue;
            row.sat = held->second.saturation;
            row.val = held->second.brightness;
        } else {
            double hue = 0.0;
            double saturation = 1.0;
            double value = 1.0;
            dmx::toHsv(color, hue, saturation, value);
            row.hue = static_cast<float>(hue);
            row.sat = static_cast<float>(saturation * 100.0);
            row.val = static_cast<float>(value * 100.0);
        }
        rows.push_back(std::move(row));
    }
    // **In place, always**: a swatch the operator is dragging is a row that moves on every pixel,
    // and its picker is a popup inside it — the crash of 2026-09-16 was this repeater built again
    // under the slider. Nothing here sets its own value, so nothing has to be. Fewer rows than
    // are on screen waits for an open picker to close: one of the rows erased may own it.
    if (holdUnderPicker(rows.size() < paletteRows_.model()->row_count())) {
        return;
    }
    paletteRows_.write(rows);
}

void RulesController::publishAll() {
    publishList();
    publishSelected();
    publishSlots();
    publishLog();
    window_->set_selected(selected_);
}

std::uint64_t RulesController::firesOf(std::string_view ruleId) const {
    const auto at = firesSeen_.find(std::string(ruleId));
    return at == firesSeen_.end() ? 0 : at->second;
}

void RulesController::setTimingSource(std::string name) {
    if (name == timingSource_) {
        return;
    }
    timingSource_ = std::move(name);
    publishTriggerNames();
    publishList();
}

std::string RulesController::problemOf(const Rule::Config& config) const {
    std::string problem = Rule(config).problem();
    if (problem.empty() && !timingSource_.empty() && trigger::needsBeatDetection(config)) {
        problem = "timing comes from " + timingSource_ + " \xE2\x80\x94 needs beat detection";
    }
    return problem;
}

void RulesController::publishTriggerNames() {
    auto triggers = std::make_shared<slint::VectorModel<slint::SharedString>>();
    for (const trigger::Trigger which : trigger::kTriggers) {
        std::string label(trigger::labelOf(which));
        // Offered still — a rule set up for the next audio set is worth having — and said.
        if (!timingSource_.empty() &&
            (which == trigger::Trigger::Onset || which == trigger::Trigger::IntensityChange)) {
            label += " (needs beat detection)";
        }
        triggers->push_back(shared(label));
    }
    window_->set_trigger_names(triggers);
}

void RulesController::publishList() {
    std::vector<RuleRow> rows;
    rows.reserve(rules_.size());
    for (const Rule::Config& config : rules_) {
        // Built rather than read from the runner: `OutputRunner::triggers()` is the output
        // thread's and is safe to read only while it is stopped. A `Rule` costs a few
        // generators to construct and this runs on a list of a handful, once per edit.
        RuleRow row{};
        row.name = shared(config.name);
        row.enabled = config.enabled;
        row.problem = shared(problemOf(config));
        row.nowhere =
            shared(config.enabled ? reachesNothing(config, targets_, patch_) : std::string());
        // By id, so a rule deleted from the middle does not hand its count to the one that
        // moves up into its place. See `firesSeen_`.
        row.fires = static_cast<int>(firesOf(config.id));
        row.chosen = rows.size() < chosen_.size() && chosen_[rows.size()];
        // The dot's ring: the live mute, from this class's own mirror (see `mutedSeen_`).
        const auto muted = mutedSeen_.find(config.id);
        row.muted = muted != mutedSeen_.end() && muted->second;
        row.armed = !ruleArmedOn_.empty() && config.id == ruleArmedOn_;
        rows.push_back(std::move(row));
    }
    // And the card's own line for the one being edited, from the same `Rule` — here rather than
    // only in `publishSelected`, because `commit` does not call that and nearly every edit that
    // changes whether a rule can fire goes through `commit`.
    window_->set_rule_problem(selected_ >= 0 && static_cast<std::size_t>(selected_) < rows.size()
                                  ? rows[static_cast<std::size_t>(selected_)].problem
                                  : slint::SharedString(""));
    // In place: this runs on the redraw timer whenever a rule fires, and the fire counts
    // move on every beat. See `writeRows`.
    writeRows(*listModel_, rows);
}

void RulesController::publishSelected() {
    const Rule::Config* rule = current();
    window_->set_selected(selected_);
    if (rule == nullptr) {
        // No rule picked: every control dashed and switched off, and the name box says what to
        // do — the markup's `none`.
        window_->set_rule_name(slint::SharedString(""));
        window_->set_rule_id(slint::SharedString(""));
        window_->set_rule_enabled(false);
        window_->set_rule_muted(false);
        window_->set_rule_rate(slint::SharedString(""));
        window_->set_can_halve(false);
        window_->set_rule_problem(slint::SharedString(""));
        window_->set_address(slint::SharedString(""));
        window_->set_conditions_on(false);
        window_->set_beat_of_bar_shown(false);
        window_->set_beat_of_bar_note(slint::SharedString(""));
        window_->set_delay_on(false);
        window_->set_remote_osc(slint::SharedString(""));
        // And what the rule's own controls showed, emptied: dashed, they went on showing the
        // deleted rule's — "bars · every 4", "Resolume 7 — clip", "reaches 1 output".
        window_->set_trigger_index(-1);
        window_->set_trigger_takes_every(false);
        window_->set_trigger_takes_pulses(false);
        window_->set_trigger_takes_cooldown(false);
        window_->set_send_index(-1);
        window_->set_host_preset_index(-1);
        window_->set_outputs_available(slint::SharedString(""));
        window_->set_sends_osc(false);
        window_->set_sends_midi(false);
        window_->set_sends_dmx(false);
        publishFollowUps();
        publishSummaries();
        publishRemote();
        return;
    }
    window_->set_rule_name(shared(rule->name));
    window_->set_rule_id(shared(rule->id));
    window_->set_rule_enabled(rule->enabled);
    window_->set_rule_problem(shared(problemOf(*rule)));

    const auto triggerIndex =
        std::find(trigger::kTriggers.begin(), trigger::kTriggers.end(), rule->trigger) -
        trigger::kTriggers.begin();
    window_->set_trigger_index(static_cast<int>(triggerIndex));
    window_->set_trigger_takes_every(trigger::takesEvery(rule->trigger));
    window_->set_every(static_cast<int>(rule->every));
    window_->set_trigger_takes_pulses(trigger::takesPulses(rule->trigger));
    window_->set_pulses(static_cast<int>(rule->pulses));
    publishBeatOfBar(*rule);
    // A's wait: its tick, its unit, and its amount in that unit — not while it is being typed in.
    window_->set_delay_on(rule->delayOn);
    window_->set_delay_unit(static_cast<int>(
        std::find(trigger::kDelayUnits.begin(), trigger::kDelayUnits.end(), rule->delayUnit) -
        trigger::kDelayUnits.begin()));
    if (!typingInto(kDelayBox)) {
        window_->set_delay_amount(shared(rule->delayUnit == trigger::DelayUnit::Milliseconds
                                             ? spellNumber(rule->delaySeconds * 1000.0)
                                             : spellNumber(rule->delayBeats)));
    }
    // A's cooldown: live for the triggers that come in bursts, switched off for the rest — where
    // the engine ignores it too (`trigger::takesCooldown`).
    window_->set_trigger_takes_cooldown(trigger::takesCooldown(rule->trigger));

    // The rule's routing, and what it currently reaches. Both are needed: the first is what
    // the rule names and the second is whether this rig has it, which is the one question a
    // preset from another rig raises.
    publishOutputChoices();
    window_->set_outputs_available(
        shared(describeRouting(rule->sendKind, rule->outputs, targets_)));

    window_->set_conditions_on(rule->conditionsOn);
    window_->set_min_confidence(static_cast<float>(rule->conditions.minConfidence));
    window_->set_allow_calm(rule->conditions.allows(features::Intensity::Calm));
    window_->set_allow_normal(rule->conditions.allows(features::Intensity::Normal));
    window_->set_allow_intense(rule->conditions.allows(features::Intensity::Intense));
    window_->set_probability(static_cast<float>(rule->conditions.probability));
    // Spelled here rather than by the markup, because both boxes are two-way bound and so the
    // property holds *text* — see `bpm-field`, where the one-way version's failure is written
    // down. `spellNumber` so a range reads "70 - 140" and not "70.000000 - 140.000000".
    //
    // And so writing one writes over what is being typed in it. Every action commits that first
    // (`commitTyping`), so this skips only a republish from outside — the main window's outputs
    // or patch changing — which would otherwise take the keystrokes out from under the operator.
    if (!typingInto(kBpmRangeBox)) {
        window_->set_bpm_range(shared(spellNumber(rule->conditions.minBpm) + " - " +
                                      spellNumber(rule->conditions.maxBpm)));
    }
    if (!typingInto(kCooldownBox)) {
        window_->set_cooldown_ms(shared(spellNumber(rule->cooldownSeconds * 1000.0)));
    }

    const auto sendIndex =
        std::find(trigger::kMessageKinds.begin(), trigger::kMessageKinds.end(), rule->sendKind) -
        trigger::kMessageKinds.begin();
    window_->set_send_index(static_cast<int>(sendIndex));
    window_->set_sends_osc(rule->sendKind == trigger::Message::Kind::Osc);
    // Three families now rather than two, so "not OSC" is no longer "MIDI": the channel
    // spinner has to stay off a lighting rule, which has no channel at all.
    window_->set_sends_midi(trigger::isMidi(rule->sendKind));
    publishDmx();
    if (!typingInto(kAddressBox)) {
        window_->set_address(shared(rule->address));
    }
    // Which preset this address is, so the picker describes the rule in front of it rather
    // than the last thing anybody clicked in it.
    window_->set_host_preset_index(presetOf(rule->address));
    window_->set_channel(rule->channel);
    window_->set_send_value(rule->sendValue);

    // The live gestures, from this class's own mirror — the output thread's rules are not safe
    // to read while it runs. See `mutedSeen_`.
    const auto muted = mutedSeen_.find(rule->id);
    window_->set_rule_muted(muted != mutedSeen_.end() && muted->second);
    publishRate(*rule);

    publishFollowUps();
    publishSummaries();
    publishRemote();
    // E's OSC addresses, which hold the rule's id: here, where the rule on screen changes, and not
    // in `publishRemote`, which every round runs — the prefix comes from the runner's snapshot, a
    // copy of every output and fixture, and it cannot change while takt4 runs.
    window_->set_remote_osc(shared("over OSC, while the main window listens: " +
                                   runner_.snapshot().oscPrefix + "/ctl/rule/" + rule->id +
                                   "/ then enable 0|1 \xC2\xB7 mute 0|1 \xC2\xB7 halve (\xC3\xB7"
                                   "2) "
                                   "\xC2\xB7 double (\xC3\x97"
                                   "2) \xC2\xB7 reset \xC2\xB7 rate and a "
                                   "number"));
}

void RulesController::publishRemote() {
    // Every path to another rule on screen comes through here — a pick, an add, a delete, a set
    // loaded — and so does every round.
    keepLearnOnShowing();
    window_->set_remote_midi_on(midi_ != nullptr && midi_->running());
    const Rule::Config* rule = current();
    if (rule == nullptr) {
        remoteRows_.write({});
        window_->set_remote_summary(slint::SharedString(""));
        return;
    }
    const std::vector<control::MidiBinding> bindings =
        midi_ != nullptr ? midi_->bindings() : std::vector<control::MidiBinding>{};
    const std::optional<control::ControlTarget> armed =
        midi_ != nullptr ? midi_->learning() : std::nullopt;
    std::vector<RemoteRow> rows;
    std::string summary;
    for (const RemoteVerb& verb : kRemoteVerbs) {
        const control::ControlTarget target(verb.action, rule->id);
        std::string bound;
        for (const control::MidiBinding& binding : bindings) {
            if (binding.target == target) {
                bound += (bound.empty() ? "" : ", ") + control::describeControl(binding);
            }
        }
        RemoteRow row{};
        row.label = slint::SharedString(verb.label);
        row.armed = armed == target;
        row.bound = !bound.empty();
        row.words = row.armed || bound.empty();
        row.reading = shared(row.armed       ? std::string("waiting for a control\xE2\x80\xA6")
                             : bound.empty() ? std::string("not bound")
                                             : bound);
        rows.push_back(row);
        if (!bound.empty()) {
            summary +=
                (summary.empty() ? "" : "  \xC2\xB7  ") + std::string(verb.label) + ": " + bound;
        }
    }
    remoteRows_.write(rows);
    window_->set_remote_summary(
        shared(summary.empty() ? std::string("no MIDI control bound") : summary));
}

void RulesController::publishBeatOfBar(const Rule::Config& rule) {
    // Where it changes something: a bar's beat, and the beat a count of more than one is laid
    // from. Every single beat is every beat from whichever, so it is not offered there.
    const bool beats = rule.trigger == trigger::Trigger::Beat;
    window_->set_beat_of_bar_shown(trigger::takesBeatOfBar(rule.trigger) &&
                                   (!beats || rule.every > 1));
    window_->set_beat_of_bar(static_cast<int>(rule.onBeat));
    window_->set_beat_of_bar_word(slint::SharedString(beats ? "from beat" : "on beat"));
    window_->set_beat_of_bar_after(slint::SharedString(beats ? "of the bar" : ""));
    // A bar of four has no fifth beat; a rule on one fires only in the longer bars, and says so
    // rather than looking like a rule that is broken.
    window_->set_beat_of_bar_note(
        !beats && rule.trigger == trigger::Trigger::Bar && rule.onBeat > 4
            ? shared("only in bars of " + std::to_string(rule.onBeat) + " beats or more")
            : slint::SharedString(""));
}

double RulesController::rateOf(const Rule::Config& rule) const {
    const auto rate = rateSeen_.find(rule.id);
    return rate == rateSeen_.end() ? 1.0 : rate->second;
}

void RulesController::publishRate(const Rule::Config& rule) {
    const double rate = rateOf(rule);
    window_->set_rule_rate(shared(describeRate(rule, rate)));
    window_->set_can_halve(steppedEvery(rule, rate) > 1);
    window_->set_euclid_pattern(shared(spellEuclid(rule, rate)));
}

void RulesController::publishSummaries() {
    const Rule::Config* rule = current();
    if (rule == nullptr) {
        window_->set_when_summary(slint::SharedString(""));
        window_->set_only_if_summary(slint::SharedString(""));
        window_->set_send_summary(slint::SharedString(""));
        window_->set_then_summary(slint::SharedString(""));
        return;
    }
    window_->set_when_summary(shared(describeWhen(*rule, rateOf(*rule))));
    window_->set_only_if_summary(shared(describeOnlyIf(*rule)));
    window_->set_send_summary(shared(describeSend(*rule, targets_, patch_)));
    window_->set_then_summary(shared(describeThen(*rule)));
}

void RulesController::publishFollowUps() {
    const Rule::Config* rule = current();
    if (rule == nullptr) {
        followRows_.clear();
        followsBuiltFor_.clear();
        followKinds_.clear();
        followRelease_.clear();
        window_->set_can_add_follow_up(false);
        return;
    }
    // Another rule's rows are built from nothing, as the chips are (`slotsBuiltFor_`). The boxes
    // on them no longer go deaf, so nothing else rebuilds them — and a box that had the keyboard
    // would go on holding what was typed for the rule before, over this one's value, and commit
    // it into this one when it let go.
    if (rule->id != followsBuiltFor_) {
        followRows_.clear();
        followsBuiltFor_ = rule->id;
    }

    // What a follow-up on *this* rule may be, and the two things left out of it.
    //
    // Kinds on the far side of the OSC/MIDI divide go, because `Rule::followUpsFor` would
    // drop them — a MIDI follow-up to an OSC rule has no channel or note to inherit — and
    // offering a choice that does nothing is worse than not offering it. `pickSend` turns any
    // that a change of send kind stranded into releases, so no row can name one.
    //
    // And OSC goes, because on an OSC rule it *is* the first entry: the same address with a
    // different argument is what a release means, so the two would behave identically. DMX
    // goes for the same reason on a lighting rule: a DMX follow-up with no effect of its own —
    // and nothing here can give it one — is exactly the release, so the list offered "release"
    // and "DMX" and both did the same thing. A MIDI kind matching the rule's own is a different
    // matter and stays — it carries a number of its own where a release inherits the one that
    // fired, which is a real second gesture.
    std::vector<trigger::Message::Kind> allowed;
    for (const trigger::Message::Kind kind : trigger::kMessageKinds) {
        if (kind != trigger::Message::Kind::Osc && kind != trigger::Message::Kind::Dmx &&
            trigger::followUpFits(kind, rule->sendKind)) {
            allowed.push_back(kind);
        }
    }
    // **"release", and what it releases.** It is the default, and the only entry that can
    // follow a *drawn* number, since the note to let go of is the one the shuffle picked —
    // which is exactly the thing a rig went looking for and did not find: it read the bare
    // word "release" as some other gesture, picked the explicit note off, and found a box
    // demanding one fixed note. The entry now says what it inherits, so the dynamic one is the
    // one that looks dynamic.
    const std::string release = releaseLabelOf(rule->sendKind);
    if (allowed != followKinds_ || release != followRelease_) {
        followKinds_ = allowed;
        followRelease_ = release;
        auto labels = std::make_shared<slint::VectorModel<slint::SharedString>>();
        labels->push_back(shared(release));
        for (const trigger::Message::Kind kind : followKinds_) {
            labels->push_back(shared(std::string(trigger::labelOf(kind))));
        }
        window_->set_follow_kinds(labels);
    }
    window_->set_can_add_follow_up(rule->followUps.size() < trigger::kMaxFollowUps);

    std::vector<FollowRow> rows;
    rows.reserve(rule->followUps.size());
    for (const trigger::FollowUp& entry : rule->followUps) {
        FollowRow row{};
        int choice = 0;
        if (entry.kind) {
            const auto at = std::find(followKinds_.begin(), followKinds_.end(), *entry.kind);
            // A kind the rule can no longer reach — the send kind was changed under it — reads
            // as a release, which is what it will actually behave as (`followUpFits` drops it,
            // and a release is what the row then means). The configuration is left alone until
            // the operator touches the row, so switching kinds back restores what they had.
            choice = at == followKinds_.end() ? 0 : static_cast<int>(at - followKinds_.begin()) + 1;
        }
        row.kind_index = choice;
        // A release inherits the fired message's number, so it has none of its own to show.
        row.takes_number = entry.kind && trigger::sendsNumber(*entry.kind);
        row.number_label = shared(row.takes_number ? numberLabelOf(*entry.kind) : "");
        row.number = entry.number;
        row.takes_value = !entry.kind || trigger::sendsValue(*entry.kind) ||
                          *entry.kind == trigger::Message::Kind::Osc;
        // Except the release of a move, which is skipped whole: a level box beside it would
        // be a setting that does nothing. The summary says why.
        if (!entry.kind && rule->sendKind == trigger::Message::Kind::Dmx &&
            dmx::takesMovement(rule->dmx.effect)) {
            row.takes_value = false;
        }
        // And of a clip, whose release is no clip whatever the box says (`Rule::followUpsFor`).
        if (!entry.kind && rule->sendKind == trigger::Message::Kind::Dmx &&
            dmx::takesClip(rule->dmx.effect)) {
            row.takes_value = false;
        }
        // Named for whatever the row resolves to, which for a release is the *released* kind
        // and not the rule's: a note on's release carries a release velocity, and a box
        // holding a bare 0 had an operator asking what it was.
        row.value_label =
            shared(valueLabelOf(entry.kind ? *entry.kind : releasedAs(rule->sendKind)));
        row.value = shared(spellValue(entry.value));
        const auto unitIndex =
            std::find(trigger::kDelayUnits.begin(), trigger::kDelayUnits.end(), entry.unit) -
            trigger::kDelayUnits.begin();
        row.unit = static_cast<int>(unitIndex);
        row.delay = shared(entry.unit == trigger::DelayUnit::Milliseconds
                               ? spellNumber(entry.delaySeconds * 1000.0)
                               : spellNumber(entry.delayBeats));
        row.summary = shared(describeFollowUp(entry, *rule));
        rows.push_back(std::move(row));
    }

    // In place: no control on these rows sets its own value, so none goes deaf and no row is built
    // again — which took the box the operator had just tabbed into down with it.
    followRows_.write(rows);
}

void RulesController::publishOutputChoices() {
    const Rule::Config* rule = current();
    if (rule == nullptr) {
        choiceRows_.clear();
        window_->set_outputs_all(false);
        window_->set_outputs_summary(slint::SharedString(""));
        return;
    }

    const auto ids = rule->outputs;
    const auto routed = [&ids](const std::string& id) {
        return std::find(ids.begin(), ids.end(), id) != ids.end();
    };

    std::vector<OutputChoice> rows;
    rows.reserve(targets_.size() + ids.size());
    for (const output::OutputTarget& target : targets_) {
        // **Only the targets this rule's kind can actually reach.** See `targetTakes`: a MIDI
        // rule ticked against an OSC target sends nothing, and nothing routes to an Art-Net
        // node by name at all. A target this rule *names* but cannot reach is still listed,
        // below, as a name that reaches nothing — which is the truth and is how it gets
        // un-ticked.
        if (!targetTakes(rule->sendKind, target)) {
            continue;
        }
        OutputChoice row{};
        row.key = shared(target.id);
        row.name = shared(target.name);
        row.chosen = routed(target.id);
        row.missing = false;
        rows.push_back(std::move(row));
    }
    // Outputs this rule is routed to that the rig no longer has, and ones it has that this
    // kind cannot reach — a rule switched from OSC to MIDI while still routed to an OSC target.
    // Listed rather than dropped, because the outcome is the same either way: the rule holds
    // it and it reaches nothing, and the list is where that is seen and un-ticked.
    for (const std::string& id : ids) {
        const output::OutputTarget* const target = output::findTarget(targets_, id);
        if (target == nullptr || !targetTakes(rule->sendKind, *target)) {
            OutputChoice row{};
            row.key = shared(id);
            row.name = shared(target != nullptr ? target->name : std::string("an output that is gone"));
            row.chosen = true;
            row.missing = true;
            rows.push_back(std::move(row));
        }
    }

    // In place. These were std tick boxes, which drop their binding the moment they are clicked —
    // so after routing one rule to "lights", every rule picked afterwards showed it ticked. The
    // list's ticks are drawn from the rows now and never tick themselves.
    choiceRows_.write(rows);

    std::vector<std::string> shown;
    for (const std::string& id : ids) {
        const output::OutputTarget* const target = output::findTarget(targets_, id);
        shown.push_back(target != nullptr ? target->name : std::string("an output that is gone"));
    }
    window_->set_outputs_all(ids.empty());
    window_->set_outputs_summary(shared(ids.empty() ? "every output" : join(shown)));
}

void RulesController::publishFixtureChoices() {
    const Rule::Config* rule = current();
    if (rule == nullptr) {
        fixtureRows_.clear();
        window_->set_fixtures_summary(slint::SharedString(""));
        window_->set_fixtures_available(slint::SharedString(""));
        window_->set_fixtures_list_note(slint::SharedString(""));
        window_->set_fixtures_reaches_nothing(false);
        return;
    }

    const std::vector<std::string>& aims = rule->dmx.fixtures;
    const auto aimed = [&aims](const std::string& key) {
        return std::find(aims.begin(), aims.end(), key) != aims.end();
    };

    std::vector<OutputChoice> rows;
    rows.reserve(patch_.size() + aims.size());
    // Groups first, because aiming at "heads" is what an operator reaches for and a list that
    // buried it under six fixture names would hide the useful half. Each group once, in the
    // order the patch introduces it.
    std::vector<std::string> groups;
    for (const dmx::Fixture& fixture : patch_) {
        if (fixture.group.empty() ||
            std::find(groups.begin(), groups.end(), fixture.group) != groups.end()) {
            continue;
        }
        groups.push_back(fixture.group);
        OutputChoice row{};
        row.key = shared(fixture.group); // a group is its label; see `dmx::Fixture::group`
        row.name = shared(fixture.group);
        row.chosen = aimed(fixture.group);
        row.missing = false;
        rows.push_back(std::move(row));
    }
    // Only the first `dmx::kMaxRoutableFixtures` (512): a rule carries its fixtures as a bit
    // each, and `dmx::resolveFixtures` reaches no further, so a tick past them would look like
    // aiming and reach nothing. The patch editor says as much when one past the last is added.
    const std::size_t reachable = std::min(patch_.size(), dmx::kMaxRoutableFixtures);
    for (std::size_t i = 0; i < reachable; ++i) {
        const dmx::Fixture& fixture = patch_[i];
        OutputChoice row{};
        row.key = shared(fixture.id);
        row.name = shared(fixture.name);
        row.chosen = aimed(fixture.id);
        row.missing = false;
        rows.push_back(std::move(row));
    }
    // What this rule aims at that the patch has no fixture or group for — a fixture since
    // deleted, or a group label no fixture carries any more. Listed rather than dropped, so
    // the routing that reaches nothing is seen and can be un-ticked.
    for (const std::string& key : aims) {
        const bool here = std::find(groups.begin(), groups.end(), key) != groups.end() ||
                          dmx::findFixture(patch_, key) != nullptr;
        if (!here) {
            OutputChoice row{};
            row.key = shared(key);
            // A group's label reads as itself; a fixture's id means nothing to anybody.
            row.name = shared(key.rfind("f-", 0) == 0 ? std::string("a fixture that is gone") : key);
            row.chosen = true;
            row.missing = true;
            rows.push_back(std::move(row));
        }
    }

    // In place, for the reason `publishOutputChoices` gives.
    fixtureRows_.write(rows);

    std::vector<std::string> shown;
    for (const std::string& key : aims) {
        const dmx::Fixture* const fixture = dmx::findFixture(patch_, key);
        shown.push_back(fixture != nullptr ? fixture->name
                        : key.rfind("f-", 0) == 0 ? std::string("a fixture that is gone")
                                                  : key);
    }
    // 176 px in Archivo 15, where the closed field has 198: "nothing — this rule sends nowhere" was
    // 232, and was only ever seen cut off.
    window_->set_fixtures_summary(shared(aims.empty() ? "nothing — sends nowhere" : join(shown)));
    // What the rule actually reaches on *this* rig, in fixtures. The count matters: "heads"
    // reaching three fixtures and "heads" reaching none look identical in a list of ticks. **Only
    // what is in the show**: a fixture the patch editor has left out is sent nothing, and was
    // counted as reached, so a rule aimed at nothing else said it reached them.
    const dmx::FixtureSet targeted = dmx::resolveFixtures(patch_, aims);
    // **And of those, the ones the effect can do anything on** (`dmx::effectReaches`): a color
    // swept over dimmers, or a movement aimed at pars, read "reaches 2 fixtures" and did nothing.
    const bool lighting = rule->sendKind == trigger::Message::Kind::Dmx;
    std::size_t reached = 0;
    std::size_t off = 0;
    std::size_t unable = 0;
    for (std::size_t i = 0; i < patch_.size() && i < dmx::kMaxRoutableFixtures; ++i) {
        if (!targeted.test(i)) {
            continue;
        }
        if (!patch_[i].enabled) {
            ++off;
        } else if (lighting && !dmx::effectReaches(patch_[i], rule->dmx.effect, rule->dmx.heads)) {
            ++unable;
        } else {
            ++reached;
        }
    }
    // What the rest lack, said of one or of several.
    const bool moving = lighting && dmx::takesMovement(rule->dmx.effect);
    const auto lack = [&](std::size_t count) -> std::string {
        if (moving) {
            return rule->dmx.heads != 0 ? "cannot move the heads ticked" : "cannot move";
        }
        return count == 1 ? "has no color channel" : "have no color channel";
    };
    std::string available;
    if (aims.empty()) {
        available = "pick at least one — a DMX rule with no fixtures does nothing";
    } else if (reached == 0 && unable > 0) {
        available = std::string(unable == 1 ? "its fixture " : "its fixtures ") + lack(unable) +
                    " — this reaches nothing";
    } else if (reached == 0) {
        available =
            off > 0 ? "its fixtures are left out of the show" : "reaches nothing on this rig";
    } else {
        available =
            "reaches " + std::to_string(reached) + (reached == 1 ? " fixture" : " fixtures") +
            (unable > 0 ? ", " + std::to_string(unable) + " " + lack(unable) : std::string{}) +
            (off > 0 ? ", " + std::to_string(off) + " left out" : std::string{});
        // And their heads, for a movement aimed at fixtures with more than one: "2 heads each".
        if (rule->sendKind == trigger::Message::Kind::Dmx && dmx::takesMovement(rule->dmx.effect) &&
            headsAimedAt(rule->dmx) >= 2) {
            std::size_t fewest = 1000;
            std::size_t most = 0;
            for (std::size_t i = 0; i < reachable; ++i) {
                if (targeted.test(i) && patch_[i].enabled) {
                    fewest = std::min(fewest, dmx::headsOf(patch_[i]));
                    most = std::max(most, dmx::headsOf(patch_[i]));
                }
            }
            available += fewest == most ? ", " + std::to_string(most) + " heads each"
                                        : ", up to " + std::to_string(most) + " heads";
        }
    }
    // And none of it goes anywhere without a node to send it to.
    const bool sent = !lighting || lightingGoesOut(targets_);
    if (reached > 0 && !sent) {
        available += " \xE2\x80\x94 but no Art-Net output is on";
    }
    window_->set_fixtures_available(shared(available));
    // In the list itself the first line has 258 px, and the sentence above is 373 in Archivo 14:
    // the list says what to do, and the field's note beside it says why.
    window_->set_fixtures_list_note(shared(aims.empty() ? "pick at least one" : available));
    window_->set_fixtures_reaches_nothing(reached == 0 || !sent);
}

std::string RulesController::describeRoleReach(const trigger::DmxSend& send) const {
    // **What the rule editor could not say, and should have.** A rule aimed at `dimmer` over
    // an RGB par used to be a rule that fired, logged, counted and lit nothing — the fixture
    // has no dimmer channel, so the effect reached no channel and the only trace was a number
    // in `DmxEngine::missed()` that nothing shows.
    //
    // The engine now fakes a dimmer out of the color (see `dmx::aims`), so the honest line
    // says which of the two is happening — and still says "reaches nothing" for the aim that
    // really does, a pan on a wash.
    if (!dmx::takesRole(send.effect)) {
        return {};
    }
    const dmx::FixtureSet mask = dmx::resolveFixtures(patch_, send.fixtures);
    if (mask.none()) {
        return {}; // "reaches no fixtures" is already said beside the fixture picker
    }
    std::size_t reached = 0;
    std::size_t faked = 0;
    std::size_t total = 0;
    const std::size_t count = std::min(patch_.size(), dmx::kMaxRoutableFixtures);
    for (std::size_t i = 0; i < count; ++i) {
        if (!mask.test(i)) {
            continue;
        }
        ++total;
        if (dmx::has(patch_[i], send.role)) {
            ++reached;
        } else if (dmx::aims(patch_[i], send.role)) {
            ++faked;
        }
    }
    if (total == 0) {
        return {};
    }
    const std::string channel(dmx::labelOf(send.role));
    if (reached + faked == 0) {
        return "none of them has a " + channel + " channel — this reaches nothing";
    }
    if (faked > 0 && reached == 0) {
        return faked == total ? "no " + channel + " channel: drives the color instead"
                              : "some have no " + channel + " channel: those drive the color";
    }
    if (reached < total) {
        return std::to_string(total - reached) + " of " + std::to_string(total) + " have no " +
               channel + " channel";
    }
    return {};
}

std::string RulesController::describeClipReach(const trigger::DmxSend& send) const {
    if (!dmx::takesClip(send.effect)) {
        return {};
    }
    const dmx::FixtureSet mask = dmx::resolveFixtures(patch_, send.fixtures);
    std::size_t zones = 0;
    std::size_t total = 0;
    const std::size_t count = std::min(patch_.size(), dmx::kMaxRoutableFixtures);
    for (std::size_t i = 0; i < count; ++i) {
        if (mask.test(i)) {
            ++total;
            if (dmx::has(patch_[i], dmx::Role::ClipSelect)) {
                ++zones;
            }
        }
    }
    if (total == 0 || zones == total) {
        return {}; // "reaches no fixtures" is already said beside the fixture picker
    }
    if (zones == 0) {
        return "none of them is a Liberation zone — this reaches nothing";
    }
    return std::to_string(total - zones) + " of " + std::to_string(total) +
           " are not Liberation zones — those it does not reach";
}

void RulesController::publishDmx() {
    const Rule::Config* rule = current();
    if (rule == nullptr) {
        window_->set_sends_dmx(false);
        return;
    }
    const trigger::DmxSend& send = rule->dmx;
    window_->set_sends_dmx(rule->sendKind == trigger::Message::Kind::Dmx);

    const auto effectIndex =
        std::find(dmx::kEffectKinds.begin(), dmx::kEffectKinds.end(), send.effect) -
        dmx::kEffectKinds.begin();
    window_->set_effect_index(static_cast<int>(effectIndex));
    const auto roleIndex =
        std::find(dmx::kAimableRoles.begin(), dmx::kAimableRoles.end(), send.role) -
        dmx::kAimableRoles.begin();
    window_->set_effect_role_index(static_cast<int>(
        roleIndex < static_cast<long long>(dmx::kAimableRoles.size()) ? roleIndex : 0));
    const auto curveIndex =
        std::find(dmx::kCurves.begin(), dmx::kCurves.end(), send.curve) - dmx::kCurves.begin();
    window_->set_effect_curve_index(static_cast<int>(curveIndex));
    const auto shapeIndex =
        std::find(dmx::kPathShapes.begin(), dmx::kPathShapes.end(), send.shape) -
        dmx::kPathShapes.begin();
    window_->set_effect_shape_index(static_cast<int>(shapeIndex));

    // Which controls this effect actually uses. Everything else is hidden rather than
    // disabled: a strobe's duty cycle greyed out on a fade is a control an operator has to
    // work out is irrelevant, and there are eight of them.
    window_->set_effect_takes_role(dmx::takesRole(send.effect));
    window_->set_effect_takes_base(dmx::takesBase(send.effect));
    window_->set_effect_takes_cycles(dmx::takesCycles(send.effect));
    window_->set_effect_takes_duty(send.effect == dmx::EffectKind::Strobe);
    window_->set_effect_takes_hue(send.effect == dmx::EffectKind::HueSweep);
    window_->set_effect_takes_shape(send.effect == dmx::EffectKind::Path);
    // A clip is a switch: nothing to time and nothing to shape (`dmx::takesDuration`).
    window_->set_effect_takes_curve(send.effect != dmx::EffectKind::Strobe &&
                                    dmx::takesDuration(send.effect));
    window_->set_effect_takes_duration(dmx::takesDuration(send.effect));
    window_->set_effect_takes_clip(dmx::takesClip(send.effect));
    window_->set_effect_clip_note(shared(describeClipReach(send)));
    window_->set_effect_takes_color(dmx::takesColor(send.effect));

    const auto colorModeIndex =
        std::find(trigger::kColorModes.begin(), trigger::kColorModes.end(), send.colorMode) -
        trigger::kColorModes.begin();
    window_->set_color_mode_index(static_cast<int>(colorModeIndex));
    window_->set_effect_role_note(shared(describeRoleReach(send)));

    window_->set_effect_base(send.base);
    window_->set_effect_duty(static_cast<float>(send.duty * 100.0));
    window_->set_effect_size(static_cast<float>(send.size * 100.0));
    // The three text boxes are bound both ways, so writing one writes over whatever is in it —
    // left alone while it holds keystrokes nobody has committed (see `typingInto`).
    if (!typingInto(kHueBox)) {
        window_->set_effect_hue(
            shared(spellNumber(send.hueFrom) + " - " + spellNumber(send.hueTo)));
    }
    if (!typingInto(kCyclesBox)) {
        window_->set_effect_cycles(shared(spellNumber(send.cycles)));
    }
    const auto unitIndex =
        std::find(trigger::kDelayUnits.begin(), trigger::kDelayUnits.end(), send.unit) -
        trigger::kDelayUnits.begin();
    window_->set_effect_unit(static_cast<int>(unitIndex));
    if (!typingInto(kDurationBox)) {
        window_->set_effect_duration(shared(send.unit == trigger::DelayUnit::Milliseconds
                                                ? spellNumber(send.durationSeconds * 1000.0)
                                                : spellNumber(send.durationBeats)));
    }
    publishFixtureChoices();
    publishHeads(send);
}

namespace {

/// What a fixture's head `nth` is called: the names its pan and its tilt have in the patch,
/// joined — "Pan, Tilt Top" — or nothing where they have none.
std::string headName(const dmx::Fixture& fixture, std::size_t nth) {
    std::vector<std::string> names;
    for (const dmx::Role role : {dmx::Role::Pan, dmx::Role::Tilt}) {
        std::size_t seen = 0;
        for (std::size_t i = 0; i < fixture.channels.size(); ++i) {
            if (fixture.channels[i] == role && seen++ == nth) {
                const std::string_view label = dmx::channelLabel(fixture, i);
                if (!label.empty()) {
                    names.emplace_back(label);
                }
                break;
            }
        }
    }
    std::string text;
    for (const std::string& name : names) {
        text += (text.empty() ? "" : ", ") + name;
    }
    return text;
}

} // namespace

std::size_t RulesController::headsAimedAt(const trigger::DmxSend& send) const {
    const dmx::FixtureSet mask = dmx::resolveFixtures(patch_, send.fixtures);
    std::size_t most = 0;
    const std::size_t count = std::min(patch_.size(), dmx::kMaxRoutableFixtures);
    for (std::size_t i = 0; i < count; ++i) {
        if (mask.test(i)) {
            most = std::max(most, dmx::headsOf(patch_[i]));
        }
    }
    return most;
}

void RulesController::publishHeads(const trigger::DmxSend& send) {
    const Rule::Config* rule = current();
    const bool moves = rule != nullptr && rule->sendKind == trigger::Message::Kind::Dmx &&
                       dmx::takesMovement(send.effect);
    // Up to 32 ticks: a head past the 32nd moves only as every head (`dmx::Payload::heads`).
    const std::size_t heads = moves ? std::min<std::size_t>(headsAimedAt(send), 32) : 0;
    window_->set_effect_takes_heads(heads >= 2);
    const std::uint32_t all = heads >= 32 ? ~std::uint32_t{0} : (std::uint32_t{1} << heads) - 1;
    const std::uint32_t ticked = send.heads == 0 ? all : (send.heads & all);

    std::vector<HeadChoice> rows;
    std::size_t tickedCount = 0;
    // How many of the ticked heads each fixture aimed at has, fewest and most among those with
    // any: the engine staggers each fixture's own (`DmxEngine`), so one spread is one stagger only
    // where they agree.
    std::size_t fewestTicked = 0;
    std::size_t mostTicked = 0;
    if (heads >= 2) {
        const dmx::FixtureSet mask = dmx::resolveFixtures(patch_, send.fixtures);
        const std::size_t count = std::min(patch_.size(), dmx::kMaxRoutableFixtures);
        rows.reserve(heads);
        for (std::size_t k = 0; k < heads; ++k) {
            // Named by its channels where every fixture aimed at that has this head calls them the
            // same — and only with a few heads, or the row would not fit a bar of sixteen.
            std::string name;
            bool agreed = heads <= 4;
            bool first = true;
            for (std::size_t i = 0; i < count && agreed; ++i) {
                if (!mask.test(i) || dmx::headsOf(patch_[i]) <= k) {
                    continue;
                }
                const std::string here = headName(patch_[i], k);
                if (first) {
                    name = here;
                    first = false;
                } else if (here != name) {
                    agreed = false;
                }
            }
            if (!agreed) {
                name.clear();
            } else if (name.size() > 28) {
                // Cut at a character, never inside one.
                std::size_t cut = 26;
                while (cut > 0 && (static_cast<unsigned char>(name[cut]) & 0xC0) == 0x80) {
                    --cut;
                }
                name = name.substr(0, cut) + "…";
            }
            HeadChoice row{};
            row.label = shared(std::to_string(k + 1) + (name.empty() ? "" : " · " + name));
            row.ticked = (ticked & (std::uint32_t{1} << k)) != 0;
            tickedCount += row.ticked ? 1U : 0U;
            rows.push_back(std::move(row));
        }
        // Fixtures with none of the ticked heads: aimed at and not reached.
        std::size_t aimed = 0;
        std::size_t without = 0;
        for (std::size_t i = 0; i < count; ++i) {
            if (!mask.test(i)) {
                continue;
            }
            ++aimed;
            const std::size_t own = std::min<std::size_t>(dmx::headsOf(patch_[i]), 32);
            const std::uint32_t has = own >= 32 ? ~std::uint32_t{0} : (std::uint32_t{1} << own) - 1;
            without += (ticked & has) == 0 ? 1U : 0U;
            const auto mine = static_cast<std::size_t>(std::popcount(ticked & has));
            if (mine > 0) {
                fewestTicked = fewestTicked == 0 ? mine : std::min(fewestTicked, mine);
                mostTicked = std::max(mostTicked, mine);
            }
        }
        window_->set_heads_note(shared(
            without > 0 ? std::to_string(without) + " of " + std::to_string(aimed) +
                              " fixtures have none of these heads: it does not reach them"
            : tickedCount == heads ? std::string("all ticked: every head moves")
                                   : std::to_string(tickedCount) + " of " + std::to_string(heads) +
                                         " ticked: only those move"));
    } else {
        window_->set_heads_note(shared({}));
    }
    headRows_.write(rows);

    // The spread, while two heads or more move: in plain words, what it does to them.
    window_->set_effect_takes_spread(heads >= 2 && tickedCount >= 2);
    const double spread = std::clamp(send.spread, 0.0, 1.0);
    window_->set_effect_spread(static_cast<float>(spread * 100.0));
    const long percent = std::lround(spread * 100.0);
    const long each =
        mostTicked == 0 ? 0 : std::lround(spread * 100.0 / static_cast<double>(mostTicked));
    const bool timed = send.unit == trigger::DelayUnit::Milliseconds ? send.durationSeconds > 0.0
                                                                     : send.durationBeats > 0.0;
    // Under the slider, beside which it says what it does: what the value it is at does.
    const std::string at = std::to_string(percent) + "%: ";
    std::string note;
    if (percent == 0) {
        note = at + "the ticked heads move together — slide right to stagger them";
    } else if (fewestTicked != mostTicked) {
        note = at + "staggered per fixture — they have different numbers of these heads";
    } else if (send.effect == dmx::EffectKind::Path) {
        note =
            at + "each ticked head " + std::to_string(each) + "% of a turn behind the one before";
    } else if (!timed) {
        note = at + "a move with no time has nothing to stagger — give it a time over";
    } else {
        note = at + "each ticked head starts " + std::to_string(each) +
               "% of the move after the one before";
    }
    window_->set_spread_note(shared(note));
}

void RulesController::publishSlots() {
    if (rowsHeld_) {
        return; // under an open picker, until it closes
    }
    const Rule::Config* rule = current();
    if (rule == nullptr) {
        if (holdUnderPicker(slotRows_.model()->row_count() > 0)) {
            return;
        }
        slotRows_.clear();
        slotsBuiltFor_.clear();
        return;
    }

    // **Built from nothing when the rule or its send kind changes, and only then.**
    //
    // `writeRows` updates rows in place, so that a box being typed into is not destroyed under
    // the cursor and a picker being dragged is not taken away (see its header). Across rules
    // that is not what is wanted: a box that had the keyboard would go on holding what was typed
    // for the rule before, over this one's value, and commit it into this one when it let go. So
    // the repeater builds fresh items for another rule. It costs the focus, which is right here —
    // the operator just clicked another rule — and it never happens on the `tick` path, where
    // the id and kind are unchanged. (Until 2026-09-30 it was also what brought a std widget's
    // lost binding back, the "editing one changes them all" bug of 2026-09-12; no control here
    // sets its own value now.)
    //
    // The DMX effect counts as a change of kind here, because it decides *which* generators a
    // rule has: switching from a fade to a position takes the level chip away and puts pan and
    // tilt in its place.
    const bool rebuild = rule->id != slotsBuiltFor_ || rule->sendKind != slotsKind_ ||
                         rule->dmx.effect != slotsEffect_ || rule->dmx.colorMode != slotsColorMode_;
    if (rebuild) {
        // Not under an open picker: a chip's swatch owns it (`rowsHeld_`).
        if (holdUnderPicker(true)) {
            return;
        }
        slotRows_.clear();
        slotsBuiltFor_ = rule->id;
        slotsKind_ = rule->sendKind;
        slotsEffect_ = rule->dmx.effect;
        // The color mode counts for the same reason the effect does: it decides *which*
        // generators the rule has — one color chip or three component chips — and a row
        // reused across that would be a red box still bound to the palette it used to be.
        slotsColorMode_ = rule->dmx.colorMode;
        // The picker's sliders belong to the rows that were on screen, and the rows are about
        // to be different ones. Kept across an ordinary republish — that is the whole point of
        // holding them — and dropped when the slots themselves change, so another rule's
        // picker opens on that rule's own color. The palette's swatches likewise: a swatch's
        // picker opened with the hue the last rule's swatch at that place was dragged to.
        pickedColors_.clear();
        pickedPalette_.clear();
    }

    // What this rule's generators produced last time it fired, in the order the chips are
    // built below — which is the order `Rule::lastSlots` promises. Empty until it has fired.
    const auto seen = slotsSeen_.find(rule->id);
    const std::vector<trigger::Value>* const produced =
        seen == slotsSeen_.end() ? nullptr : &seen->second;

    std::vector<SlotRow> rows;
    const auto push = [&rows, produced, this](const std::string& label,
                                              const Generator::Config& raw, bool color = false,
                                              bool clip = false) {
        // What the generator **accepted**, not what was typed. `Generator::config()` gives
        // back the clamped configuration, so the clamp-never-refuse policy shows on
        // screen instead of being silent: a range typed backwards comes back the right way
        // round, and a no-repeat wider than the pool comes back cut to what can be
        // satisfied. An operator who cannot see the clamp has no way to know it happened.
        const Generator::Config config = Generator(raw).config();
        SlotRow row{};
        row.label = shared(label);
        const auto kindIndex = std::find(trigger::kGeneratorKinds.begin(),
                                         trigger::kGeneratorKinds.end(), config.kind) -
                               trigger::kGeneratorKinds.begin();
        row.kind_index = static_cast<int>(kindIndex);
        row.takes_pool = trigger::takesPool(config.kind);
        row.is_list = config.pool == trigger::Pool::List;
        row.low = config.low;
        row.high = config.high;
        row.values = shared(spellValues(config.values));
        row.no_repeat = static_cast<int>(config.noRepeatWithin);
        row.fixed = shared(spellValue(config.fixed));
        row.is_fixed = config.kind == GeneratorKind::Fixed;
        row.is_live = config.kind == GeneratorKind::Live;
        row.is_normalised = row.is_live && config.source == trigger::LiveSource::BpmNormalised;
        row.normalise = shared(spellNumber(config.normaliseLow) + " - " +
                               spellNumber(config.normaliseHigh));
        row.is_weighted = config.kind == GeneratorKind::Weighted;
        row.weights = shared(spellWeights(config.choices));
        row.is_ramp = config.kind == GeneratorKind::Ramp;
        const auto shapeIndex =
            std::find(trigger::kRampShapes.begin(), trigger::kRampShapes.end(), config.shape) -
            trigger::kRampShapes.begin();
        row.shape_index = static_cast<int>(shapeIndex);
        row.ramp_bars = static_cast<int>(config.rampBars);
        row.ramp_float = config.rampFloat;
        // What this slot last produced, paired by position: this chip is being
        // pushed at index `rows.size()`, which is the slot `Rule::lastSlots` put there.
        // Blank rather than stale when the rule has not fired since it was last edited —
        // adding a placeholder shifts every chip after it, and a number under the wrong box
        // is worse than no number.
        row.last = produced != nullptr && rows.size() < produced->size()
                       ? shared(spellValue((*produced)[rows.size()]))
                       : slint::SharedString("");
        // A Liberation clip, said as Liberation says it wherever a number would be: the range
        // as two clips, the list and the weights as clips, the one fixed clip as itself. The last
        // one sent is already its name (`Rule::lastSlots`).
        row.is_clip = clip;
        if (clip) {
            row.range = shared(dmx::liberation::formatRange(config.low, config.high));
            row.values = shared(spellClips(config.values));
            row.weights = shared(spellClipWeights(config.choices));
            row.fixed = shared(spellClip(config.fixed));
        }

        // A color slot gets a swatch and a picker, because `#20ff80` is the one value in
        // this window nobody can read. The swatch shows what the generator is *set* to — a
        // fixed color, or the first of a palette — so an operator glancing at the row sees
        // the color rather than its arithmetic.
        row.is_color = color;
        if (color) {
            std::string text;
            if (config.kind == GeneratorKind::Fixed) {
                config.fixed.appendTo(text);
            } else if (!config.values.empty()) {
                config.values.front().appendTo(text);
            }
            const dmx::Color swatch = dmx::parseColor(text).value_or(dmx::kWhite);
            row.swatch = slint::Color::from_rgb_uint8(swatch.r, swatch.g, swatch.b);
            // The sliders as the operator last left them, or read off the color the first
            // time this row is drawn. See `pickedColors_` for why they are not re-derived
            // every time.
            const auto held = pickedColors_.find(static_cast<int>(rows.size()));
            if (held != pickedColors_.end()) {
                row.hue = held->second.hue;
                row.sat = held->second.saturation;
                row.val = held->second.brightness;
            } else {
                double hue = 0.0;
                double saturation = 1.0;
                double value = 1.0;
                dmx::toHsv(swatch, hue, saturation, value);
                row.hue = static_cast<float>(hue);
                row.sat = static_cast<float>(saturation * 100.0);
                row.val = static_cast<float>(value * 100.0);
            }
        }
        rows.push_back(std::move(row));
    };

    // Named by the placeholder they fill, so a chip and the address read together — each
    // template segment is an editable chip.
    const std::vector<std::string> names = [&rule] {
        std::vector<std::string> found;
        std::size_t at = 0;
        while ((at = rule->address.find('{', at)) != std::string::npos) {
            const std::size_t close = rule->address.find('}', at);
            if (close == std::string::npos) {
                break;
            }
            found.push_back(rule->address.substr(at, close - at + 1));
            at = close + 1;
        }
        return found;
    }();
    // One row per generator the rule draws, in `trigger::slotLayout`'s order — the order a fire
    // records in `Rule::lastSlots`, and the order `slotConfig` finds a row's generator by. It
    // used to be walked here and in `slotConfig` beside the core's own, with comments saying the
    // three must not drift apart; there is one walk now, and a test holds it to what a fire
    // records. Program change has nowhere to put a value and pitch bend is nothing but one; a
    // lighting effect has only the generators it uses.
    const std::vector<trigger::Slot> layout = trigger::slotLayout(*rule);
    for (const trigger::Slot& slot : layout) {
        const Generator::Config& generator = trigger::slotGenerator(*rule, slot);
        switch (slot.role) {
        case trigger::SlotRole::Segment:
            push(slot.segment < names.size() ? names[slot.segment] : "{?}", generator);
            break;
        case trigger::SlotRole::Value:
            push(valueLabelOf(rule->sendKind), generator);
            // An OSC rule's value band carries the "send a value" tick: whether the address takes
            // an argument at all. A MIDI value is the kind's to decide.
            rows.back().is_osc_value = rule->sendKind == trigger::Message::Kind::Osc;
            break;
        case trigger::SlotRole::Number:
            push(numberLabelOf(rule->sendKind), generator);
            if (!rule->numberChosen) {
                // An empty box asking for one, not the zero a fixed generator holds — a zero
                // would read as a number already chosen, and the rule is not firing because it
                // is not.
                rows.back().fixed = slint::SharedString("");
                rows.back().wanting = true;
            }
            break;
        case trigger::SlotRole::Level:
            // A clip's level is the laser zone's intensity — its dimmer, as the patch names the
            // channel — whatever role the rule last aimed at.
            push(std::string(dmx::labelOf(dmx::takesClip(rule->dmx.effect) ? dmx::Role::Dimmer
                                                                           : rule->dmx.role)),
                 generator);
            break;
        case trigger::SlotRole::Clip:
            push("clip", generator, /*color=*/false, /*clip=*/true);
            break;
        case trigger::SlotRole::Color:
            push("color", generator, /*color=*/true);
            break;
        // A mix is three chips holding numbers, and the numbers are DMX bytes, so they are
        // labelled and ranged like every other byte in this window rather than pretending to be
        // colors.
        case trigger::SlotRole::Red:
            push("red", generator);
            break;
        case trigger::SlotRole::Green:
            push("green", generator);
            break;
        case trigger::SlotRole::Blue:
            push("blue", generator);
            break;
        // Percentages of each fixture's own movement window — see `DmxSend::pan`. Labelled with
        // the unit, because 50 meaning "half way across what I allowed" rather than "DMX 50" is
        // the one thing about this pair that is not obvious.
        case trigger::SlotRole::Pan:
            push("pan %", generator);
            break;
        case trigger::SlotRole::Tilt:
            push("tilt %", generator);
            break;
        }
    }
    // The live values each slot can use, and what the ones from 0 to 1 are spread over there. The
    // lists are kept, or every redraw would hand the row a new one and shut it under the operator.
    for (std::size_t i = 0; i < rows.size() && i < layout.size(); ++i) {
        const trigger::LiveSource on = trigger::slotGenerator(*rule, layout[i]).source;
        const std::vector<trigger::LiveSource> choices = liveChoices(layout[i], on);
        std::shared_ptr<slint::VectorModel<slint::SharedString>>& listed = liveLists_[choices];
        if (listed == nullptr) {
            listed = std::make_shared<slint::VectorModel<slint::SharedString>>();
            for (const trigger::LiveSource source : choices) {
                listed->push_back(shared(std::string(trigger::labelOf(source))));
            }
        }
        rows[i].live_sources = listed;
        rows[i].live_index =
            static_cast<int>(std::find(choices.begin(), choices.end(), on) - choices.begin());
        rows[i].whole = shared(
            "is 0 to " +
            std::to_string(trigger::slotCeiling(rule->sendKind, layout[i].role).value_or(1)));
    }
    // **The names' column as wide as the longest name here**: in a column of seven characters
    // "velocity", "{button}" and "color wheel" were cut short. One width for every chip of the
    // rule, so they still line up; the face is monospaced, nine pixels a character at 15 px.
    std::size_t longest = 0;
    for (const SlotRow& row : rows) {
        const std::string label(row.label);
        const auto characters = std::count_if(label.begin(), label.end(), [](char c) {
            return (static_cast<unsigned char>(c) & 0xC0U) != 0x80U; // a UTF-8 lead byte
        });
        longest = std::max(longest, static_cast<std::size_t>(characters));
    }
    window_->set_slot_label_width(
        std::clamp(9.0f * static_cast<float>(longest) + 4.0f, 70.0f, 112.0f));
    // In place, and this is the one that mattered: these rows are the generator chips, they
    // are full of text boxes, and `tick` republishes them every time a rule fires. See
    // `writeRows`. Nothing here moves between fires *except* the last-produced readout, so
    // the common case writes no rows at all and the boxes are left entirely alone — and a row
    // that did move is told where it stands, the picker a colour slider is being dragged in
    // included (the crash of 2026-09-16 was this repeater built again under that slider).
    if (holdUnderPicker(rows.size() < slotRows_.model()->row_count())) {
        return;
    }
    slotRows_.write(rows);
    publishPalette();
}

} // namespace takt4::ui
