#include "core/control/control_action.hpp"
#include "core/control/midi_binding.hpp"
#include "core/control/midi_control.hpp"
#include "core/dmx/color.hpp"
#include "core/dmx/effect.hpp"
#include "core/dmx/fixture.hpp"
#include "core/dmx/liberation.hpp"
#include "core/engine/beat_engine.hpp"
#include "core/io/utf8.hpp"
#include "core/midi/midi_input_hub.hpp"
#include "core/model/weights.hpp"
#include "core/output/osc_message.hpp"
#include "core/output/output_runner.hpp"
#include "core/output/rule_sink.hpp"
#include "core/output/transports.hpp"
#include "core/settings/rule_json.hpp"
#include "core/tracking/random.hpp"
#include "core/tracking/state_space.hpp"
#include "core/trigger/generator.hpp"
#include "core/trigger/rule.hpp"
#include "ui/delete_guard.hpp"
#include "ui/keys.hpp"
#include "ui/model_watch.hpp"
#include "ui/rule_presets.hpp"
#include "ui/rules_controller.hpp"
#include "ui/shot.hpp"
#include "ui/window_state.hpp"

#include "support/loopback_receiver.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <slint-platform.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

using Catch::Approx;
using takt4::engine::BeatEngine;
using takt4::output::OutputRunner;
using takt4::output::Transports;
using takt4::testing::LoopbackReceiver;
using takt4::tests::ModelWatch;
using takt4::trigger::DelayUnit;
using takt4::trigger::GeneratorKind;
using takt4::trigger::Pool;
using takt4::trigger::Rule;
using takt4::trigger::Trigger;
using takt4::ui::RulesController;

namespace {

const takt4::model::ModelWeights& weights() {
    static const takt4::model::ModelWeights loaded = takt4::model::ModelWeights::fromFile(
        std::filesystem::path(TAKT4_WEIGHTS_DIR) / "generic.bin");
    return loaded;
}

const takt4::tracking::StateSpaceModel& stateSpace() {
    static const takt4::tracking::StateSpaceModel loaded =
        takt4::tracking::StateSpaceModel::fromFile(std::filesystem::path(TAKT4_STATESPACE_DIR) /
                                                   "default.bin");
    return loaded;
}

/// An engine and an output runner, which is everything a `RulesController` needs. Nothing
/// is started: the runner applies commands on the calling thread while it is stopped, which
/// is what lets a test read the rules back through `triggers()`.
struct Rig {
    std::unique_ptr<BeatEngine> engine = std::make_unique<BeatEngine>(weights(), stateSpace());
    OutputRunner runner{*engine, Transports::Config{}};
};

/// One output of each kind a rule sends to, all on: a rig on which a rule reaches something, for
/// the tests that are about something else.
std::vector<takt4::output::OutputTarget> oneOfEach() {
    using Kind = takt4::output::OutputTarget::Kind;
    std::vector<takt4::output::OutputTarget> outputs(3);
    outputs[0].id = "o-deck";
    outputs[0].name = "deck";
    outputs[0].kind = Kind::Osc;
    outputs[1].id = "o-desk";
    outputs[1].name = "desk";
    outputs[1].kind = Kind::Midi;
    outputs[2].id = "o-node";
    outputs[2].name = "node";
    outputs[2].kind = Kind::ArtNet;
    return outputs;
}

/// Where the trigger names sit in the dropdown, which is `trigger::kTriggers`' order.
int indexOf(Trigger which) {
    for (std::size_t i = 0; i < takt4::trigger::kTriggers.size(); ++i) {
        if (takt4::trigger::kTriggers[i] == which) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

/// The event log's lines, newest first, each as its three columns joined by two spaces — how the
/// log read before it had columns, which is what these tests look for words in.
std::vector<std::string> logLines(RulesController& editor) {
    std::vector<std::string> out;
    const auto log = editor.window().get_log();
    for (std::size_t i = 0; i < log->row_count(); ++i) {
        const LogLine line = *log->row_data(i);
        out.push_back(std::string(line.when) + "  " + std::string(line.rule) + "  " +
                      std::string(line.message) + (line.muted ? "  (muted, not sent)" : ""));
    }
    return out;
}

/// The newest line's message, or empty: what TEST just sent, where the editor's own "last sent"
/// bar used to say it (the redesign of 2026-09-30 took the bar out; the log says the same).
std::string newestSent(RulesController& editor) {
    const auto log = editor.window().get_log();
    return log->row_count() == 0 ? std::string() : std::string(log->row_data(0)->message);
}

/// A fixture with `count` heads, each a pan and a tilt — named "Pan 1", "Tilt 1"… as a file
/// names them, with `prefix` before each name, or unnamed when `named` is false.
takt4::dmx::Fixture manyHeads(const std::string& id, std::size_t count, bool named = true,
                              const std::string& prefix = {}) {
    takt4::dmx::Fixture fixture;
    fixture.id = id;
    fixture.name = id;
    fixture.address = 1;
    fixture.channels.push_back(takt4::dmx::Role::Dimmer);
    fixture.labels.emplace_back(named ? "Dimmer" : "");
    for (std::size_t k = 1; k <= count; ++k) {
        fixture.channels.push_back(takt4::dmx::Role::Pan);
        fixture.labels.push_back(named ? prefix + "Pan " + std::to_string(k) : "");
        fixture.channels.push_back(takt4::dmx::Role::Tilt);
        fixture.labels.push_back(named ? prefix + "Tilt " + std::to_string(k) : "");
    }
    fixture.parked.assign(fixture.channels.size(), 0);
    return fixture;
}

template <typename List, typename Value>
int positionIn(const List& list, Value value) {
    return static_cast<int>(std::find(list.begin(), list.end(), value) - list.begin());
}

/// The head ticks as the window shows them: "1 · Pan 1, Tilt 1 [x]".
std::vector<std::string> headTicks(RulesController& editor) {
    std::vector<std::string> out;
    const auto rows = editor.window().get_head_choices();
    for (std::size_t i = 0; i < rows->row_count(); ++i) {
        const HeadChoice row = *rows->row_data(i);
        out.push_back(std::string(row.label) + (row.ticked ? " [x]" : " [ ]"));
    }
    return out;
}

/// " at x, y", for a sweep's message.
std::string atPoint(float x, float y) {
    return " at " + std::to_string(static_cast<int>(x)) + ", " +
           std::to_string(static_cast<int>(y));
}

} // namespace

TEST_CASE("a random clip every fourth bar, built through the window's callbacks", "[ui][trigger]") {
    // The test the trigger engine was built to pass: a rule that fires a non-repeating random
    // clip on every fourth downbeat can be built entirely by clicking, in under a minute, by
    // someone who has not read the docs.
    //
    // Every step below is a window callback — what a click on that control calls — and nothing
    // else: no `Rule::Config` is assembled by hand. It used to say so and call the controller's
    // own methods, and was named "built by clicking"; the clicks themselves are the gesture tests
    // further down. What it produces is then checked against what that rule has to be.
    Rig rig;
    RulesController editor(rig.runner, {});
    auto& window = editor.window();
    REQUIRE(editor.rules().empty());

    // 1. A rule.
    window.invoke_rule_added();
    REQUIRE(editor.rules().size() == 1);
    CHECK(editor.selected() == 0);
    window.invoke_rule_renamed("Random clip on downbeat");

    // 2. Every fourth bar.
    window.invoke_trigger_picked(indexOf(Trigger::Bar));
    window.invoke_every_changed(4);

    // 3. Resolume's clip address, from its host preset rather than typed.
    window.invoke_host_preset_picked(1);

    // 4. The layer, which for Resolume is one number and not a sequence. A preset fills
    //    the address and leaves both chips on the default, Shuffle, so this is the operator
    //    saying "this one does not vary".
    const int fixedKind = 4;
    REQUIRE(takt4::trigger::kGeneratorKinds[fixedKind] == GeneratorKind::Fixed);
    window.invoke_slot_kind_picked(0, fixedKind);
    window.invoke_slot_fixed_edited(0, "3");

    // 5. The clips, as a sequence the operator picked. Typing a list is itself the
    //    instruction to draw from one.
    window.invoke_slot_values_edited(1, "3, 7, 1, 12");

    // 6. And on — which it already is. A new rule arrives armed now: it is invalid until it
    //    has an address, so it cannot fire while it is half-built whatever this says, and
    //    every rule and every preset arriving inert behind an unlabelled tick box was the
    //    thing an operator could not see the reason for. Left as an explicit step because it
    //    is still the last question the editor asks.
    CHECK(editor.rules().front().enabled);
    window.invoke_rule_enabled_changed(true);

    const Rule::Config& built = editor.rules().front();
    CHECK(built.name == "Random clip on downbeat");
    CHECK(built.enabled);
    CHECK(built.trigger == Trigger::Bar);
    CHECK(built.every == 4);
    CHECK(built.address == "/composition/layers/{layer}/clips/{clip}/connect");
    REQUIRE(built.segments.size() == 2);

    // Non-repeating, which is the whole point of Shuffle: every repeat reads to an audience as a
    // bug.
    CHECK(built.segments[1].kind == GeneratorKind::Shuffle);
    CHECK(built.segments[1].pool == Pool::List);
    REQUIRE(built.segments[1].values.size() == 4);
    CHECK(built.segments[1].values[0].asInt() == 3);
    CHECK(built.segments[1].values[3].asInt() == 12);

    // Resolume's connect takes 1 then 0, and a rule that sends only the 1 leaves the clip held.
    // The preset brings the release with it rather than leaving the trap to be found live.
    REQUIRE(built.followUps.size() == 1);
    CHECK_FALSE(built.followUps.front().kind.has_value()); // a release: the same address again
    CHECK(built.followUps.front().value.asInt() == 0);
    CHECK(built.value.fixed.asInt() == 1);

    // And it is a rule that will actually fire.
    CHECK(Rule(built).valid());
    REQUIRE(rig.runner.triggers().ruleCount() == 1);
    CHECK(rig.runner.triggers().rule(0).valid());

    SECTION("and what it sends is the sequence, in the order it was written") {
        // Through the real engine, from the real config: `test()` is the editor's [test] button,
        // which fires past the trigger and past the conditions on purpose.
        for (int i = 0; i < 4; ++i) {
            editor.test();
        }
        const std::vector<OutputRunner::Fired> fired = rig.runner.takeFired();
        // Four fires, each with its release — Resolume's press-then-release. The releases are
        // queued for 50 ms and only leave on a later round, so what is here is the presses.
        REQUIRE(fired.size() >= 4);

        std::vector<std::string> presses;
        for (const OutputRunner::Fired& entry : fired) {
            if (entry.message.back() == '1') {
                presses.push_back(entry.message);
            }
        }
        REQUIRE(presses.size() == 4);
        // A bag of four, drawn without replacement: every clip exactly once, and the layer
        // fixed at 3 throughout.
        for (const int clip : {3, 7, 1, 12}) {
            const std::string expected =
                "/composition/layers/3/clips/" + std::to_string(clip) + "/connect 1";
            INFO(expected);
            CHECK(std::count(presses.begin(), presses.end(), expected) == 1);
        }
    }
}

TEST_CASE("the QLC+ preset presses a button full and lets it go, and says how QLC+ learns it",
          "[ui][trigger]") {
    // QLC+ reads an int as a level from 0 to 255, a virtual console button presses on anything
    // above 0 and a flash button lets go on 0 — its own source. So 255 and then 0. And QLC+ learns
    // an address rather than being told one, so the editor says how, and where it listens.
    Rig rig;
    RulesController editor(rig.runner, {});
    auto& window = editor.window();
    window.invoke_rule_added();
    const auto& presets = takt4::ui::rule_presets::kHostPresets;
    const int qlc = static_cast<int>(presets.size()) - 1;
    REQUIRE(std::string(presets.back().label).find("QLC+") == 0);
    // Offered: the picker's list is the presets' own.
    REQUIRE(window.get_host_presets()->row_count() == presets.size());
    CHECK(std::string(*window.get_host_presets()->row_data(presets.size() - 1)) ==
          presets.back().label);

    window.invoke_host_preset_picked(qlc);
    const Rule::Config& built = editor.rules().front();
    CHECK(built.address == "/qlc/{button}");
    REQUIRE(built.segments.size() == 1);
    CHECK(built.value.kind == GeneratorKind::Fixed);
    CHECK(built.value.fixed.asInt() == 255);
    REQUIRE(built.followUps.size() == 1);
    CHECK_FALSE(built.followUps.front().kind.has_value()); // a release: the same address again
    CHECK(built.followUps.front().value.asInt() == 0);
    CHECK(Rule(built).valid());
    CHECK(window.get_host_preset_index() == qlc);
    const std::string said(window.get_status());
    CHECK(said.find("7700") != std::string::npos);
    CHECK(said.find("auto detect") != std::string::npos);
    CHECK_FALSE(window.get_status_is_error());

    // What TEST sends — the editor's own button, through the real engine — is the press at 255,
    // to the button the slot names: one, until the operator says which. It shuffled over eight,
    // so the button QLC+ learned from the TEST was pressed one fire in eight after it.
    CHECK(built.segments.front().kind == GeneratorKind::Fixed);
    editor.test();
    editor.test();
    const std::vector<OutputRunner::Fired> fired = rig.runner.takeFired();
    REQUIRE(fired.size() >= 2);
    for (const OutputRunner::Fired& one : fired) {
        if (one.followUp) {
            continue;
        }
        INFO(one.message);
        CHECK(one.message.rfind("/qlc/1 ", 0) == 0);
        CHECK(one.message.substr(one.message.size() - 4) == " 255");
    }

    SECTION("and another preset says nothing it does not need to") {
        window.invoke_host_preset_picked(1); // Resolume 7 — clip
        CHECK(std::string(window.get_status()).empty());
        CHECK(editor.rules().front().value.fixed.asInt() == 1);
    }
}

namespace {

/// Where `value` sits in `list`: the index its picker sends.
int placeIn(const auto& list, auto value) {
    return static_cast<int>(std::find(list.begin(), list.end(), value) - list.begin());
}

} // namespace

TEST_CASE("a host preset's placeholders start where that host means them", "[ui][trigger]") {
    // Every placeholder started on a shuffle over 1 to 8: Resolume's clips went to layers that
    // did not exist, and TouchDesigner's channel moved on every fire. One thing, for what names
    // one thing; a clip grid is still the shuffle it is for.
    Rig rig;
    RulesController editor(rig.runner, {});
    editor.add();
    editor.pickHostPreset(1); // Resolume 7 — clip
    const Rule::Config& clip = editor.rules().front();
    REQUIRE(clip.segments.size() == 2);
    CHECK(clip.segments[0].kind == GeneratorKind::Fixed); // {layer}
    CHECK(clip.segments[0].fixed.asInt() == 1);
    CHECK(clip.segments[1].kind == GeneratorKind::Shuffle); // {clip}
    editor.pickHostPreset(3); // TouchDesigner
    REQUIRE(editor.rules().front().segments.size() == 1);
    CHECK(editor.rules().front().segments[0].kind == GeneratorKind::Fixed);
    // And no MadMapper: its address was not one MadMapper has.
    for (const auto& preset : takt4::ui::rule_presets::kHostPresets) {
        CHECK(std::string(preset.label).find("MadMapper") == std::string::npos);
    }
}

TEST_CASE("an address edited keeps each slot with its own placeholder", "[ui][trigger]") {
    // Slots were kept by place: typing Resolume's layer into its address, the box's own
    // placeholder text, gave {clip} the layer's fixed 3 and dropped the clips.
    Rig rig;
    RulesController editor(rig.runner, {});
    editor.add();
    editor.pickHostPreset(1); // /composition/layers/{layer}/clips/{clip}/connect
    editor.pickSlotKind(0, placeIn(takt4::trigger::kGeneratorKinds, GeneratorKind::Fixed));
    editor.setSlotFixed(0, "3");
    editor.pickSlotKind(1, placeIn(takt4::trigger::kGeneratorKinds, GeneratorKind::Shuffle));
    editor.setSlotValues(1, "3, 7, 1, 12");
    REQUIRE(editor.rules().front().segments[1].values.size() == 4);

    editor.setAddress("/composition/layers/3/clips/{clip}/connect");
    const Rule::Config& rule = editor.rules().front();
    REQUIRE(rule.segments.size() == 1);
    CHECK(rule.segments[0].kind == GeneratorKind::Shuffle);
    CHECK(rule.segments[0].values.size() == 4);

    SECTION("and one renamed in its place keeps its generator") {
        editor.setAddress("/composition/layers/3/clips/{c}/connect");
        CHECK(editor.rules().front().segments[0].values.size() == 4);
    }
}

TEST_CASE("a send kind changed takes its releases to the new kind's rest", "[ui][trigger]") {
    // Pitch bend rests at 8192 and everything else at 0. A clip rule switched to pitch bend kept
    // its release at 0 — a bend all the way down — under a row saying "release (centre)"; a
    // bend's 8192 switched to a controller went out clamped to 127.
    Rig rig;
    RulesController editor(rig.runner, {});
    editor.add();
    editor.pickHostPreset(1); // a release at 0
    REQUIRE(editor.rules().front().followUps.size() == 1);
    REQUIRE(editor.rules().front().followUps[0].value.asInt() == 0);
    editor.pickSend(
        placeIn(takt4::trigger::kMessageKinds, takt4::trigger::Message::Kind::MidiPitchBend));
    CHECK(editor.rules().front().followUps[0].value.asInt() == 8192);
    editor.pickSend(placeIn(takt4::trigger::kMessageKinds, takt4::trigger::Message::Kind::MidiCc));
    CHECK(editor.rules().front().followUps[0].value.asInt() == 0);

    // A follow-up with a kind of its own sends what it was given for that kind: a pitch bend's
    // 0 there is a bend all the way down, asked for, whatever the rule sends.
    Rule::Config rule = editor.rules().front();
    rule.followUps[0].kind = takt4::trigger::Message::Kind::MidiPitchBend;
    rule.followUps[0].value = takt4::trigger::Value::ofInt(0);
    editor.setRules({rule});
    editor.pickSend(
        placeIn(takt4::trigger::kMessageKinds, takt4::trigger::Message::Kind::MidiPitchBend));
    CHECK(editor.rules().front().followUps[0].value.asInt() == 0);
}

TEST_CASE("a range written with a minus sign keeps it, and a slot range is whole numbers",
          "[ui][trigger]") {
    // Every dash split a range, so "-90 - 90" was 90 to 90 — a hue sweep that swept nothing, and
    // said nothing. And "0.2 - 0.8" as a slot's range was 0 - 0, a constant 0.
    Rig rig;
    RulesController editor(rig.runner, {});
    editor.add();
    editor.setHueRange("-90 - 90");
    CHECK(editor.rules().front().dmx.hueFrom == -90.0);
    CHECK(editor.rules().front().dmx.hueTo == 90.0);
    editor.setHueRange("-180 - 170");
    CHECK(editor.rules().front().dmx.hueFrom == -180.0);
    CHECK(editor.rules().front().dmx.hueTo == 170.0);

    editor.setAddress("/a/{n}");
    editor.setSlotRange(0, "-1 - 1");
    CHECK(editor.rules().front().segments[0].low == -1);
    CHECK(editor.rules().front().segments[0].high == 1);
    editor.setSlotRange(0, "0.2 - 0.8");
    CHECK(editor.window().get_status_is_error());
    CHECK(editor.rules().front().segments[0].low == -1); // kept, not truncated
}

TEST_CASE("a chip's name is never cut short: its column is as wide as the rule's longest",
          "[ui][trigger]") {
    // A column of seven characters cut "velocity", every MIDI note rule's value, and the QLC+
    // preset's "{button}" to "veloci..." and "{butto...". The face is monospaced, nine pixels a
    // character at 15 px, so the column is set from the longest name, for every chip of the rule.
    Rig rig;
    RulesController editor(rig.runner, {});
    editor.add();
    const auto width = [&editor] { return editor.window().get_slot_label_width(); };

    editor.setAddress("/a/{n}");
    CHECK(width() == Approx(70.0f)); // "{n}" and "value": no narrower than it always was
    editor.setAddress("/qlc/{button}");
    CHECK(width() >= 72.0f);
    // A placeholder of the operator's own, longer than any sensible column: held to the most.
    editor.setAddress("/show/{the_clip_for_the_drop}");
    CHECK(width() == Approx(112.0f));

    // A MIDI note's value is its velocity.
    const auto note =
        std::find(takt4::trigger::kMessageKinds.begin(), takt4::trigger::kMessageKinds.end(),
                  takt4::trigger::Message::Kind::MidiNote) -
        takt4::trigger::kMessageKinds.begin();
    editor.pickSend(static_cast<int>(note));
    bool velocity = false;
    const auto slots = editor.window().get_slots();
    for (std::size_t i = 0; i < slots->row_count(); ++i) {
        velocity = velocity || std::string(slots->row_data(i)->label) == "velocity";
    }
    REQUIRE(velocity);
    CHECK(width() >= 72.0f);
}

TEST_CASE("no trigger's name is cut short in its box", "[ui][trigger]") {
    // "beat 1 after a lock or DOWNBEAT" read "beat 1 after a loc..." and never said DOWNBEAT.
    Rig rig;
    RulesController editor(rig.runner, {});
    auto& window = editor.window();
    editor.add();
    for (std::size_t i = 0; i < takt4::trigger::kTriggers.size(); ++i) {
        INFO(takt4::trigger::labelOf(takt4::trigger::kTriggers[i]));
        editor.pickTrigger(static_cast<int>(i));
        editor.tick();
        (void)takt4::tests::render(window, 960, 900);
        CHECK(window.get_trigger_name_whole());
    }
}

TEST_CASE("three Resolume layers, from one pick", "[ui][trigger]") {
    // What the preset is for: clips triggered at random, over OSC, on all three of Resolume's
    // layers. One pick in the rig picker, and the three rules that come out are checked against
    // what Resolume needs of them.
    Rig rig;
    RulesController editor(rig.runner, {});

    // The menu offers the presets themselves and nothing else — it used to carry an "add a
    // preset..." entry at the front because a ComboBox has to sit on something. The window
    // adds the one back on (`rig-added(i + 1)`), so the two counts have to agree here or a
    // pick lands on the preset next to the one that was clicked.
    const auto offered = editor.window().get_rig_presets();
    REQUIRE(offered->row_count() == takt4::ui::rule_presets::kRigPresets.size());
    CHECK(std::string(*offered->row_data(0)) == "Resolume: clips on 3 layers");

    editor.addRig(1); // "Resolume: clips on 3 layers"
    REQUIRE(editor.rules().size() == 3);

    // **Highest layer first**, because that is the way Resolume stacks them: 3 above 2 above
    // 1, so a list running 1, 2, 3 down the screen is the operator's rig upside down.
    // Only the order is reversed: the layer numbers, the periods and the seeds are unchanged.
    for (int row = 0; row < 3; ++row) {
        const int layer = 3 - row;
        const Rule::Config& rule = editor.rules()[static_cast<std::size_t>(row)];
        INFO("row " << row << " should be layer " << layer);
        CHECK(rule.address == "/composition/layers/{layer}/clips/{clip}/connect");
        REQUIRE(rule.segments.size() == 2);
        // The layer is fixed and the clip is shuffled: three layers, each picking its own clip.
        CHECK(rule.segments[0].kind == GeneratorKind::Fixed);
        CHECK(rule.segments[0].fixed.asInt() == layer);
        CHECK(rule.segments[1].kind == GeneratorKind::Shuffle);
        // Resolume's connect is a mouse click, and without the release the clip stays held.
        REQUIRE(rule.followUps.size() == 1);
        CHECK_FALSE(rule.followUps.front().kind.has_value());
        CHECK(rule.followUps.front().value.asInt() == 0);
        // Armed, like every rule the editor makes. A preset is a rig somebody asked for by
        // name; arriving switched off behind an unlabelled tick box was the state nobody
        // could see the reason for.
        CHECK(rule.enabled);
        CHECK(Rule(rule).valid());
    }

    SECTION("with three seeds, or all three layers fire the same clip as each other") {
        CHECK(editor.rules()[0].seed != editor.rules()[1].seed);
        CHECK(editor.rules()[1].seed != editor.rules()[2].seed);
    }

    SECTION("and three periods, so the three do not all change on one downbeat") {
        // Three layers changing together is one event, not three.
        CHECK(editor.rules()[0].every != editor.rules()[1].every);
        CHECK(editor.rules()[1].every != editor.rules()[2].every);
    }

    SECTION("adding the same rig twice keeps both, with ids that stay unique") {
        // The control input addresses a rule by id and `TriggerEngine::find` takes the first of
        // a pair, so a duplicate id would make `/ctl/rule/<id>/enable` mean the wrong rule.
        editor.addRig(1);
        REQUIRE(editor.rules().size() == 6);
        std::set<std::string> ids;
        for (const Rule::Config& rule : editor.rules()) {
            ids.insert(rule.id);
        }
        CHECK(ids.size() == 6);
    }

    SECTION("and what they send is three layers of clips, over a real socket") {
        // End to end: the rules the preset built, fired through the engine, at a runner that
        // really sends, to a socket that really receives. Nothing about this is a mock. (It
        // used to read the runner's own log of what it fired and call that a socket.)
        LoopbackReceiver receiver;
        takt4::output::OutputTarget resolume;
        resolume.id = "o-0000cafe";
        resolume.name = "resolume";
        resolume.host = "127.0.0.1";
        resolume.port = receiver.port();
        rig.runner.post(takt4::output::OutputCommand::outputs({resolume}));
        REQUIRE(rig.runner.transports().osc().targetCount() == 1);

        for (const Rule::Config& rule : editor.rules()) {
            rig.runner.post(takt4::output::OutputCommand::testRule(rule.id));
        }

        std::set<std::string> layers;
        std::size_t seen = 0;
        for (std::string datagram = receiver.receive(); !datagram.empty();
             datagram = receiver.receive()) {
            ++seen;
            const std::size_t at = datagram.find("/composition/layers/");
            if (at != std::string::npos) {
                layers.insert(datagram.substr(at + 20, 1));
            }
        }
        INFO(seen << " datagrams arrived");
        CHECK(layers == std::set<std::string>{"1", "2", "3"});
    }
}

TEST_CASE("the other rigs a pick builds", "[ui][trigger]") {
    Rig rig;
    RulesController editor(rig.runner, {});

    SECTION("Resolume's own tempo, at its tempo controller's address") {
        editor.addRig(2);
        REQUIRE(editor.rules().size() == 2);
        CHECK(editor.rules()[0].address == "/composition/tempocontroller/tempo");
        // Resolume's tempo controller takes a float normalised 0-1 across 20-500 BPM, which is
        // exactly what the Live generator's BpmNormalised source exists for.
        CHECK(editor.rules()[0].value.kind == GeneratorKind::Live);
        CHECK(editor.rules()[0].value.source == takt4::trigger::LiveSource::BpmNormalised);
        CHECK(editor.rules()[0].value.normaliseLow == Approx(20.0));
        CHECK(editor.rules()[0].value.normaliseHigh == Approx(500.0));
        CHECK(editor.rules()[1].address == "/composition/tempocontroller/resync");
    }

    SECTION("a dashboard parameter that breathes rather than jumping") {
        editor.addRig(3);
        REQUIRE(editor.rules().size() == 1);
        const Rule::Config& rule = editor.rules()[0];
        CHECK(rule.value.kind == GeneratorKind::Ramp);
        CHECK(rule.value.rampFloat);
        // On every beat: a ramp is only as smooth as it is sampled.
        CHECK(rule.trigger == Trigger::Beat);
        CHECK(Rule(rule).valid());
    }

    SECTION("a euclidean pattern out to MIDI") {
        editor.addRig(4);
        REQUIRE(editor.rules().size() == 1);
        const Rule::Config& rule = editor.rules()[0];
        CHECK(rule.trigger == Trigger::Euclid);
        CHECK(rule.every == 8);
        CHECK(rule.pulses == 3); // the tresillo
        CHECK(rule.sendKind == takt4::trigger::Message::Kind::MidiNote);
        CHECK(Rule(rule).valid());
        // The pattern shows in the editor as something a person can read before it plays.
        editor.pick(0);
        CHECK(std::string(editor.window().get_euclid_pattern()) == "x..x..x.");
    }

    SECTION("and the picker's own label adds nothing") {
        editor.addRig(0);
        CHECK(editor.rules().empty());
    }
}

TEST_CASE("a rule that reaches nothing says so in the list, on TEST and in the log",
          "[ui][trigger]") {
    // It had a green dot, a rising count and log lines like any other: an OSC rule sent to an
    // output since deleted, a MIDI rule on a rig with no MIDI, a color aimed at lamps with none.
    Rig rig;
    RulesController editor(rig.runner, {});
    takt4::output::OutputTarget deck;
    deck.id = "o-deck";
    deck.name = "deck";
    takt4::output::OutputTarget desk = deck;
    desk.id = "o-desk";
    desk.name = "desk";
    desk.kind = takt4::output::OutputTarget::Kind::Midi;
    takt4::output::OutputTarget node = deck;
    node.id = "o-node";
    node.name = "node";
    node.kind = takt4::output::OutputTarget::Kind::ArtNet;
    takt4::dmx::Fixture lamp = takt4::dmx::fixtureFromMode("lamp", 0, 0, 1);
    lamp.id = "f-lamp";
    const auto nowhere = [&editor](int row) {
        return std::string(
            editor.window().get_rules()->row_data(static_cast<std::size_t>(row))->nowhere);
    };
    const auto after = [&editor] { // a press on TEST, as the status line and the log have it
        editor.test();
        editor.tick();
        return std::pair{std::string(editor.window().get_status()),
                         std::string(editor.window().get_log()->row_data(0)->message)};
    };
    editor.setTargets({deck});
    editor.setPatch({lamp});
    editor.add();
    editor.setAddress("/fire");

    CHECK(nowhere(0).empty());
    CHECK(after().second.find("reaches nothing") == std::string::npos);

    SECTION("the outputs it names switched off, or gone") {
        editor.setOutputs("deck");
        CHECK(nowhere(0).empty());
        deck.enabled = false;
        editor.setTargets({deck});
        CHECK(nowhere(0) == "no OSC output is on");
        takt4::output::OutputTarget wall = deck;
        wall.id = "o-wall";
        wall.name = "wall";
        wall.enabled = true;
        editor.setTargets({wall});
        CHECK(nowhere(0) == "the outputs it sends to are off or gone");
        const auto [status, logged] = after();
        CHECK(status == "TEST reaches nothing: the outputs it sends to are off or gone");
        CHECK(logged.find("(reaches nothing: the outputs it sends to are off or gone)") !=
              std::string::npos);
        CHECK(editor.window().get_log()->row_data(0)->muted); // drawn apart from what went out
        // And right again the moment it is.
        editor.setOutputs("");
        CHECK(nowhere(0).empty());
        // A rule switched off is not asked for anything.
        editor.setTargets({});
        CHECK_FALSE(nowhere(0).empty());
        editor.setEnabled(false);
        CHECK(nowhere(0).empty());
    }
    SECTION("a MIDI rule with no MIDI output") {
        editor.pickSend(
            positionIn(takt4::trigger::kMessageKinds, takt4::trigger::Message::Kind::MidiNote));
        CHECK(nowhere(0) == "no MIDI output is on");
        editor.setTargets({deck, desk});
        CHECK(nowhere(0).empty());
    }
    SECTION("lighting") {
        editor.pickSend(
            positionIn(takt4::trigger::kMessageKinds, takt4::trigger::Message::Kind::Dmx));
        CHECK(nowhere(0) == "no Art-Net output is on");
        editor.setTargets({deck, node});
        CHECK(nowhere(0) == "no fixture is picked");
        editor.setFixtureChosen("f-lamp", true);
        CHECK(nowhere(0).empty());
        CHECK(std::string(editor.window().get_fixtures_available()) == "reaches 1 fixture");
        editor.pickEffect(positionIn(takt4::dmx::kEffectKinds, takt4::dmx::EffectKind::Color));
        CHECK(nowhere(0) == "its fixtures have no color channel");
        editor.pickEffect(positionIn(takt4::dmx::kEffectKinds, takt4::dmx::EffectKind::Position));
        CHECK(nowhere(0) == "its fixtures cannot move");
        editor.pickEffect(positionIn(takt4::dmx::kEffectKinds, takt4::dmx::EffectKind::Level));
        lamp.enabled = false;
        editor.setPatch({lamp});
        CHECK(nowhere(0) == "its fixtures are left out of the show");
        editor.setPatch({});
        CHECK(nowhere(0) == "its fixtures are not in the patch");
        // The field beside the lights says when none of it is sent to a node.
        lamp.enabled = true;
        editor.setPatch({lamp});
        editor.setTargets({deck});
        CHECK(std::string(editor.window().get_fixtures_available()) ==
              "reaches 1 fixture \xE2\x80\x94 but no Art-Net output is on");
        CHECK(editor.window().get_fixtures_reaches_nothing());
    }
}

TEST_CASE("a rule is routed by naming outputs", "[ui][trigger]") {
    Rig rig;
    RulesController editor(rig.runner, {});
    std::vector<takt4::output::OutputTarget> targets(2);
    targets[0].id = "o-0000000d";
    targets[0].name = "deck";
    targets[0].port = 7000;
    targets[1].id = "o-0000000e";
    targets[1].name = "wall";
    targets[1].port = 7001;
    editor.setTargets(targets);

    editor.add();
    editor.setAddress("/fire");

    // Empty is everywhere, and says which everywhere is — an operator who has just added a
    // second output otherwise has no way to know the rule now reaches it too.
    CHECK(editor.rules()[0].outputs.empty());
    CHECK(std::string(editor.window().get_outputs_available()) == "every output: deck, wall");

    // Named by what they are called, held by what they are: the rule keeps the ids.
    editor.setOutputs("deck, wall");
    CHECK(editor.rules()[0].outputs == std::vector<std::string>{"o-0000000d", "o-0000000e"});
    CHECK(std::string(editor.window().get_outputs_available()) == "reaches 2 outputs");

    SECTION("renaming an output leaves the rule routed to it") {
        // Renaming an OSC target broke every rule routed to it, and each had to be routed again
        // by hand.
        rig.runner.post(takt4::output::OutputCommand::outputs(targets));
        REQUIRE(rig.runner.triggers().rule(0).outputMask() == 0b11);
        targets[0].name = "media server";
        editor.setTargets(targets);
        rig.runner.post(takt4::output::OutputCommand::outputs(targets));
        CHECK(editor.rules()[0].outputs == std::vector<std::string>{"o-0000000d", "o-0000000e"});
        CHECK(std::string(editor.window().get_outputs_available()) == "reaches 2 outputs");
        CHECK(rig.runner.triggers().rule(0).outputMask() == 0b11);
    }

    SECTION("a switched-off output is not counted as reached, and is said") {
        // It said "reaches 2 outputs" over a rule one of whose two outputs was off.
        targets[1].enabled = false;
        editor.setTargets(targets);
        CHECK(std::string(editor.window().get_outputs_available()) ==
              "reaches 1 output; wall is switched off");
        editor.setOutputs("");
        CHECK(std::string(editor.window().get_outputs_available()) ==
              "every output: deck; wall is switched off");
        targets[0].enabled = false;
        editor.setTargets(targets);
        CHECK(std::string(editor.window().get_outputs_available()) ==
              "every output: deck, wall are switched off");
    }

    SECTION("a name this rig does not have is kept, and said") {
        // A preset written where there was a "lights" output should still say "lights", so
        // that plugging it back in restores the routing rather than needing it retyped.
        editor.setOutputs("lights");
        CHECK(editor.rules()[0].outputs == std::vector<std::string>{"lights"});
        CHECK(std::string(editor.window().get_outputs_available()) ==
              "1 output it was routed to is gone");
    }

    SECTION("clearing the field is back to everywhere") {
        editor.setOutputs("deck");
        editor.setOutputs("");
        CHECK(editor.rules()[0].outputs.empty());
    }
}

TEST_CASE("the routing is ticked from the rig's own list of outputs", "[ui][trigger]") {
    // It used to be a field of comma-separated names, which asks an operator to remember
    // what their outputs are called and to spell each the same way twice — and a typo there
    // is a rule that silently sends nowhere. The rig knows what it has; this offers them.
    Rig rig;
    RulesController editor(rig.runner, {});
    std::vector<takt4::output::OutputTarget> targets(2);
    targets[0].id = "o-0000000d";
    targets[0].name = "deck";
    targets[1].id = "o-0000000e";
    targets[1].name = "wall";
    editor.setTargets(targets);
    const std::string deck = targets[0].id;
    const std::string wall = targets[1].id;

    editor.add();
    editor.setAddress("/fire");

    const auto choices = [&editor] { return editor.window().get_output_choices(); };

    // A rule that names nothing reaches every output, and that is the state the list opens
    // in: the "every output" line ticked, and the outputs themselves not.
    CHECK(editor.window().get_outputs_all());
    CHECK(std::string(editor.window().get_outputs_summary()) == "every output");
    REQUIRE(choices()->row_count() == 2);
    CHECK(std::string(choices()->row_data(0)->name) == "deck");
    // What a tick sends back is the output's id, not its name.
    CHECK(std::string(choices()->row_data(0)->key) == deck);
    CHECK_FALSE(choices()->row_data(0)->chosen);
    CHECK_FALSE(choices()->row_data(1)->chosen);

    SECTION("ticking one routes the rule to it alone") {
        editor.setOutputChosen(deck, true);
        CHECK(editor.rules()[0].outputs == std::vector<std::string>{deck});
        CHECK_FALSE(editor.window().get_outputs_all());
        CHECK(std::string(editor.window().get_outputs_summary()) == "deck");
        CHECK(choices()->row_data(0)->chosen);
        CHECK_FALSE(choices()->row_data(1)->chosen);

        // And more than one, which is the whole reason this is not a ComboBox.
        editor.setOutputChosen(wall, true);
        CHECK(editor.rules()[0].outputs == std::vector<std::string>{deck, wall});
        CHECK(std::string(editor.window().get_outputs_summary()) == "deck, wall");
    }

    SECTION("a renamed output stays ticked, under its new name") {
        editor.setOutputChosen(deck, true);
        targets[0].name = "media server";
        editor.setTargets(targets);
        CHECK(editor.rules()[0].outputs == std::vector<std::string>{deck});
        CHECK(std::string(editor.window().get_outputs_summary()) == "media server");
        CHECK(std::string(choices()->row_data(0)->name) == "media server");
        CHECK(choices()->row_data(0)->chosen);
        CHECK_FALSE(choices()->row_data(0)->missing);
    }

    SECTION("ticking the same one twice does not name it twice") {
        editor.setOutputChosen(deck, true);
        editor.setOutputChosen(deck, true);
        CHECK(editor.rules()[0].outputs == std::vector<std::string>{deck});
    }

    SECTION("unticking the last one is every output again") {
        // An empty list *is* everywhere (`output::resolveOutputs`), so there is no third
        // state to get wrong: the two cannot disagree because there is only one of them.
        editor.setOutputChosen(deck, true);
        editor.setOutputChosen(deck, false);
        CHECK(editor.rules()[0].outputs.empty());
        CHECK(editor.window().get_outputs_all());
        CHECK(std::string(editor.window().get_outputs_summary()) == "every output");
    }

    SECTION("and every output is one click from anywhere") {
        editor.setOutputChosen(wall, true);
        editor.chooseAllOutputs();
        CHECK(editor.rules()[0].outputs.empty());
        CHECK(editor.window().get_outputs_all());
    }

    SECTION("an output this rig has not got is listed, marked, and can only be taken off") {
        // A preset written where there was a "lights" output. It cannot be typed back — the
        // list is the rig's — so it has to be visible while it is still named.
        editor.setOutputs("lights");
        REQUIRE(choices()->row_count() == 3);
        CHECK(std::string(choices()->row_data(2)->name) == "an output that is gone");
        CHECK(std::string(choices()->row_data(2)->key) == "lights");
        CHECK(choices()->row_data(2)->chosen);
        CHECK(choices()->row_data(2)->missing);
        CHECK_FALSE(choices()->row_data(0)->missing);

        editor.setOutputChosen("lights", false);
        CHECK(editor.rules()[0].outputs.empty());
        CHECK(choices()->row_count() == 2);
    }

    SECTION("an output added to the rig appears in the list") {
        targets.emplace_back();
        targets[2].id = "o-0000000f";
        targets[2].name = "haze";
        editor.setTargets(targets);
        REQUIRE(choices()->row_count() == 3);
        CHECK(std::string(choices()->row_data(2)->name) == "haze");
    }

    SECTION("and the list follows the selected rule") {
        editor.setOutputChosen(wall, true);
        editor.add();
        CHECK(editor.window().get_outputs_all());
        editor.pick(0);
        CHECK(std::string(editor.window().get_outputs_summary()) == "wall");
    }
}

TEST_CASE("a list typed into the editor is the sequence that comes out", "[ui][trigger]") {
    Rig rig;
    RulesController editor(rig.runner, {});
    editor.add();
    editor.setAddress("/fire/{what}");
    REQUIRE(editor.rules().front().segments.size() == 1);

    SECTION("numbers stay numbers and names stay names") {
        // The generators produce `trigger::Value`, so a sequence can be of anything a
        // rule can send — which is what lets an address name its own sections.
        editor.setSlotValues(0, "intro, build, drop");
        const takt4::trigger::Generator::Config& config = editor.rules().front().segments[0];
        REQUIRE(config.values.size() == 3);
        CHECK(config.values[0].kind() == takt4::trigger::Value::Kind::Text);
        CHECK(config.values[0].text() == "intro");

        editor.setSlotValues(0, "3, 7, 1, 12");
        CHECK(editor.rules().front().segments[0].values[0].kind() ==
              takt4::trigger::Value::Kind::Int);
    }

    SECTION("it is written the way it was typed, so the field reads back") {
        editor.setSlotValues(0, "  3 ,7,  1 , 12 ");
        REQUIRE(editor.rules().front().segments[0].values.size() == 4);
        // Whitespace forgiven, because a person typed it.
        CHECK(editor.rules().front().segments[0].values[2].asInt() == 1);
    }

    SECTION("in order is a different rule from shuffled, and both are one click") {
        editor.setSlotValues(0, "3, 7, 1, 12");
        editor.pickSlotKind(0, 2); // Cycle
        CHECK(editor.rules().front().segments[0].kind == GeneratorKind::Cycle);
        CHECK(editor.rules().front().segments[0].pool == Pool::List);
    }

    SECTION("what the editor shows back is what the generator accepted") {
        // The generators' clamp-never-refuse policy, made visible. A range typed backwards is
        // a range, not an error — and an operator who cannot see it was swapped has no way
        // to know it happened.
        editor.setSlotRange(0, "12 - 3");
        const SlotRow shown = *editor.window().get_slots()->row_data(0);
        CHECK(shown.low == 3);
        CHECK(shown.high == 12);

        // And a no-repeat wider than the pool can satisfy comes back cut to what can.
        editor.setSlotValues(0, "1, 2, 3");
        editor.setSlotNoRepeat(0, 40);
        CHECK(editor.window().get_slots()->row_data(0)->no_repeat == 2);
    }

    SECTION("switching a range to a list starts from the range that was there") {
        // Otherwise the operator ticks the box and their values vanish, which reads as the
        // control having lost them.
        editor.setSlotRange(0, "1 - 5");
        editor.setSlotPool(0, true);
        const std::vector<takt4::trigger::Value>& values =
            editor.rules().front().segments[0].values;
        REQUIRE(values.size() == 5);
        CHECK(values[0].asInt() == 1);
        CHECK(values[4].asInt() == 5);
    }
}

TEST_CASE("the address and its chips stay in step", "[ui][trigger]") {
    // What makes a rule valid is mostly one generator per placeholder, so an edit that adds a
    // `{}` should hand the operator a chip rather than a rule that refuses to fire.
    Rig rig;
    RulesController editor(rig.runner, {});
    editor.add();

    editor.setAddress("/a/{one}/b");
    CHECK(editor.rules().front().segments.size() == 1);
    CHECK(Rule(editor.rules().front()).valid());

    editor.setAddress("/a/{one}/b/{two}");
    CHECK(editor.rules().front().segments.size() == 2);
    CHECK(Rule(editor.rules().front()).valid());

    editor.setAddress("/a/b");
    CHECK(editor.rules().front().segments.empty());
    CHECK(Rule(editor.rules().front()).valid());
}

TEST_CASE("the host preset picker says what the rule is, and custom empties it", "[ui][trigger]") {
    // Picking the Resolume preset, then changing the picker back to "custom", left the Resolume
    // address, its two chips and its press-then-release all still there under a box that said
    // "custom". Both halves of that were wrong — the box never followed the rule, and "custom"
    // did nothing.
    Rig rig;
    RulesController editor(rig.runner, {});
    editor.add();

    editor.pickHostPreset(1); // Resolume 7 — clip
    REQUIRE(editor.rules().front().address == "/composition/layers/{layer}/clips/{clip}/connect");
    REQUIRE(editor.rules().front().segments.size() == 2);
    CHECK(editor.rules().front().followUps.size() == 1);
    // The picker names the preset the address is, rather than whatever was last clicked.
    CHECK(editor.window().get_host_preset_index() == 1);

    SECTION("custom clears the address, its chips and the host's release") {
        editor.pickHostPreset(0);
        CHECK(editor.rules().front().address.empty());
        CHECK(editor.rules().front().segments.empty());
        // Press-then-release is a fact about Resolume's `connect`, not about OSC.
        CHECK(editor.rules().front().followUps.empty());
        CHECK(editor.window().get_host_preset_index() == 0);
        CHECK(std::string(editor.window().get_address()).empty());
        // And it says so, on a status line that until now nothing drew.
        CHECK(std::string(editor.window().get_status()).find("Cleared") != std::string::npos);
        CHECK_FALSE(editor.window().get_status_is_error());
    }

    SECTION("editing one character of a preset's address is no longer that preset") {
        editor.setAddress("/composition/layers/{layer}/clips/{clip}/select");
        CHECK(editor.window().get_host_preset_index() == 0);
        // What the operator typed is kept; only the picker's claim about it changed.
        CHECK(editor.rules().front().address == "/composition/layers/{layer}/clips/{clip}/select");
        CHECK(editor.rules().front().segments.size() == 2);
    }

    SECTION("and selecting another rule brings that rule's answer, not this one's") {
        editor.add();
        CHECK(editor.window().get_host_preset_index() == 0);
        editor.pick(0);
        CHECK(editor.window().get_host_preset_index() == 1);
    }

    SECTION("custom picked again over an address of the operator's own changes nothing") {
        // A dropdown reports a pick of the entry it already shows — the mouse wheel over a
        // focused one does it a notch at a time — and this one reads "custom" for any address
        // that is not a preset's, so scrolling past it wiped the address and every follow-up.
        editor.setAddress("/my/own/{n}");
        editor.addFollowUp();
        REQUIRE(editor.window().get_host_preset_index() == 0);
        const std::size_t follows = editor.rules().front().followUps.size();
        editor.pickHostPreset(0);
        CHECK(editor.rules().front().address == "/my/own/{n}");
        CHECK(editor.rules().front().segments.size() == 1);
        CHECK(editor.rules().front().followUps.size() == follows);
        CHECK_FALSE(editor.window().get_status_is_error());
    }

    SECTION("the next edit that works takes the status line back down") {
        editor.pickHostPreset(0);
        REQUIRE(!std::string(editor.window().get_status()).empty());
        editor.rename("something");
        CHECK(std::string(editor.window().get_status()).empty());
    }
}

TEST_CASE("a new rule arrives with a name, numbered", "[ui][trigger]") {
    // A list of "(unnamed)" rows is a list nobody can read, and naming a rule is a step an
    // operator building one will skip. The number at least says which of them this is.
    Rig rig;
    RulesController editor(rig.runner, {});

    editor.add();
    editor.add();
    editor.add();
    REQUIRE(editor.rules().size() == 3);
    CHECK(editor.rules()[0].name == "Trigger #1");
    CHECK(editor.rules()[1].name == "Trigger #2");
    CHECK(editor.rules()[2].name == "Trigger #3");

    SECTION("and the number is not one already taken") {
        // Deleting from the middle would otherwise make two rules called the same thing,
        // since the next number comes from how many there are.
        editor.pick(1);
        editor.remove();
        editor.add();
        REQUIRE(editor.rules().size() == 3);
        CHECK(editor.rules()[2].name == "Trigger #4");
    }
}

TEST_CASE("several rules are chosen at once, and acted on at once", "[ui][trigger]") {
    // Control-click and shift-click in the rule list choose several rules, to copy or delete
    // at once.
    Rig rig;
    RulesController editor(rig.runner, {});
    for (int i = 0; i < 5; ++i) {
        editor.add();
    }
    REQUIRE(editor.rules().size() == 5);

    SECTION("a plain click is one row, as it always was") {
        editor.pick(2);
        CHECK(editor.chosen() == std::vector<int>{2});
        CHECK(editor.selected() == 2);
    }

    SECTION("control adds and removes one row at a time") {
        editor.pick(1);
        editor.pickWith(3, true, false);
        editor.pickWith(4, true, false);
        CHECK(editor.chosen() == std::vector<int>{1, 3, 4});
        // The editor follows the row that was clicked, whichever way the click went.
        CHECK(editor.selected() == 4);
        editor.pickWith(3, true, false);
        CHECK(editor.chosen() == std::vector<int>{1, 4});
    }

    SECTION("control never empties the selection") {
        // With nothing chosen there is no rule for the editor to show and none for the marks
        // to act on, so the last one stays.
        editor.pick(2);
        editor.pickWith(2, true, false);
        CHECK(editor.chosen() == std::vector<int>{2});
    }

    SECTION("shift takes the run from the anchor, and the anchor stays put") {
        editor.pick(1);
        editor.pickWith(3, false, true);
        CHECK(editor.chosen() == std::vector<int>{1, 2, 3});
        // Again from the same anchor rather than from where the last shift-click landed, so
        // the run shrinks instead of walking off down the list.
        editor.pickWith(2, false, true);
        CHECK(editor.chosen() == std::vector<int>{1, 2});
        // And backwards over the anchor.
        editor.pickWith(0, false, true);
        CHECK(editor.chosen() == std::vector<int>{0, 1});
    }

    SECTION("deleting takes every chosen rule") {
        editor.pick(1);
        editor.pickWith(3, false, true);
        const std::string kept = editor.rules()[4].id;
        editor.remove();
        REQUIRE(editor.rules().size() == 2);
        CHECK(editor.rules()[1].id == kept);
        // The row that moved up into the first hole, which is where the eye is.
        CHECK(editor.selected() == 1);
        CHECK(editor.chosen() == std::vector<int>{1});
    }

    SECTION("duplicating takes every chosen rule, in order, after the last of them") {
        editor.pick(0);
        editor.pickWith(1, false, true);
        const std::string first = editor.rules()[0].id;
        const std::string second = editor.rules()[1].id;
        editor.duplicate();
        REQUIRE(editor.rules().size() == 7);
        CHECK(editor.rules()[2].id != first);
        CHECK(editor.rules()[3].id != second);
        // Distinct ids, or a control surface's /ctl/rule/<id>/enable is ambiguous — including
        // between two copies made in the same gesture.
        CHECK(editor.rules()[2].id != editor.rules()[3].id);
        // The copies are what the operator is looking at now.
        CHECK(editor.chosen() == std::vector<int>{2, 3});
    }

    SECTION("a copy made after one was deleted is not given the deleted one's id") {
        // "<id>-copy" came out the same again, so a control surface's button aimed at the
        // deleted copy drove the next copy made.
        editor.pick(0);
        editor.duplicate();
        const std::string deleted = editor.rules()[1].id;
        editor.pick(1);
        editor.remove();
        editor.pick(0);
        editor.duplicate();
        CHECK(editor.rules()[1].id != deleted);
        CHECK(editor.rules()[1].id.rfind("r-", 0) == 0);
    }

    SECTION("a mark on a row outside the selection acts on that row alone") {
        editor.pick(0);
        editor.pickWith(1, false, true);
        REQUIRE(editor.chosen().size() == 2);
        editor.removeAt(4);
        CHECK(editor.rules().size() == 4); // one gone, not three
    }

    SECTION("a mark on a row inside the selection acts on all of it") {
        editor.pick(0);
        editor.pickWith(2, false, true);
        editor.removeAt(1);
        CHECK(editor.rules().size() == 2);
    }

    SECTION("a preset arrives selected whole, so it can be undone in one gesture") {
        editor.addRig(1); // three Resolume layers
        REQUIRE(editor.rules().size() == 8);
        CHECK(editor.chosen() == std::vector<int>{5, 6, 7});
        editor.remove();
        CHECK(editor.rules().size() == 5);
    }
}

TEST_CASE("the rule list is edited by clicking too", "[ui][trigger]") {
    Rig rig;
    RulesController editor(rig.runner, {});

    editor.add();
    editor.rename("first");
    editor.add();
    editor.rename("second");
    REQUIRE(editor.rules().size() == 2);
    CHECK(editor.selected() == 1);

    SECTION("ids are distinct, because a control surface addresses a rule by one") {
        CHECK(editor.rules()[0].id != editor.rules()[1].id);
        // And each is usable as an OSC address segment, which is what `Rule` checks first.
        // Both rules are still invalid — a new one has no address — so this asks the
        // narrower question the ids are actually about.
        CHECK(Rule(editor.rules()[0]).problem().find("id") == std::string::npos);
        CHECK(Rule(editor.rules()[1]).problem().find("id") == std::string::npos);
    }

    SECTION("a new rule is armed, named, and says what it still needs") {
        // An invalid rule is held and shown rather than refused. A brand-new one is
        // exactly that state, and the list's own dot is where it shows — which is why being
        // armed costs nothing: it cannot fire until it has an address.
        CHECK(editor.rules()[0].enabled);
        const Rule fresh(editor.rules()[0]);
        CHECK_FALSE(fresh.valid());
        CHECK(fresh.problem() == "an OSC rule needs an address");
    }

    SECTION("seeds are distinct, or every rule fires the same clip as every other") {
        CHECK(editor.rules()[0].seed != editor.rules()[1].seed);
    }

    SECTION("a copy is a different rule, not the same one twice") {
        editor.pick(0);
        editor.duplicate();
        REQUIRE(editor.rules().size() == 3);
        CHECK(editor.selected() == 1); // the copy, ready to edit
        CHECK(editor.rules()[1].id != editor.rules()[0].id);
        CHECK(editor.rules()[1].seed != editor.rules()[0].seed);
        CHECK(editor.rules()[1].name == "first copy");
    }

    SECTION("deleting keeps a selection where it can") {
        editor.remove();
        REQUIRE(editor.rules().size() == 1);
        CHECK(editor.selected() == 0);
        CHECK(editor.rules()[0].name == "first");

        editor.remove();
        CHECK(editor.rules().empty());
        CHECK(editor.selected() == -1);
        // And every edit is a no-op rather than a crash with nothing selected.
        editor.rename("nobody");
        editor.setEvery(4);
        editor.setSlotValues(0, "1, 2");
        CHECK(editor.rules().empty());
    }

    SECTION("what the editor has is what the output thread has") {
        CHECK(rig.runner.triggers().ruleCount() == 2);
        editor.remove();
        CHECK(rig.runner.triggers().ruleCount() == 1);
    }
}

TEST_CASE("the conditions an operator types are read leniently", "[ui][trigger]") {
    Rig rig;
    RulesController editor(rig.runner, {});
    editor.add();

    SECTION("a BPM range, however it is written") {
        for (const char* text : {"120 - 140", "120-140", "120 to 140", "140 - 120", " 120  140 "}) {
            INFO(text);
            editor.setBpmRange(text);
            CHECK(editor.rules().front().conditions.minBpm == Approx(120.0));
            CHECK(editor.rules().front().conditions.maxBpm == Approx(140.0));
        }
    }

    SECTION("and cleared back to any") {
        editor.setBpmRange("120 - 140");
        editor.setBpmRange("any");
        CHECK(editor.rules().front().conditions.minBpm == Approx(0.0));
        CHECK(editor.rules().front().conditions.maxBpm == Approx(1000.0));
    }

    SECTION("something that is not a range is refused rather than half-applied") {
        editor.setBpmRange("120 - 140");
        editor.setBpmRange("fast");
        CHECK(editor.rules().front().conditions.minBpm == Approx(120.0));
        CHECK(editor.window().get_status_is_error());
    }

    SECTION("milliseconds on screen, seconds in the rule") {
        editor.setCooldown("500");
        CHECK(editor.rules().front().cooldownSeconds == Approx(0.5));
        // The same for a follow-up's own delay, which is two numbers rather than one — see
        // `trigger::FollowUp::delayBeats` — so the unit is picked before the number is typed.
        editor.addFollowUp();
        editor.pickFollowUnit(0, 0); // milliseconds
        editor.setFollowDelay(0, "50");
        REQUIRE(editor.rules().front().followUps.size() == 1);
        CHECK(editor.rules().front().followUps.front().delaySeconds == Approx(0.05));
    }

    SECTION("intensity is a set, indexed by its own wire numbers") {
        editor.setIntensity(0, false);
        CHECK_FALSE(editor.rules().front().conditions.allows(takt4::features::Intensity::Calm));
        CHECK(editor.rules().front().conditions.allows(takt4::features::Intensity::Normal));
    }
}

TEST_CASE("PANIC is reachable from the editor and latches", "[ui][trigger]") {
    // PANIC has to be reachable from the UI, a keyboard shortcut, OSC and MIDI — for live use
    // that is not negotiable. This is the UI, and it is a latch rather than a flush.
    Rig rig;
    RulesController editor(rig.runner, {});
    editor.add();
    editor.setAddress("/fire");

    CHECK_FALSE(rig.runner.panicked());
    editor.panic();
    CHECK(rig.runner.panicked());
    CHECK(editor.window().get_panicked());

    // A second press is not a release — it used to be, so a double-click undid the halt.
    // RELEASE is its own button.
    editor.panic();
    CHECK(rig.runner.panicked());
    editor.releasePanic();
    CHECK_FALSE(rig.runner.panicked());
    CHECK_FALSE(editor.window().get_panicked());
}

TEST_CASE("the editor's PANIC holds through a double click and answers Escape", "[ui][trigger]") {
    // The same fixes as the main window's, driven with real clicks and keys: PANIC only engages,
    // RELEASE appears above it (below the preset menu) so PANIC does not move and the second
    // click of a double-click still lands on it, Escape is PANIC from anywhere in this window —
    // and Escape in a text box only leaves the box.
    Rig rig;
    RulesController editor(rig.runner, {});
    editor.add();
    const std::string before = editor.rules().front().name;
    auto& window = editor.window();
    window.show();
    window.window().dispatch_scale_factor_change_event(1.0f);
    window.window().dispatch_resize_event(
        slint::LogicalSize({takt4::ui::kRulesWindowWidth, takt4::ui::kRulesWindowHeight}));
    window.window().dispatch_window_active_changed_event(true);
    const auto click = [&window](float x, float y) {
        const slint::LogicalPosition at({x, y});
        window.window().dispatch_pointer_move_event(at);
        window.window().dispatch_pointer_press_event(at, slint::PointerEventButton::Left);
        window.window().dispatch_pointer_release_event(at, slint::PointerEventButton::Left);
    };
    const auto press = [&window](const std::string& key) {
        window.window().dispatch_key_press_event(slint::SharedString(key));
        window.window().dispatch_key_release_event(slint::SharedString(key));
    };
    const std::string escape(1, '\x1b');

    // PANIC: the bottom of the rule list, found by climbing from the window's bottom edge.
    constexpr float kX = 60.0f;
    float panicY = -1.0f;
    for (float y = takt4::ui::kRulesWindowHeight - 14.0f;
         y > takt4::ui::kRulesWindowHeight - 140.0f && panicY < 0.0f; y -= 4.0f) {
        click(kX, y);
        if (rig.runner.panicked()) {
            panicY = y;
        }
    }
    REQUIRE(panicY > 0.0f);
    click(kX, panicY); // the second click of the double-click
    CHECK(rig.runner.panicked());

    bool released = false;
    for (float y = panicY - 20.0f; y > panicY - 120.0f && !released; y -= 4.0f) {
        click(kX, y);
        released = !rig.runner.panicked();
    }
    CHECK(released);

    press(escape);
    CHECK(rig.runner.panicked());
    editor.releasePanic();

    // The rule's name box in the top row, found by typing into candidates until the name
    // changes. Only the hit is asserted on: it is the round in which Escape was inside a box.
    // Right of the "enabled" tick and MUTE, which a click would switch.
    bool found = false;
    bool panickedInBox = true;
    for (float y = 12.0f; y < 58.0f && !found; y += 4.0f) {
        for (float x = 480.0f; x < 880.0f && !found; x += 20.0f) {
            click(x, y);
            press("q");
            press(escape);
            if (editor.rules().front().name != before) {
                found = true;
                panickedInBox = rig.runner.panicked();
            }
            if (rig.runner.panicked()) {
                editor.releasePanic();
            }
        }
    }
    INFO("no click landed in the rule's name box");
    REQUIRE(found);
    CHECK_FALSE(panickedInBox);
    CHECK(editor.rules().front().name.find('q') != std::string::npos);
}

TEST_CASE("Escape and M still work in the rule editor when what was clicked is scrolled away",
          "[ui][control]") {
    // Three notches of the wheel were enough at 600 tall: both keys went dead until a click.
    Rig rig;
    RulesController editor(rig.runner, {});
    editor.add();
    editor.setAddress("/go");
    for (int k = 0; k < 12 && editor.rules()[0].trigger != Trigger::Bar; ++k) {
        editor.pickTrigger(k);
    }
    editor.setEvery(2); // every bar has nothing to halve
    editor.show();
    auto& window = editor.window();
    auto& slintWindow = window.window();
    slintWindow.dispatch_scale_factor_change_event(1.0f);
    slintWindow.dispatch_resize_event(
        slint::LogicalSize({takt4::ui::kRulesWindowWidth, takt4::ui::kRulesWindowHeight}));
    slintWindow.dispatch_window_active_changed_event(true);
    const auto settle = [] { slint::platform::update_timers_and_animations(); };
    const auto click = [&](float x, float y) {
        const slint::LogicalPosition at({x, y});
        slintWindow.dispatch_pointer_move_event(at);
        slintWindow.dispatch_pointer_press_event(at, slint::PointerEventButton::Left);
        slintWindow.dispatch_pointer_release_event(at, slint::PointerEventButton::Left);
        settle();
    };
    const auto press = [&](const std::string& key) {
        slintWindow.dispatch_key_press_event(slint::SharedString(key));
        slintWindow.dispatch_key_release_event(slint::SharedString(key));
        settle();
    };
    // The x2 button on the trigger's sheet, near the top of what scrolls, found by what it does.
    bool hit = false;
    for (float y = 112.0f; y < 170.0f && !hit; y += 6.0f) {
        for (float x = 600.0f; x < 1000.0f && !hit; x += 8.0f) {
            click(x, y);
            hit = std::string(window.get_rule_rate()) == "now every bar" &&
                  editor.rules().front().trigger == Trigger::Bar;
        }
    }
    REQUIRE(hit);
    slintWindow.dispatch_resize_event(slint::LogicalSize({takt4::ui::kRulesWindowWidth, 600.0f}));
    settle();
    const slint::LogicalPosition over({700.0f, 400.0f});
    for (int i = 0; i < 8; ++i) {
        slintWindow.dispatch_pointer_move_event(over);
        slintWindow.dispatch_pointer_scroll_event(over, 0.0f, -60.0f);
        for (int k = 0; k < 4; ++k) {
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
            settle();
        }
    }
    int fired = 0;
    window.on_manual_fired([&fired] { ++fired; });
    press("m");
    CHECK(fired == 1);
    press(std::string(1, '\x1b'));
    CHECK(rig.runner.panicked());
    editor.releasePanic();
    press(std::string(1, '\x1b'));
    CHECK(rig.runner.panicked());
}

TEST_CASE("the M key fires the manual rules from the editor too, and is a letter in a box",
          "[ui][trigger]") {
    // The trigger list offers "manual (M key)", and M only worked on the main window: a manual
    // rule built in the editor could not be fired from it (found 2026-09-30). Real keys, into the
    // window; the runner is not started, so what is posted is applied as it is posted.
    Rig rig;
    RulesController editor(rig.runner, {});
    editor.add();
    editor.setAddress("/fire");
    editor.pickTrigger(indexOf(Trigger::Manual));
    REQUIRE(editor.rules().front().trigger == Trigger::Manual);
    REQUIRE(rig.runner.triggers().rule(0).valid());
    const std::string before = editor.rules().front().name;
    auto& window = editor.window();
    window.show();
    window.window().dispatch_scale_factor_change_event(1.0f);
    window.window().dispatch_resize_event(
        slint::LogicalSize({takt4::ui::kRulesWindowWidth, takt4::ui::kRulesWindowHeight}));
    window.window().dispatch_window_active_changed_event(true);
    const auto settle = [] { slint::platform::update_timers_and_animations(); };
    const auto click = [&](float x, float y) {
        const slint::LogicalPosition at({x, y});
        window.window().dispatch_pointer_move_event(at);
        window.window().dispatch_pointer_press_event(at, slint::PointerEventButton::Left);
        window.window().dispatch_pointer_release_event(at, slint::PointerEventButton::Left);
        settle();
    };
    const auto press = [&](const std::string& key) {
        window.window().dispatch_key_press_event(slint::SharedString(key));
        window.window().dispatch_key_release_event(slint::SharedString(key));
        settle();
    };
    const auto fires = [&rig] { return rig.runner.triggers().rule(0).fires(); };

    // From the window's resting place, as it opens.
    press("m");
    CHECK(fires() == 1);
    press("M");
    CHECK(fires() == 2);
    // A held key repeats; only its first press counts.
    window.window().dispatch_key_press_event(slint::SharedString("m"));
    window.window().dispatch_key_press_repeat_event(slint::SharedString("m"));
    window.window().dispatch_key_press_repeat_event(slint::SharedString("m"));
    window.window().dispatch_key_release_event(slint::SharedString("m"));
    settle();
    CHECK(fires() == 3);

    // In the rule's name box it is a letter. Found as the Escape test finds it, by typing into
    // candidates until the name changes.
    bool found = false;
    for (float y = 12.0f; y < 58.0f && !found; y += 4.0f) {
        for (float x = 480.0f; x < 880.0f && !found; x += 20.0f) {
            click(x, y);
            const std::uint64_t seen = fires();
            press("m");
            if (editor.rules().front().name != before) {
                found = true;
                CHECK(fires() == seen);
            }
            press(std::string(1, '\x1b')); // leaves the box, or panics from outside one
            if (rig.runner.panicked()) {
                editor.releasePanic();
            }
        }
    }
    INFO("no click landed in the rule's name box");
    REQUIRE(found);
    CHECK(editor.rules().front().name.find('m') != std::string::npos);
}

TEST_CASE("what fired reaches the editor's log, in columns", "[ui][trigger]") {
    // The last-fired line: the message actually sent, with a timestamp. The editor's own bar for
    // it has been gone since 2026-09-30: the log says it, in three columns — when, which rule,
    // what went out — and its folded heading reads the newest.
    Rig rig;
    RulesController editor(rig.runner, {});
    editor.setTargets(oneOfEach());
    editor.add();
    editor.rename("Clip seven");
    editor.setAddress("/composition/layers/3/clips/{clip}/connect");
    editor.setSlotValues(0, "7");

    editor.test();
    editor.tick();

    REQUIRE(editor.window().get_log()->row_count() > 0);
    const LogLine newest = *editor.window().get_log()->row_data(0);
    INFO(std::string(newest.when) << " | " << std::string(newest.rule) << " | "
                                  << std::string(newest.message));
    // The message as it went out, with the placeholder filled in — not the template.
    CHECK(std::string(newest.message).find("/composition/layers/3/clips/7/connect") !=
          std::string::npos);
    CHECK(std::string(newest.rule) == "Clip seven");
    CHECK(std::string(newest.when).back() == 's');
    CHECK_FALSE(newest.muted);
    // And the main window's triggers row says it too.
    CHECK(editor.lastFiredAnywhere().find("/composition/layers/3/clips/7/connect") !=
          std::string::npos);

    SECTION("and the log can be cleared without touching the rules") {
        editor.clearLog();
        CHECK(editor.window().get_log()->row_count() == 0);
        CHECK(editor.rules().size() == 1);
    }
}

TEST_CASE("the event log names a rule as the list does, not by its id", "[ui][trigger]") {
    // The log said "rule1-copy2", a word this window shows nowhere else, so a line in it could
    // not be matched to a rule.
    Rig rig;
    RulesController editor(rig.runner, {});
    editor.add();
    editor.setAddress("/composition/master");
    editor.rename("Strobe the wash");
    editor.add(); // a second, unnamed, as the list shows one
    editor.setAddress("/composition/tempo");
    editor.rename("");
    const std::string namedId = editor.rules().front().id;
    const std::string unnamedId = editor.rules().back().id;

    const auto lines = [&editor] { return logLines(editor); };
    editor.pick(0);
    editor.test();
    editor.pick(1);
    editor.test();
    editor.tick();
    const std::vector<std::string> said = lines();
    REQUIRE(said.size() >= 2);
    bool named = false;
    bool unnamed = false;
    for (const std::string& line : said) {
        INFO("log: " << line);
        CHECK(line.find(namedId) == std::string::npos);
        CHECK(line.find(unnamedId) == std::string::npos);
        named = named || line.find("Strobe the wash") != std::string::npos;
        unnamed = unnamed || line.find("(unnamed)") != std::string::npos;
    }
    CHECK(named);
    CHECK(unnamed);

    SECTION("and a rule deleted since it fired is said to be gone") {
        editor.test(); // the second, again
        editor.removeAt(1);
        editor.tick();
        CHECK(lines().front().find("(a rule since deleted)") != std::string::npos);
    }
}

TEST_CASE("a rule firing does not rebuild the boxes being typed into", "[ui][trigger]") {
    // Editing a rule's text boxes during a set was almost impossible: every beat of the music
    // took the keyboard out of the box being typed in.
    //
    // `tick` runs on the redraw timer and republishes the rules and their generator slots
    // every time a rule fires — which, for a rule on beats, is every beat. It did that with
    // `set_vector`, which resets the model, which makes the repeater destroy and rebuild
    // every row. The generator chips are rows, and they are full of text boxes.
    Rig rig;
    RulesController editor(rig.runner, {});
    editor.add();
    editor.setAddress("/composition/layers/3/clips/{clip}/connect");
    editor.pickSlotKind(0, static_cast<int>(GeneratorKind::Shuffle));
    editor.setSlotRange(0, "1 - 8");

    // Settle first, so what is counted is the steady state a set is actually in and not the
    // one-off publishing that building the rule caused.
    editor.test();
    editor.tick();

    const auto slots = editor.window().get_slots();
    const auto rules = editor.window().get_rules();
    // The `{clip}` placeholder and the value beside it — two chips, both editable.
    REQUIRE(slots->row_count() == 2);
    const auto slotWatch = std::make_shared<ModelWatch>();
    const auto ruleWatch = std::make_shared<ModelWatch>();
    slots->attach_peer(slotWatch);
    rules->attach_peer(ruleWatch);
    const auto chipBefore = *slots->row_data(0);

    // A couple of bars' worth, watching what the chip's readout says as it goes.
    std::set<std::string> readouts;
    for (int beat = 0; beat < 16; ++beat) {
        editor.test();
        editor.tick();
        readouts.insert(std::string(slots->row_data(0)->last));
    }

    // **Not one rebuild, on either list.** This is the assertion that would have caught the
    // bug. A reset makes the repeater destroy its items and build new ones, and a new item
    // is a new element tree — which is what took the keyboard away from whichever box had
    // it. A row *changing* leaves the element alone, and Slint drops a `text:` binding the
    // moment somebody types into the box, so a half-typed field is not overwritten either.
    CHECK(slotWatch->resets == 0);
    CHECK(ruleWatch->resets == 0);
    CHECK(slotWatch->added == 0);
    CHECK(slotWatch->removed == 0);

    // What the rows are *allowed* to carry: both lists have a live readout on them now — the
    // fire count on a rule, the last value on a chip — so they do get written, which is the
    // point of them. Every field an operator can edit has to be untouched.
    CHECK(slotWatch->changes > 0);
    CHECK(ruleWatch->changes > 0);

    const auto chipAfter = *slots->row_data(0);
    CHECK(chipAfter.kind_index == chipBefore.kind_index);
    CHECK(chipAfter.low == chipBefore.low);
    CHECK(chipAfter.high == chipBefore.high);
    CHECK(chipAfter.no_repeat == chipBefore.no_repeat);
    CHECK(std::string(chipAfter.values) == std::string(chipBefore.values));
    CHECK(std::string(chipAfter.fixed) == std::string(chipBefore.fixed));
    CHECK(chipAfter.ramp_bars == chipBefore.ramp_bars);

    // ...and the one field that moved is the readout, which really is following the draws:
    // a shuffle over 1-8 does not hand back the same number sixteen times.
    CHECK_FALSE(std::string(chipAfter.last).empty());
    CHECK(readouts.size() > 1);

    SECTION("and a rule really added still reaches the list") {
        editor.add();
        CHECK(ruleWatch->resets == 0);
        CHECK(ruleWatch->added == 1);
        CHECK(rules->row_count() == 2);
    }

    SECTION("and a rule removed still leaves the list") {
        editor.remove();
        CHECK(ruleWatch->resets == 0);
        CHECK(ruleWatch->removed == 1);
        CHECK(rules->row_count() == 0);
    }
}

TEST_CASE("every card counts its own fires, and a release is not one", "[ui][trigger]") {
    // The count in the rule list was drawn from a vector nothing ever incremented, so it
    // read 0 forever — a number on screen that was not a number. The trap in wiring it up is
    // press-and-release: a Resolume connect sends a 1 and then a 0, both of which reach the
    // fire observer, and counting the pair would say every clip rule had fired twice as often
    // as it had.
    Rig rig;
    RulesController editor(rig.runner, {});
    editor.addRig(1); // three layers, each a connect with a release
    REQUIRE(editor.rules().size() == 3);

    const auto rules = editor.window().get_rules();
    REQUIRE(rules->row_count() == 3);
    CHECK(rules->row_data(0)->fires == 0);

    // The first rule only, five times.
    editor.pick(0);
    for (int i = 0; i < 5; ++i) {
        editor.test();
        editor.tick();
    }

    CHECK(rules->row_data(0)->fires == 5);
    // And only its own: the other two cards have not been touched.
    CHECK(rules->row_data(1)->fires == 0);
    CHECK(rules->row_data(2)->fires == 0);

    // Whether a *release* is counted is settled where the releases actually come out — see
    // "a release reaches an observer marked as one" in tests/trigger. The runner applies
    // commands on the calling thread while it is stopped, so nothing here brings a round
    // round, and a follow-up sits in the engine's queue for the whole of this test.

    SECTION("and a count follows its rule when one above it is deleted") {
        // The counts used to be a vector indexed by row. Deleting a rule from the middle
        // shifted every count below it up one, so a card would inherit a number that
        // belonged to the rule that had just been removed.
        editor.pick(1);
        for (int i = 0; i < 3; ++i) {
            editor.test();
            editor.tick();
        }
        REQUIRE(rules->row_data(1)->fires == 3);

        editor.pick(0);
        editor.remove();
        REQUIRE(rules->row_count() == 2);
        // What was the second rule is now the first, and it brought its own three with it.
        CHECK(rules->row_data(0)->fires == 3);
        CHECK(rules->row_data(1)->fires == 0);

        // And the deleted rule's five did not go to whoever gets its id next. `add` numbers
        // ids from the set's size, so a rule added now is called what the deleted one was.
        editor.add();
        REQUIRE(rules->row_count() == 3);
        CHECK(rules->row_data(2)->fires == 0);
    }

    SECTION("and a preset load starts the counts again") {
        // A preset can reuse the ids of the set it replaces, so keeping the counts would
        // hand a card a number belonging to a rule that is no longer loaded.
        REQUIRE(rules->row_data(0)->fires == 5);
        std::vector<Rule::Config> fresh;
        Rule::Config one;
        one.id = editor.rules().front().id; // the same id the counted rule had
        one.name = "From a file";
        fresh.push_back(one);
        editor.setRules(std::move(fresh));
        REQUIRE(rules->row_count() == 1);
        CHECK(rules->row_data(0)->fires == 0);
    }
}

TEST_CASE("a preset load replaces what the editor is showing", "[ui][trigger]") {
    Rig rig;
    Rule::Config loaded;
    loaded.id = "from-a-file";
    loaded.name = "Loaded";
    loaded.address = "/loaded";

    RulesController editor(rig.runner, {loaded});
    REQUIRE(editor.rules().size() == 1);
    CHECK(editor.selected() == 0);
    CHECK(std::string(editor.window().get_rule_name()) == "Loaded");

    Rule::Config other;
    other.id = "later";
    other.name = "Later";
    editor.setRules({other});
    CHECK(editor.rules().size() == 1);
    CHECK(editor.rules()[0].id == "later");
    CHECK(std::string(editor.window().get_rule_name()) == "Later");
}

TEST_CASE("the list and the log are dragged to size", "[ui]") {
    // The one thing about a divider worth testing is whether it moves, and that cannot be asked
    // of the markup — only of a drag. So this is a real press, a real move and a real release,
    // dispatched into the window; nothing here calls the handler directly.
    //
    // The gap between the list and the editor drags the list (260 to start, not drawn); the
    // divider over the event log drags the log taller or shorter — only while it is open, and
    // folded it has nothing to drag.
    //
    // No controller: the dividers are markup, and a `RulesController` wants an output runner — a
    // Link session and three sockets — which a question about a pane's size has no business
    // opening.
    auto window = RulesWindow::create();
    window->show();
    window->window().dispatch_scale_factor_change_event(1.0f);
    const float w = takt4::ui::kRulesWindowWidth;
    const float h = takt4::ui::kRulesWindowHeight;
    window->window().dispatch_resize_event(slint::LogicalSize({w, h}));

    const auto drag = [&window](float x0, float y0, float x1, float y1) {
        window->window().dispatch_pointer_move_event(slint::LogicalPosition({x0, y0}));
        window->window().dispatch_pointer_press_event(slint::LogicalPosition({x0, y0}),
                                                      slint::PointerEventButton::Left);
        window->window().dispatch_pointer_move_event(slint::LogicalPosition({x1, y1}));
        window->window().dispatch_pointer_release_event(slint::LogicalPosition({x1, y1}),
                                                        slint::PointerEventButton::Left);
    };
    REQUIRE(window->get_list_width() == Approx(260.0f));
    // The gap between the list and the editor: from the page's 10 px margin, past the list.
    const float gap = 10.0f + window->get_list_width() + 5.0f;

    SECTION("the rule list narrows when the gap beside it is pulled left") {
        drag(gap, 400.0f, gap - 40.0f, 400.0f);
        CHECK(window->get_list_width() == Approx(220.0f).margin(1.0f));
        // And widens again, by the same gap, which moved with it.
        const float moved = 10.0f + window->get_list_width() + 5.0f;
        drag(moved, 400.0f, moved + 70.0f, 400.0f);
        CHECK(window->get_list_width() == Approx(290.0f).margin(1.0f));
    }

    SECTION("it cannot be dragged away entirely — the gap is what drags it back") {
        drag(gap, 400.0f, 0.0f, 400.0f);
        CHECK(window->get_list_width() >= 200.0f);
    }

    SECTION("the log's divider drags it taller while it is open, and does nothing folded") {
        const float lines = window->get_log_lines_height();
        REQUIRE_FALSE(window->get_log_open());
        // Folded, the log is 40 px along the bottom and the divider the 10 px over it.
        const float foldedDivider = h - 10.0f - 40.0f - 5.0f;
        drag(500.0f, foldedDivider, 500.0f, foldedDivider - 60.0f);
        CHECK(window->get_log_lines_height() == Approx(lines));

        window->set_log_open(true);
        // Open: its heading, its lines and 10 px under them.
        const float divider = h - 10.0f - (42.0f + lines + 10.0f) - 5.0f;
        drag(500.0f, divider, 500.0f, divider - 60.0f);
        CHECK(window->get_log_lines_height() == Approx(lines + 60.0f).margin(1.0f));
    }
}

TEST_CASE("a row the controller changes is told where it stands", "[ui][trigger]") {
    // The other half of "a rule firing does not rebuild the boxes being typed into".
    //
    // Until 2026-09-30 a row whose dropdown or tick box the controller changed was built again
    // as a new element, a redraw later: a std `ComboBox` or `CheckBox` that had been used had
    // set its own value, dropped its binding, and would go on showing the last thing anybody
    // picked anywhere: a value range edited on one rule showed on every rule.
    // Every control in the window is weltformat.slint's now, and none of those sets its own value
    // (see `Pick`), so a row is told what changed where it stands — which is what keeps a box
    // just clicked into, and a picker being dragged, on the screen.
    Rig rig;
    RulesController editor(rig.runner, {});
    editor.add();
    editor.setAddress("/deck/{clip}");
    editor.pickSlotKind(0, static_cast<int>(GeneratorKind::Shuffle));
    editor.setSlotRange(0, "1 - 4");
    editor.tick();

    const auto slots = editor.window().get_slots();
    REQUIRE(slots->row_count() == 2);
    const auto watch = std::make_shared<ModelWatch>();
    slots->attach_peer(watch);

    // The dropdown: a pick the controller answers with a different kind of row entirely.
    editor.pickSlotKind(0, static_cast<int>(GeneratorKind::Random));
    editor.tick();
    CHECK(slots->row_data(0)->kind_index ==
          static_cast<int>(std::find(takt4::trigger::kGeneratorKinds.begin(),
                                     takt4::trigger::kGeneratorKinds.end(), GeneratorKind::Random) -
                           takt4::trigger::kGeneratorKinds.begin()));
    CHECK(watch->changes > 0);
    CHECK(watch->removed == 0);
    CHECK(watch->added == 0);
    CHECK(watch->resets == 0);

    SECTION("a text box is told without being rebuilt") {
        // A range typed the wrong way round, which the rule holds the right way round.
        editor.setSlotRange(0, "8 - 1");
        CHECK(slots->row_data(0)->low == 1);
        CHECK(slots->row_data(0)->high == 8);
        editor.tick();
        CHECK(watch->removed == 0);
        CHECK(watch->resets == 0);
    }

    SECTION("a number box is told without being rebuilt") {
        // A guard wider than the pool can satisfy is clamped.
        editor.setSlotRange(0, "1 - 8");
        editor.setSlotNoRepeat(0, 40);
        CHECK(slots->row_data(0)->no_repeat == 7); // one less than the eight distinct values
        editor.tick();
        CHECK(watch->removed == 0);
        CHECK(watch->resets == 0);
    }

    SECTION("and so does picking another rule, whose chips are different boxes entirely") {
        editor.add();
        editor.tick();
        const auto second = std::make_shared<ModelWatch>();
        editor.window().get_slots()->attach_peer(second);
        editor.pick(0);
        editor.tick();
        CHECK(second->resets > 0);
        CHECK(editor.window().get_slots()->row_count() == 2);
    }
}

TEST_CASE("picking another rule builds its chips once, and the redraw after it builds nothing",
          "[ui][trigger]") {
    // Picking another rule empties the chips and builds that rule's from nothing, so a box that
    // had the keyboard does not carry what was typed for one rule into the next. The redraw after
    // it must then leave them alone: an element built again for a box nothing had changed takes
    // the keyboard from whoever had just clicked into it (found 2026-09-28, when a row marked for
    // rebuilding in one rule was rebuilt in the next; nothing is marked for that any more, and
    // this holds that nothing is built on the redraw either).
    Rig rig;
    RulesController editor(rig.runner, {});
    for (int i = 0; i < 2; ++i) {
        editor.add();
        editor.setAddress("/deck/{clip}");
        editor.pickSlotKind(0, static_cast<int>(GeneratorKind::Shuffle));
    }
    editor.pick(0);
    editor.tick();

    // A dropdown picked in rule 1 — its row is due a rebuild — and rule 2 picked before the
    // redraw that would have done it.
    editor.pickSlotKind(0, static_cast<int>(GeneratorKind::Random));
    editor.pick(1);
    const auto slots = editor.window().get_slots();
    REQUIRE(slots->row_count() == 2);
    const auto watch = std::make_shared<ModelWatch>();
    slots->attach_peer(watch);

    editor.tick();
    CHECK(watch->removed == 0);
    CHECK(watch->added == 0);
    CHECK(watch->resets == 0);
}

TEST_CASE("the BPM range and the cooldown follow the rule that is selected", "[ui][trigger]") {
    // Both boxes are two-way bound, so the *property* is the box: the controller spells the
    // text (`publishSelected`) and parses it back. A one-way binding died on the first
    // keystroke and left rule 1's range showing over every rule picked after it.
    Rig rig;
    RulesController editor(rig.runner, {});
    editor.add();
    editor.add();

    editor.pick(0);
    editor.setBpmRange("120 - 140");
    editor.setCooldown("500");
    CHECK(std::string(editor.window().get_bpm_range()) == "120 - 140");
    CHECK(std::string(editor.window().get_cooldown_ms()) == "500");
    CHECK(editor.rules().front().conditions.minBpm == Approx(120.0));
    CHECK(editor.rules().front().cooldownSeconds == Approx(0.5));

    // The second rule has neither, and has to say so rather than showing the first's.
    editor.pick(1);
    CHECK(std::string(editor.window().get_bpm_range()) == "0 - 1000");
    CHECK(std::string(editor.window().get_cooldown_ms()) == "0");
    CHECK(editor.rules().back().cooldownSeconds == Approx(0.0));

    // And back, unchanged by the excursion.
    editor.pick(0);
    CHECK(std::string(editor.window().get_bpm_range()) == "120 - 140");
    CHECK(std::string(editor.window().get_cooldown_ms()) == "500");

    SECTION("a range given backwards is read the way round it was meant") {
        editor.setBpmRange("140 - 120");
        CHECK(editor.rules().front().conditions.minBpm == Approx(120.0));
        CHECK(editor.rules().front().conditions.maxBpm == Approx(140.0));
    }

    SECTION("and an empty box undoes it") {
        editor.setBpmRange("");
        CHECK(editor.rules().front().conditions.minBpm == Approx(0.0));
        CHECK(editor.rules().front().conditions.maxBpm == Approx(1000.0));
    }
}

TEST_CASE("the editor never shows a rule the marks would not act on", "[ui][trigger]") {
    // Control-clicking a chosen row takes it *out* of the selection. The editor used to stay
    // on it anyway, so the card on screen was a rule the × and copy marks would not touch:
    // press × on any lit row and the others go while the one being read stays. Found by the
    // soak test below, which is the only reason it is written down rather than reported.
    Rig rig;
    RulesController editor(rig.runner, {});
    for (int i = 0; i < 4; ++i) {
        editor.add();
    }
    REQUIRE(editor.rules().size() == 4);

    // Rows 1, 2 and 3 chosen, the editor on 3.
    editor.pick(1);
    editor.pickWith(2, /*control=*/true, false);
    editor.pickWith(3, /*control=*/true, false);
    REQUIRE(editor.chosen() == std::vector<int>{1, 2, 3});
    REQUIRE(editor.selected() == 3);

    // Take 3 back out. The selection is 1 and 2, so the editor has to be on one of them.
    editor.pickWith(3, /*control=*/true, false);
    CHECK(editor.chosen() == std::vector<int>{1, 2});
    CHECK(editor.selected() == 2); // the nearest still chosen, which is where the eye is

    SECTION("and a control-click that would empty the selection leaves that row selected") {
        editor.pick(0);
        REQUIRE(editor.chosen() == std::vector<int>{0});
        editor.pickWith(0, /*control=*/true, false);
        CHECK(editor.chosen() == std::vector<int>{0});
        CHECK(editor.selected() == 0);
    }

    SECTION("and the marks act on the whole selection, from any row in it") {
        editor.removeAt(1); // row 1 is chosen, so this is "delete 1 and 2"
        CHECK(editor.rules().size() == 2);
        CHECK(editor.selected() >= 0);
        CHECK(editor.chosen().size() == 1);
    }

    SECTION("and a mark on a row outside the selection acts on that row alone") {
        editor.removeAt(0); // row 0 is not chosen
        CHECK(editor.rules().size() == 3);
    }
}

TEST_CASE("the editor survives being hammered", "[ui][trigger]") {
    // A soak, seeded so a failure is reproducible. It is not looking for a particular bug —
    // it is looking for the class of them: an index kept across an edit that moved it, a
    // selection left pointing at a rule that no longer exists, a slot addressed on a rule
    // whose send kind changed underneath it. Every one of those is a crash rather than a
    // wrong answer, so the assertions are the invariants and the test is the exercise.
    Rig rig;
    RulesController editor(rig.runner, {});
    takt4::tracking::Xoshiro256pp random(20260913);

    const auto invariants = [&editor] {
        const std::vector<int> chosen = editor.chosen();
        const auto rules = static_cast<int>(editor.rules().size());
        if (rules == 0) {
            REQUIRE(editor.selected() == -1);
            REQUIRE(chosen.empty());
            return;
        }
        // Something is always selected, it is always in range, and it is always one of the
        // rows the marks would act on — see the test above.
        REQUIRE(editor.selected() >= 0);
        REQUIRE(editor.selected() < rules);
        REQUIRE_FALSE(chosen.empty());
        for (const int row : chosen) {
            REQUIRE(row >= 0);
            REQUIRE(row < rules);
        }
        REQUIRE(std::find(chosen.begin(), chosen.end(), editor.selected()) != chosen.end());
        // A control surface addresses a rule by id, and `TriggerEngine::find` takes the first
        // of a pair, so the editor must never make two the same.
        std::set<std::string> ids;
        for (const auto& rule : editor.rules()) {
            ids.insert(rule.id);
        }
        REQUIRE(ids.size() == editor.rules().size());
    };

    for (int step = 0; step < 400; ++step) {
        const auto rules = static_cast<int>(editor.rules().size());
        const int row =
            rules == 0 ? 0 : static_cast<int>(random.bounded(static_cast<std::uint64_t>(rules)));
        switch (random.bounded(16)) {
        case 0:
            editor.add();
            break;
        case 1:
            editor.addRig(static_cast<int>(random.bounded(4)) + 1);
            break;
        case 2:
            editor.remove();
            break;
        case 3:
            editor.duplicate();
            break;
        case 4:
            editor.removeAt(row);
            break;
        case 5:
            editor.duplicateAt(row);
            break;
        case 6:
            editor.pickWith(row, random.bounded(2) != 0, random.bounded(2) != 0);
            break;
        case 7:
            editor.pickTrigger(static_cast<int>(random.bounded(takt4::trigger::kTriggers.size())));
            break;
        case 8:
            editor.pickSend(static_cast<int>(random.bounded(takt4::trigger::kMessageKinds.size())));
            break;
        case 9:
            editor.setAddress(random.bounded(2) != 0 ? "/deck/{a}/{b}" : "/deck/go");
            break;
        case 10:
            editor.pickSlotKind(
                static_cast<int>(random.bounded(3)),
                static_cast<int>(random.bounded(takt4::trigger::kGeneratorKinds.size())));
            break;
        case 11:
            editor.setSlotRange(static_cast<int>(random.bounded(3)), "9 - 2");
            break;
        case 12:
            editor.addFollowUp();
            break;
        case 13:
            editor.removeFollowUp(static_cast<int>(random.bounded(3)));
            break;
        case 14:
            editor.pickHostPreset(
                static_cast<int>(random.bounded(takt4::ui::rule_presets::kHostPresets.size())));
            break;
        default:
            editor.tick();
            break;
        }
        invariants();
    }

    // And it is still a working editor rather than merely an intact one.
    editor.tick();
    if (editor.rules().empty()) {
        editor.add();
    }
    editor.pick(0);
    editor.rename("after the storm");
    CHECK(editor.rules().front().name == "after the storm");
    CHECK(rig.runner.triggers().ruleCount() == editor.rules().size());
}

TEST_CASE("a trigger sends a note on and a real note off, from one rule", "[ui][trigger]") {
    // A note on that triggers a Liberation laser clip and, when the beat is done, a note off
    // from the same rule: its follow-up, a second send box, built by clicking.
    //
    // A **real** 0x80. The velocity-zero convention is widely understood and not universal;
    // that controller holds its clip until a note off arrives, so the rig never released.
    Rig rig;
    RulesController editor(rig.runner, {});
    editor.add();
    editor.pickSend(1); // MIDI note, in `kMessageKinds` order
    editor.setChannel(10);
    REQUIRE(editor.rules().front().sendKind == takt4::trigger::Message::Kind::MidiNote);

    // Slot 0 is the note number for a MIDI rule, slot 1 the velocity — `slotConfig`'s order.
    editor.pickSlotKind(0, static_cast<int>(GeneratorKind::Fixed));
    editor.setSlotFixed(0, "36");
    editor.pickSlotKind(1, static_cast<int>(GeneratorKind::Fixed));
    editor.setSlotFixed(1, "110");

    // One follow-up, which a note arrives with: a release, a note off on the note that fired.
    editor.pickFollowUnit(0, 0); // milliseconds
    editor.setFollowDelay(0, "1");
    REQUIRE(editor.rules().front().followUps.size() == 1);
    CHECK_FALSE(editor.rules().front().followUps.front().kind.has_value());

    // What the row says it will do, which is the line the editor added because the old tick box
    // read as making note on and note off exclusive.
    const auto follows = editor.window().get_follow_ups();
    REQUIRE(follows->row_count() == 1);
    CHECK(std::string(follows->row_data(0)->summary) == "note off, same note, channel 10");

    // And what really leaves. The runner has to be going for a follow-up to come due, since
    // it is a clock rather than a beat that pays it out.
    rig.runner.start();
    editor.test();
    std::vector<std::string> lines;
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds{5};
    while (std::chrono::steady_clock::now() < until && lines.size() < 2) {
        editor.tick();
        lines = logLines(editor);
        std::this_thread::sleep_for(std::chrono::milliseconds{2});
    }
    rig.runner.stop();

    // Newest first, so the release is line 0 and the press line 1.
    REQUIRE(lines.size() >= 2);
    INFO("log: " << lines[0] << " | " << lines[1]);
    CHECK(lines[0].find("note off 36 ch 10") != std::string::npos);
    CHECK(lines[1].find("note on 36 ch 10 = 110") != std::string::npos);

    // The status byte the two put on the wire, which is the half a counter cannot see: a
    // rule can decide to release and still send 0x90.
    CHECK(takt4::output::midiStatusFor(takt4::trigger::Message::Kind::MidiNote, 10) == 0x99);
    CHECK(takt4::output::midiStatusFor(takt4::trigger::Message::Kind::MidiNoteOff, 10) == 0x89);
}

TEST_CASE("a shuffled note is let go of on the note that was drawn", "[ui][trigger]") {
    // The other half of the test above: the note off goes to whatever note the note on just
    // sent, which changes at every fire when the note is shuffled — not to one static number.
    // The rule above sends a fixed 36, so it could not tell these apart.
    //
    // It was never missing — it is what "release" has always meant — but the editor offered
    // the explicit *MIDI note off* instead, which comes with a box demanding one number,
    // and nothing on that row said the number would be wrong. So this checks the behaviour
    // **and** the three labels that now point at it.
    Rig rig;
    RulesController editor(rig.runner, {});
    editor.add();
    editor.pickSend(1); // MIDI note
    editor.setChannel(3);
    editor.pickSlotKind(0, static_cast<int>(GeneratorKind::Shuffle));
    editor.setSlotRange(0, "73 - 104");
    editor.pickSlotKind(1, static_cast<int>(GeneratorKind::Fixed));
    editor.setSlotFixed(1, "127");

    editor.pickFollowUnit(0, 0); // milliseconds, so the release comes due without a tempo
    editor.setFollowDelay(0, "1");

    // The dropdown's first entry names what it inherits, rather than the bare "release" that
    // was read as some other gesture entirely.
    const auto kinds = editor.window().get_follow_kinds();
    REQUIRE(kinds->row_count() >= 1);
    CHECK(std::string(*kinds->row_data(0)) == "release (same note)");

    // And the row's own boxes say what they are. The value box held a bare 0 and nothing else,
    // no label to say what it was — it is the release velocity, and now it says so.
    {
        const auto rows = editor.window().get_follow_ups();
        REQUIRE(rows->row_count() == 1);
        const auto row = *rows->row_data(0);
        CHECK_FALSE(row.takes_number); // a release has no number of its own — that is the point
        CHECK(row.takes_value);
        CHECK(std::string(row.value_label) == "velocity");
        CHECK(std::string(row.summary) == "note off, same note, channel 3");
    }

    // Picking the explicit note off instead is the trap. It is still allowed
    // — a second, deliberate note off is a real thing to want — but the row now says what it
    // will really do, beside the fixed number it is asking for.
    editor.pickFollowKind(0, 2); // "MIDI note off" in `followKinds_` order, past release
    {
        const auto rows = editor.window().get_follow_ups();
        REQUIRE(rows->row_count() == 1);
        const auto row = *rows->row_data(0);
        CHECK(row.takes_number);
        CHECK(std::string(row.number_label) == "note");
        CHECK(std::string(row.value_label) == "velocity");
        const std::string summary(row.summary);
        INFO("summary: " << summary);
        CHECK(summary.find("the trigger sends a different one each time") != std::string::npos);
        CHECK(summary.find("release") != std::string::npos);
    }
    editor.pickFollowKind(0, 0); // back to the release, which is what the rig wants
    REQUIRE_FALSE(editor.rules().front().followUps.front().kind.has_value());

    // Now the behaviour itself: fire it several times and check every release names the note
    // its own press drew. One fire proves nothing — a shuffle can draw the number a stale
    // field happened to hold.
    rig.runner.start();
    std::vector<std::string> lines;
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds{10};
    for (int i = 0; i < 6; ++i) {
        editor.test();
        while (std::chrono::steady_clock::now() < until &&
               lines.size() < static_cast<std::size_t>(i + 1) * 2) {
            editor.tick();
            lines = logLines(editor);
            std::this_thread::sleep_for(std::chrono::milliseconds{2});
        }
    }
    rig.runner.stop();

    // The log is newest first, so walking it in pairs gives release then press.
    const auto noteIn = [](const std::string& line, const std::string& after) {
        const std::size_t at = line.find(after);
        if (at == std::string::npos) {
            return -1;
        }
        return std::atoi(line.c_str() + at + after.size());
    };
    REQUIRE(lines.size() >= 12);
    int drawn = 0;
    for (std::size_t i = 0; i + 1 < 12; i += 2) {
        const int off = noteIn(lines[i], "note off ");
        const int on = noteIn(lines[i + 1], "note on ");
        INFO("pair " << i << ": " << lines[i] << " | " << lines[i + 1]);
        REQUIRE(on >= 73);
        REQUIRE(on <= 104);
        CHECK(off == on); // the whole point: let go of the note that was actually played
        drawn = drawn == 0 || drawn == on ? on : -1;
    }
    // And it really was shuffling, or the check above passes on a rule that sends one note.
    CHECK(drawn == -1);
}

TEST_CASE("what was typed is kept when the operator clicks away", "[ui][trigger]") {
    // **Driven by real pointer and key events**, not by calling the callback: what is under
    // test is the markup, and the markup is where the bug was.
    //
    // Every box here commits on Enter. That is the ordinary contract and it hides a trap: an
    // operator who types and then clicks something else has *finished*, not cancelled, and
    // until now what they typed sat in the box until the next publish wrote over it and the
    // edit was gone without a word. Enter that did nothing, leaving the box in edit mode, is the
    // same box seen from the other side.
    //
    // The cooldown box, because it holds one number: a digit typed at whatever position the
    // click leaves the caret in still makes a number, so the test does not depend on where
    // inside the box it landed. On an onset rule, where the cooldown is live.
    Rig rig;
    RulesController editor(rig.runner, {});
    editor.add();
    editor.pickTrigger(indexOf(Trigger::Onset));
    auto& window = editor.window();
    window.show();
    window.window().dispatch_scale_factor_change_event(1.0f);
    window.window().dispatch_resize_event(
        slint::LogicalSize({takt4::ui::kRulesWindowWidth, takt4::ui::kRulesWindowHeight}));
    window.window().dispatch_window_active_changed_event(true);
    REQUIRE(std::string(window.get_cooldown_ms()) == "0");
    const auto click = [&window](float x, float y) {
        const slint::LogicalPosition at({x, y});
        window.window().dispatch_pointer_move_event(at);
        window.window().dispatch_pointer_press_event(at, slint::PointerEventButton::Left);
        window.window().dispatch_pointer_release_event(at, slint::PointerEventButton::Left);
        slint::platform::update_timers_and_animations();
    };
    const auto type = [&window](const char* key) {
        window.window().dispatch_key_press_event(slint::SharedString(key));
        window.window().dispatch_key_release_event(slint::SharedString(key));
        slint::platform::update_timers_and_animations();
    };

    // **Found rather than written down.** A coordinate in this file would be a number that
    // rots the first time a row moves, and a test that then clicked on nothing would go on
    // passing for ever. This sweeps A's second row until a digit typed and entered lands in the
    // cooldown box, which is proof that box takes the keyboard; the rule is put back each time.
    // Below the trigger's dropdown, which a stray click would open and Enter pick from.
    float boxX = -1.0f;
    float boxY = -1.0f;
    // Under the "then wait" row since 2026-10-06: from below it, so a probe types into neither
    // its box nor its unit.
    for (float y = 222.0f; y < 268.0f && boxX < 0.0f; y += 2.0f) {
        for (float x = 420.0f; x < 540.0f && boxX < 0.0f; x += 20.0f) {
            click(x, y);
            type("5");
            type("\n");
            if (editor.rules().front().cooldownSeconds > 0.0) {
                boxX = x;
                boxY = y;
            }
            editor.setCooldown("0");
        }
    }
    INFO("the cooldown box never took a keystroke — the sweep found no text field");
    REQUIRE(boxX >= 0.0f);
    REQUIRE(editor.rules().front().cooldownSeconds == Approx(0.0));

    click(boxX, boxY);
    type("5");
    // The box has it and the **rule has not**: a box commits when the edit is finished, not
    // on every keystroke.
    CHECK(editor.rules().front().cooldownSeconds == Approx(0.0));

    // A click away — on A's heading, beside its title, which is nothing but the sheet behind it —
    // which is finishing rather than cancelling. A click on nothing is the case `FocusSink`
    // exists for.
    click(600.0f, 98.0f); // and the box's commit, a loop late, run by `click`

    CHECK(editor.rules().front().cooldownSeconds > 0.0);
    CHECK_FALSE(window.get_status_is_error());
}

TEST_CASE("the send-to ticks follow the rule that is selected", "[ui][trigger]") {
    // **Driven by real clicks**, because what is under test is a `CheckBox` losing its
    // binding — a fact about the markup and the toolkit rather than about the controller,
    // whose model rows were right the whole time.
    //
    // A tick box drops `checked: choice.chosen` the moment somebody clicks it, and the
    // routing popup was the one repeater no publisher rebuilt. So after routing one rule to
    // an output, every rule selected afterwards showed that output already ticked — and
    // clicking it to route *that* rule un-ticked it and did nothing at all. Measured: with
    // the rebuild taken out, the second rule below stays unrouted.
    Rig rig;
    RulesController editor(rig.runner, {});
    takt4::output::OutputTarget wall;
    wall.id = "o-000000aa";
    wall.name = "wall";
    wall.host = "127.0.0.1";
    wall.port = 7000;
    editor.setTargets({wall});
    editor.add(); // rule 0
    editor.add(); // rule 1
    REQUIRE(editor.rules().size() == 2);

    auto& window = editor.window();
    window.show();
    window.window().dispatch_scale_factor_change_event(1.0f);
    window.window().dispatch_resize_event(
        slint::LogicalSize({takt4::ui::kRulesWindowWidth, takt4::ui::kRulesWindowHeight}));
    window.window().dispatch_window_active_changed_event(true);

    const auto click = [&window](float x, float y) {
        const slint::LogicalPosition at({x, y});
        window.window().dispatch_pointer_move_event(at);
        window.window().dispatch_pointer_press_event(at, slint::PointerEventButton::Left);
        window.window().dispatch_pointer_release_event(at, slint::PointerEventButton::Left);
    };

    // **Found rather than written down**, for the reason the cooldown sweep gives: a
    // coordinate in this file rots the first time a row moves, and a test that then clicked
    // on nothing would go on passing for ever.
    //
    // The control is a closed field that opens a popup, so a candidate is only the opener if
    // a click just below it lands on the popup's first row — "every output", which clears
    // the rule's routing and is what says both clicks landed. Anything already open is
    // closed first, or a stray click from the last candidate would be credited to this one.
    editor.pick(0);
    // The sweep passes over the SEND kind dropdown on its way down the pane, and a stray pick
    // there turns the rule into a MIDI or a lighting one — which since 2026-09-16 changes what
    // the routing list is allowed to offer, and on a lighting rule takes the row away
    // altogether. So the kind is put back before each candidate and a candidate that moved it
    // is not believed. See `targetTakes`: a rule is only offered the outputs it can reach.
    const auto oscKind = static_cast<int>(std::find(takt4::trigger::kMessageKinds.begin(),
                                                    takt4::trigger::kMessageKinds.end(),
                                                    takt4::trigger::Message::Kind::Osc) -
                                          takt4::trigger::kMessageKinds.begin());
    const auto stillOsc = [&editor] {
        return editor.rules().front().sendKind == takt4::trigger::Message::Kind::Osc;
    };
    float openX = -1.0f;
    float openY = -1.0f;
    float everyOutputY = -1.0f;
    // Inside the editor's pane, in the column C's boxes share (every box 240 wide from the label
    // column's end): a probe in the rule list beside it selects the other rule, which the next
    // probes then route — and the second rule has to be left unrouted for the question at the
    // end.
    for (float y = 250.0f; y < 760.0f && everyOutputY < 0.0f; y += 4.0f) {
        for (float x = 440.0f; x < 660.0f && everyOutputY < 0.0f; x += 40.0f) {
            editor.pickSend(oscKind);
            editor.setOutputs("wall"); // something for "every output" to clear
            click(4.0f, 4.0f);         // close whatever is open: the page's margin, outside everything
            click(x, y);
            slint::platform::update_timers_and_animations(); // `changed is-open` runs a loop late
            // The opener is what opens the list — `routing-open` says so — and only then is the
            // list itself hunted, which under AddressSanitizer is the difference between seconds
            // and ctest's five-minute limit.
            if (!window.get_routing_open()) {
                continue;
            }
            // Above the opener as well as below it: **where a popup opens is Slint's to say**,
            // and since the SEND rows were given a line each the field sits low enough that
            // this one opens above it — measured, its first row 84px over a field at 540, placed
            // inside the headless platform's 520px window whatever height the test dispatched.
            // Opened again for each probe, since a probe that misses it is a click outside it,
            // which closes it.
            for (float row = y - 130.0f; row < y + 80.0f && everyOutputY < 0.0f; row += 8.0f) {
                click(4.0f, 4.0f);
                click(x, y);
                click(x + 30.0f, row);
                if (editor.rules().front().outputs.empty() && stillOsc()) {
                    openX = x;
                    openY = y;
                    everyOutputY = row;
                }
            }
        }
    }
    INFO("no pair of clicks reached the popup's \"every output\" row");
    REQUIRE(everyOutputY >= 0.0f);
    INFO("opener at " << openX << "," << openY << ", every-output row at " << everyOutputY);

    // The popup is still open — the last click was inside it — so the ticks are below the
    // separator under that row. The one for "wall" is the one that routes the rule.
    const float tickX = openX + 30.0f;
    float tickY = -1.0f;
    for (float row = everyOutputY + 4.0f; row < everyOutputY + 90.0f && tickY < 0.0f; row += 2.0f) {
        click(tickX, row);
        if (!editor.rules().front().outputs.empty() && stillOsc()) {
            tickY = row;
        }
    }
    INFO("no tick below the \"every output\" row routed the rule");
    REQUIRE(tickY >= 0.0f);
    REQUIRE(editor.rules().front().outputs == std::vector<std::string>{wall.id});

    // And now the question. Rule 1 names no output, so the box has to come up clear — one
    // click on it, in the same place, routes this rule rather than un-ticking the last.
    editor.pick(1);
    editor.tick(); // the rebuild is deferred by a round, as every other one is
    REQUIRE(editor.rules().back().outputs.empty());
    click(tickX, tickY);
    INFO("tick at " << tickX << "," << tickY);
    CHECK(editor.rules().back().outputs == std::vector<std::string>{wall.id});

    // And the first rule is untouched by any of it.
    CHECK(editor.rules().front().outputs == std::vector<std::string>{wall.id});
}

TEST_CASE("a rig preset added again brings its own streams", "[ui][trigger]") {
    // `Generator::Config::seed` exists so that two rules in a preset do not fire the same
    // clip as each other. A renamed copy stepped its seed by a flat amount, so the *third*
    // rig added shared the second's — two layers drawing the same clips, which is the one
    // thing the seed is for.
    Rig rig;
    RulesController editor(rig.runner, {});
    editor.addRig(1);
    editor.addRig(1);
    editor.addRig(1);
    REQUIRE(editor.rules().size() == 9);

    std::set<std::string> ids;
    std::set<std::uint64_t> seeds;
    for (const Rule::Config& rule : editor.rules()) {
        INFO(rule.id << "  seed " << rule.seed);
        ids.insert(rule.id);
        seeds.insert(rule.seed);
    }
    CHECK(ids.size() == editor.rules().size());
    CHECK(seeds.size() == editor.rules().size());
}

TEST_CASE("a text value too long for its buffer still reaches the window", "[ui][trigger]") {
    // **Every string the window is given goes through `slint::SharedString`, and Slint's own
    // `slint_shared_string_from_bytes` is `core::str::from_utf8(..).unwrap()`** — a Rust
    // panic across the C ABI, which is an abort rather than an exception.
    //
    // So a `Value` cut through the middle of a UTF-8 character did not merely fail to save:
    // it killed the process. Measured on the real takt4.exe with a settings file carrying
    // one, before the fix: dead 1.1 s after launch with FAST_FAIL_FATAL_APP_EXIT and nothing
    // on screen to say why. `Value::ofText` cuts on a character boundary now; this is the
    // path that would abort if it stopped.
    //
    // The assertion is almost beside the point — if the cut came back malformed this test
    // would not fail, it would take the binary with it, which Catch2 reports as a crash.
    Rig rig;
    Rule::Config config;
    config.id = "clip";
    config.address = "/deck/{label}";
    takt4::trigger::Generator::Config segment;
    segment.kind = GeneratorKind::Fixed;
    // 46 ASCII bytes then U+00E9, so the 47-byte cut falls inside the accented character.
    segment.fixed = takt4::trigger::Value::ofText(std::string(46, 'a') + "\xC3\xA9");
    config.segments.push_back(segment);
    config.value.kind = GeneratorKind::Fixed;
    config.value.fixed = takt4::trigger::Value::ofInt(1);

    RulesController editor(rig.runner, {config});
    editor.tick();
    const auto slots = editor.window().get_slots();
    REQUIRE(slots->row_count() == 2);
    CHECK(std::string(slots->row_data(0)->fixed) == std::string(46, 'a'));

    SECTION("and a value that fits keeps every byte of itself") {
        // The other direction: nothing is given up that did not have to be.
        Rule::Config keeps = config;
        keeps.segments.front().fixed = takt4::trigger::Value::ofText("drop \xE2\x82\xAC");
        RulesController other(rig.runner, {keeps});
        other.tick();
        CHECK(std::string(other.window().get_slots()->row_data(0)->fixed) == "drop \xE2\x82\xAC");
    }
}

TEST_CASE("clicking a button finishes what was being typed", "[ui][trigger]") {
    // **The other half of "the operator has finished".**
    //
    // Every box in this window commits when it loses the keyboard focus, which is what makes
    // clicking away save the edit rather than lose it. Nothing in either window was willing
    // to *take* the focus, so a click on a heading, on the panel behind a row, or on a button
    // moved it nowhere: the box stayed lit and what was typed in it stayed uncommitted.
    // Answered by `FocusSink` in theme.slint.
    //
    // Driven by real pointer events, because what is under test is the markup: the controller
    // was right all along and a test that called the callback would pass either way.
    Rig rig;
    RulesController editor(rig.runner, {});
    editor.add();
    editor.pickTrigger(indexOf(Trigger::Onset)); // where the cooldown is live
    auto& window = editor.window();
    window.show();
    window.window().dispatch_scale_factor_change_event(1.0f);
    window.window().dispatch_resize_event(
        slint::LogicalSize({takt4::ui::kRulesWindowWidth, takt4::ui::kRulesWindowHeight}));
    window.window().dispatch_window_active_changed_event(true);
    REQUIRE(std::string(window.get_cooldown_ms()) == "0");

    // The cooldown box, found rather than written down — a coordinate in this file rots the
    // first time a row moves, and a test that then clicked on nothing would pass for ever.
    const auto click = [&window](float x, float y) {
        const slint::LogicalPosition at({x, y});
        window.window().dispatch_pointer_move_event(at);
        window.window().dispatch_pointer_press_event(at, slint::PointerEventButton::Left);
        window.window().dispatch_pointer_release_event(at, slint::PointerEventButton::Left);
    };
    const auto type = [&window](const char* key) {
        window.window().dispatch_key_press_event(slint::SharedString(key));
        window.window().dispatch_key_release_event(slint::SharedString(key));
        slint::platform::update_timers_and_animations();
    };

    // Below the trigger's dropdown, which a stray click would open and Enter pick from. A digit
    // and Enter that reach the rule are the box; the rule is put back after every probe.
    float boxX = -1.0f;
    float boxY = -1.0f;
    // Under the "then wait" row since 2026-10-06: from below it, so a probe types into neither
    // its box nor its unit.
    for (float y = 222.0f; y < 268.0f && boxX < 0.0f; y += 2.0f) {
        for (float x = 420.0f; x < 540.0f && boxX < 0.0f; x += 20.0f) {
            click(x, y);
            type("5");
            type("\n");
            if (editor.rules().front().cooldownSeconds > 0.0) {
                boxX = x;
                boxY = y;
            }
            editor.setCooldown("0");
        }
    }
    INFO("the cooldown box never took a keystroke — the sweep found no text field");
    REQUIRE(boxX >= 0.0f);
    click(boxX, boxY);
    type("5");
    // Typed, not committed: that is the contract, and it is what makes the rest of this test
    // mean something.
    REQUIRE(editor.rules().front().cooldownSeconds == Approx(0.0));

    SECTION("a click on the panel behind the rows commits it") {
        // **A click that touches nothing else**, which is the whole claim: the commit has to
        // come from the background taking the focus and not from having landed on a slider,
        // a tick box or another text field. So the sweep below only accepts a point after
        // checking that every other setting on the rule is where it was — a click on the
        // probability slider would also commit the box, and would prove nothing.
        const takt4::trigger::Conditions before = editor.rules().front().conditions;
        const auto inert = [&editor, &before] {
            const takt4::trigger::Conditions& now = editor.rules().front().conditions;
            return now.minConfidence == Approx(before.minConfidence) &&
                   now.probability == Approx(before.probability) &&
                   now.minBpm == Approx(before.minBpm) && now.maxBpm == Approx(before.maxBpm) &&
                   now.intensities == before.intensities;
        };
        // A's sheet right of its rows — past the note beside the cooldown box, where the sheet has
        // nothing on it — and the empty part of the rule list under its one row: nothing in
        // either region can commit the box except the background itself.
        const slint::SharedString rate = window.get_rule_rate();
        bool committed = false;
        for (float y = 124.0f; y < 150.0f && !committed; y += 6.0f) {
            for (float x = 900.0f; x < 970.0f && !committed; x += 20.0f) {
                click(x, y);
                committed = editor.rules().front().cooldownSeconds > 0.0 && inert() &&
                            window.get_rule_rate() == rate;
            }
        }
        INFO("cooldown box held \"" << std::string(window.get_cooldown_ms()) << "\"");
        CHECK(committed);
    }

    SECTION("and so does pressing a button") {
        // PANIC, bottom left of the rule list — a `Btn`, whose own touch area would
        // otherwise swallow the click before the background ever saw it.
        //
        // **Found first, then pressed once.** This used to accept any click in the region that
        // committed the box, which a click on any other button, or on the background, does as
        // well — it never checked that PANIC was hit. So PANIC is found by what it does,
        // released, the box typed into again, and PANIC pressed at that spot: then the commit
        // can only have come from the button.
        float panicX = -1.0f;
        float panicY = -1.0f;
        for (float y = 750.0f; y < 812.0f && panicX < 0.0f; y += 4.0f) {
            for (float x = 40.0f; x < 190.0f && panicX < 0.0f; x += 20.0f) {
                click(x, y);
                slint::platform::update_timers_and_animations();
                if (rig.runner.panicked()) {
                    panicX = x;
                    panicY = y;
                }
            }
        }
        {
            INFO("no click in the rule list's bottom row panicked the runner");
            REQUIRE(panicX >= 0.0f);
        }
        editor.releasePanic();
        REQUIRE_FALSE(rig.runner.panicked());

        // Emptied and typed into, so what it holds is known: End, then Backspace until it is
        // empty, then 7.
        click(boxX, boxY);
        takt4::tests::endOfText(window.window());
        slint::platform::update_timers_and_animations();
        for (int i = 0; i < 12; ++i) {
            type("\b");
        }
        type("7");
        // Typed, not committed, as before.
        REQUIRE(editor.rules().front().cooldownSeconds * 1000.0 != Approx(7.0).margin(0.5));

        click(panicX, panicY);
        slint::platform::update_timers_and_animations();
        CHECK(rig.runner.panicked()); // it was PANIC that was pressed
        CHECK(editor.rules().front().cooldownSeconds * 1000.0 == Approx(7.0).margin(0.5));
        editor.releasePanic();
    }
}

TEST_CASE("a rule is only offered the outputs its kind can reach", "[ui][trigger]") {
    // **A choice that cannot do anything is worse than no choice**, because ticking it looks
    // like routing and is silence. `RuleSink` already sends MIDI only to MIDI ports and OSC
    // only to OSC targets, and nothing routes to an Art-Net node by name at all — a lighting
    // rule picks its *fixtures* and the fixture says which universe it is in. The editor knew
    // none of that and offered all three lists to all three kinds.
    Rig rig;
    RulesController editor(rig.runner, {});
    takt4::output::OutputTarget wall;
    wall.id = "o-000000aa";
    wall.name = "wall";
    wall.host = "127.0.0.1";
    wall.port = 7000;
    takt4::output::OutputTarget desk;
    desk.id = "o-000000bb";
    desk.name = "desk";
    desk.kind = takt4::output::OutputTarget::Kind::Midi;
    desk.device = "Some MIDI Out";
    takt4::output::OutputTarget node;
    node.id = "o-000000cc";
    node.name = "RDM10";
    node.kind = takt4::output::OutputTarget::Kind::ArtNet;
    node.host = "192.168.1.33";
    node.port = 6454;
    // And the two kinds every rig has had since the outputs became one list: Link, first, and a
    // MIDI clock. Neither takes a rule's message — Link carries the timeline and the clock the
    // clock — and this filter had never been shown either (the test that looked at them tested a
    // function nothing called).
    takt4::output::OutputTarget link;
    link.id = "o-000000dd";
    link.name = "Link";
    link.kind = takt4::output::OutputTarget::Kind::Link;
    takt4::output::OutputTarget clock;
    clock.id = "o-000000ee";
    clock.name = "tempo clock";
    clock.kind = takt4::output::OutputTarget::Kind::MidiClock;
    clock.device = "Some MIDI Out";
    editor.setTargets({link, wall, desk, node, clock});
    editor.add();
    editor.tick();

    const auto names = [&editor] {
        std::vector<std::string> found;
        const auto rows = editor.window().get_output_choices();
        for (std::size_t i = 0; i < rows->row_count(); ++i) {
            found.push_back(std::string(rows->row_data(i)->name));
        }
        return found;
    };

    // A fresh rule sends OSC.
    CHECK(names() == std::vector<std::string>{"wall"});
    {
        const std::string line(editor.window().get_outputs_available());
        INFO(line);
        CHECK(line.find("RDM10") == std::string::npos);
        CHECK(line.find("Link") == std::string::npos);
        CHECK(line.find("tempo clock") == std::string::npos);
    }

    SECTION("a MIDI rule is offered the MIDI port and nothing else") {
        const auto midi =
            std::find(takt4::trigger::kMessageKinds.begin(), takt4::trigger::kMessageKinds.end(),
                      takt4::trigger::Message::Kind::MidiNote) -
            takt4::trigger::kMessageKinds.begin();
        editor.pickSend(static_cast<int>(midi));
        editor.tick();
        // Not the clock, which is a MIDI device as well — it sends the clock and nothing else.
        CHECK(names() == std::vector<std::string>{"desk"});
        const std::string line(editor.window().get_outputs_available());
        INFO(line);
        CHECK(line.find("RDM10") == std::string::npos);
        CHECK(line.find("tempo clock") == std::string::npos);
        CHECK(line.find("desk") != std::string::npos);
    }

    SECTION("an output the rule holds but its kind cannot reach is shown as reaching nothing") {
        editor.setOutputChosen(wall.id, true);
        const auto midi =
            std::find(takt4::trigger::kMessageKinds.begin(), takt4::trigger::kMessageKinds.end(),
                      takt4::trigger::Message::Kind::MidiCc) -
            takt4::trigger::kMessageKinds.begin();
        editor.pickSend(static_cast<int>(midi));
        editor.tick();
        const auto rows = editor.window().get_output_choices();
        bool sawWall = false;
        for (std::size_t i = 0; i < rows->row_count(); ++i) {
            if (std::string(rows->row_data(i)->name) == "wall") {
                sawWall = true;
                // Kept so it can be un-ticked, and marked so it is not mistaken for routing.
                CHECK(rows->row_data(i)->missing);
            }
        }
        CHECK(sawWall);
    }
}

TEST_CASE("a color generator starts as a color rather than as the integers 1 to 8",
          "[ui][trigger][dmx]") {
    // `Generator::Config`'s default is shuffle over 1 to 8, which is right for a clip index
    // and nonsense for a color: every draw is a number `parseColor` cannot read,
    // so every fire fell back to white while the editor showed a box asking which eight
    // colors 1 through 8 were.
    Rig rig;
    RulesController editor(rig.runner, {});
    editor.add();
    const auto dmx =
        std::find(takt4::trigger::kMessageKinds.begin(), takt4::trigger::kMessageKinds.end(),
                  takt4::trigger::Message::Kind::Dmx) -
        takt4::trigger::kMessageKinds.begin();
    editor.pickSend(static_cast<int>(dmx));
    const auto colorEffect =
        std::find(takt4::dmx::kEffectKinds.begin(), takt4::dmx::kEffectKinds.end(),
                  takt4::dmx::EffectKind::Color) -
        takt4::dmx::kEffectKinds.begin();
    editor.pickEffect(static_cast<int>(colorEffect));
    editor.tick();

    const takt4::trigger::Generator::Config& color = editor.rules().front().dmx.color;
    CHECK(color.kind == GeneratorKind::Fixed);
    CHECK(takt4::dmx::parseColor(color.fixed.text()).has_value());

    SECTION("and switching it to shuffle seeds a palette rather than a number range") {
        const auto shuffle =
            std::find(takt4::trigger::kGeneratorKinds.begin(),
                      takt4::trigger::kGeneratorKinds.end(), GeneratorKind::Shuffle) -
            takt4::trigger::kGeneratorKinds.begin();
        editor.pickSlotKind(0, static_cast<int>(shuffle));
        editor.tick();
        const takt4::trigger::Generator::Config& seeded = editor.rules().front().dmx.color;
        CHECK(seeded.pool == Pool::List);
        CHECK(seeded.values.size() >= 4);
        for (const takt4::trigger::Value& value : seeded.values) {
            INFO("palette entry " << value.text());
            CHECK(takt4::dmx::parseColor(value.text()).has_value());
        }
        // And the editor shows them as swatches rather than as a comma-separated line.
        CHECK(editor.window().get_palette_shown());
        CHECK(editor.window().get_palette()->row_count() == seeded.values.size());
    }

    SECTION("the mix mode gives one generator per component, over the whole byte") {
        editor.pickColorMode(1); // mix red, green, blue
        editor.tick();
        const takt4::trigger::DmxSend& send = editor.rules().front().dmx;
        CHECK(send.colorMode == takt4::trigger::ColorMode::Mix);
        CHECK(send.red.low == 0);
        CHECK(send.red.high == 255);
        // Three chips, one per component, in the order `Rule::buildPayload` draws them.
        const auto slots = editor.window().get_slots();
        REQUIRE(slots->row_count() == 3);
        CHECK(std::string(slots->row_data(0)->label) == "red");
        CHECK(std::string(slots->row_data(1)->label) == "green");
        CHECK(std::string(slots->row_data(2)->label) == "blue");
        // And the palette is not offered, because in this mode there is not one.
        CHECK_FALSE(editor.window().get_palette_shown());
    }
}

TEST_CASE("dragging a color slider does not tear its own picker down", "[ui][trigger][dmx]") {
    // **The crash.** Moving the hue slider in the color picker crashed the program.
    //
    // The picker is a `PopupWindow` inside the palette repeater, so the swatch it belongs to
    // is one of the items that repeater owns. `setPaletteColor` republished the palette, and
    // `publishPalette` asked `rowsNeedRebuild` whether any surviving row had moved — with a
    // comparator that compared *every* field, including the swatch and the hue the slider had
    // just changed. So every pixel of the drag said "this row moved, build the repeater
    // again", and the next redraw did: `rebuildRows` clears `paletteRows_`, the repeater
    // throws its items away, and the item being thrown away is the one holding the open popup
    // and the slider under the operator's finger.
    //
    // What this counts is the reset, which is the cause; the gesture test below is the effect.
    Rig rig;
    RulesController editor(rig.runner, {});
    editor.add();
    const auto dmx =
        std::find(takt4::trigger::kMessageKinds.begin(), takt4::trigger::kMessageKinds.end(),
                  takt4::trigger::Message::Kind::Dmx) -
        takt4::trigger::kMessageKinds.begin();
    editor.pickSend(static_cast<int>(dmx));
    const auto colorEffect =
        std::find(takt4::dmx::kEffectKinds.begin(), takt4::dmx::kEffectKinds.end(),
                  takt4::dmx::EffectKind::Color) -
        takt4::dmx::kEffectKinds.begin();
    editor.pickEffect(static_cast<int>(colorEffect));
    editor.addPaletteColor(); // a fixed color becomes a palette, which is what has swatches
    editor.tick();

    const auto palette = editor.window().get_palette();
    REQUIRE(palette->row_count() > 1);
    // Settle first: building the rule rebuilt the repeater, as it is entitled to.
    editor.tick();
    const auto watch = std::make_shared<ModelWatch>();
    palette->attach_peer(watch);

    // One call per pixel of movement — which is what `changed(v)` on the hue slider is — with
    // the redraw timer running between them, as it does in the app.
    for (int hue = 0; hue < 90; ++hue) {
        editor.setPaletteColor(0, static_cast<float>(hue), 100.0f, 100.0f);
        editor.tick();
    }

    // **Not one reset.** A reset here is the popup being destroyed under the pointer that is
    // dragging it. Measured before the fix: 90 of them, one per pixel.
    INFO("palette model resets during the drag: " << watch->resets);
    CHECK(watch->resets == 0);
    CHECK(watch->removed == 0);
    // ...and the drag still did its job: the row follows the slider.
    CHECK(watch->changes > 0);
    CHECK(editor.rules().front().dmx.color.values.front().text() ==
          takt4::dmx::formatColor(takt4::dmx::fromHsv(89.0, 1.0, 1.0)));

    SECTION("and the same is true of the fixed color's picker") {
        // The other picker on the same row, which has the same popup in the same repeater —
        // `slotRows_` rather than `paletteRows_`, and `setSlotColor` rather than
        // `setPaletteColor`, but the same drag and the same teardown.
        editor.setRules({});
        editor.add();
        editor.pickSend(static_cast<int>(dmx));
        editor.pickEffect(static_cast<int>(colorEffect));
        editor.tick();
        editor.tick();
        const auto slots = editor.window().get_slots();
        REQUIRE(slots->row_count() == 1);
        const auto slotWatch = std::make_shared<ModelWatch>();
        slots->attach_peer(slotWatch);
        for (int hue = 0; hue < 90; ++hue) {
            editor.setSlotColor(0, static_cast<float>(hue), 100.0f, 100.0f);
            editor.tick();
        }
        INFO("slot model resets during the drag: " << slotWatch->resets);
        CHECK(slotWatch->resets == 0);
    }
}

TEST_CASE("the hue slider can be dragged the way it was when it crashed", "[ui][trigger][dmx]") {
    // **Driven by real pointer events**, because the thing that broke is a popup being
    // destroyed while the pointer has a grab on something inside it, and neither half of that
    // exists unless the gesture is real. The test above counts the cause; this one makes the
    // gesture. Reverted, it does not fail — it takes the process down, which is the crash itself.
    Rig rig;
    RulesController editor(rig.runner, {});
    auto& window = editor.window();
    window.show();
    window.window().dispatch_scale_factor_change_event(1.0f);
    // Tall enough that the picker, which hangs below its swatch, has somewhere to hang — and
    // that the pane does not scroll: a color rule's rows are taller than 1000px since each
    // setting got a named row of its own, and a pane that scrolled between the sweep and the
    // drag put the drag on something else.
    window.window().dispatch_resize_event(
        slint::LogicalSize({takt4::ui::kRulesWindowWidth, 1400.0f}));
    window.window().dispatch_window_active_changed_event(true);

    const auto dmx =
        std::find(takt4::trigger::kMessageKinds.begin(), takt4::trigger::kMessageKinds.end(),
                  takt4::trigger::Message::Kind::Dmx) -
        takt4::trigger::kMessageKinds.begin();
    const auto colorEffect =
        std::find(takt4::dmx::kEffectKinds.begin(), takt4::dmx::kEffectKinds.end(),
                  takt4::dmx::EffectKind::Color) -
        takt4::dmx::kEffectKinds.begin();
    const auto click = [&window](float x, float y) {
        const slint::LogicalPosition at({x, y});
        window.window().dispatch_pointer_move_event(at);
        window.window().dispatch_pointer_press_event(at, slint::PointerEventButton::Left);
        window.window().dispatch_pointer_release_event(at, slint::PointerEventButton::Left);
    };
    // A rule with a palette, built from nothing. Called again before every candidate below,
    // because a press that misses the picker lands on whatever is underneath it, and a stray
    // drag on the confidence slider or a dropdown would leave the next candidate testing a
    // different rule. A picker a probe left open is closed first, by a click in the page's
    // margin, as the operator's next click would close it: a set loaded under an open picker
    // waits for it to close (`RulesController::rowsHeld_`).
    const auto buildRule = [&] {
        if (editor.pickerOpen()) {
            click(4.0f, 4.0f);
        }
        editor.setRules({});
        editor.add();
        editor.pickSend(static_cast<int>(dmx));
        editor.pickEffect(static_cast<int>(colorEffect));
        editor.addPaletteColor();
        editor.tick();
        editor.tick();
    };
    buildRule();
    REQUIRE(window.get_palette_shown());
    REQUIRE(window.get_palette()->row_count() > 1);

    const auto firstColor = [&] {
        return std::string(editor.rules().front().dmx.color.values.front().text());
    };
    const std::string before = firstColor();

    // **Found rather than written down**, for the reason the other sweeps in this file give: a
    // coordinate in this file rots the first time a row moves, and a test that then clicked on
    // nothing would go on passing for ever.
    //
    // A swatch is 40px wide and 30px tall, so a 16px by 8px step cannot step over one, and the
    // picker itself says when one has been hit — `PopupWindow::is-open` reaches the controller,
    // which is the wiring the rebuild guard runs on.
    float swatchX = 0.0f;
    float swatchY = 0.0f;
    bool opened = false;
    // Right of C's label column, where the palette's swatches start (the slot's name column,
    // then the swatches).
    for (float y = 300.0f; y < 900.0f && !opened; y += 8.0f) {
        for (float x = 380.0f; x < 700.0f && !opened; x += 16.0f) {
            click(x, y);
            if (editor.pickerOpen()) {
                opened = true;
                swatchX = x;
                swatchY = y;
                break;
            }
            // Whatever that click did land on, undone before the next candidate.
            buildRule();
        }
    }
    INFO("no click anywhere in the editor pane opened a color picker");
    REQUIRE(opened);
    INFO("the swatch was hit at " << swatchX << ", " << swatchY);

    // And now a slider inside it, found the same way. **Where the picker opens cannot be
    // computed from the markup**: it is written to hang below its swatch, and Slint puts it
    // wherever it fits — measured, from a swatch at the bottom of the pane, entirely *above*
    // it. So this hunts rather than assuming, and it hunts with a plain click, because a press
    // on a slider's track sets the value there and then (see Slint's `SliderBase`) — a click
    // that moves the color has landed on one.
    //
    // The swatch is clicked again whenever the picker has closed: a click that misses the
    // popup is a click outside it, which closes it, and every later probe would be pressing on
    // nothing.
    //
    // **REMOVE moves the first color too**, by taking it away — and the picker's REMOVE was met
    // before any slider once the picker opened somewhere else (2026-09-26, when the rows above
    // it were each given a line of their own). A probe that shrank the palette found a button,
    // not a slider: the rule is built again and the hunt goes on.
    const std::size_t colors = window.get_palette()->row_count();
    float sliderX = -1.0f;
    float sliderY = -1.0f;
    //
    // From the top of the window: a popup is placed inside the window the platform really has —
    // the test binaries' headless one is 520px tall, whatever size a test dispatches — so a
    // picker for a swatch at 828 opens wholly above 520, and a hunt that began 360px over the
    // swatch reached only its last row.
    for (float y = 0.0f; y < swatchY + 300.0f && sliderX < 0.0f; y += 8.0f) {
        for (float x = std::max(0.0f, swatchX - 300.0f); x < swatchX + 300.0f && sliderX < 0.0f;
             x += 8.0f) {
            if (!editor.pickerOpen()) {
                click(swatchX, swatchY);
            }
            if (!editor.pickerOpen()) {
                continue;
            }
            click(x, y);
            if (window.get_palette()->row_count() != colors) {
                buildRule();
                continue;
            }
            if (firstColor() != before) {
                sliderX = x;
                sliderY = y;
            }
        }
    }
    INFO("the picker opened but no click inside it moved the first palette color");
    REQUIRE(sliderX >= 0.0f);
    INFO("a slider is at " << sliderX << ", " << sliderY);

    // **The gesture that crashed.** Press on the slider and walk it sideways, letting the
    // redraw timer run between the moves exactly as it does in the app: the move publishes,
    // the publish asked for the repeater to be built again, and the tick built it — destroying
    // the popup this pointer is holding and the slider inside it.
    buildRule();
    click(swatchX, swatchY);
    REQUIRE(editor.pickerOpen());
    const slint::LogicalPosition grab({sliderX, sliderY});
    window.window().dispatch_pointer_move_event(grab);
    window.window().dispatch_pointer_press_event(grab, slint::PointerEventButton::Left);
    std::set<std::string> seen;
    for (float at = sliderX; at < sliderX + 120.0f; at += 4.0f) {
        window.window().dispatch_pointer_move_event(slint::LogicalPosition({at, sliderY}));
        editor.tick();
        seen.insert(firstColor());
    }
    const slint::LogicalPosition let({sliderX + 120.0f, sliderY});
    window.window().dispatch_pointer_move_event(let);
    window.window().dispatch_pointer_release_event(let, slint::PointerEventButton::Left);
    editor.tick();

    // **The slider kept its grab for the whole drag.** This is the assertion that fails
    // without the fix even on a run that does not take the process down with it: once the
    // repeater has been rebuilt, the element the pointer is holding is gone, so the rest of
    // the movement reaches nothing and the color stops following the hand.
    INFO("colors seen during a thirty-step drag: " << seen.size());
    CHECK(seen.size() > 10);
    // ...and the picker is still up, the palette still a palette, the rule still a color rule.
    CHECK(editor.pickerOpen());
    CHECK(takt4::dmx::parseColor(firstColor()).has_value());
    CHECK(window.get_palette_shown());
    CHECK(window.get_palette()->row_count() == editor.rules().front().dmx.color.values.size());
    CHECK(editor.rules().front().dmx.effect == takt4::dmx::EffectKind::Color);
}

TEST_CASE("a new rule switched to MIDI waits for its number and says so", "[ui][trigger]") {
    // A new MIDI rule firing junk, the way an operator meets it: press +, pick "MIDI CC" to start
    // building, and the rule used to fire CC 1 to 8 at a value of one on every bar, to every MIDI
    // output.
    // Now it stays armed and waits for a number, in words.
    Rig rig;
    RulesController editor(rig.runner, {});
    editor.add();
    const auto cc = std::find(takt4::trigger::kMessageKinds.begin(),
                              takt4::trigger::kMessageKinds.end(),
                              takt4::trigger::Message::Kind::MidiCc) -
                    takt4::trigger::kMessageKinds.begin();
    editor.pickSend(static_cast<int>(cc));
    editor.tick();

    REQUIRE(rig.runner.triggers().ruleCount() == 1);
    CHECK(editor.rules().front().enabled); // armed
    CHECK_FALSE(rig.runner.triggers().rule(0).valid());
    CHECK(std::string(editor.window().get_rule_problem()) == "choose a controller number");
    // The list row says it too, not only with a color.
    CHECK(std::string(editor.window().get_rules()->row_data(0)->problem) ==
          "choose a controller number");

    // The number box is empty and asks for one; the value is a velocity that can be heard.
    const auto slots = editor.window().get_slots();
    REQUIRE(slots->row_count() == 2);
    CHECK(std::string(slots->row_data(0)->fixed).empty());
    CHECK(slots->row_data(0)->wanting);
    CHECK(std::string(slots->row_data(1)->fixed) == "100");

    // TEST, the one gesture that fires past the trigger and the conditions, reaches nothing.
    editor.test();
    CHECK(rig.runner.takeFired().empty());

    // Text is not a number, and does not arm it.
    editor.setSlotFixed(0, "volume");
    CHECK_FALSE(rig.runner.triggers().rule(0).valid());

    // A number does.
    editor.setSlotFixed(0, "7");
    CHECK(rig.runner.triggers().rule(0).valid());
    CHECK(std::string(editor.window().get_rule_problem()).empty());
    editor.test();
    const std::vector<OutputRunner::Fired> fired = rig.runner.takeFired();
    REQUIRE(fired.size() == 1);
    CHECK(fired.front().message == "cc 7 ch 1 = 100");

    SECTION("a note number chosen for a note on carries to a note off") {
        editor.pickSend(1); // note on, `kMessageKinds` order: a controller is not a note
        CHECK_FALSE(rig.runner.triggers().rule(0).valid());
        editor.setSlotFixed(0, "60");
        editor.pickSend(2); // note off
        CHECK(editor.rules().front().numberChosen);
        CHECK(rig.runner.triggers().rule(0).valid());
    }
    SECTION("but not to a program change, where 7 is a different instruction") {
        const auto program = std::find(takt4::trigger::kMessageKinds.begin(),
                                       takt4::trigger::kMessageKinds.end(),
                                       takt4::trigger::Message::Kind::MidiProgramChange) -
                             takt4::trigger::kMessageKinds.begin();
        editor.pickSend(static_cast<int>(program));
        CHECK_FALSE(rig.runner.triggers().rule(0).valid());
        CHECK(std::string(editor.window().get_rule_problem()) == "choose a program number");
    }
}

TEST_CASE("a muted rule's fire is logged as not sent", "[ui][trigger]") {
    // A muted rule runs — its generators advance and its count moves, which is what keeps it in
    // phase — and nothing leaves. The log said it had.
    Rig rig;
    RulesController editor(rig.runner, {});
    editor.add();
    editor.setAddress("/go");
    editor.pickTrigger(indexOf(Trigger::Manual));
    editor.setMuted(true);

    rig.runner.post(takt4::output::OutputCommand::manual());
    editor.tick();

    const auto log = editor.window().get_log();
    REQUIRE(log->row_count() == 1);
    // Marked on its own rather than written into the message, so the log draws it apart.
    const LogLine line = *log->row_data(0);
    INFO(std::string(line.message));
    CHECK(std::string(line.message).find("/go") != std::string::npos);
    CHECK(std::string(line.message).find("muted") == std::string::npos);
    CHECK(line.muted);
    // And the main window's triggers row, which has one line to say it in.
    CHECK(editor.lastFiredAnywhere().find("muted, not sent") != std::string::npos);
}

TEST_CASE("a switch flipped from a control surface shows in the editor and survives its edits",
          "[ui][trigger]") {
    // A Stream Deck's /ctl/rule/<id>/enable 0 went to the live rule and nowhere else: the editor
    // went on showing the rule switched on, and the next edit it made to any rule — a keystroke
    // of a rename — posted the set whole and switched it back on.
    Rig rig;
    std::vector<Rule::Config> saved;
    RulesController editor(rig.runner, {});
    editor.setRulesChanged([&saved](const std::vector<Rule::Config>& rules) { saved = rules; });
    editor.add();
    editor.setAddress("/go");
    const std::string id = editor.rules().front().id;
    REQUIRE(rig.runner.triggers().rule(0).enabled());

    // From outside the editor, the way `control::OscControl` reaches it.
    rig.runner.post(takt4::output::OutputCommand::ruleEnabled(id, false));
    rig.runner.post(takt4::output::OutputCommand::ruleMuted(id, true));
    editor.tick();

    CHECK_FALSE(editor.rules().front().enabled);
    CHECK_FALSE(editor.window().get_rule_enabled());
    CHECK(editor.window().get_rule_muted());
    CHECK_FALSE(editor.window().get_rules()->row_data(0)->enabled);
    // Enabled is configuration and is saved; the owner is told.
    REQUIRE_FALSE(saved.empty());
    CHECK_FALSE(saved.front().enabled);

    // And an edit afterwards leaves the rule where the surface put it.
    editor.rename("renamed after");
    CHECK_FALSE(rig.runner.triggers().rule(0).enabled());
    CHECK(rig.runner.triggers().rule(0).muted());

    // While ticking the box in the editor still switches it back on.
    editor.setEnabled(true);
    CHECK(rig.runner.triggers().rule(0).enabled());
}

TEST_CASE("the editor's switch still works on a rule a control surface switched",
          "[ui][trigger]") {
    // The test above passes because it renames the rule before ticking the box. Without that: a
    // surface switches the rule, the editor takes the new state in without posting it, and the
    // operator's click posts the set with the switch at what the *running* rule is already
    // configured to — so `carryFrom` keeps the surface's live switch, and the rule goes on firing
    // behind an unticked box (or stays silent behind a ticked one).
    const bool surfaceTurnsOn = GENERATE(true, false);
    INFO((surfaceTurnsOn ? "the surface switched it on" : "the surface switched it off"));
    Rig rig;
    RulesController editor(rig.runner, {});
    editor.add();
    editor.setAddress("/strobe");
    const std::string id = editor.rules().front().id;
    editor.setEnabled(!surfaceTurnsOn);
    editor.tick();
    REQUIRE(rig.runner.triggers().rule(0).enabled() == !surfaceTurnsOn);

    rig.runner.post(takt4::output::OutputCommand::ruleEnabled(id, surfaceTurnsOn));
    editor.tick();
    REQUIRE(editor.window().get_rule_enabled() == surfaceTurnsOn);

    // The operator puts it back from the editor.
    editor.window().invoke_rule_enabled_changed(!surfaceTurnsOn);
    editor.tick();
    CHECK(rig.runner.triggers().rule(0).enabled() == !surfaceTurnsOn);
    CHECK(editor.rules().front().enabled == !surfaceTurnsOn);
    CHECK(editor.window().get_rule_enabled() == !surfaceTurnsOn);
}

TEST_CASE("a weighted generator is given its values and weights", "[ui][trigger]") {
    // "weighted" was offered in the kind list with no way to say what to weight, so the
    // generator had nothing to draw from and sent zero on every fire.
    Rig rig;
    RulesController editor(rig.runner, {});
    editor.add();
    editor.setAddress("/w");
    const int slot = 0; // the value, on an address with no placeholders
    const auto weighted = std::find(takt4::trigger::kGeneratorKinds.begin(),
                                    takt4::trigger::kGeneratorKinds.end(), GeneratorKind::Weighted) -
                          takt4::trigger::kGeneratorKinds.begin();
    editor.pickSlotKind(slot, static_cast<int>(weighted));
    editor.setSlotWeights(slot, "7:3, 12:1");

    const auto& choices = editor.rules().front().value.choices;
    REQUIRE(choices.size() == 2);
    CHECK(choices[0].value.asInt() == 7);
    CHECK(choices[0].weight == Approx(3.0));
    CHECK(choices[1].value.asInt() == 12);
    CHECK(choices[1].weight == Approx(1.0));
    const auto slots = editor.window().get_slots();
    REQUIRE(slots->row_count() == 1);
    CHECK(slots->row_data(0)->is_weighted);
    CHECK(std::string(slots->row_data(0)->weights) == "7:3, 12:1");

    // What it sends is those values, the first three times as often as the second.
    int sevens = 0;
    int twelves = 0;
    int other = 0;
    for (int i = 0; i < 400; ++i) {
        editor.test();
    }
    for (const OutputRunner::Fired& fired : rig.runner.takeFired()) {
        if (fired.message == "/w 7") {
            ++sevens;
        } else if (fired.message == "/w 12") {
            ++twelves;
        } else {
            ++other;
        }
    }
    INFO(sevens << " sevens, " << twelves << " twelves, " << other << " other");
    CHECK(other == 0);
    CHECK(sevens + twelves == 400);
    CHECK(sevens > 2 * twelves);
    CHECK(sevens < 4 * twelves);

    SECTION("a weight that is not a number is refused, and the list kept") {
        editor.setSlotWeights(slot, "7:lots");
        CHECK(editor.window().get_status_is_error());
        CHECK(editor.rules().front().value.choices.size() == 2);
    }
}

TEST_CASE("a normalised tempo is given the host's range", "[ui][trigger]") {
    // "BPM normalised" maps the tempo onto 0 to 1 across a host's range — Resolume's is 20 to
    // 500 — and the range had no control, so no other host could use it.
    Rig rig;
    RulesController editor(rig.runner, {});
    editor.add();
    editor.setAddress("/tempo");
    const auto live = std::find(takt4::trigger::kGeneratorKinds.begin(),
                                takt4::trigger::kGeneratorKinds.end(), GeneratorKind::Live) -
                      takt4::trigger::kGeneratorKinds.begin();
    const auto normalised =
        std::find(takt4::trigger::kLiveSources.begin(), takt4::trigger::kLiveSources.end(),
                  takt4::trigger::LiveSource::BpmNormalised) -
        takt4::trigger::kLiveSources.begin();
    editor.pickSlotKind(0, static_cast<int>(live));
    editor.pickSlotLive(0, static_cast<int>(normalised));
    const auto slots = editor.window().get_slots();
    REQUIRE(slots->row_count() == 1);
    CHECK(slots->row_data(0)->is_normalised);
    CHECK(std::string(slots->row_data(0)->normalise) == "20 - 500");

    editor.setSlotNormalise(0, "60 - 200");
    CHECK(editor.rules().front().value.normaliseLow == Approx(60.0));
    CHECK(editor.rules().front().value.normaliseHigh == Approx(200.0));
    CHECK(std::string(editor.window().get_slots()->row_data(0)->normalise) == "60 - 200");

    SECTION("upside down is refused, and the range kept") {
        editor.setSlotNormalise(0, "200 - 60");
        CHECK(editor.window().get_status_is_error());
        CHECK(editor.rules().front().value.normaliseLow == Approx(60.0));
    }
}

TEST_CASE("a lighting rule is not offered a follow-up that is the release again",
          "[ui][trigger][dmx]") {
    // A lighting rule's follow-up list offered "release" and "DMX", and a DMX follow-up with no
    // effect of its own is the release — two entries doing one thing.
    Rig rig;
    RulesController editor(rig.runner, {});
    editor.add();
    const auto dmx = std::find(takt4::trigger::kMessageKinds.begin(),
                               takt4::trigger::kMessageKinds.end(),
                               takt4::trigger::Message::Kind::Dmx) -
                     takt4::trigger::kMessageKinds.begin();
    editor.pickSend(static_cast<int>(dmx));
    editor.addFollowUp();
    CHECK(editor.window().get_follow_kinds()->row_count() == 1);

    SECTION("while a note still has its real second gestures") {
        editor.pickSend(1); // note on
        CHECK(editor.window().get_follow_kinds()->row_count() > 1);
    }
}

TEST_CASE("a follow-up a file gave an effect of its own says so on its row", "[ui][trigger][dmx]") {
    // A file's `dmxFollow` was shown as a plain release: what it did could not be seen.
    Rig rig;
    RulesController editor(rig.runner, {});
    Rule::Config rule;
    rule.id = "lit";
    rule.sendKind = takt4::trigger::Message::Kind::Dmx;
    rule.dmx.effect = takt4::dmx::EffectKind::Color;
    takt4::trigger::FollowUp follow;
    takt4::trigger::DmxFollow strobe;
    strobe.effect = takt4::dmx::EffectKind::Strobe;
    follow.dmx = strobe;
    // Pushed, not assigned from a braced list: GCC 13 at -O2 under ASan takes that for a copy out
    // of bounds (-Warray-bounds), and the linux-asan job builds with warnings as errors.
    rule.followUps.push_back(follow);
    editor.setRules({rule});
    const auto rows = editor.window().get_follow_ups();
    REQUIRE(rows->row_count() == 1);
    const std::string summary(rows->row_data(0)->summary);
    INFO(summary);
    CHECK(summary.find(std::string(takt4::dmx::labelOf(takt4::dmx::EffectKind::Strobe))) == 0);
    CHECK(summary.find("as the file set it") != std::string::npos);
    CHECK(std::string(editor.window().get_then_summary()).find("release as ") !=
          std::string::npos);
}

TEST_CASE("a lighting rule's release says what it does to the light", "[ui][trigger][dmx]") {
    // The words came from the OSC branch: "release (same address)" and "the same address" on a
    // rule that has no address. And a move's release is skipped by `Rule::followUpsFor`, so on
    // a pan or tilt effect the row sends nothing and has to say so rather than offer a level
    // that does nothing. The engine's half is in dmx_rule_test.cpp ("a release with no effect
    // of its own dims what fired", "a release of a movement effect is skipped").
    Rig rig;
    RulesController editor(rig.runner, {});
    editor.add();
    const auto indexIn = [](const auto& list, auto value) {
        return static_cast<int>(std::find(list.begin(), list.end(), value) - list.begin());
    };
    editor.pickSend(indexIn(takt4::trigger::kMessageKinds, takt4::trigger::Message::Kind::Dmx));
    editor.addFollowUp();
    const auto row = [&editor] {
        const auto rows = editor.window().get_follow_ups();
        REQUIRE(rows->row_count() == 1);
        return *rows->row_data(0);
    };

    CHECK(std::string(*editor.window().get_follow_kinds()->row_data(0)) ==
          "release (same fixtures)");
    // The default effect: a level on the dimmer.
    CHECK(std::string(row().summary) == "dimmer to this level, same fixtures");
    CHECK(row().takes_value);
    CHECK(std::string(row().value_label) == "level");

    SECTION("a color comes back at the release's level") {
        editor.pickEffect(indexIn(takt4::dmx::kEffectKinds, takt4::dmx::EffectKind::Color));
        CHECK(std::string(row().summary) == "the same color at this level, same fixtures");
        CHECK(row().takes_value);
    }

    SECTION("a flash on another channel releases that channel") {
        editor.pickEffect(indexIn(takt4::dmx::kEffectKinds, takt4::dmx::EffectKind::Flash));
        editor.pickRole(indexIn(takt4::dmx::kAimableRoles, takt4::dmx::Role::Red));
        CHECK(std::string(row().summary) == "red to this level, same fixtures");
    }

    SECTION("a move has no release, and the row says it sends nothing") {
        for (const auto move : {takt4::dmx::EffectKind::Position, takt4::dmx::EffectKind::Path,
                                takt4::dmx::EffectKind::Home}) {
            editor.pickEffect(indexIn(takt4::dmx::kEffectKinds, move));
            INFO("effect " << takt4::dmx::labelOf(move));
            const std::string summary(row().summary);
            CHECK(summary.find("sends nothing") != std::string::npos);
            CHECK_FALSE(row().takes_value);
        }
    }
}

TEST_CASE("a halving the count typed since has no room for is forgotten", "[ui][trigger]") {
    // Every 8 halved three times is every one. Typed down to every 2 it was still an eighth of
    // that, shown as every one, and two presses of ×2 did nothing at all.
    Rig rig;
    RulesController editor(rig.runner, {});
    editor.add();
    editor.setAddress("/go");
    editor.pickTrigger(indexOf(Trigger::Bar));
    editor.setEvery(8);
    auto& window = editor.window();
    const auto rate = [&window] { return std::string(window.get_rule_rate()); };
    const std::string written = rate();
    for (int i = 0; i < 3; ++i) {
        editor.nudgeRate(0.5);
    }
    REQUIRE(rate() != written);
    SECTION("no room for it") {
        editor.setEvery(2);
        CHECK(rate() == written); // as it is with no rate at all
        editor.nudgeRate(2.0);
        CHECK(rate() == "now every 4 bars");
    }
    SECTION("room for it still") {
        editor.setEvery(16);
        CHECK(rate() == "now every 2 bars");
    }
}

TEST_CASE("the rate buttons are greyed out on a trigger with no count", "[ui][trigger]") {
    // ÷2 and ×2 multiply how many beats or bars a rule counts; a downbeat, a lock change or a
    // manual press has no count, so pressing them changed a number nothing read. Driven by real
    // clicks: what is under test is the button's `enabled`.
    Rig rig;
    RulesController editor(rig.runner, {});
    editor.add();
    editor.setAddress("/go");
    editor.pickTrigger(indexOf(Trigger::Bar));
    editor.setEvery(2);
    auto& window = editor.window();
    window.show();
    window.window().dispatch_scale_factor_change_event(1.0f);
    window.window().dispatch_resize_event(
        slint::LogicalSize({takt4::ui::kRulesWindowWidth, takt4::ui::kRulesWindowHeight}));
    window.window().dispatch_window_active_changed_event(true);
    const auto click = [&window](float x, float y) {
        const slint::LogicalPosition at({x, y});
        window.window().dispatch_pointer_move_event(at);
        window.window().dispatch_pointer_press_event(at, slint::PointerEventButton::Left);
        window.window().dispatch_pointer_release_event(at, slint::PointerEventButton::Left);
    };

    // The ÷2 button, found by what pressing it does on a counted trigger. On A's first line, after
    // the count and its note, so the sweep starts right of the trigger dropdown — a stray pick
    // there would change the trigger it is checked against — and of the count's box.
    float foundX = -1.0f;
    float foundY = -1.0f;
    for (float y = 112.0f; y < 170.0f && foundX < 0.0f; y += 6.0f) {
        for (float x = 600.0f; x < 1000.0f && foundX < 0.0f; x += 8.0f) {
            click(x, y);
            if (std::string(window.get_rule_rate()) == "now every bar" &&
                editor.rules().front().trigger == Trigger::Bar) {
                foundX = x;
                foundY = y;
            }
        }
    }
    INFO("no click landed on the halve button");
    REQUIRE(foundX >= 0.0f);
    editor.nudgeRate(2.0); // back to as written
    REQUIRE(std::string(window.get_rule_rate()).empty());
    // On every one it has nothing left to halve, and is off there too.
    editor.setEvery(1);
    editor.tick();
    click(foundX, foundY);
    CHECK(rig.runner.triggers().rule(0).rate() == 1.0);

    editor.pickTrigger(indexOf(Trigger::Downbeat));
    editor.tick();
    click(foundX, foundY);
    INFO("halve at " << foundX << "," << foundY);
    CHECK(std::string(window.get_rule_rate()).empty());
}

namespace {

/// The rule editor, shown at its own size on the headless platform, with the two gestures the
/// tests below are made of.
struct Shown {
    /// At the window's own size, or taller — the THEN SEND rows are below the fold at 872, and a
    /// scrolled pane would put a click somewhere a person would not.
    explicit Shown(RulesController& editor, float height = takt4::ui::kRulesWindowHeight)
        : window(editor.window()) {
        window.show();
        window.window().dispatch_scale_factor_change_event(1.0f);
        window.window().dispatch_resize_event(
            slint::LogicalSize({takt4::ui::kRulesWindowWidth, height}));
        window.window().dispatch_window_active_changed_event(true);
    }
    /// Whatever Slint runs a loop late — a `changed has-focus`, a `changed` on a popup's
    /// `is-open` — run now, so a gesture's consequences are in before the next is made.
    static void settle() { slint::platform::update_timers_and_animations(); }
    void click(float x, float y) const {
        const slint::LogicalPosition at({x, y});
        window.window().dispatch_pointer_move_event(at);
        window.window().dispatch_pointer_press_event(at, slint::PointerEventButton::Left);
        window.window().dispatch_pointer_release_event(at, slint::PointerEventButton::Left);
        settle();
    }
    /// The right button, which puts a slider back to its default.
    void rightClick(float x, float y) const {
        const slint::LogicalPosition at({x, y});
        window.window().dispatch_pointer_move_event(at);
        window.window().dispatch_pointer_press_event(at, slint::PointerEventButton::Right);
        window.window().dispatch_pointer_release_event(at, slint::PointerEventButton::Right);
        settle();
    }
    void type(const std::string& text) const {
        for (const char c : text) {
            const slint::SharedString key(std::string(1, c));
            window.window().dispatch_key_press_event(key);
            window.window().dispatch_key_release_event(key);
        }
        settle();
    }
    /// Enter, which commits the box that has the keyboard. Not Tab: from a generator chip's
    /// box on the headless platform a Tab moves nothing and commits nothing, and a probe that
    /// relied on it was credited to the next click instead — one step off every time.
    void enter() const { type("\n"); }
    void escape() const { type("\x1b"); }
    /// Everything in the box that has the keyboard gone — End, then Backspace until it is empty
    /// — so what is typed next is all it holds, wherever the click left the caret.
    void clearBox() const {
        takt4::tests::endOfText(window.window());
        settle();
        type(std::string(40, '\b'));
    }
    /// A key by its Slint name — `Key.UpArrow` is U+F700, `Key.DownArrow` U+F701.
    void key(const slint::SharedString& text) const {
        window.window().dispatch_key_press_event(text);
        window.window().dispatch_key_release_event(text);
        settle();
    }
    /// A notch of the mouse wheel over a point, the way a pane scrolled past a box delivers it.
    void wheel(float x, float y, float dy) const {
        const slint::LogicalPosition at({x, y});
        window.window().dispatch_pointer_move_event(at);
        window.window().dispatch_pointer_scroll_event(at, 0.0f, dy);
        settle();
    }
    RulesWindow& window;
};

/// Where a click lands in a box: the first point of a sweep at which `probe` (a click there,
/// then whatever the box is asked to do) says it hit. `reset` puts back whatever a miss did.
struct Spot {
    float x = -1.0f;
    float y = -1.0f;
    [[nodiscard]] bool found() const { return x >= 0.0f; }
};

template <typename Probe, typename Reset>
Spot sweep(float x0, float x1, float dx, float y0, float y1, float dy, Probe probe, Reset reset) {
    for (float y = y0; y < y1; y += dy) {
        for (float x = x0; x < x1; x += dx) {
            const bool hit = probe(x, y);
            reset();
            if (hit) {
                return {x, y};
            }
        }
    }
    return {};
}

} // namespace

TEST_CASE("clicking from one chip's box into the next keeps the second one", "[ui][trigger]") {
    // Leaving the first box commits it, and a box that was typed into has to come back as a new
    // element — so the next redraw rebuilds the chips. If that rebuild tore down the box the
    // operator had just clicked into, what they typed next went nowhere.
    Rig rig;
    RulesController editor(rig.runner, {});
    editor.add();
    editor.setAddress("/composition/layers/{layer}/clips/{clip}/connect");
    editor.pickSlotKind(0, static_cast<int>(GeneratorKind::Fixed));
    editor.setSlotFixed(0, "1");
    editor.pickSlotKind(1, static_cast<int>(GeneratorKind::Fixed));
    editor.setSlotFixed(1, "1");
    editor.tick();
    const Shown shown(editor);
    editor.tick();

    // The {layer} box: the first spot where a digit and Enter change the layer. Right of the
    // slot's kind dropdown, which a stray click would open and Enter pick from.
    float layerX = -1.0f;
    float layerY = -1.0f;
    // Clear of the "1" at the box's left too, so the caret lands after it, as a person's click
    // on a box's empty part leaves it.
    for (float y = 480.0f; y < 740.0f && layerX < 0.0f; y += 4.0f) {
        for (float x = 580.0f; x < 860.0f && layerX < 0.0f; x += 40.0f) {
            shown.click(x, y);
            shown.type("9");
            shown.enter();
            editor.tick();
            if (editor.rules().front().segments[0].fixed.asInt() != 1) {
                layerX = x;
                layerY = y;
            }
        }
    }
    {
        INFO("no click landed in the layer box");
        REQUIRE(layerX >= 0.0f);
    }
    editor.setSlotFixed(0, "1");
    editor.tick();

    // The {clip} box below it, found the same way.
    float clipX = -1.0f;
    float clipY = -1.0f;
    for (float y = layerY + 20.0f; y < layerY + 140.0f && clipX < 0.0f; y += 4.0f) {
        for (float x = 580.0f; x < 860.0f && clipX < 0.0f; x += 40.0f) {
            shown.click(x, y);
            shown.type("9");
            shown.enter();
            editor.tick();
            if (editor.rules().front().segments[1].fixed.asInt() != 1) {
                clipX = x;
                clipY = y;
            }
        }
    }
    {
        INFO("no click landed in the clip box");
        REQUIRE(clipX >= 0.0f);
    }
    // Both back to one: a probe that missed every box typed into whichever box still had the
    // keyboard, which is the layer's.
    editor.setSlotFixed(0, "1");
    editor.setSlotFixed(1, "1");
    editor.tick();
    REQUIRE(editor.rules().front().segments[0].fixed.asInt() == 1);

    // The gesture: a digit in the layer box, a click into the clip box, a redraw, and then a
    // digit and Enter there.
    shown.click(layerX, layerY);
    shown.type("4");
    shown.click(clipX, clipY);
    editor.tick();
    editor.tick();
    shown.type("7");
    shown.enter();
    editor.tick();
    INFO("layer at " << layerX << "," << layerY << "; clip at " << clipX << "," << clipY);
    CHECK(editor.rules().front().segments[0].fixed.asInt() == 14); // the layer was committed
    CHECK(editor.rules().front().segments[1].fixed.asInt() == 17); // and the clip box kept
}

TEST_CASE("a box typed into and then another rule clicked keeps the edit on its own rule",
          "[ui][trigger]") {
    // Clicking a rule in the list does not take the keyboard off a box on its own, so a box typed
    // into kept its text across the switch — and committed it, when it did lose the focus, into
    // whichever rule was showing by then.
    Rig rig;
    RulesController editor(rig.runner, {});
    for (int i = 0; i < 2; ++i) {
        editor.add();
        editor.setAddress("/layer/{n}");
        editor.pickSlotKind(0, static_cast<int>(GeneratorKind::Fixed));
        editor.setSlotFixed(0, "1");
    }
    editor.pick(0);
    editor.tick();
    const Shown shown(editor);
    editor.tick();

    // A rule's one slot, or -1 for a rule with none: a probe that misses can leave it so.
    const auto slotOf = [&editor](std::size_t rule) -> std::int64_t {
        const Rule::Config& config = editor.rules()[rule];
        return config.segments.empty() ? -1 : config.segments[0].fixed.asInt();
    };
    // The first rule's box: the first spot where a digit and Enter change its slot, and nothing
    // else. **Every miss is put back** before the next probe: the hunt begins over the preset
    // picker, and a click that opened it and an Enter that picked from it gave the rule another
    // address — Resolume's resync, which has no slot at all — so every probe after that typed
    // into the address box and none could ever land.
    const Spot box = sweep(
        530.0f, 820.0f, 40.0f, 400.0f, 740.0f, 4.0f,
        [&](float x, float y) {
            shown.click(x, y);
            shown.type("9");
            shown.enter();
            editor.tick();
            return editor.rules()[0].address == "/layer/{n}" && slotOf(0) != 1 && slotOf(0) != -1;
        },
        [&] {
            // Anything a miss opened closed by a click in the page's margin, outside everything
            // (Escape would be PANIC here), and the rule as it was.
            shown.click(4.0f, 4.0f);
            editor.pick(0);
            editor.setAddress("/layer/{n}");
            editor.pickSlotKind(0, static_cast<int>(GeneratorKind::Fixed));
            editor.setSlotFixed(0, "1");
            while (!editor.rules()[0].followUps.empty()) {
                editor.removeFollowUp(0);
            }
            editor.tick();
        });
    {
        INFO("no click landed in the chip's box");
        REQUIRE(box.found());
    }
    REQUIRE(slotOf(0) == 1);
    REQUIRE(slotOf(1) == 1);

    // The second rule in the list, found by clicking down its column.
    shown.click(box.x, box.y);
    shown.type("5");
    bool switched = false;
    for (float y = 60.0f; y < 300.0f && !switched; y += 4.0f) {
        shown.click(60.0f, y);
        switched = editor.selected() == 1;
    }
    REQUIRE(switched);
    editor.tick();
    editor.tick();
    // And away from everything, which is where a focus still in a box would finally commit.
    shown.click(700.0f, 40.0f);
    editor.tick();

    CHECK(slotOf(0) != 1);  // the edit went to its own rule
    CHECK(slotOf(0) != -1); // as an edit of its slot
    CHECK(slotOf(1) == 1);  // and not to the one clicked
}

TEST_CASE("removing a swatch from its own picker lets the chips rebuild again",
          "[ui][trigger][dmx]") {
    // REMOVE is inside the picker and closes it before taking the swatch away — and the
    // swatch's own "the picker is open" watcher goes with the swatch before it can say the
    // picker closed. Left believing a picker was open, the editor held every chip rebuild for
    // the rest of the session: the "editing one changes them all" bug again.
    //
    // **The first swatch and the last.** The fix above held for every swatch but the last:
    // removing the first leaves the element that showed it standing (it shows the next color
    // now) and its watcher reports the close; removing the last takes the last element away at
    // once, watcher and all.
    const bool last = GENERATE(false, true);
    INFO((last ? "the last swatch" : "the first swatch"));
    Rig rig;
    RulesController editor(rig.runner, {});
    editor.add();
    const auto dmx = std::find(takt4::trigger::kMessageKinds.begin(),
                               takt4::trigger::kMessageKinds.end(),
                               takt4::trigger::Message::Kind::Dmx) -
                     takt4::trigger::kMessageKinds.begin();
    editor.pickSend(static_cast<int>(dmx));
    const auto color = std::find(takt4::dmx::kEffectKinds.begin(), takt4::dmx::kEffectKinds.end(),
                                 takt4::dmx::EffectKind::Color) -
                       takt4::dmx::kEffectKinds.begin();
    editor.pickEffect(static_cast<int>(color));
    editor.addPaletteColor();
    editor.addPaletteColor();
    editor.tick();
    const Shown shown(editor);
    editor.tick();
    const auto swatches = editor.window().get_palette();
    REQUIRE(swatches->row_count() >= 2);
    const std::size_t before = swatches->row_count();

    // A swatch: the first click that opens a picker. Down to the window's foot: a color rule's
    // palette sits low, under each lighting setting's named row. Each miss is followed by a click
    // in the page's margin, outside everything, which closes whatever it opened.
    float swatchX = -1.0f;
    float swatchY = -1.0f;
    for (float y = 300.0f; y < 860.0f && swatchX < 0.0f; y += 4.0f) {
        for (float x = 380.0f; x < 800.0f && swatchX < 0.0f; x += 6.0f) {
            shown.click(x, y);
            if (editor.pickerOpen()) {
                swatchX = x;
                swatchY = y;
            } else {
                shown.click(4.0f, 4.0f); // close anything a miss opened
            }
        }
    }
    {
        INFO("no click opened a swatch's picker");
        REQUIRE(swatchX >= 0.0f);
    }
    // That is whichever swatch the sweep met first — the second of three, as it happens, which is
    // the one this test removed until 2026-09-26. Where the row starts is found by walking left to
    // the last point that still opens a picker; swatches are 40 px wide with 8 between, so the
    // one wanted is aimed at from there.
    float rowLeft = swatchX;
    for (float x = swatchX; x > std::max(240.0f, swatchX - 200.0f); x -= 3.0f) {
        shown.click(x, swatchY);
        if (editor.pickerOpen()) {
            rowLeft = x;
        }
        shown.click(4.0f, 4.0f); // close it
    }
    swatchX = rowLeft + 20.0f + (last ? 48.0f * static_cast<float>(before - 1) : 0.0f);
    shown.click(swatchX, swatchY);
    {
        INFO("the row starts at " << rowLeft << "; aimed at " << swatchX << ", " << swatchY);
        REQUIRE(editor.pickerOpen());
    }
    shown.click(4.0f, 4.0f);
    REQUIRE(swatches->row_count() == before);
    std::vector<takt4::trigger::Value> kept = editor.rules().front().dmx.color.values;
    REQUIRE(kept.size() == before);
    kept.erase(last ? kept.end() - 1 : kept.begin());

    // Its REMOVE: hunted inside the popup, which is wherever it fitted — so the picker is
    // opened again before every probe, since a probe that misses it closes it.
    bool removed = false;
    for (float y = swatchY - 360.0f; y < swatchY + 360.0f && !removed; y += 6.0f) {
        for (float x = swatchX - 40.0f; x < swatchX + 300.0f && !removed; x += 12.0f) {
            if (!editor.pickerOpen()) {
                shown.click(swatchX, swatchY);
                if (!editor.pickerOpen()) {
                    continue;
                }
            }
            shown.click(x, y);
            removed = swatches->row_count() < before;
        }
    }
    {
        INFO("no click inside the picker removed the swatch");
        REQUIRE(removed);
    }
    // The one that was meant — or the test is about some other swatch.
    CHECK(editor.rules().front().dmx.color.values == kept);
    editor.tick();
    editor.tick();
    CHECK_FALSE(editor.pickerOpen());
}

TEST_CASE("a set loaded under an open color picker waits for it to close",
          "[ui][trigger][dmx]") {
    // IMPORT, the presets window or a remote /ctl/preset while a color slider was being dragged
    // built the chips again and shortened the palette under it, destroying the row that owns the
    // open popup: the shape of the crash of 2026-09-16. And the held picker's drag went on into
    // the loaded set's palette.
    Rig rig;
    RulesController editor(rig.runner, {});
    editor.add();
    editor.pickSend(
        placeIn(takt4::trigger::kMessageKinds, takt4::trigger::Message::Kind::Dmx));
    editor.pickEffect(placeIn(takt4::dmx::kEffectKinds, takt4::dmx::EffectKind::Color));
    editor.addPaletteColor();
    editor.addPaletteColor();
    editor.tick();
    const Shown shown(editor);
    editor.tick();
    const auto swatches = editor.window().get_palette();
    const auto chips = editor.window().get_slots();
    REQUIRE(swatches->row_count() >= 2);

    // A swatch, found by the first click that opens a picker; a miss is closed again with a
    // click in the page's margin.
    bool opened = false;
    for (float y = 300.0f; y < 860.0f && !opened; y += 4.0f) {
        for (float x = 380.0f; x < 800.0f && !opened; x += 6.0f) {
            shown.click(x, y);
            opened = editor.pickerOpen();
            if (!opened) {
                shown.click(4.0f, 4.0f);
            }
        }
    }
    {
        INFO("no click opened a swatch's picker");
        REQUIRE(opened);
    }
    const auto paletteWatch = std::make_shared<ModelWatch>();
    const auto chipWatch = std::make_shared<ModelWatch>();
    swatches->attach_peer(paletteWatch);
    chips->attach_peer(chipWatch);
    const std::size_t shownSwatches = swatches->row_count();

    // Another set: another rule, its palette one color long.
    Rule::Config loaded = editor.rules().front();
    loaded.id = "loaded";
    loaded.dmx.color.values = {takt4::trigger::Value::ofText("#00ff00")};
    editor.setRules({loaded});
    editor.tick();
    Shown::settle();
    // Nothing the picker's row belongs to was built again or taken away, and it is still up.
    CHECK(editor.pickerOpen());
    CHECK(paletteWatch->resets == 0);
    CHECK(paletteWatch->removed == 0);
    CHECK(chipWatch->resets == 0);
    CHECK(chipWatch->removed == 0);
    CHECK(swatches->row_count() == shownSwatches);
    // What the held picker asks for is about the rows on screen, not the loaded set.
    editor.window().invoke_palette_color_changed(0, 240.0f, 100.0f, 100.0f);
    editor.window().invoke_slot_color_changed(0, 240.0f, 100.0f, 100.0f);
    REQUIRE(editor.rules().size() == 1);
    CHECK(editor.rules().front().dmx.color.values == loaded.dmx.color.values);
    CHECK(editor.rules().front().dmx.color.fixed == loaded.dmx.color.fixed);

    // Closed, the rows are the loaded set's.
    shown.click(4.0f, 4.0f);
    editor.tick();
    CHECK_FALSE(editor.pickerOpen());
    CHECK(swatches->row_count() == 1);
    CHECK(std::string(swatches->row_data(0)->hex) == "#00ff00");
    CHECK(chips->row_count() == takt4::trigger::slotLayout(loaded).size());
    // And a set loaded with no picker open is published at once, as ever.
    Rule::Config again = loaded;
    again.id = "again";
    again.dmx.color.values = {takt4::trigger::Value::ofText("#0000ff"),
                              takt4::trigger::Value::ofText("#ff0000")};
    editor.setRules({again});
    CHECK(swatches->row_count() == 2);
}

TEST_CASE("a slot's dropdown survives the redraws while it is open, and its pick lands",
          "[ui][trigger]") {
    // Of all the popups inside repeaters, only the two color pickers had a test. A repeated row
    // rebuilt while its dropdown is open takes the popup away under the pointer — the color
    // picker's crash in another shape. So the slot row's generator dropdown is opened with the
    // pointer, the editor redraws ten times while it is open, and then an entry in its list is
    // clicked, which only lands if the popup is still there.
    Rig rig;
    RulesController editor(rig.runner, {});
    auto& window = editor.window();
    window.show();
    window.window().dispatch_scale_factor_change_event(1.0f);
    window.window().dispatch_resize_event(
        slint::LogicalSize({takt4::ui::kRulesWindowWidth, takt4::ui::kRulesWindowHeight}));
    window.window().dispatch_window_active_changed_event(true);

    const auto settle = [] { slint::platform::update_timers_and_animations(); };
    const auto click = [&window, &settle](float x, float y) {
        const slint::LogicalPosition at({x, y});
        window.window().dispatch_pointer_move_event(at);
        window.window().dispatch_pointer_press_event(at, slint::PointerEventButton::Left);
        window.window().dispatch_pointer_release_event(at, slint::PointerEventButton::Left);
        settle();
    };
    const auto key = [&window](const slint::SharedString& text) {
        window.window().dispatch_key_press_event(text);
        window.window().dispatch_key_release_event(text);
    };
    // A rule with one slot, built afresh before every probe: a probe that misses lands on
    // whatever is underneath it.
    // A shuffle over 1-8, so a fire's readout moves: the gesture below fires the rule while
    // the list is open.
    const auto build = [&] {
        editor.setRules({});
        editor.add();
        editor.setAddress("/fire/{what}");
        editor.pickSlotKind(0, static_cast<int>(GeneratorKind::Shuffle));
        editor.setSlotRange(0, "1 - 8");
        editor.tick();
        settle();
    };
    const auto kind = [&editor] { return editor.rules().front().segments.front().kind; };
    build();
    REQUIRE(editor.rules().front().segments.size() == 1);
    const GeneratorKind initial = kind();

    // The dropdown, found by what one step of it does: a click on it opens its list, one arrow
    // key lights the next entry, Enter picks it, and the slot is on the next kind.
    float comboX = -1.0f;
    float comboY = -1.0f;
    for (float y = 440.0f; y < 720.0f && comboX < 0.0f; y += 8.0f) {
        for (float x = 300.0f; x < 620.0f && comboX < 0.0f; x += 16.0f) {
            click(x, y);
            key(u8"\uF701"); // Key.DownArrow
            key(u8"\n");     // Key.Return
            settle();
            if (kind() != initial) {
                comboX = x;
                comboY = y;
            }
            build();
        }
    }
    {
        INFO("no click in the slot rows reached the generator dropdown");
        REQUIRE(comboX >= 0.0f);
    }

    // An entry in the list, found with nothing redrawing, and the kind it picks noted. The
    // popup opens wherever Slint finds room, so it is hunted above and below — and hunted
    // without the redraws, because a probe that misses lands on whatever is underneath, and
    // "the kind changed" alone is not "the popup was clicked".
    float entryY = -1.0f;
    GeneratorKind picked = initial;
    for (float dy = -320.0f; dy <= 320.0f && entryY < 0.0f; dy += 6.0f) {
        if (dy > -14.0f && dy < 14.0f) {
            continue; // the dropdown itself
        }
        build();
        click(comboX, comboY);
        click(comboX, comboY + dy);
        if (kind() != initial) {
            entryY = comboY + dy;
            picked = kind();
        }
    }
    {
        INFO("no click opened the dropdown and landed on its list");
        REQUIRE(entryY >= 0.0f);
    }

    // Then the gesture: opened, left open through ten redraws, and that same entry clicked.
    //
    // **With the rule firing through them**, as it does on every beat while an operator edits
    // it: each fire writes the slot's "last produced" readout into the very row whose list is
    // open. Ten redraws with nothing moving could not have seen a rebuild, since nothing was
    // stale — a readout counted as a change that needs a new element would take the list away
    // on the first fire, and pass that test.
    // A rule fires nothing while PANIC is engaged, and a probe that missed could have landed on it.
    editor.releasePanic();
    build();
    const auto slots = window.get_slots();
    const auto watch = std::make_shared<ModelWatch>();
    slots->attach_peer(watch);
    std::set<std::string> readouts;
    click(comboX, comboY);
    for (int redraw = 0; redraw < 10; ++redraw) {
        editor.test();
        editor.tick();
        settle();
        readouts.insert(std::string(slots->row_data(0)->last));
    }
    click(comboX, entryY);
    INFO("dropdown at " << comboX << ", " << comboY << "; entry at " << entryY);
    std::string said;
    for (const std::string& readout : readouts) {
        said += "[" + readout + "]";
    }
    INFO("the slot's readout said " << said);
    CHECK(readouts.size() > 1); // the row really was changing under the list
    CHECK(watch->changes > 0);
    CHECK(kind() == picked);
}

TEST_CASE("every rule has a seed of its own, whatever was added, copied or deleted",
          "[ui][trigger]") {
    // `add` counted the rules for a seed and `duplicate` stepped from its source's, so after a
    // delete a new rule took a surviving rule's seed, and a copy of the first rule took the
    // second's — and two rules with one seed draw the same "random" clips.
    Rig rig;
    RulesController editor(rig.runner, {});
    const auto distinct = [&editor] {
        std::set<std::uint64_t> seeds;
        for (const Rule::Config& rule : editor.rules()) {
            seeds.insert(rule.seed);
        }
        return seeds.size() == editor.rules().size();
    };
    editor.add();
    editor.add();
    editor.add();
    REQUIRE(distinct());

    editor.pick(0);
    editor.remove(); // two left, and a count of two was the first survivor's seed
    editor.add();
    CHECK(distinct());

    editor.pick(0);
    editor.duplicate(); // the source's seed + 977 was the next rule's
    CHECK(distinct());

    editor.pickWith(0, false, false);
    editor.pickWith(2, false, true); // three chosen, three copies at once
    editor.duplicate();
    CHECK(distinct());

    editor.addRig(1);
    editor.addRig(1); // the same rig twice
    CHECK(distinct());
    CHECK(editor.rules().size() > 8);
}

TEST_CASE("a color typed as hex puts the picker's sliders on that color", "[ui][trigger][dmx]") {
    // The sliders are held as they were last dragged (black has no hue to read back), and typing
    // a hex kept them — so the picker opened on the old saturation and brightness over the new
    // color, and the next drag turned it into something else.
    Rig rig;
    RulesController editor(rig.runner, {});
    editor.add();
    editor.pickSend(static_cast<int>(
        std::find(takt4::trigger::kMessageKinds.begin(), takt4::trigger::kMessageKinds.end(),
                  takt4::trigger::Message::Kind::Dmx) -
        takt4::trigger::kMessageKinds.begin()));
    editor.pickEffect(static_cast<int>(
        std::find(takt4::dmx::kEffectKinds.begin(), takt4::dmx::kEffectKinds.end(),
                  takt4::dmx::EffectKind::Color) -
        takt4::dmx::kEffectKinds.begin()));
    const auto chip = [&editor] { return *editor.window().get_slots()->row_data(0); };
    REQUIRE(chip().is_color);

    editor.setSlotColor(0, 120.0f, 50.0f, 40.0f);
    REQUIRE(chip().sat == 50.0f);
    REQUIRE(chip().val == 40.0f);

    editor.setSlotFixed(0, "#ff0000");
    CHECK(chip().hue == 0.0f);
    CHECK(chip().sat == 100.0f);
    CHECK(chip().val == 100.0f);
}

TEST_CASE("a box that sends a number or a color refuses what it cannot send", "[ui][trigger]") {
    // A note list "36, kick, 38" sent note 0 for "kick"; a fixed color typed "red" stayed in
    // its box and went out as white. Neither said a word.
    using takt4::trigger::kGeneratorKinds;
    Rig rig;
    RulesController editor(rig.runner, {});
    editor.add();
    const auto rule = [&editor]() -> const auto& { return editor.rules().front(); };
    editor.pickSend(
        placeIn(takt4::trigger::kMessageKinds, takt4::trigger::Message::Kind::MidiNote));
    const auto said = [&editor] { return std::string(editor.window().get_status()); };

    // The note number: a list, then weights, each read whole or not at all.
    editor.pickSlotKind(0, placeIn(kGeneratorKinds, GeneratorKind::Shuffle));
    editor.setSlotValues(0, "36, 40, 38");
    REQUIRE(rule().number.values.size() == 3);
    editor.setSlotValues(0, "36, kick, 38");
    CHECK(editor.window().get_status_is_error());
    CHECK(said().find("\"kick\" is not a number") != std::string::npos);
    CHECK(said().find("note number") != std::string::npos);
    REQUIRE(rule().number.values.size() == 3);
    CHECK(rule().number.values[1].asInt() == 40); // the list it had, kept
    // And the box shows the list it kept, not what was refused.
    CHECK(std::string(editor.window().get_slots()->row_data(0)->values) == "36, 40, 38");

    editor.pickSlotKind(0, placeIn(kGeneratorKinds, GeneratorKind::Weighted));
    editor.setSlotWeights(0, "36:3, 38:1");
    REQUIRE(rule().number.choices.size() == 2);
    editor.setSlotWeights(0, "36:3, snare:1");
    CHECK(said().find("\"snare\" is not a number") != std::string::npos);
    REQUIRE(rule().number.choices.size() == 2);
    CHECK(rule().number.choices[1].value.asInt() == 38);

    // The velocity, which went out as 0 — a note off — for a word.
    editor.setSlotFixed(1, "110");
    REQUIRE(rule().value.fixed.asInt() == 110);
    editor.setSlotFixed(1, "loud");
    CHECK(said().find("velocity") != std::string::npos);
    CHECK(rule().value.fixed.asInt() == 110);

    // An OSC value is text as readily as a number.
    editor.pickSend(placeIn(takt4::trigger::kMessageKinds, takt4::trigger::Message::Kind::Osc));
    editor.setAddress("/scene/{name}");
    editor.setSlotFixed(0, "intro");
    CHECK_FALSE(editor.window().get_status_is_error());
    CHECK(rule().segments.front().fixed.text() == "intro");

    SECTION("a color it cannot read is refused, one it can is kept as it will be sent") {
        editor.pickSend(placeIn(takt4::trigger::kMessageKinds, takt4::trigger::Message::Kind::Dmx));
        editor.pickEffect(placeIn(takt4::dmx::kEffectKinds, takt4::dmx::EffectKind::Color));
        REQUIRE(editor.window().get_slots()->row_data(0)->is_color);
        editor.setSlotFixed(0, "ff2040");
        CHECK_FALSE(editor.window().get_status_is_error());
        CHECK(rule().dmx.color.fixed.text() == "#ff2040");
        editor.setSlotFixed(0, "red");
        CHECK(editor.window().get_status_is_error());
        CHECK(said().find("\"red\" is not a color") != std::string::npos);
        CHECK(rule().dmx.color.fixed.text() == "#ff2040");
        CHECK(std::string(editor.window().get_slots()->row_data(0)->fixed) == "#ff2040");
        editor.setSlotFixed(0, "255, 32, 64");
        CHECK(rule().dmx.color.fixed.text() == "#ff2040");
    }
    SECTION("a DMX level is a number") {
        editor.pickSend(placeIn(takt4::trigger::kMessageKinds, takt4::trigger::Message::Kind::Dmx));
        editor.pickEffect(placeIn(takt4::dmx::kEffectKinds, takt4::dmx::EffectKind::Flash));
        REQUIRE(editor.window().get_slots()->row_count() >= 1);
        editor.setSlotFixed(0, "half");
        CHECK(said().find("\"half\" is not a number") != std::string::npos);
    }
}

TEST_CASE("a box being typed in when a set loads commits nothing into the loaded set",
          "[ui][trigger]") {
    // A set loaded from outside (IMPORT, the presets window, a remote /ctl/preset) dropped what
    // was half typed, but the box's own commit still came a turn later, onto the loaded set's
    // rule at the same row.
    Rig rig;
    RulesController editor(rig.runner, {});
    editor.add();
    editor.setAddress("/mine");
    auto& window = editor.window();
    window.invoke_rule_typed(0, "/half-typed"); // the address box
    Rule::Config loaded = editor.rules().front();
    loaded.id = "loaded";
    loaded.address = "/theirs";
    editor.setRules({loaded});
    // The box loses the keyboard and commits what it held.
    window.invoke_address_edited("/half-typed");
    CHECK(editor.rules().front().address == "/theirs");
    // Typing after the load is typing for the rule showing now, and lands.
    window.invoke_rule_typed(0, "/half-typed");
    window.invoke_address_edited("/half-typed");
    CHECK(editor.rules().front().address == "/half-typed");
}

TEST_CASE("what is typed into a follow-up stays with it when a row above it goes",
          "[ui][trigger]") {
    // The record of a box being typed into held its row by index, and removing an earlier
    // follow-up left it pointing one row down — so the next commit wrote the text into the
    // follow-up that had taken that place. The window's × commits first; this is every other way
    // a row goes.
    Rig rig;
    RulesController editor(rig.runner, {});
    editor.add();
    editor.setAddress("/fire");
    for (int i = 0; i < 3; ++i) {
        editor.addFollowUp();
    }
    const auto follows = [&editor]() -> const std::vector<takt4::trigger::FollowUp>& {
        return editor.rules().front().followUps;
    };
    REQUIRE(follows().size() == 3);
    const auto unit = follows()[2].unit;
    const auto delay = [&follows, unit](std::size_t i) {
        return unit == takt4::trigger::DelayUnit::Milliseconds ? follows()[i].delaySeconds * 1000.0
                                                              : follows()[i].delayBeats;
    };
    editor.setFollowDelay(0, "1");
    editor.setFollowDelay(1, "2");
    editor.setFollowDelay(2, "3");

    editor.window().invoke_follow_typed(2, 1, "9"); // typed into the third one's delay
    editor.removeFollowUp(0);
    editor.window().invoke_rule_picked(0); // an action, which commits what is typed first
    REQUIRE(follows().size() == 2);
    CHECK(delay(0) == 2.0); // the second one, untouched
    CHECK(delay(1) == 9.0); // the third one, which was typed into

    SECTION("and goes with its row when that row is the one removed") {
        editor.window().invoke_follow_typed(1, 1, "7");
        editor.removeFollowUp(1);
        editor.window().invoke_rule_picked(0);
        REQUIRE(follows().size() == 1);
        CHECK(delay(0) == 2.0);
    }
}

TEST_CASE("a kind picked for a MIDI number nobody chose does not arm the rule", "[ui][trigger]") {
    // Picking "shuffle" on the number a new MIDI rule is asking for marked it chosen, and the rule
    // fired over the generator's default range — CC 1 to 8 at 100 — before any range was typed:
    // the junk a new MIDI rule used to fire, through another door. Ticking "list" did the same.
    Rig rig;
    RulesController editor(rig.runner, {});
    editor.add();
    editor.setAddress("/x");
    editor.pickSend(static_cast<int>(
        std::find(takt4::trigger::kMessageKinds.begin(), takt4::trigger::kMessageKinds.end(),
                  takt4::trigger::Message::Kind::MidiCc) -
        takt4::trigger::kMessageKinds.begin()));
    const auto rule = [&editor]() -> const Rule::Config& { return editor.rules().front(); };
    const std::vector<takt4::trigger::Slot> layout = takt4::trigger::slotLayout(rule());
    const auto found = std::find_if(layout.begin(), layout.end(), [](const auto& slot) {
        return slot.role == takt4::trigger::SlotRole::Number;
    });
    REQUIRE(found != layout.end());
    const int number = static_cast<int>(found - layout.begin());
    REQUIRE_FALSE(rule().numberChosen);
    const auto asking = [&editor, number] {
        return editor.window().get_slots()->row_data(static_cast<std::size_t>(number))->wanting;
    };

    editor.pickSlotKind(number, static_cast<int>(GeneratorKind::Shuffle));
    CHECK_FALSE(rule().numberChosen);
    CHECK(Rule(rule()).problem() == "choose a controller number");
    CHECK(asking());
    editor.setSlotPool(number, true);
    CHECK_FALSE(rule().numberChosen);
    CHECK(asking());
    editor.setSlotPool(number, false);

    // Entering the numbers is what chooses them.
    editor.setSlotRange(number, "20 - 30");
    CHECK(rule().numberChosen);
    CHECK(Rule(rule()).problem().empty());
    CHECK_FALSE(asking());
}

TEST_CASE("a double-click on a rule's x deletes one rule, not two", "[ui][trigger]") {
    // The row below moves up under the pointer when a row is deleted, so the second click of a
    // double-click on × deleted it too — two rules for one gesture, and no undo. A second press
    // on the same row's mark within the double-click time is ignored.
    Rig rig;
    RulesController editor(rig.runner, {});
    const auto five = [&editor] {
        editor.setRules({});
        for (int i = 0; i < 5; ++i) {
            editor.add();
        }
        editor.pick(4);
        editor.tick();
        Shown::settle();
    };
    five();
    const Shown shown(editor);
    editor.tick();
    auto& window = shown.window.window();
    const auto hover = [&window](float x, float y) {
        window.dispatch_pointer_move_event(slint::LogicalPosition({x, y}));
        Shown::settle();
    };
    const auto press = [&window](float x, float y) {
        const slint::LogicalPosition at({x, y});
        window.dispatch_pointer_press_event(at, slint::PointerEventButton::Left);
        window.dispatch_pointer_release_event(at, slint::PointerEventButton::Left);
    };
    const auto count = [&editor] { return editor.rules().size(); };

    // The first row's ×, found by what a press on it does with the pointer resting there.
    const Spot mark = sweep(
        8.0f, 440.0f, 8.0f, 24.0f, 220.0f, 6.0f,
        [&](float x, float y) {
            hover(x, y);
            press(x, y);
            Shown::settle();
            editor.tick();
            return count() == 4;
        },
        [&] {
            if (count() != 5) {
                five();
            }
        });
    INFO("the mark at " << mark.x << ", " << mark.y);
    REQUIRE(mark.found());
    REQUIRE(count() == 5);

    std::this_thread::sleep_for(takt4::ui::DeleteGuard::interval() + std::chrono::milliseconds{50});
    hover(mark.x, mark.y);
    press(mark.x, mark.y);
    Shown::settle();
    editor.tick();
    press(mark.x, mark.y); // the second click of a double-click, on the row that moved up
    Shown::settle();
    editor.tick();
    CHECK(count() == 4);

    // A deliberate press after the double-click time deletes the next one.
    std::this_thread::sleep_for(takt4::ui::DeleteGuard::interval() + std::chrono::milliseconds{50});
    press(mark.x, mark.y);
    Shown::settle();
    editor.tick();
    CHECK(count() == 3);
}

TEST_CASE("the rule editor refuses nan and inf, and clamps a number too big to hold",
          "[ui][trigger][dmx]") {
    // `from_chars` reads "nan" and "inf" as numbers, so a duration of inf made an effect that
    // never ended, a hue of nan went into `fromHsv`, and a BPM range of nan never fired; and a
    // finite number past an int's or a float's range was converted blind, which is undefined
    // behaviour.
    Rig rig;
    RulesController editor(rig.runner, {});
    editor.add();
    const auto rule = [&editor]() -> const Rule::Config& { return editor.rules().front(); };
    editor.pickSend(static_cast<int>(
        std::find(takt4::trigger::kMessageKinds.begin(), takt4::trigger::kMessageKinds.end(),
                  takt4::trigger::Message::Kind::Dmx) -
        takt4::trigger::kMessageKinds.begin()));
    editor.setDuration("2");
    REQUIRE(rule().dmx.durationBeats == 2.0);
    editor.setBpmRange("120 - 140");
    REQUIRE(rule().conditions.minBpm == 120.0);
    for (const std::string bad : {"inf", "nan", "-inf", "infinity", "1e999"}) {
        INFO(bad);
        editor.setDuration(bad);
        CHECK(rule().dmx.durationBeats == 2.0);
        CHECK(editor.window().get_status_is_error());
        editor.setBpmRange(bad + " - 140");
        CHECK(rule().conditions.minBpm == 120.0);
        CHECK(rule().conditions.maxBpm == 140.0);
    }
    editor.pickEffect(static_cast<int>(
        std::find(takt4::dmx::kEffectKinds.begin(), takt4::dmx::kEffectKinds.end(),
                  takt4::dmx::EffectKind::HueSweep) -
        takt4::dmx::kEffectKinds.begin()));
    editor.setHueRange("0 - 360");
    editor.setHueRange("nan - 360");
    CHECK(rule().dmx.hueFrom == 0.0);

    SECTION("a number past what holds it is clamped to what it can hold") {
        editor.setRules({});
        editor.add();
        editor.setAddress("/x/{n}");
        editor.pickSlotKind(0, static_cast<int>(GeneratorKind::Shuffle));
        editor.setSlotRange(0, "1e12 - 5");
        const auto& shuffled = rule().segments.front();
        CHECK(std::max(shuffled.low, shuffled.high) == 2147483647);
        editor.setSlotValues(0, "1e300");
        REQUIRE(!rule().segments.front().values.empty());
        CHECK(rule().segments.front().values.front().asFloat() ==
              std::numeric_limits<float>::max());
        editor.pickSlotKind(0, static_cast<int>(GeneratorKind::Weighted));
        editor.setSlotWeights(0, "7:1e300, 8:1");
        REQUIRE(rule().segments.front().choices.size() == 2);
        CHECK(rule().segments.front().choices.front().weight == 1.0e9);
    }
}

TEST_CASE("a color's generator offers only the kinds that can make a color", "[ui][trigger][dmx]") {
    // The color chip offered all seven kinds, and "ramp" and "live value" compute numbers —
    // which the color reader takes as hex ("100" is #110000) or refuses, so the lamp went white.
    // Its list is now the five that hand back a value they were given.
    Rig rig;
    RulesController editor(rig.runner, {});
    auto& window = editor.window();
    window.show();
    window.window().dispatch_scale_factor_change_event(1.0f);
    window.window().dispatch_resize_event(
        slint::LogicalSize({takt4::ui::kRulesWindowWidth, takt4::ui::kRulesWindowHeight}));
    window.window().dispatch_window_active_changed_event(true);
    const auto settle = [] { slint::platform::update_timers_and_animations(); };
    const auto click = [&window, &settle](float x, float y) {
        const slint::LogicalPosition at({x, y});
        window.window().dispatch_pointer_move_event(at);
        window.window().dispatch_pointer_press_event(at, slint::PointerEventButton::Left);
        window.window().dispatch_pointer_release_event(at, slint::PointerEventButton::Left);
        settle();
    };
    const auto key = [&window, &settle](const slint::SharedString& text) {
        window.window().dispatch_key_press_event(text);
        window.window().dispatch_key_release_event(text);
        settle();
    };
    const slint::SharedString up(u8"");   // Key.UpArrow
    const slint::SharedString down(u8""); // Key.DownArrow
    const slint::SharedString enter("\n");      // Key.Return
    // A lighting rule sending one color: its one chip is the color, on "fixed".
    const auto build = [&] {
        editor.setRules({});
        editor.add();
        editor.pickSend(static_cast<int>(
            std::find(takt4::trigger::kMessageKinds.begin(), takt4::trigger::kMessageKinds.end(),
                      takt4::trigger::Message::Kind::Dmx) -
            takt4::trigger::kMessageKinds.begin()));
        editor.pickEffect(static_cast<int>(
            std::find(takt4::dmx::kEffectKinds.begin(), takt4::dmx::kEffectKinds.end(),
                      takt4::dmx::EffectKind::Color) -
            takt4::dmx::kEffectKinds.begin()));
        editor.tick();
        settle();
    };
    const auto kind = [&editor] { return editor.rules().front().dmx.color.kind; };
    build();
    REQUIRE(kind() == GeneratorKind::Fixed);
    REQUIRE(window.get_slots()->row_data(0)->is_color);

    // The dropdown, found by what one step of it does: from "fixed", one Up is "weighted". Down
    // to the window's foot, where the chip sits since each lighting setting got a named row.
    float comboX = -1.0f;
    float comboY = -1.0f;
    for (float y = 400.0f; y < 860.0f && comboX < 0.0f; y += 8.0f) {
        for (float x = 300.0f; x < 620.0f && comboX < 0.0f; x += 16.0f) {
            click(x, y);
            key(up);
            key(enter);
            if (kind() == GeneratorKind::Weighted) {
                comboX = x;
                comboY = y;
            }
            build();
        }
    }
    {
        INFO("no click reached the color chip's dropdown");
        REQUIRE(comboX >= 0.0f);
    }

    // Past the end of its list and back one. "Fixed" is the last of the five, so that is
    // "weighted" again; on the list of seven it would be "live value", which the rule refuses,
    // and the color would stay "fixed" under a dropdown saying otherwise.
    click(comboX, comboY);
    for (int step = 0; step < 8; ++step) {
        key(down);
    }
    key(up);
    key(enter);
    INFO("dropdown at " << comboX << ", " << comboY);
    CHECK(kind() == GeneratorKind::Weighted);

    SECTION("and the rule refuses them from anywhere else") {
        build();
        for (const GeneratorKind computed : {GeneratorKind::Live, GeneratorKind::Ramp}) {
            editor.pickSlotKind(0, static_cast<int>(computed));
            CHECK(kind() == GeneratorKind::Fixed);
        }
        // A number still takes them: a mix's red can ramp.
        editor.pickColorMode(1);
        editor.pickSlotKind(0, static_cast<int>(GeneratorKind::Ramp));
        CHECK(editor.rules().front().dmx.red.kind == GeneratorKind::Ramp);
    }
}

namespace {

/// TEST, found by what it does: the first click near the top right after which the rule has
/// fired — a line more in the log. The rule has to be one that can.
Spot findTest(RulesController& editor, const Shown& shown) {
    return sweep(
        900.0f, 1000.0f, 10.0f, 8.0f, 58.0f, 6.0f,
        [&](float x, float y) {
            const std::size_t before = editor.window().get_log()->row_count();
            shown.click(x, y);
            editor.tick();
            return editor.window().get_log()->row_count() > before;
        },
        [] {});
}

} // namespace

TEST_CASE("a number box answers Escape by putting itself back, and panics nothing",
          "[ui][trigger]") {
    // The number boxes were std `SpinBox`es, whose text input takes no control key — so Escape,
    // pressed to back out of "every", went on up to the window, where it is PANIC, and every rule
    // halted with the lights frozen. Now Escape leaves the box holding what it held, and PANIC is
    // one more Escape away, as it is from a text box.
    //
    // And the rest of what the `SpinBox` got wrong, on the same box: Enter sets what was typed
    // and the box then says so (a `Count` never writes its own value, so the controller has
    // to), TEST commits a number still being typed, and the mouse wheel over it does nothing.
    Rig rig;
    RulesController editor(rig.runner, {});
    editor.add();
    editor.setAddress("/fire");
    editor.pickTrigger(indexOf(Trigger::Bar));
    editor.setEvery(4);
    editor.tick();
    const Shown shown(editor);
    editor.tick();
    const auto every = [&editor] { return editor.rules().front().every; };

    // The box: the first spot where a cleared box, a digit and Enter set the count.
    const Spot box = sweep(
        470.0f, 700.0f, 10.0f, 96.0f, 160.0f, 4.0f,
        [&](float x, float y) {
            shown.click(x, y);
            shown.clearBox();
            shown.type("7");
            shown.enter();
            return every() == 7;
        },
        [&] {
            editor.pickTrigger(indexOf(Trigger::Bar));
            editor.setEvery(4);
            if (rig.runner.panicked()) {
                editor.releasePanic();
            }
        });
    INFO("every at " << box.x << ", " << box.y);
    REQUIRE(box.found());
    REQUIRE(every() == 4);
    REQUIRE(editor.window().get_every() == 4);

    SECTION("Enter sets it, and the box says so") {
        shown.click(box.x, box.y);
        shown.clearBox();
        shown.type("12");
        shown.enter();
        CHECK(every() == 12);
        CHECK(editor.window().get_every() == 12);
    }

    SECTION("Escape puts it back and halts nothing, and the next Escape is PANIC") {
        shown.click(box.x, box.y);
        shown.clearBox();
        shown.type("9");
        shown.escape();
        CHECK_FALSE(rig.runner.panicked());
        CHECK(every() == 4);
        // What the box holds now, committed by a click in it and Enter: the 4, not the 9.
        shown.click(box.x, box.y);
        shown.enter();
        CHECK(every() == 4);
        // And the keyboard is back with the window, where Escape is still PANIC.
        shown.escape();
        CHECK(rig.runner.panicked());
    }

    SECTION("the mouse wheel over it changes nothing, with the keyboard in it or not") {
        shown.wheel(box.x, box.y, 40.0f);
        shown.wheel(box.x, box.y, 40.0f);
        CHECK(every() == 4);
        shown.click(box.x, box.y);
        shown.wheel(box.x, box.y, -40.0f);
        shown.wheel(box.x, box.y, -40.0f);
        shown.enter();
        CHECK(every() == 4);
    }
}

TEST_CASE("TEST sends on the MIDI channel still being typed", "[ui][trigger]") {
    // A channel typed into a number box and not entered, then TEST. The box commits when it lets
    // go of the keyboard — a turn of the event loop after the click on TEST, which had fired the
    // rule on the old channel by then. The channel is in what goes out, so the log says which one
    // TEST used.
    Rig rig;
    RulesController editor(rig.runner, {});
    editor.setTargets(oneOfEach());
    const auto build = [&] {
        editor.setRules({});
        editor.add();
        editor.pickSend(1); // MIDI note
        editor.setChannel(3);
        editor.pickSlotKind(0, static_cast<int>(GeneratorKind::Fixed));
        editor.setSlotFixed(0, "60");
        editor.tick();
        Shown::settle();
    };
    build();
    const Shown shown(editor);
    build();
    const auto channel = [&editor] { return editor.rules().front().channel; };
    const Spot box = sweep(
        380.0f, 900.0f, 12.0f, 360.0f, 520.0f, 4.0f,
        [&](float x, float y) {
            shown.click(x, y);
            shown.clearBox();
            shown.type("9");
            shown.enter();
            return channel() == 9;
        },
        [&] {
            if (channel() != 3 || editor.rules().front().sendKind !=
                                      takt4::trigger::Message::Kind::MidiNote) {
                build();
            }
        });
    INFO("channel box at " << box.x << ", " << box.y);
    REQUIRE(box.found());
    const Spot test = findTest(editor, shown);
    REQUIRE(test.found());
    REQUIRE(newestSent(editor).find(" ch 3") != std::string::npos);

    shown.click(box.x, box.y);
    shown.clearBox();
    shown.type("5"); // no Enter
    shown.click(test.x, test.y);
    editor.tick();
    const std::string fired = newestSent(editor);
    INFO("fired: " << fired);
    CHECK(fired.find(" ch 5") != std::string::npos);
    CHECK(channel() == 5);
    CHECK(editor.window().get_channel() == 5);
}

namespace {

/// A MIDI note rule with one follow-up that has a number of its own — an explicit note off —
/// built afresh, so a probe that missed leaves nothing behind.
void buildNoteOff(RulesController& editor) {
    editor.setRules({});
    editor.add();
    editor.pickSend(1); // MIDI note
    editor.setChannel(3);
    editor.pickSlotKind(0, static_cast<int>(GeneratorKind::Fixed));
    editor.setSlotFixed(0, "60");
    editor.pickFollowKind(0, 2); // the release it arrives with made "MIDI note off", past "release"
    editor.tick();
    Shown::settle();
}

/// The three boxes of that follow-up's row, found by typing a 9 into each and pressing Enter.
struct FollowBoxes {
    Spot number;
    Spot value;
    Spot delay;
};

FollowBoxes findFollowBoxes(RulesController& editor, const Shown& shown) {
    const auto owed = [&editor] { return editor.rules().front().followUps.front(); };
    const auto nine = [&](float x, float y) {
        shown.click(x, y);
        shown.clearBox();
        shown.type("9");
        shown.enter();
        editor.tick();
    };
    const auto rebuild = [&] { buildNoteOff(editor); };
    FollowBoxes boxes;
    // The number first, down the column it sits in: past the 210 px kind dropdown and its label.
    boxes.number = sweep(
        560.0f, 640.0f, 20.0f, 560.0f, 1460.0f, 6.0f,
        [&](float x, float y) {
            nine(x, y);
            return owed().number == 9;
        },
        rebuild);
    if (!boxes.number.found()) {
        return boxes;
    }
    // The other two along the same row.
    const float row = boxes.number.y;
    boxes.value = sweep(
        boxes.number.x + 60.0f, 900.0f, 8.0f, row, row + 1.0f, 1.0f,
        [&](float x, float y) {
            nine(x, y);
            return owed().value.asInt() == 9;
        },
        rebuild);
    // And the delay on the row's second line, under the kind and after "after" (the band is two
    // lines).
    boxes.delay = sweep(
        300.0f, 1000.0f, 8.0f, row + 20.0f, row + 56.0f, 4.0f,
        [&](float x, float y) {
            nine(x, y);
            return owed().delayBeats == Approx(9.0);
        },
        rebuild);
    return boxes;
}

} // namespace

TEST_CASE("a follow-up's number takes every digit typed into it", "[ui][trigger]") {
    // The number was a `SpinBox`, which sent every keystroke: typing 60 sent the 6, the 6 changed
    // the row, the next redraw built the row again — and the 0 went into a box that no longer
    // existed. The rule sent note off 6. So the gesture is the operator's, with a redraw between
    // each key the way a running show puts one there.
    Rig rig;
    RulesController editor(rig.runner, {});
    buildNoteOff(editor);
    const Shown shown(editor, 1500.0f);
    buildNoteOff(editor);
    REQUIRE(editor.rules().front().followUps.front().kind.has_value());
    const FollowBoxes boxes = findFollowBoxes(editor, shown);
    INFO("number at " << boxes.number.x << ", " << boxes.number.y);
    REQUIRE(boxes.number.found());
    const auto owed = [&editor] { return editor.rules().front().followUps.front(); };

    SECTION("typed, with redraws between the keys") {
        const auto watch = std::make_shared<ModelWatch>();
        editor.window().get_follow_ups()->attach_peer(watch);
        shown.click(boxes.number.x, boxes.number.y);
        shown.clearBox();
        shown.type("6");
        editor.tick();
        editor.tick();
        shown.type("0");
        editor.tick();
        shown.enter();
        editor.tick();
        CHECK(owed().number == 60);
        CHECK(watch->removed == 0); // the row was never built again under the keys
    }

    SECTION("stepped with the arrow keys, with a redraw between the steps") {
        shown.click(boxes.number.x, boxes.number.y);
        shown.clearBox();
        shown.type("10");
        shown.enter();
        REQUIRE(owed().number == 10);
        shown.click(boxes.number.x, boxes.number.y);
        shown.key(u8""); // Key.UpArrow
        editor.tick();
        editor.tick();
        shown.key(u8"");
        editor.tick();
        shown.enter();
        CHECK(owed().number == 12);
    }
}

TEST_CASE("a follow-up's value committed by clicking into its delay keeps the delay box",
          "[ui][trigger]") {
    // The last case of a row built again under the typing. Leaving the value box commits it; the
    // commit changed the row; and the row was built again at the next redraw — with the delay box
    // the operator had just moved into, so what they typed there went nowhere. The boxes are
    // `Entry`s now, told in place, and the row is left standing.
    Rig rig;
    RulesController editor(rig.runner, {});
    buildNoteOff(editor);
    const Shown shown(editor, 1500.0f);
    buildNoteOff(editor);
    const FollowBoxes boxes = findFollowBoxes(editor, shown);
    INFO("value at " << boxes.value.x << ", " << boxes.value.y << "; delay at " << boxes.delay.x
                     << ", " << boxes.delay.y);
    REQUIRE(boxes.value.found());
    REQUIRE(boxes.delay.found());
    const auto owed = [&editor] { return editor.rules().front().followUps.front(); };

    shown.click(boxes.value.x, boxes.value.y);
    shown.clearBox();
    shown.type("100");
    shown.click(boxes.delay.x, boxes.delay.y);
    editor.tick();
    editor.tick();
    shown.clearBox();
    shown.type("3");
    shown.enter();
    editor.tick();
    CHECK(owed().value.asInt() == 100);
    CHECK(owed().delayBeats == Approx(3.0));
}

TEST_CASE("a follow-up's value typed and then the row above removed stays with its own row",
          "[ui][trigger]") {
    // The same shape as the outputs' × in the main window, in the rule editor. The rows are
    // written in place, so × on a row above hands the element below it the next follow-up — and
    // the box typed into commits by its index when it lets go of the keyboard, a turn of the
    // event loop after the click. The × commits what was typed first; the box's own late commit
    // is then only an echo of it (`RulesController::echo_`), and is dropped rather than sent to
    // the next row.
    Rig rig;
    RulesController editor(rig.runner, {});
    // **The second and third hold the same value**, and that is the case that needs the echo.
    // Where the row that moves up holds something else, the box is told its new value before
    // its own late commit runs, and commits that. Where it holds the same, the box is told
    // nothing and still holds what was typed (measured: with distinct values this test passed
    // with the echo taken out).
    const auto build = [&] {
        buildNoteOff(editor);
        editor.addFollowUp();
        editor.addFollowUp();
        editor.setFollowValue(0, "10");
        editor.setFollowValue(1, "11");
        editor.setFollowValue(2, "11");
        editor.tick();
        Shown::settle();
    };
    build();
    const Shown shown(editor, 1500.0f);
    build();
    const auto value = [&editor](std::size_t i) {
        return editor.rules().front().followUps[i].value.asInt();
    };

    // The second row's value box and the first row's ×, found by what they do. The second row
    // is a release, with no number box, so its value sits further left than the first row's.
    // Steps a quarter of the box's width and height: every probe builds the rule again, and at
    // eight by four this sweep alone took over two minutes under ASan.
    const Spot box = sweep(
        440.0f, 900.0f, 16.0f, 560.0f, 1460.0f, 8.0f,
        [&](float x, float y) {
            shown.click(x, y);
            shown.clearBox();
            shown.type("9");
            shown.enter();
            editor.tick();
            return editor.rules().front().followUps.size() == 3 && value(1) == 9;
        },
        build);
    INFO("second row's value at " << box.x << ", " << box.y);
    REQUIRE(box.found());
    const Spot cross = sweep(
        800.0f, 1000.0f, 6.0f, box.y - 90.0f, box.y - 10.0f, 3.0f,
        [&](float x, float y) {
            shown.click(x, y);
            editor.tick();
            return editor.rules().front().followUps.size() == 2 && value(0) == 11;
        },
        build);
    INFO("first row's x at " << cross.x << ", " << cross.y);
    REQUIRE(cross.found());

    // Past the double-click time of the probe's own press on that ×, which the next press
    // would otherwise be taken as the second click of (`DeleteGuard`).
    std::this_thread::sleep_for(takt4::ui::DeleteGuard::interval() + std::chrono::milliseconds{50});
    shown.click(box.x, box.y);
    shown.clearBox();
    shown.type("77"); // no Enter
    const slint::LogicalPosition at({cross.x, cross.y});
    editor.window().window().dispatch_pointer_move_event(at);
    editor.window().window().dispatch_pointer_press_event(at, slint::PointerEventButton::Left);
    editor.window().window().dispatch_pointer_release_event(at, slint::PointerEventButton::Left);
    // What the event loop does next, in the order it does it: the box's late commit, then a
    // redraw.
    Shown::settle();
    editor.tick();
    Shown::settle();
    REQUIRE(editor.rules().front().followUps.size() == 2);
    CHECK(value(0) == 77); // the row it was typed on
    CHECK(value(1) == 11); // and not the one that moved up under the box

    // And the × took the keyboard, as a button does: it used to take nothing, so the box
    // stayed lit over the row that moved up, still holding the 77, and what was typed next went
    // into that row.
    shown.type("5");
    shown.enter();
    editor.tick();
    CHECK(value(0) == 77);
    CHECK(value(1) == 11);
}

TEST_CASE("a chip's box typed into still shows what the controller sets afterwards",
          "[ui][trigger]") {
    // Why the chip rows stopped being rebuilt for their text: the boxes are `Entry`s, which
    // take what the row says whenever they are not being typed in — where a box bound one way
    // went deaf at the first keystroke and showed that forever. Seen the way the operator would
    // meet it: a click in the box and Enter commit whatever it is showing.
    Rig rig;
    RulesController editor(rig.runner, {});
    const auto build = [&] {
        editor.setRules({});
        editor.add();
        editor.setAddress("/deck/{clip}");
        editor.pickSlotKind(0, static_cast<int>(GeneratorKind::Shuffle));
        editor.setSlotRange(0, "1 - 8");
        editor.tick();
        Shown::settle();
    };
    build();
    const Shown shown(editor);
    build();
    const auto range = [&editor] {
        const auto& chip = editor.rules().front().segments.front();
        return std::make_pair(chip.low, chip.high);
    };

    // Right of the slot's kind dropdown and its "list" tick, which a stray click would switch.
    const Spot box = sweep(
        590.0f, 820.0f, 30.0f, 440.0f, 760.0f, 4.0f,
        [&](float x, float y) {
            shown.click(x, y);
            shown.clearBox();
            shown.type("2 - 5");
            shown.enter();
            editor.tick();
            return range() == std::make_pair(2, 5);
        },
        [&] {
            if (range() != std::make_pair(1, 8) || editor.rules().front().address != "/deck/{clip}") {
                build();
            }
        });
    INFO("range box at " << box.x << ", " << box.y);
    REQUIRE(box.found());

    // Typed into, the way the operator does, and entered.
    shown.click(box.x, box.y);
    shown.clearBox();
    shown.type("2 - 6");
    shown.enter();
    editor.tick();
    REQUIRE(range() == std::make_pair(2, 6));
    // Then changed by the controller rather than by the box — as another rule's values, a kind
    // switched and back, or a preset would.
    editor.setSlotRange(0, "3 - 4");
    editor.tick();
    Shown::settle();
    // What the box shows, committed.
    shown.click(box.x, box.y);
    shown.enter();
    editor.tick();
    CHECK(range() == std::make_pair(3, 4));
}

TEST_CASE("+ ADD after typing into every leaves the new rule's count alone", "[ui][trigger]") {
    // The echo the other way: a number typed into "every" and not entered, then + ADD. The action
    // commits the 7 to the rule it was typed for, and the new rule is put in the box — whose late
    // commit, of the 7 still in it, went to the new rule.
    //
    // **The first rule starts at the count a new one gets.** Then the box's value comes back to
    // where it was by the end of the click, the box is told of no change, and it still holds the
    // 7 when it lets go — the case the echo is for. From any other count the box is told the new
    // rule's, and this passed with the echo taken out (measured).
    const std::uint32_t fresh = Rule::Config{}.every; // what + ADD gives a new rule
    Rig rig;
    RulesController editor(rig.runner, {});
    const auto build = [&] {
        editor.setRules({});
        editor.add();
        editor.pickTrigger(indexOf(Trigger::Bar));
        editor.setEvery(static_cast<int>(fresh));
        editor.tick();
        Shown::settle();
    };
    build();
    const Shown shown(editor);
    build();
    const Spot box = sweep(
        470.0f, 700.0f, 10.0f, 96.0f, 160.0f, 4.0f,
        [&](float x, float y) {
            shown.click(x, y);
            shown.clearBox();
            shown.type("7");
            shown.enter();
            return editor.rules().front().every == 7;
        },
        [&] {
            if (editor.rules().size() != 1 || editor.rules().front().every != fresh ||
                editor.rules().front().trigger != Trigger::Bar) {
                build();
            }
        });
    const Spot plus = sweep(
        220.0f, 270.0f, 6.0f, 14.0f, 54.0f, 4.0f,
        [&](float x, float y) {
            shown.click(x, y);
            return editor.rules().size() == 2;
        },
        [&] {
            if (editor.rules().size() != 1) {
                build();
            }
        });
    INFO("every at " << box.x << ", " << box.y << "; + at " << plus.x << ", " << plus.y);
    REQUIRE(box.found());
    REQUIRE(plus.found());
    build();
    REQUIRE(fresh != 7);

    shown.click(box.x, box.y);
    shown.clearBox();
    shown.type("7"); // no Enter
    const slint::LogicalPosition at({plus.x, plus.y});
    editor.window().window().dispatch_pointer_move_event(at);
    editor.window().window().dispatch_pointer_press_event(at, slint::PointerEventButton::Left);
    editor.window().window().dispatch_pointer_release_event(at, slint::PointerEventButton::Left);
    Shown::settle();
    editor.tick();
    Shown::settle();
    REQUIRE(editor.rules().size() == 2);
    CHECK(editor.rules()[0].every == 7);
    CHECK(editor.rules()[1].every == fresh);
}

TEST_CASE("TEST fires the address being typed, not the one before it", "[ui][trigger]") {
    // A box commits when it loses the keyboard, a turn of the event loop after the click that
    // took it — so TEST posted the rule as it was, and a new rule sent nothing at all. Every
    // action now commits what is being typed before it runs.
    Rig rig;
    RulesController editor(rig.runner, {});
    editor.setTargets(oneOfEach());
    const auto build = [&] {
        editor.setRules({});
        editor.add();
        editor.setAddress("/before");
        editor.tick();
        Shown::settle();
    };
    build();
    const Shown shown(editor);
    build();
    const Spot test = findTest(editor, shown);
    REQUIRE(test.found());

    // Below SEND AS and the preset, whose lists a probe would open and Enter pick from — and put
    // back if one did, since the address goes when the rule stops being OSC.
    const Spot address = sweep(
        300.0f, 900.0f, 100.0f, 444.0f, 640.0f, 4.0f,
        [&](float x, float y) {
            shown.click(x, y);
            shown.clearBox();
            shown.type("/probe");
            shown.enter();
            return editor.rules().front().address == "/probe";
        },
        [&] {
            if (editor.rules().front().address != "/before" ||
                editor.rules().front().sendKind != takt4::trigger::Message::Kind::Osc) {
                build();
            }
        });
    INFO("address at " << address.x << ", " << address.y);
    REQUIRE(address.found());
    build();

    shown.click(address.x, address.y);
    shown.clearBox();
    shown.type("/after");
    shown.click(test.x, test.y); // no Enter: the click is what finishes the edit
    editor.tick();
    const std::string fired = newestSent(editor);
    INFO("fired: " << fired);
    CHECK(fired.find("/after") != std::string::npos);
    CHECK(editor.rules().front().address == "/after");

    SECTION("and a republish from outside leaves what is being typed alone") {
        // The main window's outputs changing republishes the rule — and the address box is bound
        // both ways, so that wrote the stored address over the keystrokes.
        shown.click(address.x, address.y);
        shown.clearBox();
        shown.type("/typing");
        takt4::output::OutputTarget wall;
        wall.id = "o-000000aa";
        wall.name = "wall";
        wall.host = "127.0.0.1";
        wall.port = 7000;
        editor.setTargets({wall});
        editor.tick();
        shown.enter();
        CHECK(editor.rules().front().address == "/typing");
    }
}

TEST_CASE("+ ADD keeps what was typed into the rule it was typed for", "[ui][trigger]") {
    // + ADD, MUTE, a follow-up's ×, a click on another rule — each republished the rule, and the
    // BPM box, bound both ways, took the stored range back over the keystrokes. The box's late
    // commit then sent that stored range, and the edit was gone.
    Rig rig;
    RulesController editor(rig.runner, {});
    const auto build = [&] {
        editor.setRules({});
        editor.add();
        editor.setBpmRange("any");
        editor.window().set_only_if_folded(false); // a new rule's ONLY IF opens folded
        editor.tick();
        Shown::settle();
    };
    build();
    const Shown shown(editor);
    build();
    const auto bpm = [&editor] {
        const auto& conditions = editor.rules().front().conditions;
        return std::make_pair(conditions.minBpm, conditions.maxBpm);
    };
    const auto anyBpm = bpm();

    const Spot box = sweep(
        330.0f, 620.0f, 20.0f, 300.0f, 500.0f, 4.0f,
        [&](float x, float y) {
            shown.click(x, y);
            shown.clearBox();
            shown.type("90 - 95");
            shown.enter();
            return bpm() == std::make_pair(90.0, 95.0);
        },
        [&] {
            if (bpm() != anyBpm || editor.rules().size() != 1) {
                build();
            }
        });
    INFO("BPM box at " << box.x << ", " << box.y);
    REQUIRE(box.found());
    const Spot plus = sweep(
        220.0f, 270.0f, 6.0f, 14.0f, 54.0f, 4.0f,
        [&](float x, float y) {
            shown.click(x, y);
            return editor.rules().size() == 2;
        },
        [&] {
            if (editor.rules().size() != 1) {
                build();
            }
        });
    INFO("+ at " << plus.x << ", " << plus.y);
    REQUIRE(plus.found());

    shown.click(box.x, box.y);
    shown.clearBox();
    shown.type("100 - 110");
    shown.click(plus.x, plus.y);
    editor.tick();
    REQUIRE(editor.rules().size() == 2);
    CHECK(bpm() == std::make_pair(100.0, 110.0)); // the first rule: the one it was typed into
    const auto& added = editor.rules().back().conditions;
    CHECK(std::make_pair(added.minBpm, added.maxBpm) == anyBpm); // and not the new one
}

TEST_CASE("a palette's + is still there to click after a dozen colors at the window's narrowest",
          "[ui][trigger][dmx]") {
    // The swatches never wrapped, and at 900 px (then the least width; 960 since 2026-09-30) the
    // "+" left the pane after about eight colors — cut off by the pane, so no click could reach
    // it and the palette could not be added to. The swatches are placed on a grid of their own,
    // which adds nothing to a row's least width, so this asks the pointer rather than the layout.
    Rig rig;
    RulesController editor(rig.runner, {});
    using takt4::dmx::EffectKind;
    using takt4::trigger::Message;
    const auto build = [&editor] {
        editor.setRules({});
        editor.add();
        editor.window().set_send_folded(false);
        editor.pickSend(static_cast<int>(std::find(takt4::trigger::kMessageKinds.begin(),
                                                   takt4::trigger::kMessageKinds.end(),
                                                   Message::Kind::Dmx) -
                                         takt4::trigger::kMessageKinds.begin()));
        editor.pickEffect(static_cast<int>(
            std::find(takt4::dmx::kEffectKinds.begin(), takt4::dmx::kEffectKinds.end(),
                      EffectKind::Color) -
            takt4::dmx::kEffectKinds.begin()));
        for (int i = 0; i < 12; ++i) {
            editor.addPaletteColor();
        }
        editor.tick();
        editor.tick();
    };
    build();
    auto& window = editor.window();
    window.show();
    window.window().dispatch_scale_factor_change_event(1.0f);
    window.window().dispatch_resize_event(slint::LogicalSize({960.0f, 1400.0f}));
    window.window().dispatch_window_active_changed_event(true);
    const auto click = [&window](float x, float y) {
        const slint::LogicalPosition at({x, y});
        window.window().dispatch_pointer_move_event(at);
        window.window().dispatch_pointer_press_event(at, slint::PointerEventButton::Left);
        window.window().dispatch_pointer_release_event(at, slint::PointerEventButton::Left);
        slint::platform::update_timers_and_animations();
    };
    const std::size_t colors = editor.rules().front().dmx.color.values.size();
    REQUIRE(colors >= 12);
    // What a probe may have changed: the rule, and C's fold — its arrow is above the palette.
    const auto built = [&editor, colors] {
        const Rule::Config& rule = editor.rules().front();
        return editor.rules().size() == 1 && rule.sendKind == Message::Kind::Dmx &&
               rule.dmx.effect == EffectKind::Color &&
               rule.dmx.colorMode == takt4::trigger::ColorMode::Palette &&
               rule.dmx.color.values.size() == colors && rule.followUps.empty() &&
               !editor.window().get_send_folded();
    };

    // Found by what it does. Each probe is followed by a click in the page's corner, below the
    // event log — outside the test platform's 900 x 520 window, which every popup is placed
    // inside, so it is outside whatever popup the probe opened and closes it without choosing
    // anything in it — and by the rule built again if the probe changed it: a swatch's picker
    // has a "remove", and a palette one short is never one more.
    float plusX = -1.0f;
    float plusY = -1.0f;
    const float left = 10.0f + window.get_list_width() + 10.0f;
    for (float y = 300.0f; y < 1350.0f && plusX < 0.0f; y += 6.0f) {
        for (float x = left + 8.0f; x < 960.0f && plusX < 0.0f; x += 8.0f) {
            click(x, y);
            if (editor.rules().front().dmx.color.values.size() == colors + 1) {
                plusX = x;
                plusY = y;
            }
            click(955.0f, 1396.0f);
            if (!built()) {
                build();
            }
        }
    }
    INFO("+ at " << plusX << ", " << plusY);
    CHECK(plusX >= 0.0f);
}

TEST_CASE("nothing in the rule editor runs off its pane at the window's narrowest",
          "[ui][trigger]") {
    // Two rows that ran off the pane, and what rendering at 900px found beside them. At
    // the window's minimum width a THEN SEND row lost its unit, its summary and its ×, a
    // palette's "+" left the pane after eight colors, and a pulse's numbers, a list chip's
    // no-repeat and a ramp's "whole numbers" did the same. Each is laid out here at 960px wide
    // (the minimum since the Weltformat editor, 2026-09-30), with every section open and
    // tall enough that nothing scrolls, and the least width the editor's rows ask for is held
    // against the width the pane gives them. **Not by pixels**: the pane's scroll view holds
    // its content to its own width, so a row too wide for it is cut off at the edge and draws
    // nothing outside it — a first version of this read the divider beside the pane, and
    // passed with the {clip} chip's no-repeat cut in half.
    Rig rig;
    RulesController editor(rig.runner, {});
    auto& window = editor.window();
    using Kind = takt4::trigger::Message::Kind;
    using takt4::dmx::EffectKind;
    const auto sendAs = [&editor](Kind kind) {
        editor.pickSend(static_cast<int>(std::find(takt4::trigger::kMessageKinds.begin(),
                                                   takt4::trigger::kMessageKinds.end(), kind) -
                                         takt4::trigger::kMessageKinds.begin()));
    };
    const auto effect = [&editor](EffectKind kind) {
        editor.pickEffect(static_cast<int>(std::find(takt4::dmx::kEffectKinds.begin(),
                                                     takt4::dmx::kEffectKinds.end(), kind) -
                                           takt4::dmx::kEffectKinds.begin()));
    };
    const auto followKind = [&window](const std::string& label) {
        const auto kinds = window.get_follow_kinds();
        for (std::size_t i = 0; i < kinds->row_count(); ++i) {
            if (std::string(*kinds->row_data(i)) == label) {
                return static_cast<int>(i);
            }
        }
        FAIL("no follow-up kind \"" << label << "\"");
        return -1;
    };
    const auto fresh = [&editor] {
        editor.setRules({});
        editor.add();
    };

    struct Case {
        const char* what;
        std::function<void()> build;
    };
    const std::vector<Case> cases = {
        {"a MIDI note with a note and a CC to follow it",
         [&] {
             fresh();
             sendAs(Kind::MidiNote);
             editor.addFollowUp();
             editor.addFollowUp();
             editor.addFollowUp();
             editor.pickFollowKind(1, followKind("MIDI note"));
             editor.pickFollowKind(2, followKind("MIDI CC"));
         }},
        {"an OSC address whose chip draws from a list, with a release",
         [&] {
             fresh();
             sendAs(Kind::Osc);
             editor.setAddress("/composition/layers/{layer}/clips/{clip}/connect");
             editor.pickSlotKind(1, static_cast<int>(GeneratorKind::Shuffle));
             editor.setSlotPool(1, true);
             editor.setSlotValues(1, "3, 7, 1, 12");
             editor.setSlotNoRepeat(1, 2);
             editor.addFollowUp();
             // And slowed from a control surface, which says so beside ÷2 and ×2 — and keeps
             // saying it at this width rather than eliding to "…".
             editor.window().set_rule_rate(slint::SharedString("16× slower"));
         }},
        {"a Euclidean pattern, sped up",
         [&] {
             fresh();
             sendAs(Kind::Osc);
             editor.pickTrigger(static_cast<int>(
                 std::find(takt4::trigger::kTriggers.begin(), takt4::trigger::kTriggers.end(),
                           takt4::trigger::Trigger::Euclid) -
                 takt4::trigger::kTriggers.begin()));
             REQUIRE(editor.rules().front().trigger == takt4::trigger::Trigger::Euclid);
             for (int i = 0; i < 4; ++i) {
                 editor.nudgeRate(2.0);
             }
             editor.tick();
             REQUIRE_FALSE(std::string(window.get_rule_rate()).empty());
         }},
        {"an OSC value that ramps",
         [&] {
             fresh();
             sendAs(Kind::Osc);
             editor.setAddress("/composition/master");
             editor.setSendValue(true);
             editor.pickSlotKind(0, static_cast<int>(GeneratorKind::Ramp));
             REQUIRE(editor.rules().front().value.kind == GeneratorKind::Ramp);
         }},
        {"an OSC value drawn by weight",
         [&] {
             fresh();
             sendAs(Kind::Osc);
             editor.setAddress("/composition/master");
             editor.setSendValue(true);
             editor.pickSlotKind(0, static_cast<int>(GeneratorKind::Weighted));
         }},
        {"an OSC value that follows the tempo across a range",
         [&] {
             fresh();
             sendAs(Kind::Osc);
             editor.setAddress("/composition/master");
             editor.setSendValue(true);
             editor.pickSlotKind(0, static_cast<int>(GeneratorKind::Live));
             editor.pickSlotLive(
                 0, static_cast<int>(std::find(takt4::trigger::kLiveSources.begin(),
                                               takt4::trigger::kLiveSources.end(),
                                               takt4::trigger::LiveSource::BpmNormalised) -
                                     takt4::trigger::kLiveSources.begin()));
             REQUIRE(editor.rules().front().value.source ==
                     takt4::trigger::LiveSource::BpmNormalised);
         }},
        {"a fixed color",
         [&] {
             fresh();
             sendAs(Kind::Dmx);
             effect(EffectKind::Color);
         }},
        {"a pulse on a dimmer",
         [&] {
             fresh();
             sendAs(Kind::Dmx);
             effect(EffectKind::Pulse);
         }},
        {"a strobe",
         [&] {
             fresh();
             sendAs(Kind::Dmx);
             effect(EffectKind::Strobe);
         }},
        {"beats from a beat of the bar, slowed down as far as they go",
         [&] {
             fresh();
             editor.pickTrigger(static_cast<int>(std::find(takt4::trigger::kTriggers.begin(),
                                                           takt4::trigger::kTriggers.end(),
                                                           takt4::trigger::Trigger::Beat) -
                                                 takt4::trigger::kTriggers.begin()));
             editor.setEvery(2);
             window.invoke_beat_of_bar_changed(2);
             for (int i = 0; i < 5; ++i) {
                 editor.nudgeRate(2.0);
             }
             editor.tick();
             REQUIRE(std::string(window.get_rule_rate()) == "now every 64 beats");
             REQUIRE(window.get_beat_of_bar_shown());
         }},
        {"the first beat 1 after a lock or DOWNBEAT, the longest name a trigger has",
         [&] {
             fresh();
             editor.pickTrigger(static_cast<int>(std::find(takt4::trigger::kTriggers.begin(),
                                                           takt4::trigger::kTriggers.end(),
                                                           takt4::trigger::Trigger::LockDownbeat) -
                                                 takt4::trigger::kTriggers.begin()));
         }},
        {"a hue sweep",
         [&] {
             fresh();
             sendAs(Kind::Dmx);
             effect(EffectKind::HueSweep);
         }},
        {"a path",
         [&] {
             fresh();
             sendAs(Kind::Dmx);
             effect(EffectKind::Path);
         }},
        {"a path over four heads, each named at length, spread",
         [&] {
             fresh();
             editor.setPatch({manyHeads("f-quad", 4, true, "Bewegungskopf Unterseite ")});
             sendAs(Kind::Dmx);
             effect(EffectKind::Path);
             editor.setFixtureChosen("f-quad", true);
             editor.setSpread(40.0f);
             REQUIRE(editor.window().get_effect_takes_spread());
         }},
        {"a position over sixteen heads, two of them ticked",
         [&] {
             fresh();
             editor.setPatch({manyHeads("f-bar", 16)});
             sendAs(Kind::Dmx);
             effect(EffectKind::Position);
             editor.setFixtureChosen("f-bar", true);
             for (int k = 2; k < 16; ++k) {
                 editor.toggleHead(k, false);
             }
             REQUIRE(editor.rules().front().dmx.heads == 0b11);
         }},
        {"a palette of twelve colors",
         [&] {
             fresh();
             sendAs(Kind::Dmx);
             effect(EffectKind::Color);
             for (int i = 0; i < 12; ++i) {
                 editor.addPaletteColor();
             }
         }},
    };
    for (const Case& c : cases) {
        INFO(c.what);
        c.build();
        window.set_only_if_folded(false); // a new rule's opens folded, and it has rows too
        editor.tick();
        editor.tick();
        // Drawn, then drawn again once the list has given way: it is fitted to the window and to
        // the rows a loop after either changes.
        (void)takt4::tests::render(window, 960, 1900);
        slint::platform::update_timers_and_animations();
        (void)takt4::tests::render(window, 960, 1900);
        INFO("the rows ask for " << window.get_body_least_width() << "px and the pane has "
                                 << window.get_body_width() << "px");
        CHECK(window.get_body_width() > 400.0f); // laid out at 960, not at nothing
        // Measuring something: every rule has rows wider than the headings alone (245 px), which
        // is all a first build of this window passed up, so that this passed for every rule.
        CHECK(window.get_body_least_width() > 400.0f);
        CHECK(window.get_body_least_width() <= window.get_body_width() + 0.5f);
    }

    // And the list dragged as wide as it goes, at the window's opening width, with the widest row
    // measured: it stops where the editor's rows would start to run off, not at two-fifths of the
    // window, where they were 112 px short.
    const auto widest = std::find_if(cases.begin(), cases.end(), [](const Case& c) {
        return std::string(c.what) == "a Euclidean pattern, sped up";
    });
    REQUIRE(widest != cases.end());
    widest->build();
    window.set_only_if_folded(false);
    editor.tick();
    editor.tick();
    (void)takt4::tests::render(window, 1000, 1900);
    slint::platform::update_timers_and_animations();
    (void)takt4::tests::render(window, 1000, 1900);
    const float least = window.get_body_least_width();
    const float before = window.get_body_width();
    REQUIRE(before >= least);
    // The gap between the list and the editor, from the page's 10 px margin past the list.
    const float gap = 10.0f + window.get_list_width() + 5.0f;
    const auto at = [](float x) { return slint::LogicalPosition({x, 400.0f}); };
    window.window().dispatch_pointer_move_event(at(gap));
    window.window().dispatch_pointer_press_event(at(gap), slint::PointerEventButton::Left);
    for (float x = gap; x <= gap + 300.0f; x += 10.0f) {
        window.window().dispatch_pointer_move_event(at(x));
        slint::platform::update_timers_and_animations();
    }
    window.window().dispatch_pointer_release_event(at(gap + 300.0f), slint::PointerEventButton::Left);
    slint::platform::update_timers_and_animations();
    (void)takt4::tests::render(window, 1000, 1900);
    INFO("the rows ask for " << least << "px; the pane had " << before << "px and has "
                             << window.get_body_width() << "px");
    CHECK(window.get_body_width() < before); // the drag widened the list
    CHECK(window.get_body_least_width() <= window.get_body_width() + 0.5f);

    // At the narrowest, the list gives way to what the widest row leaves it — measured, not written
    // down: it was 248 beside 692 px of rows, and is 281 beside the 659 they have asked for since
    // A's count boxes and its rate reading narrowed (2026-10-06). Left 12 px wider than that, a drag
    // left moves it from where it is drawn: from where it was left, the first 12 px would move
    // nothing. The last drag is one quick move of 10 px — in 2 px moves a drag counted from where
    // it was left lands within a pixel of the right place by another road (measured: it passed
    // with that broken).
    const float fits = 960.0f - 20.0f - least;
    INFO("the list fits in " << fits << "px at the window's narrowest");
    REQUIRE(fits > 212.0f);
    REQUIRE(fits < 0.4f * 960.0f);
    const auto drag = [&window](float from, float to, float by = 2.0f) {
        const auto point = [](float x) { return slint::LogicalPosition({x, 400.0f}); };
        window.window().dispatch_pointer_move_event(point(from));
        window.window().dispatch_pointer_press_event(point(from), slint::PointerEventButton::Left);
        const float step = to < from ? -by : by;
        for (float x = from + step; (step < 0.0f) ? x >= to : x <= to; x += step) {
            window.window().dispatch_pointer_move_event(point(x));
            slint::platform::update_timers_and_animations();
        }
        window.window().dispatch_pointer_release_event(point(to), slint::PointerEventButton::Left);
        slint::platform::update_timers_and_animations();
    };
    drag(10.0f + window.get_list_width() + 5.0f, 10.0f); // back to its narrowest, 200
    const float left = std::round(fits) + 12.0f;
    drag(10.0f + window.get_list_width() + 5.0f, 10.0f + left + 5.0f);
    REQUIRE(window.get_list_width() == Approx(left).margin(1.0f)); // left there
    (void)takt4::tests::render(window, 960, 1900);
    slint::platform::update_timers_and_animations();
    (void)takt4::tests::render(window, 960, 1900);
    REQUIRE(window.get_list_width() == Approx(fits).margin(1.0f)); // given way
    const float drawn = 10.0f + window.get_list_width() + 5.0f;
    drag(drawn, drawn - 10.0f, 10.0f);
    CHECK(window.get_list_width() == Approx(fits - 10.0f).margin(1.0f));
}

TEST_CASE("a click on a rule's dot mutes that rule and leaves the one being edited alone",
          "[ui][trigger]") {
    // The dot beside each rule in the list is its mute switch — filled while it sends, a ring
    // while it is muted — and not a way of choosing the row. The same live mute as MUTE, straight
    // to the output thread.
    Rig rig;
    RulesController editor(rig.runner, {});
    // Two rules with addresses, so neither row carries a line saying it will not fire; both
    // sending, said outright each time they are built.
    const auto build = [&] {
        editor.setRules({});
        editor.add();
        editor.setAddress("/one");
        editor.add();
        editor.setAddress("/two");
        editor.setMutedAt(0, false);
        editor.setMutedAt(1, false);
        editor.pick(0);
        editor.tick();
        Shown::settle();
    };
    build();
    const Shown shown(editor);
    build();
    const auto muted = [&editor](std::size_t row) {
        return editor.window().get_rules()->row_data(row)->muted;
    };
    const auto liveMuted = [&rig, &editor](std::size_t row) {
        for (const auto& live : rig.runner.liveRules()) {
            if (live.id == editor.rules()[row].id) {
                return live.muted;
            }
        }
        return false;
    };

    // Each row's dot, found by what a click on it does. A click on the row beside a dot picks
    // that row instead, which is put back.
    const auto findDot = [&](std::size_t row, float y0, float y1) {
        return sweep(
            12.0f, 80.0f, 4.0f, y0, y1, 4.0f,
            [&](float x, float y) {
                shown.click(x, y);
                return muted(row);
            },
            [&] {
                if (muted(0) || muted(1) || editor.selected() != 0 ||
                    editor.rules().size() != 2) {
                    build();
                }
            });
    };
    const Spot first = findDot(0, 76.0f, 130.0f);
    const Spot second = findDot(1, first.y + 30.0f, first.y + 90.0f);
    INFO("dots at " << first.x << ", " << first.y << " and " << second.x << ", " << second.y);
    REQUIRE(first.found());
    REQUIRE(second.found());
    // Into each dot's middle: the sweep found its top left corner.
    const float x = second.x + 6.0f;
    const float y = second.y + 6.0f;

    shown.click(x, y);
    editor.tick();
    CHECK(muted(1));
    CHECK(liveMuted(1)); // the rule on the output thread, which is what stops sending
    CHECK_FALSE(muted(0));
    CHECK_FALSE(liveMuted(0));
    // And the rule being edited is still the one being edited, alone in the selection; MUTE
    // speaks for it, and it is not muted.
    CHECK(editor.selected() == 0);
    CHECK(editor.chosen() == std::vector<int>{0});
    CHECK_FALSE(editor.window().get_rule_muted());

    // Again, and it sends.
    shown.click(x, y);
    editor.tick();
    CHECK_FALSE(muted(1));
    CHECK_FALSE(liveMuted(1));

    // The first row's dot is the rule being edited's: MUTE says so as well.
    shown.click(first.x + 6.0f, first.y + 6.0f);
    editor.tick();
    CHECK(muted(0));
    CHECK(liveMuted(0));
    CHECK(editor.window().get_rule_muted());
    CHECK(editor.selected() == 0);
}

TEST_CASE("B's tick switches ONLY IF on and off, folded or open", "[ui][trigger]") {
    // B has a switch in its heading. A new rule has it off and folded, and fires every time A
    // comes round; ticked, the conditions below it apply.
    Rig rig;
    RulesController editor(rig.runner, {});
    const auto build = [&] {
        editor.setRules({});
        editor.add();
        editor.tick();
        Shown::settle();
    };
    build();
    const Shown shown(editor);
    build();
    auto& window = editor.window();
    const auto on = [&editor] { return editor.rules().front().conditionsOn; };
    CHECK_FALSE(on());
    CHECK(window.get_only_if_folded());
    CHECK_FALSE(window.get_conditions_on());
    CHECK(std::string(window.get_only_if_summary()) == "off — fires every time A comes round");

    // Beside B's letter, under A — under its "then wait" row since 2026-10-06.
    const Spot tick = sweep(
        290.0f, 380.0f, 4.0f, 240.0f, 340.0f, 4.0f,
        [&](float x, float y) {
            shown.click(x, y);
            return on();
        },
        [&] {
            if (on() || !window.get_only_if_folded() || editor.rules().size() != 1) {
                build();
            }
        });
    INFO("tick at " << tick.x << ", " << tick.y);
    REQUIRE(tick.found());
    // Its middle: the sweep found its top left corner, and opened, B's heading sits 4 px lower.
    const float tx = tick.x + 8.0f;
    const float ty = tick.y + 8.0f;

    shown.click(tx, ty);
    CHECK(on());
    CHECK(window.get_conditions_on());
    // **Ticked, it opens**: what was just switched on is what is set next.
    CHECK_FALSE(window.get_only_if_folded());
    CHECK(std::string(window.get_only_if_summary()) ==
          "on — nothing set yet, so it fires every time A comes round");
    shown.click(tx, ty);
    CHECK_FALSE(on());
    CHECK_FALSE(window.get_conditions_on());
    CHECK_FALSE(window.get_only_if_folded()); // and unticked, it is left as it is

    // Open, the tick is where it was.
    window.set_only_if_folded(false);
    Shown::settle();
    shown.click(tx, ty);
    CHECK(on());

    // What it switches: a condition that excludes a beat holds the rule only while it is on.
    editor.setMinConfidence(0.9);
    editor.setConditionsOn(false);
    CHECK_FALSE(editor.rules().front().conditionsOn);
    CHECK(editor.rules().front().conditions.minConfidence == Approx(0.9)); // kept, for later
    CHECK(std::string(window.get_only_if_summary()) == "off — fires every time A comes round");
}

TEST_CASE("the readings beside B's sliders are typed into", "[ui][trigger]") {
    // The two sliders each have a reading at the end — "0.7", "90%" — which a click opens as a
    // box. The confidence is typed as the meter reads it, 0 to 1, or as a percentage; the
    // probability as the percentage it reads.
    Rig rig;
    RulesController editor(rig.runner, {});
    const auto build = [&] {
        editor.setRules({});
        editor.add();
        editor.setConditionsOn(true);
        editor.window().set_only_if_folded(false);
        editor.window().set_send_folded(false);
        editor.tick();
        Shown::settle();
    };
    build();
    const Shown shown(editor);
    build();
    const auto conditions = [&editor] { return editor.rules().front().conditions; };

    // At the right end of B's first two rows, clear of the scroll bar. The rule has no address,
    // so the line under the name says it will not fire, and everything is a line lower. The fold
    // arrows are in the same column, and a probe that folds a section is put back.
    const Spot confidence = sweep(
        880.0f, 984.0f, 8.0f, 250.0f, 350.0f, 4.0f,
        [&](float x, float y) {
            shown.click(x, y);
            shown.clearBox();
            shown.type("0.4");
            shown.enter();
            return conditions().minConfidence == Approx(0.4);
        },
        [&] {
            if (conditions().minConfidence != 0.0 || conditions().probability != 1.0 ||
                editor.window().get_only_if_folded() || editor.window().get_send_folded()) {
                build();
            }
        });
    INFO("confidence reading at " << confidence.x << ", " << confidence.y);
    REQUIRE(confidence.found());
    const Spot probability = sweep(
        880.0f, 984.0f, 8.0f, confidence.y + 20.0f, confidence.y + 70.0f, 4.0f,
        [&](float x, float y) {
            shown.click(x, y);
            shown.clearBox();
            shown.type("25");
            shown.enter();
            return conditions().probability == Approx(0.25);
        },
        [&] {
            if (conditions().minConfidence != 0.0 || conditions().probability != 1.0 ||
                editor.window().get_only_if_folded() || editor.window().get_send_folded()) {
                build();
            }
        });
    INFO("probability reading at " << probability.x << ", " << probability.y);
    REQUIRE(probability.found());

    const auto typeInto = [&](const Spot& at, const std::string& text) {
        shown.click(at.x, at.y);
        shown.clearBox();
        shown.type(text);
        shown.enter();
    };
    typeInto(confidence, "70%");
    CHECK(conditions().minConfidence == Approx(0.7));
    typeInto(confidence, "85");
    CHECK(conditions().minConfidence == Approx(0.85)); // eighty-five means a percentage
    typeInto(confidence, "0.3");
    CHECK(conditions().minConfidence == Approx(0.3));
    // And the slider follows: the reading is what the rule holds.
    CHECK(editor.window().get_min_confidence() == Approx(0.3f));

    typeInto(probability, "90%");
    CHECK(conditions().probability == Approx(0.9));
    typeInto(probability, "250");
    CHECK(conditions().probability == Approx(1.0)); // clamped to always
    CHECK(editor.window().get_probability() == Approx(1.0f));

    // Refused, said, and the rule left as it was. Last: the message is a line of its own under
    // the name, and everything below it moves down while it is there.
    typeInto(confidence, "lots");
    CHECK(conditions().minConfidence == Approx(0.3));
    CHECK(editor.window().get_status_is_error());
}

TEST_CASE("the cooldown box takes a number only where the trigger reads one", "[ui][trigger]") {
    // "at most once every N ms" belongs to A, and only a trigger that comes in bursts reads it
    // (`trigger::takesCooldown`). On a bar it is drawn dashed and empty and cannot be typed into;
    // the number a rule already has is kept for when it comes back.
    Rig rig;
    RulesController editor(rig.runner, {});
    const auto build = [&] {
        editor.setRules({});
        editor.add();
        editor.pickTrigger(indexOf(Trigger::Onset));
        editor.setCooldown("0");
        editor.tick();
        Shown::settle();
    };
    build();
    const Shown shown(editor);
    build();
    auto& window = editor.window();
    const auto cooldown = [&editor] { return editor.rules().front().cooldownSeconds; };
    CHECK(window.get_trigger_takes_cooldown());

    // Below the trigger's dropdown, which a stray click would open and Enter pick from.
    const Spot box = sweep(
        420.0f, 540.0f, 20.0f, 222.0f, 268.0f, 2.0f,
        [&](float x, float y) {
            shown.click(x, y);
            shown.clearBox();
            shown.type("250");
            shown.enter();
            return cooldown() == Approx(0.25);
        },
        [&] {
            if (cooldown() != 0.0 || editor.rules().front().trigger != Trigger::Onset) {
                build();
            }
        });
    INFO("cooldown box at " << box.x << ", " << box.y);
    REQUIRE(box.found());
    shown.click(box.x, box.y);
    shown.clearBox();
    shown.type("250");
    shown.enter();
    REQUIRE(cooldown() == Approx(0.25));
    CHECK(std::string(window.get_when_summary()) == "onset · at most once every 250 ms");

    // The operator's way there: away from the box, then another trigger.
    shown.click(600.0f, 98.0f);
    editor.pickTrigger(indexOf(Trigger::Bar));
    editor.tick();
    Shown::settle();
    CHECK_FALSE(window.get_trigger_takes_cooldown());
    shown.click(box.x, box.y);
    shown.clearBox();
    shown.type("900");
    shown.enter();
    CHECK(cooldown() == Approx(0.25)); // nothing reached it
    CHECK(std::string(window.get_when_summary()).find("ms") == std::string::npos);

    editor.pickTrigger(indexOf(Trigger::Onset));
    editor.tick();
    CHECK(window.get_trigger_takes_cooldown());
    CHECK(std::string(window.get_cooldown_ms()) == "250");
}

TEST_CASE("a fold arrow folds its section and keeps what was being typed in it", "[ui][trigger]") {
    // A to D and the event log each fold to their heading, and folded a section says what it
    // holds. The arrow is a click like any other: what was being typed commits first, and a
    // folded section's body is clipped rather than removed, so the box's own late commit has
    // somewhere to land.
    const std::uint32_t fresh = 4;
    Rig rig;
    RulesController editor(rig.runner, {});
    auto& window = editor.window();
    const auto build = [&] {
        editor.setRules({});
        editor.add();
        editor.pickTrigger(indexOf(Trigger::Bar));
        editor.setEvery(static_cast<int>(fresh));
        window.set_when_folded(false);
        window.set_log_open(false);
        editor.tick();
        Shown::settle();
    };
    build();
    const Shown shown(editor);
    build();
    const Spot box = sweep(
        470.0f, 700.0f, 10.0f, 96.0f, 160.0f, 4.0f,
        [&](float x, float y) {
            shown.click(x, y);
            shown.clearBox();
            shown.type("7");
            shown.enter();
            return editor.rules().front().every == 7;
        },
        [&] {
            if (editor.rules().size() != 1 || editor.rules().front().every != fresh ||
                editor.rules().front().trigger != Trigger::Bar) {
                build();
            }
        });
    // A's arrow, at the right of its heading and clear of the scroll bar.
    const Spot arrow = sweep(
        920.0f, 984.0f, 4.0f, 78.0f, 118.0f, 4.0f,
        [&](float x, float y) {
            shown.click(x, y);
            return window.get_when_folded();
        },
        [&] {
            if (window.get_when_folded() || editor.rules().size() != 1) {
                build();
            }
        });
    INFO("every at " << box.x << ", " << box.y << "; A's arrow at " << arrow.x << ", " << arrow.y);
    REQUIRE(box.found());
    REQUIRE(arrow.found());
    build();

    shown.click(box.x, box.y);
    shown.clearBox();
    shown.type("9"); // no Enter
    shown.click(arrow.x, arrow.y);
    editor.tick();
    CHECK(window.get_when_folded());
    CHECK(editor.rules().front().every == 9);
    CHECK(std::string(window.get_when_summary()) == "every 9 bars, counting from the first");
    // And the summary follows the rule while it is folded.
    editor.setEvery(2);
    CHECK(std::string(window.get_when_summary()) == "every 2 bars, counting from the first");
    shown.click(arrow.x, arrow.y);
    CHECK_FALSE(window.get_when_folded());

    SECTION("the log's arrow opens it, and the window says so to be saved") {
        const Spot logArrow = sweep(
            920.0f, 984.0f, 4.0f, 820.0f, 868.0f, 4.0f,
            [&](float x, float y) {
                shown.click(x, y);
                return window.get_log_open();
            },
            [&] {
                if (window.get_log_open()) {
                    window.set_log_open(false);
                    Shown::settle();
                }
            });
        INFO("the log's arrow at " << logArrow.x << ", " << logArrow.y);
        REQUIRE(logArrow.found());
        shown.click(logArrow.x, logArrow.y);
        CHECK(window.get_log_open());
        takt4::settings::MachineSettings machine;
        editor.layoutInto(machine);
        CHECK(machine.ruleLogOpen);
        CHECK_FALSE(machine.ruleSectionsFolded[0]);
        CHECK(machine.ruleSectionsFolded[1]); // B, folded on a new rule
    }
}

TEST_CASE("A's beat of the bar is typed into, and its wait is ticked and typed into",
          "[ui][trigger]") {
    // Which beat of the bar a rule fires on — one on the first beat, another on the second — and
    // an optional wait in A, unticked by default, in ms, beats or bars. Driven as a person
    // would: the box after "on beat", the "then wait" tick under it, and the box after that.
    Rig rig;
    RulesController editor(rig.runner, {});
    auto& window = editor.window();
    const auto build = [&] {
        editor.setRules({});
        editor.add();
        editor.pickTrigger(indexOf(Trigger::Bar));
        window.set_when_folded(false);
        window.set_log_open(false);
        editor.tick();
        Shown::settle();
    };
    build();
    const Shown shown(editor);
    build();
    const auto rule = [&editor] { return editor.rules().front(); };
    const auto untouched = [&] {
        return editor.rules().size() == 1 && rule().trigger == Trigger::Bar && rule().every == 1 &&
               rule().onBeat == 1 && !rule().delayOn &&
               rule().delayBeats == Approx(Rule::Config{}.delayBeats);
    };
    // A new rule: on the bar's first beat, and no wait — nothing optional is on.
    REQUIRE(untouched());
    CHECK(window.get_beat_of_bar_shown());
    CHECK(std::string(window.get_beat_of_bar_word()) == "on beat");
    CHECK_FALSE(window.get_delay_on());

    // The box after "on beat", right of "every" on A's first row.
    const Spot beat = sweep(
        600.0f, 780.0f, 10.0f, 110.0f, 160.0f, 4.0f,
        [&](float x, float y) {
            shown.click(x, y);
            shown.clearBox();
            shown.type("3");
            shown.enter();
            return rule().onBeat == 3;
        },
        [&] {
            if (!untouched()) {
                build();
            }
        });
    // The tick that says "then wait", on the row under it.
    const Spot tick = sweep(
        284.0f, 330.0f, 4.0f, 160.0f, 200.0f, 4.0f,
        [&](float x, float y) {
            shown.click(x, y);
            return rule().delayOn;
        },
        [&] {
            if (!untouched()) {
                build();
            }
        });
    // And the box after it.
    const Spot amount = sweep(
        380.0f, 500.0f, 10.0f, 160.0f, 200.0f, 4.0f,
        [&](float x, float y) {
            shown.click(x, y);
            shown.clearBox();
            shown.type("0.25");
            shown.enter();
            return rule().delayBeats == Approx(0.25);
        },
        [&] {
            if (!untouched()) {
                build();
            }
        });
    INFO("on beat at " << beat.x << ", " << beat.y << "; then wait at " << tick.x << ", "
                       << tick.y << "; its box at " << amount.x << ", " << amount.y);
    REQUIRE(beat.found());
    REQUIRE(tick.found());
    REQUIRE(amount.found());

    // The whole gesture, on a fresh rule: beat 2, ticked, a quarter of a beat.
    build();
    shown.click(beat.x + 6.0f, beat.y + 6.0f);
    shown.clearBox();
    shown.type("2");
    shown.enter();
    shown.click(tick.x + 6.0f, tick.y + 6.0f);
    shown.click(amount.x + 6.0f, amount.y + 6.0f);
    shown.clearBox();
    shown.type("0.25");
    shown.enter();
    editor.tick();
    CHECK(rule().onBeat == 2);
    CHECK(rule().delayOn);
    CHECK(rule().delayBeats == Approx(0.25));
    CHECK(window.get_beat_of_bar() == 2);
    CHECK(window.get_delay_on());
    CHECK(std::string(window.get_delay_amount()) == "0.25");
    CHECK(std::string(window.get_when_summary()) == "every bar, on beat 2 · sent 0.25 beats later");
    // And on the output thread, which is what fires.
    REQUIRE(rig.runner.triggers().ruleCount() == 1);
    CHECK(rig.runner.triggers().rule(0).config().onBeat == 2);
    CHECK(rig.runner.triggers().rule(0).config().delayOn);

    SECTION("milliseconds go into their own number, and the beats' are kept") {
        editor.pickDelayUnit(0);
        CHECK(std::string(window.get_delay_amount()) == "100"); // the untouched default
        shown.click(amount.x + 6.0f, amount.y + 6.0f);
        shown.clearBox();
        shown.type("120");
        shown.enter();
        CHECK(rule().delayUnit == takt4::trigger::DelayUnit::Milliseconds);
        CHECK(rule().delaySeconds == Approx(0.12));
        CHECK(rule().delayBeats == Approx(0.25));
    }
    SECTION("unticked, the wait is off and its amount kept") {
        shown.click(tick.x + 6.0f, tick.y + 6.0f);
        CHECK_FALSE(rule().delayOn);
        CHECK(rule().delayBeats == Approx(0.25));
        CHECK(std::string(window.get_when_summary()) == "every bar, on beat 2");
    }
}

TEST_CASE("the beat of the bar is offered only where it changes something", "[ui][trigger]") {
    // "Never offer a choice that cannot do anything": every single beat is every beat, whichever
    // beat it is laid from; every two is a choice of which two. A bar names its beat; nothing
    // else counts beats at all.
    Rig rig;
    RulesController editor(rig.runner, {});
    auto& window = editor.window();
    editor.setRules({});
    editor.add();
    editor.pickTrigger(indexOf(Trigger::Beat));
    editor.setEvery(1);
    CHECK_FALSE(window.get_beat_of_bar_shown());
    editor.setEvery(2);
    CHECK(window.get_beat_of_bar_shown());
    CHECK(std::string(window.get_beat_of_bar_word()) == "from beat");
    CHECK(std::string(window.get_beat_of_bar_after()) == "of the bar");
    editor.pickTrigger(indexOf(Trigger::Onset));
    CHECK_FALSE(window.get_beat_of_bar_shown());
    editor.pickTrigger(indexOf(Trigger::Bar));
    CHECK(window.get_beat_of_bar_shown());
    CHECK(std::string(window.get_beat_of_bar_word()) == "on beat");
    // A beat a bar of four has not got says so.
    editor.setOnBeat(5);
    CHECK(std::string(window.get_beat_of_bar_note()) == "only in bars of 5 beats or more");
    editor.setOnBeat(4);
    CHECK(std::string(window.get_beat_of_bar_note()).empty());
}

TEST_CASE("the rule editor's folds are the window's, and come back as they were left",
          "[ui][trigger]") {
    // Folds are the window's and remembered across launches, like the main window's.
    // `applyLayout` and `layoutInto` are the two ends; WindowController calls them with the
    // machine's settings (see the window test for the launch).
    Rig rig;
    RulesController editor(rig.runner, {});
    takt4::settings::MachineSettings machine;
    machine.ruleSectionsFolded = {true, false, true, true};
    machine.ruleLogOpen = true;
    machine.ruleLogHeight = 144.0;
    editor.applyLayout(machine);
    auto& window = editor.window();
    CHECK(window.get_when_folded());
    CHECK_FALSE(window.get_only_if_folded());
    CHECK(window.get_send_folded());
    CHECK(window.get_then_folded());
    CHECK(window.get_log_open());
    CHECK(window.get_log_lines_height() == Approx(144.0f));

    // Each arrow flips its own.
    editor.toggleFold(2);
    editor.toggleFold(4);
    takt4::settings::MachineSettings out;
    editor.layoutInto(out);
    CHECK(out.ruleSectionsFolded == std::array<bool, 4>{true, false, false, true});
    CHECK_FALSE(out.ruleLogOpen);
    CHECK(out.ruleLogHeight == Approx(144.0)); // the height kept for when it opens again

    // A new rule's B starts folded — whatever B was left as, since a new rule has nothing in it.
    editor.add();
    CHECK(window.get_only_if_folded());
    CHECK_FALSE(editor.rules().back().conditionsOn);
}

TEST_CASE("the preset menu adds the rig picked, and Escape closes it without adding or panicking",
          "[ui][trigger]") {
    // The foot of the list: "select a preset", a menu whose words never change, whose list adds
    // the rig picked. A popup opens where there is room, so its list is hunted.
    Rig rig;
    RulesController editor(rig.runner, {});
    auto& window = editor.window();
    // Escape only while the list is open: anywhere else in this window it is PANIC.
    const auto closeList = [&window] {
        if (window.get_presets_open()) {
            window.window().dispatch_key_press_event(slint::SharedString("\x1b"));
            window.window().dispatch_key_release_event(slint::SharedString("\x1b"));
            Shown::settle();
        }
    };
    const auto build = [&] {
        closeList();
        editor.setRules({});
        editor.tick();
        Shown::settle();
    };
    build();
    const Shown shown(editor);
    build();

    // The menu, at the foot of the list, found by a click that opens its list.
    const Spot menu = sweep(
        40.0f, 240.0f, 40.0f, 690.0f, 760.0f, 4.0f,
        [&](float x, float y) {
            shown.click(x, y);
            return window.get_presets_open();
        },
        [&] {
            if (window.get_presets_open() || !editor.rules().empty()) {
                build();
            }
        });
    INFO("menu at " << menu.x << ", " << menu.y);
    REQUIRE(menu.found());
    REQUIRE_FALSE(window.get_presets_open());

    // Escape closes the list: nothing added, and not PANIC.
    shown.click(menu.x, menu.y);
    REQUIRE(window.get_presets_open());
    shown.escape();
    CHECK_FALSE(window.get_presets_open());
    CHECK(editor.rules().empty());
    CHECK_FALSE(rig.runner.panicked());

    // Its first entry: hunted from the top of the window down, the list opened before each probe.
    float entryY = -1.0f;
    for (float y = 20.0f; y < 860.0f && entryY < 0.0f; y += 6.0f) {
        if (y > menu.y - 20.0f && y < menu.y + 20.0f) {
            continue; // the menu itself
        }
        shown.click(menu.x, menu.y);
        shown.click(menu.x, y);
        if (!editor.rules().empty()) {
            entryY = y;
        }
        build();
    }
    INFO("first entry at " << entryY);
    REQUIRE(entryY >= 0.0f);

    shown.click(menu.x, menu.y);
    shown.click(menu.x, entryY);
    editor.tick();
    CHECK_FALSE(window.get_presets_open());
    // The first entry is `addRig(1)`, three Resolume layers.
    Rig otherRig;
    RulesController other(otherRig.runner, {});
    other.addRig(1);
    CHECK(editor.rules().size() == other.rules().size());
    CHECK(editor.rules().front().address == other.rules().front().address);
}

TEST_CASE("RELEASE appears between the preset menu and PANIC, and the menu moves up for it",
          "[ui][trigger]") {
    // RELEASE pops up above PANIC and below the "select a preset" menu, which moves up when
    // PANIC is hit. PANIC itself never moves, so the second click of a double-click still lands
    // on it. Real clicks: where the menu was before PANIC, a click releases; the menu is found
    // again higher up.
    Rig rig;
    RulesController editor(rig.runner, {});
    editor.add();
    auto& window = editor.window();
    const Shown shown(editor);
    const auto closeList = [&] {
        if (window.get_presets_open()) {
            shown.escape();
        }
    };
    constexpr float kX = 60.0f;
    const float bottom = takt4::ui::kRulesWindowHeight;

    // PANIC: climbing from the window's bottom edge until a click engages it.
    float panicY = -1.0f;
    for (float y = bottom - 14.0f; y > bottom - 140.0f && panicY < 0.0f; y -= 4.0f) {
        shown.click(kX, y);
        if (rig.runner.panicked()) {
            panicY = y;
        }
        closeList();
    }
    INFO("PANIC at " << panicY);
    REQUIRE(panicY > 0.0f);
    editor.releasePanic();
    editor.tick();
    Shown::settle();

    // The menu with PANIC let go of: the first click above PANIC that opens its list.
    float menuBefore = -1.0f;
    for (float y = panicY - 4.0f; y > panicY - 160.0f && menuBefore < 0.0f; y -= 4.0f) {
        shown.click(kX, y);
        if (window.get_presets_open()) {
            menuBefore = y;
        }
        closeList();
        if (rig.runner.panicked()) {
            // Still inside PANIC, which is 46 px tall: let go and keep climbing.
            editor.releasePanic();
            editor.tick();
            Shown::settle();
        }
    }
    INFO("menu before PANIC at " << menuBefore);
    REQUIRE(menuBefore > 0.0f);
    REQUIRE(editor.rules().size() == 1); // no probe picked a preset

    // PANIC, by a click where it was found: it has not moved.
    shown.click(kX, panicY);
    editor.tick();
    Shown::settle();
    REQUIRE(rig.runner.panicked());
    REQUIRE(window.get_panicked());

    // Where the menu was is RELEASE now — not the menu, whose list would open.
    shown.click(kX, menuBefore);
    editor.tick();
    Shown::settle();
    CHECK_FALSE(window.get_presets_open());
    CHECK_FALSE(rig.runner.panicked());
    closeList();

    // And the menu moved up by RELEASE's height and the gap, found again with PANIC held.
    shown.click(kX, panicY);
    editor.tick();
    Shown::settle();
    REQUIRE(rig.runner.panicked());
    float menuAfter = -1.0f;
    for (float y = menuBefore - 4.0f; y > menuBefore - 160.0f && menuAfter < 0.0f; y -= 4.0f) {
        shown.click(kX, y);
        if (window.get_presets_open()) {
            menuAfter = y;
        }
        closeList();
        if (!rig.runner.panicked()) {
            // A probe landed on RELEASE: engage again and keep climbing.
            shown.click(kX, panicY);
            editor.tick();
            Shown::settle();
        }
    }
    INFO("menu with PANIC held at " << menuAfter);
    REQUIRE(menuAfter > 0.0f);
    CHECK(menuAfter < menuBefore - 30.0f);
    CHECK(rig.runner.panicked());
    CHECK(editor.rules().size() == 1);
}

TEST_CASE("D's + add adds a follow-up, and the log's clear empties the log", "[ui][trigger]") {
    // Two buttons in headings that no other test presses: "+ add" beside D's fold arrow, "clear"
    // beside the log's.
    Rig rig;
    RulesController editor(rig.runner, {});
    auto& window = editor.window();
    const auto build = [&] {
        editor.setRules({});
        editor.add();
        editor.setAddress("/probe");
        window.set_then_folded(false);
        window.set_log_open(false);
        editor.test();
        editor.tick();
        Shown::settle();
    };
    build();
    const Shown shown(editor);
    build();
    REQUIRE(window.get_log()->row_count() > 0);

    // Left of the fold arrows' column, from C's rows down to the log.
    const Spot add = sweep(
        860.0f, 940.0f, 10.0f, 520.0f, 810.0f, 4.0f,
        [&](float x, float y) {
            shown.click(x, y);
            return editor.rules().front().followUps.size() == 1;
        },
        [&] {
            if (!editor.rules().front().followUps.empty() || window.get_then_folded() ||
                editor.rules().size() != 1) {
                build();
            }
        });
    INFO("+ add at " << add.x << ", " << add.y);
    REQUIRE(add.found());
    shown.click(add.x, add.y);
    CHECK(editor.rules().front().followUps.size() == 1);
    shown.click(add.x, add.y);
    CHECK(editor.rules().front().followUps.size() == 2);

    const Spot clear = sweep(
        840.0f, 940.0f, 8.0f, 818.0f, 868.0f, 4.0f,
        [&](float x, float y) {
            shown.click(x, y);
            return window.get_log()->row_count() == 0;
        },
        [&] {
            if (window.get_log()->row_count() == 0 || window.get_log_open()) {
                build();
            }
        });
    INFO("clear at " << clear.x << ", " << clear.y);
    REQUIRE(clear.found());
    shown.click(clear.x, clear.y);
    CHECK(window.get_log()->row_count() == 0);
    CHECK_FALSE(window.get_log_open()); // clearing is not opening
}

// --- found reviewing the redesigned patch editor's fix, 2026-10-01 ----------------------------
//
// A box that had the keyboard commits a turn of the event loop after the click that took it, and
// commits what it shows. Three ways that went wrong in this window, each driven with real clicks.

TEST_CASE("an empty MIDI number box clicked into and away chooses nothing", "[ui][trigger]") {
    // The junk a new MIDI rule used to fire, through another door: a new MIDI CC rule waits for
    // its number with the box empty, and a click into it and away — or Enter, or the window
    // losing the keyboard — committed "", which read as 0, marked the number chosen, and the rule
    // fired CC 0 (bank select) at 100 to every MIDI output. A box commits nothing it was not
    // changed from (weltformat's `Entry`).
    Rig rig;
    RulesController editor(rig.runner, {});
    const auto cc = static_cast<int>(
        std::find(takt4::trigger::kMessageKinds.begin(), takt4::trigger::kMessageKinds.end(),
                  takt4::trigger::Message::Kind::MidiCc) -
        takt4::trigger::kMessageKinds.begin());
    const auto build = [&] {
        editor.setRules({});
        editor.add();
        editor.pickSend(cc);
        // Open, as the sweep's clicks on a fold arrow may have left a sheet folded.
        editor.applyLayout(takt4::settings::MachineSettings{});
        editor.tick();
        Shown::settle();
    };
    build();
    const Shown shown(editor, 1200.0f);
    build();
    const auto chosen = [&editor] { return editor.rules().front().numberChosen; };
    REQUIRE_FALSE(chosen());

    // The box: where a 7 typed and entered chooses CC 7. Judged by the box's own number, not by the
    // rule being armed: picking "live value" from the kind's list arms it too (the number is then
    // the source's), and in this window that list can open over the pointer.
    const Spot box = sweep(
        300.0f, 990.0f, 30.0f, 300.0f, 900.0f, 8.0f,
        [&](float x, float y) {
            shown.click(x, y);
            shown.type("7");
            shown.enter();
            return chosen() && std::string(editor.window().get_slots()->row_data(0)->fixed) == "7";
        },
        [&] {
            shown.click(4.0f, 4.0f);
            build();
        });
    INFO("the number box at " << box.x << ", " << box.y);
    REQUIRE(box.found());

    build();
    shown.click(box.x, box.y); // the keyboard, nothing typed
    shown.click(4.0f, 4.0f);   // and the page's margin
    Shown::settle();
    CHECK_FALSE(chosen());
    CHECK_FALSE(rig.runner.triggers().rule(0).valid());
    CHECK(std::string(editor.window().get_rule_problem()) == "choose a controller number");

    shown.click(box.x, box.y);
    shown.enter(); // Enter, nothing typed
    CHECK_FALSE(chosen());

    shown.click(box.x, box.y);
    shown.window.window().dispatch_window_active_changed_event(false); // another program
    Shown::settle();
    shown.window.window().dispatch_window_active_changed_event(true);
    Shown::settle();
    CHECK_FALSE(chosen());
    editor.test();
    CHECK(rig.runner.takeFired().empty());
}

TEST_CASE("leaving the cooldown box for another rule keeps that rule's cooldown", "[ui][trigger]") {
    // A rule on bars keeps the cooldown it had on onset, for when it comes back, and its box is
    // shown empty. Clicking from one rule's cooldown box to that rule in the list committed the
    // empty box onto it, and wiped the cooldown it was keeping — typed into or not.
    Rig rig;
    RulesController editor(rig.runner, {});
    editor.setTargets(oneOfEach());
    const auto build = [&] {
        editor.setRules({});
        editor.add(); // A: onset, at most once every 250 ms
        editor.setAddress("/a");
        editor.pickTrigger(indexOf(Trigger::Onset));
        editor.setCooldown("250");
        editor.add(); // B: onset at 500, then bars — the 500 kept
        editor.setAddress("/b");
        editor.pickTrigger(indexOf(Trigger::Onset));
        editor.setCooldown("500");
        editor.pickTrigger(indexOf(Trigger::Bar));
        editor.pick(0);
        editor.applyLayout(takt4::settings::MachineSettings{}); // a sweep may have folded a sheet
        editor.tick();
        Shown::settle();
    };
    build();
    const Shown shown(editor, 1200.0f);
    build();
    REQUIRE(editor.rules()[1].cooldownSeconds == Approx(0.5));
    const auto a = [&editor] { return editor.rules()[0].cooldownSeconds; };
    const auto b = [&editor] { return editor.rules()[1].cooldownSeconds; };

    // A's cooldown box: where 321 typed and entered sets it.
    const Spot box = sweep(
        300.0f, 990.0f, 20.0f, 60.0f, 300.0f, 4.0f,
        [&](float x, float y) {
            shown.click(x, y);
            shown.clearBox();
            shown.type("321");
            shown.enter();
            return a() == Approx(0.321);
        },
        [&] {
            shown.click(4.0f, 4.0f);
            build();
        });
    INFO("A's cooldown at " << box.x << ", " << box.y);
    REQUIRE(box.found());
    // B in the list: its row, the second, under the list's heading and key.
    constexpr float kRowB = 145.0f;

    build();
    shown.click(box.x, box.y); // nothing typed
    shown.click(120.0f, kRowB);
    Shown::settle();
    REQUIRE(editor.selected() == 1);
    CHECK(b() == Approx(0.5));
    CHECK(a() == Approx(0.25));

    build();
    shown.click(box.x, box.y);
    shown.clearBox();
    shown.type("300"); // typed, not entered
    shown.click(120.0f, kRowB);
    Shown::settle();
    REQUIRE(editor.selected() == 1);
    CHECK(a() == Approx(0.3));
    CHECK(b() == Approx(0.5));
}

namespace {

int sendIndexOf(takt4::trigger::Message::Kind kind) {
    return positionIn(takt4::trigger::kMessageKinds, kind);
}
int kindIndexOf(GeneratorKind kind) {
    return positionIn(takt4::trigger::kGeneratorKinds, kind);
}
/// Past a double-click's time, for the press that means it.
void pastDoubleClick() {
    std::this_thread::sleep_for(takt4::ui::DeleteGuard::interval() + std::chrono::milliseconds(60));
}

} // namespace

TEST_CASE("a number typed into an empty MIDI box and rubbed out again chooses nothing",
          "[ui][trigger]") {
    // The box itself commits nothing then, but the last keystroke was kept as "", which the next
    // action read as 0: TEST sent CC 0, bank select, to every MIDI output, and the rule went on.
    using takt4::trigger::Message;
    Rig rig;
    RulesController editor(rig.runner, {});
    const auto build = [&] {
        editor.setRules({});
        editor.add();
        editor.pickSend(sendIndexOf(Message::Kind::MidiCc));
        editor.applyLayout(takt4::settings::MachineSettings{});
        editor.tick();
        Shown::settle();
    };
    build();
    const Shown shown(editor, 1200.0f);
    build();
    auto& window = editor.window();
    const auto chosen = [&editor] { return editor.rules().front().numberChosen; };
    const Spot box = sweep(
        300.0f, 990.0f, 30.0f, 300.0f, 900.0f, 8.0f,
        [&](float x, float y) {
            shown.click(x, y);
            shown.type("7");
            shown.enter();
            return chosen() && std::string(window.get_slots()->row_data(0)->fixed) == "7";
        },
        [&] {
            shown.click(4.0f, 4.0f);
            build();
        });
    INFO("the number box at " << box.x << ", " << box.y);
    REQUIRE(box.found());

    for (const bool clickedAway : {false, true}) {
        INFO("clicked away first: " << clickedAway);
        build();
        shown.click(box.x, box.y);
        shown.type("3\b");
        if (clickedAway) {
            shown.click(4.0f, 4.0f);
        }
        window.invoke_rule_tested();
        Shown::settle();
        Shown::settle();
        CHECK_FALSE(chosen());
        CHECK(rig.runner.triggers().rule(0).fires() == 0);
        CHECK(std::string(window.get_status()) == "TEST sends nothing: choose a controller number");
        window.invoke_rule_duplicated_at(0); // and anything else done after it
        CHECK_FALSE(chosen());
    }

    // A list and weights rubbed out: the same.
    build();
    window.invoke_slot_kind_picked(0, kindIndexOf(GeneratorKind::Shuffle));
    window.invoke_slot_typed(0, 2, "");
    window.invoke_slot_values_edited(0, "");
    CHECK_FALSE(chosen());
    CHECK(std::string(window.get_status()).find("at least one entry") != std::string::npos);
    window.invoke_slot_kind_picked(0, kindIndexOf(GeneratorKind::Weighted));
    window.invoke_slot_weights_edited(0, " , ");
    CHECK_FALSE(chosen());
    CHECK(std::string(window.get_status()).find("Nothing typed") != std::string::npos);
}

TEST_CASE("Escape out of one of B's readings throws away what was typed", "[ui][trigger]") {
    // 95 typed, Escape, and then TEST or another rule: the next action set the 95 on the rule.
    Rig rig;
    RulesController editor(rig.runner, {});
    editor.setTargets(oneOfEach());
    const auto build = [&] {
        editor.setRules({});
        editor.add();
        editor.setAddress("/a");
        editor.setConditionsOn(true);
        editor.setProbability(0.7);
        editor.applyLayout(takt4::settings::MachineSettings{});
        editor.window().set_only_if_folded(false);
        editor.tick();
        Shown::settle();
    };
    build();
    const Shown shown(editor, 1200.0f);
    build();
    const auto probability = [&editor] { return editor.rules().front().conditions.probability; };
    const Spot reading = sweep(
        700.0f, 990.0f, 10.0f, 100.0f, 400.0f, 4.0f,
        [&](float x, float y) {
            shown.click(x, y);
            shown.type("33");
            shown.enter();
            return probability() == Approx(0.33);
        },
        [&] {
            shown.click(4.0f, 4.0f);
            build();
        });
    INFO("the probability reading at " << reading.x << ", " << reading.y);
    REQUIRE(reading.found());

    build();
    shown.click(reading.x, reading.y);
    shown.type("95");
    shown.escape();
    CHECK_FALSE(rig.runner.panicked()); // it only left the box
    editor.window().invoke_rule_tested();
    CHECK(probability() == Approx(0.7));
    // Typed and not thrown away, TEST takes it, as every action does.
    shown.click(reading.x, reading.y);
    shown.type("95");
    editor.window().invoke_rule_tested();
    CHECK(probability() == Approx(0.95));
}

TEST_CASE("a rule's name stays in its box, and goes to no other rule", "[ui][trigger]") {
    // The box went back to the old name when it was let go of, and the next key typed there put the
    // old name back on the rule.
    Rig rig;
    RulesController editor(rig.runner, {});
    const auto build = [&] {
        editor.setRules({});
        editor.add();
        editor.setAddress("/a");
        editor.tick();
        Shown::settle();
    };
    build();
    const Shown shown(editor);
    build();
    auto& window = editor.window();
    const Spot box = sweep(
        420.0f, 760.0f, 40.0f, 16.0f, 60.0f, 6.0f,
        [&](float x, float y) {
            shown.click(x, y);
            shown.type("Z");
            shown.enter();
            return editor.rules().front().name.find('Z') != std::string::npos;
        },
        [&] {
            shown.click(4.0f, 4.0f);
            build();
        });
    INFO("the name box at " << box.x << ", " << box.y);
    REQUIRE(box.found());

    build();
    shown.click(box.x, box.y);
    shown.clearBox();
    shown.type("Front flash");
    shown.click(4.0f, 4.0f);
    Shown::settle();
    CHECK(editor.rules().front().name == "Front flash");
    CHECK(std::string(window.get_rule_name()) == "Front flash");
    CHECK(std::string(window.get_rules()->row_data(0)->name) == "Front flash");
    shown.click(box.x, box.y);
    takt4::tests::endOfText(window.window());
    shown.type("es");
    shown.enter();
    CHECK(editor.rules().front().name == "Front flashes");

    // Typed and not entered, then an action: it is taken first, and to this rule.
    shown.click(box.x, box.y);
    takt4::tests::endOfText(window.window());
    shown.type("!");
    window.invoke_rule_added();
    Shown::settle();
    REQUIRE(editor.rules().size() == 2);
    CHECK(editor.rules()[0].name == "Front flashes!");
    CHECK(editor.rules()[1].name.find('!') == std::string::npos);
    CHECK(std::string(window.get_rule_name()) == editor.rules()[1].name);

    // A set loaded under the typing, by a show controller say: the typing goes with its rule.
    build();
    shown.click(box.x, box.y);
    shown.type("half a na");
    Rule::Config loaded;
    loaded.id = "loaded";
    loaded.name = "the loaded one";
    loaded.address = "/b";
    editor.setRules({loaded});
    Shown::settle();
    shown.click(4.0f, 4.0f);
    Shown::settle();
    window.invoke_rule_tested();
    CHECK(editor.rules().front().name == "the loaded one");
    // And with the box still held as it loads, the next key is typed into the loaded name.
    build();
    shown.click(box.x, box.y);
    shown.type("half a na");
    editor.setRules({loaded});
    Shown::settle();
    takt4::tests::endOfText(window.window());
    shown.type("s");
    shown.enter();
    CHECK(editor.rules().front().name == "the loaded ones");
}

TEST_CASE("what cannot go in an address is refused in a slot, and TEST says what it cannot send",
          "[ui][trigger]") {
    Rig rig;
    RulesController editor(rig.runner, {});
    editor.setTargets(oneOfEach());
    auto& window = editor.window();
    const auto said = [&window] { return std::string(window.get_status()); };
    editor.add();
    editor.setAddress("/takt4/{name}");
    window.invoke_slot_kind_picked(0, kindIndexOf(GeneratorKind::Fixed));
    window.invoke_slot_fixed_edited(0, "front-wash");
    REQUIRE(editor.rules().front().segments[0].fixed.text() == "front-wash");
    window.invoke_slot_fixed_edited(0, "front wash");
    CHECK(editor.rules().front().segments[0].fixed.text() == "front-wash");
    CHECK(said().find("\"front wash\" cannot go in an address") != std::string::npos);
    CHECK(std::string(window.get_slots()->row_data(0)->fixed) == "front-wash");
    window.invoke_slot_kind_picked(0, kindIndexOf(GeneratorKind::Cycle));
    window.invoke_slot_values_edited(0, "drums, front wash");
    CHECK(said().find("\"front wash\"") != std::string::npos);
    CHECK(editor.rules().front().segments[0].values.empty());
    // The value beside it takes any text: it is an argument, not part of the address.
    window.invoke_slot_fixed_edited(1, "front wash");
    CHECK(editor.rules().front().value.fixed.text() == "front wash");

    // One in a set from a file: the rule fires, and TEST says which of its values never goes out.
    Rule::Config loaded = editor.rules().front();
    loaded.segments[0].pool = takt4::trigger::Pool::List;
    loaded.segments[0].values = {takt4::trigger::Value::ofText("drums"),
                                 takt4::trigger::Value::ofText("front wash")};
    editor.setRules({loaded});
    window.invoke_rule_tested();
    CHECK(said().find("TEST may send nothing: \"front wash\"") != std::string::npos);
    // And with nothing else to draw, it says it will not fire, in the list too.
    loaded.segments[0].values = {takt4::trigger::Value::ofText("front wash")};
    editor.setRules({loaded});
    CHECK(std::string(window.get_rules()->row_data(0)->problem).find("\"front wash\"") !=
          std::string::npos);
}

TEST_CASE("a slot offers the live values that are any use in it, and the one it is on",
          "[ui][trigger]") {
    using takt4::trigger::LiveSource;
    using takt4::trigger::Message;
    Rig rig;
    RulesController editor(rig.runner, {});
    auto& window = editor.window();
    const auto offered = [&window](std::size_t slot) {
        std::vector<std::string> names;
        const auto model = window.get_slots()->row_data(slot)->live_sources;
        for (std::size_t i = 0; i < model->row_count(); ++i) {
            names.emplace_back(*model->row_data(i));
        }
        return names;
    };
    const auto on = [&](std::size_t slot) {
        return offered(
            slot)[static_cast<std::size_t>(window.get_slots()->row_data(slot)->live_index)];
    };
    editor.add();
    editor.setAddress("/a");
    window.invoke_slot_kind_picked(0, kindIndexOf(GeneratorKind::Live));
    CHECK(offered(0).size() == takt4::trigger::kLiveSources.size()); // OSC carries anything
    CHECK(on(0) == "BPM");
    CHECK(std::string(window.get_slots()->row_data(0)->whole) == "is 0 to 1");

    window.invoke_send_picked(sendIndexOf(Message::Kind::MidiCc));
    // On BPM still, from before: shown, or the box would be empty over a rule sending 127.
    CHECK(on(1) == "BPM");
    window.invoke_slot_kind_picked(1, kindIndexOf(GeneratorKind::Fixed));
    window.invoke_slot_kind_picked(1, kindIndexOf(GeneratorKind::Live));
    CHECK(on(1) == "BPM normalised"); // not the tempo itself, which no controller reaches
    CHECK(offered(1) == std::vector<std::string>{"BPM normalised", "beat in bar", "confidence",
                                                 "meter", "intensity"});
    CHECK(std::string(window.get_slots()->row_data(1)->whole) == "is 0 to 127");
    // And the entry picked is the one shown at that place.
    window.invoke_slot_live_picked(1, 2);
    CHECK(editor.rules().front().value.source == LiveSource::Confidence);
    CHECK(on(1) == "confidence");
    // The same list, not another like it: a row handed a new one on every redraw shuts it.
    const auto before = window.get_slots()->row_data(1)->live_sources;
    editor.tick();
    window.invoke_slot_live_picked(1, 0);
    CHECK(window.get_slots()->row_data(1)->live_sources == before);
}

TEST_CASE("a kind, a trigger or an effect just picked starts on something that works",
          "[ui][trigger]") {
    using takt4::trigger::Message;
    using takt4::trigger::Value;
    Rig rig;
    RulesController editor(rig.runner, {});
    auto& window = editor.window();
    const auto rule = [&editor]() -> const Rule::Config& { return editor.rules().front(); };
    const auto fresh = [&](Message::Kind kind) {
        editor.setRules({});
        editor.add();
        window.invoke_send_picked(sendIndexOf(kind));
    };

    SECTION("a euclidean pattern is a pattern") {
        fresh(Message::Kind::Osc);
        window.invoke_trigger_picked(indexOf(Trigger::Euclid));
        CHECK(rule().every == 8);
        CHECK(rule().pulses == 3);
        // One already typed is kept.
        window.invoke_every_changed(16);
        window.invoke_pulses_changed(5);
        window.invoke_trigger_picked(indexOf(Trigger::Beat));
        window.invoke_trigger_picked(indexOf(Trigger::Euclid));
        CHECK(rule().every == 16);
        CHECK(rule().pulses == 5);
    }
    SECTION("a strobe blinks more than once, and a fade after it does not") {
        fresh(Message::Kind::Dmx);
        window.invoke_effect_picked(
            positionIn(takt4::dmx::kEffectKinds, takt4::dmx::EffectKind::Strobe));
        CHECK(rule().dmx.cycles == 4.0);
        window.invoke_effect_picked(
            positionIn(takt4::dmx::kEffectKinds, takt4::dmx::EffectKind::Path));
        CHECK(rule().dmx.cycles == 1.0);
        window.invoke_effect_cycles_edited("3"); // the operator's own
        window.invoke_effect_picked(
            positionIn(takt4::dmx::kEffectKinds, takt4::dmx::EffectKind::Strobe));
        CHECK(rule().dmx.cycles == 3.0);
    }
    SECTION("a ramp or a shuffle covers what the slot carries") {
        struct Case {
            Message::Kind kind;
            std::size_t slot;
            int low;
            int high;
        };
        for (const Case& one :
             {Case{Message::Kind::MidiNote, 1, 1, 127}, Case{Message::Kind::MidiCc, 1, 0, 127},
              Case{Message::Kind::MidiPitchBend, 0, 0, 16383},
              Case{Message::Kind::Dmx, 0, 0, 255}}) {
            for (const GeneratorKind picked :
                 {GeneratorKind::Ramp, GeneratorKind::Shuffle, GeneratorKind::Random}) {
                INFO(takt4::trigger::labelOf(one.kind) << ", " << takt4::trigger::labelOf(picked));
                fresh(one.kind);
                if (one.kind == Message::Kind::Dmx) {
                    window.invoke_effect_picked(
                        positionIn(takt4::dmx::kEffectKinds, takt4::dmx::EffectKind::Level));
                }
                window.invoke_slot_kind_picked(static_cast<int>(one.slot), kindIndexOf(picked));
                const auto row = *window.get_slots()->row_data(one.slot);
                // A shuffle holds every value it draws, 4096 at most: of a bend, those around rest.
                const bool part =
                    one.kind == Message::Kind::MidiPitchBend && picked == GeneratorKind::Shuffle;
                CHECK(row.low == (part ? 6144 : one.low));
                CHECK(row.high == (part ? 10239 : one.high));
            }
        }
    }
    SECTION("and in the other order: the shuffle first, then what it is sent as") {
        // Fitted only when it was picked last: a shuffle turned into a controller's drew 1 to 8.
        const auto ranged = [&](Message::Kind kind, std::size_t slot, int low, int high) {
            window.invoke_send_picked(sendIndexOf(kind));
            const auto row = *window.get_slots()->row_data(slot);
            INFO(takt4::trigger::labelOf(kind) << ": " << row.low << " to " << row.high);
            CHECK(row.low == low);
            CHECK(row.high == high);
        };
        fresh(Message::Kind::Osc);
        window.invoke_slot_kind_picked(0, kindIndexOf(GeneratorKind::Shuffle));
        ranged(Message::Kind::MidiCc, 1, 0, 127);
        ranged(Message::Kind::MidiNote, 1, 1, 127);
        ranged(Message::Kind::MidiPitchBend, 0, 6144, 10239);
        ranged(Message::Kind::MidiCc, 1, 0, 127);
        // One somebody has set is theirs.
        window.invoke_slot_range_edited(1, "20 - 40");
        ranged(Message::Kind::MidiNote, 1, 20, 40);
    }
    SECTION("a bend's whole range is narrowed to what a shuffle holds, whoever set it") {
        fresh(Message::Kind::MidiPitchBend);
        window.invoke_slot_kind_picked(0, kindIndexOf(GeneratorKind::Random));
        window.invoke_slot_range_edited(0, "0 - 16000");
        window.invoke_slot_kind_picked(0, kindIndexOf(GeneratorKind::Shuffle));
        CHECK(rule().value.high - rule().value.low == 4095);
        CHECK(rule().value.low > 5000);
    }
    SECTION("ticking list on a range too long to list gives its ends, and never nothing") {
        fresh(Message::Kind::MidiCc);
        window.invoke_slot_kind_picked(1, kindIndexOf(GeneratorKind::Shuffle));
        editor.setSlotPool(1, true);
        REQUIRE(rule().value.values.size() == 2);
        CHECK(rule().value.values[0].asInt() == 0);
        CHECK(rule().value.values[1].asInt() == 127);
    }
    SECTION("stepping through live value does not choose a number") {
        fresh(Message::Kind::MidiCc);
        REQUIRE_FALSE(rule().numberChosen);
        window.invoke_slot_kind_picked(0, kindIndexOf(GeneratorKind::Live));
        CHECK(rule().numberChosen); // its source's
        window.invoke_slot_kind_picked(0, kindIndexOf(GeneratorKind::Live));
        CHECK(rule().numberChosen);
        window.invoke_slot_kind_picked(0, kindIndexOf(GeneratorKind::Fixed));
        CHECK_FALSE(rule().numberChosen);
        // One that was chosen stays so.
        window.invoke_slot_fixed_edited(0, "21");
        window.invoke_slot_kind_picked(0, kindIndexOf(GeneratorKind::Live));
        window.invoke_slot_kind_picked(0, kindIndexOf(GeneratorKind::Fixed));
        CHECK(rule().numberChosen);
    }
    SECTION("nor does trying its sources, or its range, on the way through") {
        fresh(Message::Kind::MidiCc);
        window.invoke_slot_kind_picked(0, kindIndexOf(GeneratorKind::Live));
        window.invoke_slot_live_picked(0, 1);
        window.invoke_slot_normalise_edited(0, "60 - 180");
        CHECK(rule().numberChosen);
        // Nor doing the same on another rule meanwhile.
        editor.add();
        window.invoke_send_picked(sendIndexOf(Message::Kind::MidiCc));
        window.invoke_slot_kind_picked(0, kindIndexOf(GeneratorKind::Live));
        window.invoke_rule_picked(0);
        window.invoke_slot_kind_picked(0, kindIndexOf(GeneratorKind::Shuffle));
        CHECK_FALSE(editor.rules()[0].numberChosen);
        window.invoke_rule_picked(1);
        window.invoke_slot_kind_picked(0, kindIndexOf(GeneratorKind::Shuffle));
        CHECK_FALSE(editor.rules()[1].numberChosen);
    }
    SECTION("weights start from what the slot had") {
        const auto weights = [&window](std::size_t slot) {
            return std::string(window.get_slots()->row_data(slot)->weights);
        };
        const int weighted = kindIndexOf(GeneratorKind::Weighted);
        fresh(Message::Kind::Osc);
        window.invoke_slot_fixed_edited(0, "5");
        window.invoke_slot_kind_picked(0, weighted);
        CHECK(weights(0) == "5:1");
        fresh(Message::Kind::MidiNote);
        window.invoke_slot_kind_picked(1, weighted);
        CHECK(weights(1) == "100:1"); // the velocity it had, and not 0, which is a note off
        // A number nobody has chosen is still not chosen.
        window.invoke_slot_kind_picked(0, weighted);
        CHECK_FALSE(rule().numberChosen);
        CHECK(rule().number.choices.empty());
        // A list, then a range.
        fresh(Message::Kind::MidiCc);
        window.invoke_slot_kind_picked(1, kindIndexOf(GeneratorKind::Cycle));
        window.invoke_slot_values_edited(1, "10, 20");
        window.invoke_slot_kind_picked(1, weighted);
        CHECK(weights(1) == "10:1, 20:1");
        fresh(Message::Kind::MidiCc);
        window.invoke_slot_kind_picked(1, kindIndexOf(GeneratorKind::Shuffle));
        window.invoke_slot_kind_picked(1, weighted);
        CHECK(weights(1) == "0:1, 127:1");
        // A color, which nothing but a color can seed.
        fresh(Message::Kind::Dmx);
        window.invoke_effect_picked(
            positionIn(takt4::dmx::kEffectKinds, takt4::dmx::EffectKind::Color));
        window.invoke_slot_fixed_edited(0, "#ff2040");
        window.invoke_slot_kind_picked(
            0, positionIn(takt4::trigger::kColorGeneratorKinds, GeneratorKind::Weighted));
        CHECK(weights(0) == "#ff2040:1");
    }
    SECTION("a note is let go of a beat later, and nothing else is") {
        fresh(Message::Kind::MidiNote);
        REQUIRE(rule().followUps.size() == 1);
        CHECK_FALSE(rule().followUps[0].kind.has_value());
        CHECK(rule().followUps[0].unit == DelayUnit::Beats);
        CHECK(rule().followUps[0].delayBeats == 1.0);
        window.invoke_send_picked(sendIndexOf(Message::Kind::MidiCc)); // tried, and another
        CHECK(rule().followUps.empty());
        window.invoke_send_picked(sendIndexOf(Message::Kind::MidiNote));
        window.invoke_send_picked(sendIndexOf(Message::Kind::MidiPitchBend)); // whose rest is 8192
        CHECK(rule().followUps.empty());
        window.invoke_send_picked(sendIndexOf(Message::Kind::MidiNote));
        window.invoke_follow_delay_edited(0, "2"); // touched, so it is the operator's
        window.invoke_send_picked(sendIndexOf(Message::Kind::MidiCc));
        CHECK(rule().followUps.size() == 1);
        // Taken away, D says what that means.
        window.invoke_send_picked(sendIndexOf(Message::Kind::MidiNote));
        window.invoke_follow_up_removed(0);
        REQUIRE(rule().followUps.empty());
        CHECK(std::string(window.get_then_summary()).find("stays on until stop") !=
              std::string::npos);
    }
}

TEST_CASE("a number past what the slot carries is refused, and says what it takes",
          "[ui][trigger]") {
    // A note range 100 - 200 was taken without a word and sent note 127 three times in four.
    using takt4::trigger::Message;
    Rig rig;
    RulesController editor(rig.runner, {});
    auto& window = editor.window();
    const auto said = [&window] { return std::string(window.get_status()); };
    const auto rule = [&editor]() -> const Rule::Config& { return editor.rules().front(); };
    editor.add();
    window.invoke_send_picked(sendIndexOf(Message::Kind::MidiNote));
    window.invoke_slot_fixed_edited(0, "60");
    window.invoke_slot_fixed_edited(1, "90");
    window.invoke_slot_fixed_edited(1, "200");
    CHECK(rule().value.fixed.asInt() == 90);
    CHECK(said() == "200 cannot be sent: a velocity is a whole number from 0 to 127.");
    window.invoke_slot_fixed_edited(1, "0.5"); // which went out as 1
    CHECK(rule().value.fixed.asInt() == 90);
    window.invoke_slot_fixed_edited(0, "-1");
    CHECK(rule().number.fixed.asInt() == 60);
    window.invoke_slot_kind_picked(0, kindIndexOf(GeneratorKind::Shuffle));
    window.invoke_slot_range_edited(0, "36 - 43");
    window.invoke_slot_range_edited(0, "100 - 200");
    CHECK(rule().number.low == 36);
    CHECK(rule().number.high == 43);
    CHECK(said().find("a note number is a whole number from 0 to 127") != std::string::npos);
    window.invoke_slot_values_edited(0, "36, 38, 300");
    CHECK(said().find("300") != std::string::npos);
    CHECK(rule().number.pool == takt4::trigger::Pool::Range);
    window.invoke_slot_kind_picked(0, kindIndexOf(GeneratorKind::Weighted));
    window.invoke_slot_weights_edited(0, "36:1, 300:2");
    CHECK(said().find("300") != std::string::npos);

    // What each kind carries: a bend's is its own, and OSC's is anything.
    window.invoke_send_picked(sendIndexOf(Message::Kind::MidiPitchBend));
    window.invoke_slot_fixed_edited(0, "12000");
    CHECK(rule().value.fixed.asInt() == 12000);
    window.invoke_send_picked(sendIndexOf(Message::Kind::Osc));
    editor.setAddress("/a");
    window.invoke_slot_fixed_edited(0, "-70000.5");
    CHECK(rule().value.fixed.asFloat() == Approx(-70000.5f));
    window.invoke_send_picked(sendIndexOf(Message::Kind::Dmx));
    window.invoke_effect_picked(
        positionIn(takt4::dmx::kEffectKinds, takt4::dmx::EffectKind::Position));
    window.invoke_slot_fixed_edited(0, "50");
    window.invoke_slot_fixed_edited(0, "150");
    CHECK(rule().dmx.pan.fixed.asInt() == 50);
    CHECK(said() == "150 cannot be sent: a pan is a whole number from 0 to 100.");

    // A release's velocity, and a wait longer than takt4 keeps.
    window.invoke_send_picked(sendIndexOf(Message::Kind::MidiNote));
    window.invoke_follow_up_added();
    window.invoke_follow_value_edited(0, "64");
    window.invoke_follow_value_edited(0, "300");
    CHECK(rule().followUps[0].value.asInt() == 64);
    window.invoke_follow_unit_picked(0, positionIn(takt4::trigger::kDelayUnits, DelayUnit::Bars));
    window.invoke_follow_delay_edited(0, "8");
    window.invoke_follow_delay_edited(0, "1000");
    CHECK(rule().followUps[0].delayBeats == 8.0);
    CHECK(said() == "1000 bars is longer than takt4 waits: 5 minutes at most.");
    window.invoke_delay_toggled(true);
    window.invoke_delay_unit_picked(
        positionIn(takt4::trigger::kDelayUnits, DelayUnit::Milliseconds));
    window.invoke_delay_edited("300000");
    window.invoke_delay_edited("300001");
    CHECK(rule().delaySeconds == Approx(300.0));
}

TEST_CASE("the halve button stops at every one, and a pattern is drawn as it plays",
          "[ui][trigger]") {
    Rig rig;
    RulesController editor(rig.runner, {});
    auto& window = editor.window();
    editor.add();
    editor.setAddress("/a");
    window.invoke_trigger_picked(indexOf(Trigger::Bar));
    CHECK_FALSE(window.get_can_halve()); // a new rule: every bar
    window.invoke_every_changed(4);
    CHECK(window.get_can_halve());
    window.invoke_rule_rate_changed(0.5f);
    CHECK(std::string(window.get_rule_rate()) == "now every 2 bars");
    window.invoke_rule_rate_changed(0.5f);
    CHECK(std::string(window.get_rule_rate()) == "now every bar");
    CHECK_FALSE(window.get_can_halve());
    window.invoke_rule_rate_changed(0.5f); // from a control surface, where nothing is off
    window.invoke_rule_rate_changed(2.0f);
    CHECK(std::string(window.get_rule_rate()) == "now every 2 bars");
    CHECK(rig.runner.triggers().rule(0).effectiveEvery() == 2);
    // The count typed under a rate: what it comes to, at once.
    window.invoke_every_changed(8);
    CHECK(std::string(window.get_rule_rate()) == "now every 4 bars");

    window.invoke_rule_rate_changed(2.0f);
    window.invoke_trigger_picked(indexOf(Trigger::Euclid));
    window.invoke_pulses_changed(3);
    REQUIRE(editor.rules().front().every == 8);
    CHECK(std::string(window.get_euclid_pattern()) == "x..x..x.");
    window.invoke_rule_rate_changed(0.5f);
    CHECK(std::string(window.get_euclid_pattern()) == "x.xx");
    CHECK(std::string(window.get_rule_rate()) == "now 3 in 4");
}

TEST_CASE("a rule's x over several picked rules asks before it takes them all", "[ui][trigger]") {
    // Every rule of a preset arrives picked: "clips on 3 layers" added, x pressed on the one that
    // was not wanted, and all three went, with no way back.
    Rig rig;
    RulesController editor(rig.runner, {});
    auto& window = editor.window();
    const Shown shown(editor);
    const auto armed = [&window](std::size_t row) {
        return window.get_rules()->row_data(row)->armed;
    };
    const auto rig3 = [&] {
        editor.setRules({});
        editor.setTargets(oneOfEach()); // or each row says why it reaches nothing, and is taller
        window.invoke_rig_added(1);
        editor.tick();
        Shown::settle();
        REQUIRE(editor.rules().size() == 3);
    };
    rig3();
    // The second row's x, under its row: found with one rule picked, where one press deletes.
    const Spot cross = sweep(
        200.0f, 300.0f, 4.0f, 130.0f, 150.0f, 6.0f,
        [&](float x, float y) {
            window.invoke_rule_picked(1);
            pastDoubleClick();
            shown.click(x, y);
            return editor.rules().size() == 2;
        },
        [&] { rig3(); });
    INFO("the second row's x at " << cross.x << ", " << cross.y);
    REQUIRE(cross.found());

    rig3();
    pastDoubleClick();
    shown.click(cross.x, cross.y);
    CHECK(editor.rules().size() == 3);
    CHECK(armed(1));
    CHECK_FALSE(armed(0));
    CHECK(std::string(window.get_status()).find("delete all 3 picked triggers") !=
          std::string::npos);
    shown.click(cross.x, cross.y); // the second click of a double-click
    CHECK(editor.rules().size() == 3);

    SECTION("the press after it deletes them") {
        pastDoubleClick();
        shown.click(cross.x, cross.y);
        CHECK(editor.rules().empty());
    }
    SECTION("the row clicked first is the one that goes") {
        const std::string gone = editor.rules()[1].id;
        shown.click(120.0f, cross.y);
        CHECK_FALSE(armed(1));
        CHECK(std::string(window.get_status()).empty());
        pastDoubleClick();
        shown.click(cross.x, cross.y);
        REQUIRE(editor.rules().size() == 2);
        CHECK(editor.rules()[0].id != gone);
        CHECK(editor.rules()[1].id != gone);
    }
    SECTION("anything else touched lets go of it") {
        for (const auto& [x, y] : {std::pair{4.0f, 4.0f}, std::pair{600.0f, 34.0f}}) {
            INFO("clicked " << x << ", " << y);
            shown.click(4.0f, 4.0f);
            pastDoubleClick();
            shown.click(cross.x, cross.y);
            REQUIRE(armed(1));
            shown.click(x, y);
            CHECK_FALSE(armed(1));
            pastDoubleClick();
            shown.click(cross.x, cross.y);
            CHECK(editor.rules().size() == 3);
        }
    }
}

TEST_CASE("a number typed into B's reading goes to its own rule when another is clicked",
          "[ui][trigger]") {
    // B's readings kept no keystrokes, so a value typed and not entered was lost on a click to
    // another rule — or, when that rule's reading said the same, landed on it. Both rules at 100 %
    // and then the second at 80 %; 50 typed into the first's, and the second clicked.
    for (const double second : {1.0, 0.8}) {
        INFO("the second rule at " << second);
        Rig rig;
        RulesController editor(rig.runner, {});
        editor.setTargets(oneOfEach());
        const auto build = [&] {
            editor.setRules({});
            for (const char* address : {"/a", "/b"}) {
                editor.add();
                editor.setAddress(address);
                editor.setConditionsOn(true);
            }
            editor.setProbability(second);
            editor.pick(0);
            editor.setProbability(1.0);
            editor.applyLayout(takt4::settings::MachineSettings{}); // a sweep may have folded one
            editor.window().set_only_if_folded(false);
            editor.tick();
            Shown::settle();
        };
        build();
        const Shown shown(editor, 1200.0f);
        build();
        const auto probability = [&editor](std::size_t i) {
            return editor.rules()[i].conditions.probability;
        };

        // A's probability reading: where 33 typed and entered sets it.
        const Spot reading = sweep(
            700.0f, 990.0f, 10.0f, 100.0f, 400.0f, 4.0f,
            [&](float x, float y) {
                shown.click(x, y);
                shown.type("33");
                shown.enter();
                return probability(0) == Approx(0.33);
            },
            [&] {
                shown.click(4.0f, 4.0f);
                build();
            });
        INFO("the probability reading at " << reading.x << ", " << reading.y);
        REQUIRE(reading.found());

        build();
        shown.click(reading.x, reading.y);
        shown.type("50"); // typed, not entered
        shown.click(120.0f, 145.0f);
        Shown::settle();
        REQUIRE(editor.selected() == 1);
        CHECK(probability(0) == Approx(0.5));
        CHECK(probability(1) == Approx(second));
    }
}

TEST_CASE("a double-click on a rule's copy mark makes one copy", "[ui][trigger]") {
    // As × is guarded against the second click of a double-click: copy made two copies.
    Rig rig;
    RulesController editor(rig.runner, {});
    editor.add();
    editor.window().invoke_rule_duplicated_at(0);
    editor.window().invoke_rule_duplicated_at(0);
    CHECK(editor.rules().size() == 2);
    std::this_thread::sleep_for(takt4::ui::DeleteGuard::interval() + std::chrono::milliseconds(60));
    editor.window().invoke_rule_duplicated_at(0);
    CHECK(editor.rules().size() == 3);
}

TEST_CASE("a movement aimed at fixtures with several heads ticks which of them move",
          "[ui][trigger][dmx][heads]") {
    // A tick per head, all ticked being every head, and a spread under them that staggers the
    // ticked heads, at 0 until it is slid.
    using takt4::dmx::EffectKind;
    using takt4::trigger::Message;
    Rig rig;
    RulesController editor(rig.runner, {});
    editor.setTargets(oneOfEach());
    takt4::dmx::Fixture one = takt4::dmx::fixtureFromMode("head", 6, 0, 40);
    one.id = "f-one";
    editor.setPatch({manyHeads("f-twin", 2), one});
    editor.add();
    editor.pickSend(positionIn(takt4::trigger::kMessageKinds, Message::Kind::Dmx));
    editor.setFixtureChosen("f-twin", true);
    auto& window = editor.window();
    const auto send = [&editor] { return editor.rules().front().dmx; };
    const auto said = [](const slint::SharedString& text) { return std::string(text); };

    // A level on the dimmer moves nothing: no heads to choose.
    CHECK_FALSE(window.get_effect_takes_heads());
    CHECK_FALSE(window.get_effect_takes_spread());
    CHECK(said(window.get_fixtures_available()) == "reaches 1 fixture");

    editor.pickEffect(positionIn(takt4::dmx::kEffectKinds, EffectKind::Position));
    CHECK(window.get_effect_takes_heads());
    CHECK(headTicks(editor) ==
          std::vector<std::string>{"1 · Pan 1, Tilt 1 [x]", "2 · Pan 2, Tilt 2 [x]"});
    CHECK(said(window.get_heads_note()) == "all ticked: every head moves");
    CHECK(said(window.get_fixtures_available()) == "reaches 1 fixture, 2 heads each");
    CHECK(window.get_effect_takes_spread());
    CHECK(window.get_effect_spread() == 0.0f);
    CHECK(said(window.get_spread_note()) ==
          "0%: the ticked heads move together — slide right to stagger them");
    CHECK(send().heads == 0);

    SECTION("one unticked moves the other alone, and the last tick cannot go") {
        editor.toggleHead(0, false);
        CHECK(send().heads == 0b10);
        CHECK(headTicks(editor) ==
              std::vector<std::string>{"1 · Pan 1, Tilt 1 [ ]", "2 · Pan 2, Tilt 2 [x]"});
        CHECK_FALSE(window.get_effect_takes_spread()); // one head: nothing to stagger it against
        CHECK(said(window.get_heads_note()) == "1 of 2 ticked: only those move");

        editor.toggleHead(1, false);
        CHECK(send().heads == 0b10); // refused
        CHECK(said(window.get_status()) ==
              "A rule moves at least one head: tick another before unticking this one.");
        CHECK(window.get_status_is_error());
        CHECK(headTicks(editor)[1] == "2 · Pan 2, Tilt 2 [x]");

        editor.toggleHead(0, true);
        CHECK(send().heads == 0);                 // all ticked is every head again
        CHECK(said(window.get_status()).empty()); // and the refusal is answered
        CHECK(window.get_effect_takes_spread());
    }
    SECTION("a tick past the heads there are is nothing") {
        editor.toggleHead(2, false);
        editor.toggleHead(-1, false);
        CHECK(send().heads == 0);
        CHECK(said(window.get_status()).empty());
    }
    SECTION("the spread says what it does, in the effect's own words") {
        editor.setSpread(50.0f);
        CHECK(send().spread == Approx(0.5));
        CHECK(window.get_effect_spread() == Approx(50.0f));
        CHECK(said(window.get_spread_note()) ==
              "50%: each ticked head starts 25% of the move after the one before");
        editor.pickEffect(positionIn(takt4::dmx::kEffectKinds, EffectKind::Path));
        CHECK(window.get_effect_takes_spread());
        CHECK(said(window.get_spread_note()) ==
              "50%: each ticked head 25% of a turn behind the one before");
        editor.pickEffect(positionIn(takt4::dmx::kEffectKinds, EffectKind::Position));
        editor.setDuration("0");
        CHECK(said(window.get_spread_note()) ==
              "50%: a move with no time has nothing to stagger — give it a time over");
        editor.setSpread(250.0f);
        CHECK(send().spread == 1.0);
        editor.setSpread(-5.0f);
        CHECK(send().spread == 0.0);
    }
    SECTION("a fixture with fewer heads among them is said, and what misses it") {
        editor.setFixtureChosen("f-one", true);
        CHECK(said(window.get_fixtures_available()) == "reaches 2 fixtures, up to 2 heads");
        // Each fixture's own ticked heads are staggered, and here those are two and one: no one
        // number is true of both.
        editor.setSpread(50.0f);
        CHECK(said(window.get_spread_note()) ==
              "50%: staggered per fixture — they have different numbers of these heads");
        editor.toggleHead(0, false);
        CHECK(said(window.get_heads_note()) ==
              "1 of 2 fixtures have none of these heads: it does not reach them");
    }
    SECTION("aimed only at a fixture with one head, there is nothing to choose") {
        editor.setFixtureChosen("f-twin", false);
        editor.setFixtureChosen("f-one", true);
        CHECK_FALSE(window.get_effect_takes_heads());
        CHECK_FALSE(window.get_effect_takes_spread());
        CHECK(window.get_head_choices()->row_count() == 0);
        CHECK(said(window.get_fixtures_available()) == "reaches 1 fixture");
    }
    SECTION("a head is named only where every fixture calls it the same") {
        editor.setPatch({manyHeads("f-twin", 2), manyHeads("f-other", 2, true, "Yoke ")});
        editor.setFixtureChosen("f-other", true);
        CHECK(headTicks(editor) == std::vector<std::string>{"1 [x]", "2 [x]"});
        editor.setPatch({manyHeads("f-twin", 2, false)});
        CHECK(headTicks(editor) == std::vector<std::string>{"1 [x]", "2 [x]"});
        // A long name is cut at a character, never inside one, with an ellipsis: 26 bytes of
        // this one end inside the "Ü", so the cut steps back a byte.
        editor.setPatch({manyHeads("f-twin", 2, true, "Bewegungskopf Unterseite Ü ")});
        const std::string cut = headTicks(editor)[0];
        CHECK(cut == "1 · Bewegungskopf Unterseite … [x]");
        CHECK(takt4::io::isValidUtf8(cut));
        // Five heads are numbers only: names would not fit a row.
        editor.setPatch({manyHeads("f-twin", 5)});
        CHECK(headTicks(editor) ==
              std::vector<std::string>{"1 [x]", "2 [x]", "3 [x]", "4 [x]", "5 [x]"});
    }
}

TEST_CASE("a head's tick is clicked to leave it out, and clicked again to put it back",
          "[ui][trigger][dmx][heads]") {
    // The heads row by the pointer: what the test above proves through the controller's methods,
    // proved here through the markup — a click on a head's tick reaches that head.
    using takt4::dmx::EffectKind;
    using takt4::trigger::Message;
    Rig rig;
    RulesController editor(rig.runner, {});
    editor.setPatch({manyHeads("f-twin", 2)});
    const auto build = [&] {
        editor.setRules({});
        editor.add();
        editor.setAddress("/a");
        editor.pickSend(positionIn(takt4::trigger::kMessageKinds, Message::Kind::Dmx));
        editor.setFixtureChosen("f-twin", true);
        editor.pickEffect(positionIn(takt4::dmx::kEffectKinds, EffectKind::Position));
        editor.applyLayout(takt4::settings::MachineSettings{}); // a probe may have folded one
        editor.window().set_send_folded(false);
        editor.tick();
        Shown::settle();
    };
    build();
    const Shown shown(editor, 1400.0f);
    build();
    const auto heads = [&editor] { return editor.rules().front().dmx.heads; };
    const auto built = [&] {
        if (editor.rules().size() != 1) {
            return false;
        }
        const Rule::Config& rule = editor.rules().front();
        return rule.sendKind == Message::Kind::Dmx && rule.dmx.effect == EffectKind::Position &&
               rule.dmx.fixtures == std::vector<std::string>{"f-twin"} && rule.dmx.heads == 0 &&
               !editor.window().get_send_folded();
    };

    // Head 1's tick: the first click that leaves head 1 out. A click below the event log, outside
    // the platform's 900 x 520 window, closes whatever popup a miss opened.
    const Spot first = sweep(
        200.0f, 990.0f, 8.0f, 100.0f, 1300.0f, 4.0f,
        [&](float x, float y) {
            shown.click(x, y);
            return heads() == 0b10;
        },
        [&] {
            shown.click(990.0f, 1396.0f);
            if (!built()) {
                build();
            }
        });
    INFO("head 1's tick at " << first.x << ", " << first.y);
    REQUIRE(first.found());
    // Its middle: the sweep found its corner.
    const float x1 = first.x + 8.0f;
    const float y1 = first.y + 6.0f;
    shown.click(x1, y1);
    REQUIRE(heads() == 0b10);
    shown.click(x1, y1);
    CHECK(heads() == 0); // ticked back: every head

    // Head 2's, along the same row: unticking it leaves head 1 alone.
    float x2 = -1.0f;
    for (float x = x1 + 24.0f; x < 990.0f && x2 < 0.0f; x += 4.0f) {
        shown.click(x, y1);
        if (heads() == 0b01) {
            x2 = x;
        } else if (!built()) {
            build();
        }
    }
    INFO("head 2's tick at " << x2 << ", " << y1);
    REQUIRE(x2 > 0.0f);
    // With head 2 out, head 1's is the last tick: a click on it is refused, and says so.
    shown.click(x1, y1);
    CHECK(heads() == 0b01);
    CHECK(std::string(editor.window().get_status()) ==
          "A rule moves at least one head: tick another before unticking this one.");
}

TEST_CASE("sixteen heads are ticked on a grid, each click reaching its own head",
          "[ui][trigger][dmx][heads]") {
    // More than eight heads are laid out eight a row: a click on each tick must reach that head,
    // and no other — the grid is placed by hand, so its arithmetic is what is being proved.
    using takt4::dmx::EffectKind;
    using takt4::trigger::Message;
    Rig rig;
    RulesController editor(rig.runner, {});
    editor.setPatch({manyHeads("f-bar", 16)});
    const auto build = [&] {
        editor.setRules({});
        editor.add();
        editor.setAddress("/a");
        editor.pickSend(positionIn(takt4::trigger::kMessageKinds, Message::Kind::Dmx));
        editor.setFixtureChosen("f-bar", true);
        editor.pickEffect(positionIn(takt4::dmx::kEffectKinds, EffectKind::Position));
        editor.applyLayout(takt4::settings::MachineSettings{});
        editor.window().set_send_folded(false);
        editor.tick();
        Shown::settle();
    };
    build();
    const Shown shown(editor, 1400.0f);
    build();
    REQUIRE(editor.window().get_head_choices()->row_count() == 16);
    const auto heads = [&editor] { return editor.rules().front().dmx.heads; };
    constexpr std::uint32_t kAll = 0xFFFF;

    const Spot first = sweep(
        200.0f, 990.0f, 8.0f, 100.0f, 1300.0f, 4.0f,
        [&](float x, float y) {
            shown.click(x, y);
            return heads() == (kAll & ~std::uint32_t{1});
        },
        [&] {
            shown.click(990.0f, 1396.0f);
            if (editor.rules().size() != 1 || heads() != 0 ||
                editor.rules().front().dmx.effect != EffectKind::Position ||
                editor.window().get_send_folded()) {
                build();
            }
        });
    INFO("head 1's tick at " << first.x << ", " << first.y);
    REQUIRE(first.found());
    const float x0 = first.x + 6.0f;
    const float y0 = first.y + 6.0f;
    for (int k = 0; k < 16; ++k) {
        INFO("head " << k + 1);
        const float x = x0 + static_cast<float>(k % 8) * 52.0f;
        const float y = y0 + static_cast<float>(k / 8) * 28.0f;
        shown.click(x, y);
        CHECK(heads() == (kAll & ~(std::uint32_t{1} << k)));
        shown.click(x, y);
        CHECK(heads() == 0);
    }
}

TEST_CASE("a right-click puts each of the rule editor's sliders back to a new rule's, and does "
          "nothing anywhere else",
          "[ui][trigger][dmx][heads]") {
    // A right-click on any slider sets it back to its default.
    // Every slider of a rule is moved off what a new rule has, and the whole editor is
    // right-clicked on a grid: each slider must come back to a new rule's value, and nothing a
    // right-click lands on may change anything else. Two rules between them show every slider:
    // a path (size, spread) and a strobe (duty), each with B's confidence and probability.
    using takt4::dmx::EffectKind;
    using takt4::trigger::Message;
    const Rule::Config fresh;
    for (const EffectKind effect : {EffectKind::Path, EffectKind::Strobe}) {
        INFO("a " << takt4::dmx::labelOf(effect));
        Rig rig;
        RulesController editor(rig.runner, {});
        editor.setPatch({manyHeads("f-twin", 2)});
        const auto build = [&] {
            editor.setRules({});
            editor.add();
            editor.setAddress("/a");
            editor.pickSend(positionIn(takt4::trigger::kMessageKinds, Message::Kind::Dmx));
            editor.setFixtureChosen("f-twin", true);
            editor.pickEffect(positionIn(takt4::dmx::kEffectKinds, effect));
            editor.setConditionsOn(true);
            editor.setMinConfidence(0.6);
            editor.setProbability(0.4);
            editor.setDuty(20.0f);
            editor.setSize(20.0f);
            editor.setSpread(60.0f);
            editor.applyLayout(takt4::settings::MachineSettings{});
            editor.window().set_only_if_folded(false);
            editor.window().set_send_folded(false);
            editor.tick();
            Shown::settle();
        };
        build();
        const Shown shown(editor, 1400.0f);
        build();
        // Less its id, which every `add` makes afresh: a rule built again is the same rule here.
        const auto json = [](std::vector<Rule::Config> rules) {
            for (Rule::Config& rule : rules) {
                rule.id.clear();
            }
            return takt4::settings::rulesToJson(rules);
        };
        const std::string asBuilt = json(editor.rules());
        REQUIRE(editor.window().get_effect_takes_spread() == (effect == EffectKind::Path));

        std::set<std::string> reset;
        std::vector<std::string> wrong;
        // A 16 x 12 px grid: every slider is 24 px tall and wider than 100, and the smallest
        // thing a right-click could land on, a list row's x, is 20 px square. Finer, the sweep
        // took 96 s under ASan here, a third of CI's 300 s timeout on a far faster machine.
        for (float y = 40.0f; y < 1390.0f; y += 12.0f) {
            for (float x = 10.0f; x < 990.0f; x += 16.0f) {
                shown.rightClick(x, y);
                editor.tick();
                if (editor.rules().size() != 1) {
                    wrong.push_back("the rules changed" + atPoint(x, y));
                    build();
                    continue;
                }
                const Rule::Config now = editor.rules().front();
                const auto check = [&](const char* what, double value, double set, double was) {
                    if (value == Approx(set)) {
                        return;
                    }
                    if (value == Approx(was)) {
                        reset.insert(what);
                    } else {
                        wrong.push_back(std::string(what) + " to " + std::to_string(value) +
                                        atPoint(x, y));
                    }
                };
                check("confidence", now.conditions.minConfidence, 0.6,
                      fresh.conditions.minConfidence);
                check("probability", now.conditions.probability, 0.4, fresh.conditions.probability);
                if (effect == EffectKind::Strobe) {
                    check("duty", now.dmx.duty, 0.2, fresh.dmx.duty);
                } else {
                    check("size", now.dmx.size, 0.2, fresh.dmx.size);
                    check("spread", now.dmx.spread, 0.6, fresh.dmx.spread);
                }
                // And nothing else: the rule as built once the sliders are put back as set.
                Rule::Config same = now;
                same.conditions.minConfidence = 0.6;
                same.conditions.probability = 0.4;
                same.dmx.duty = 0.2;
                same.dmx.size = 0.2;
                same.dmx.spread = 0.6;
                if (json({same}) != asBuilt) {
                    wrong.push_back("the rule changed otherwise" + atPoint(x, y));
                }
                if (json(editor.rules()) != asBuilt || editor.window().get_only_if_folded() ||
                    editor.window().get_send_folded()) {
                    build();
                }
            }
        }
        INFO("wrong: " << (wrong.empty() ? std::string("nothing") : wrong.front()) << " ("
                       << wrong.size() << ")");
        CHECK(wrong.empty());
        if (effect == EffectKind::Strobe) {
            CHECK(reset == std::set<std::string>{"confidence", "duty", "probability"});
        } else {
            CHECK(reset == std::set<std::string>{"confidence", "probability", "size", "spread"});
        }
    }
}

TEST_CASE("a right-click on a colour picker's slider puts that one back to white's",
          "[ui][trigger][dmx]") {
    // A new colour is white: hue 0, no saturation, full brightness. Each of the picker's three
    // tracks, right-clicked, puts its own part of the colour back to white's and leaves the other
    // two as they were.
    Rig rig;
    RulesController editor(rig.runner, {});
    auto& window = editor.window();
    window.show();
    window.window().dispatch_scale_factor_change_event(1.0f);
    window.window().dispatch_resize_event(
        slint::LogicalSize({takt4::ui::kRulesWindowWidth, 1400.0f}));
    window.window().dispatch_window_active_changed_event(true);
    const auto buildRule = [&] {
        editor.setRules({});
        editor.add();
        editor.pickSend(
            positionIn(takt4::trigger::kMessageKinds, takt4::trigger::Message::Kind::Dmx));
        editor.pickEffect(positionIn(takt4::dmx::kEffectKinds, takt4::dmx::EffectKind::Color));
        // A palette: a new colour rule is one fixed colour until a second is added.
        editor.addPaletteColor();
        editor.setPaletteColor(0, 220.0f, 75.0f, 50.0f);
        editor.tick();
        editor.tick();
    };
    buildRule();
    REQUIRE(window.get_palette_shown());
    REQUIRE(editor.rules().front().dmx.color.values.size() > 1);
    const auto firstColor = [&] {
        return std::string(editor.rules().front().dmx.color.values.front().text());
    };
    const std::string set = firstColor();
    const auto click = [&window](float x, float y, slint::PointerEventButton button) {
        const slint::LogicalPosition at({x, y});
        window.window().dispatch_pointer_move_event(at);
        window.window().dispatch_pointer_press_event(at, button);
        window.window().dispatch_pointer_release_event(at, button);
        slint::platform::update_timers_and_animations();
    };
    float swatchX = 0.0f;
    float swatchY = 0.0f;
    for (float y = 300.0f; y < 900.0f && !editor.pickerOpen(); y += 8.0f) {
        for (float x = 380.0f; x < 700.0f; x += 16.0f) {
            click(x, y, slint::PointerEventButton::Left);
            if (editor.pickerOpen()) {
                swatchX = x;
                swatchY = y;
                break;
            }
            buildRule();
        }
    }
    REQUIRE(editor.pickerOpen());
    INFO("the swatch at " << swatchX << ", " << swatchY);

    // Right-clicked all over and round the picker (placed inside the platform's 520 px window,
    // wherever that puts it), opened again whenever a click outside it has closed it.
    const auto hsv = [](takt4::dmx::Color color) {
        double h = 0.0;
        double s = 0.0;
        double v = 0.0;
        takt4::dmx::toHsv(color, h, s, v);
        return std::array<double, 3>{h, s, v};
    };
    const std::array<double, 3> was = hsv(*takt4::dmx::parseColor(set));
    std::set<std::string> reset;
    std::vector<std::string> wrong;
    const std::size_t colors = window.get_palette()->row_count();
    // 12 px down a picker whose tracks are 24 px tall, 16 across: see the sweep above.
    for (float y = 0.0f; y < swatchY + 300.0f; y += 12.0f) {
        for (float x = std::max(0.0f, swatchX - 300.0f); x < swatchX + 300.0f; x += 16.0f) {
            if (!editor.pickerOpen()) {
                click(swatchX, swatchY, slint::PointerEventButton::Left);
            }
            click(x, y, slint::PointerEventButton::Right);
            editor.tick();
            if (window.get_palette()->row_count() != colors) {
                wrong.push_back("the palette changed" + atPoint(x, y));
                buildRule();
                continue;
            }
            if (firstColor() == set) {
                continue;
            }
            const std::array<double, 3> now = hsv(*takt4::dmx::parseColor(firstColor()));
            // One part at white's, the other two as they were — to a byte's rounding.
            const auto within = [](double a, double b, double by) { return std::abs(a - b) <= by; };
            if (within(now[0], 0.0, 2.0) && within(now[1], was[1], 0.02) &&
                within(now[2], was[2], 0.02)) {
                reset.insert("hue");
            } else if (within(now[1], 0.0, 0.01) && within(now[2], was[2], 0.02)) {
                reset.insert("sat"); // with no saturation there is no hue to keep
            } else if (within(now[2], 1.0, 0.01) && within(now[0], was[0], 2.0) &&
                       within(now[1], was[1], 0.02)) {
                reset.insert("bright");
            } else {
                wrong.push_back(firstColor() + atPoint(x, y));
            }
            editor.setPaletteColor(0, 220.0f, 75.0f, 50.0f);
            editor.tick();
        }
    }
    INFO("wrong: " << (wrong.empty() ? std::string("nothing") : wrong.front()) << " ("
                   << wrong.size() << ")");
    CHECK(wrong.empty());
    CHECK(reset == std::set<std::string>{"bright", "hue", "sat"});
}

// --- the Liberation preset ---------------------------------------------------------------------

namespace {

/// A rule editor whose Liberation prompt hands what it needs to the test, as the window controller
/// would take it: the zones go into the patch, and come back through `setPatch`.
struct LiberationEditor {
    Rig rig;
    RulesController editor{rig.runner, {}};
    std::optional<RulesController::RigSetup> asked;
    /// What adding costs, said before it goes on — as a window says a fixture import half done in
    /// the patch editor (`RulesController::RigNeeded`). Empty: it goes on at once.
    std::string cost;

    LiberationEditor() {
        editor.setRigNeeded([this](const RulesController::RigSetup& setup) {
            asked = setup;
            if (!cost.empty() && !setup.goAhead) {
                return cost;
            }
            editor.setPatch(setup.patch);
            return std::string{};
        });
    }

    /// The prompt's answers back where they start — what a probe that missed its box typed into
    /// whatever box it found instead.
    void resetAsk(int lasers) {
        editor.setLaserCount(lasers);
        editor.setLiberationHost("127.0.0.1");
        editor.setLiberationUniverse(1);
        editor.setLiberationAddress(1);
        for (int laser = 0; laser < 4; ++laser) {
            editor.setLaserClip(laser, false, "1-1");
            editor.setLaserClip(laser, true, "21-1");
        }
        editor.setLiberationMove(false);
        editor.setLiberationAmount(25);
        editor.setLiberationBars(4);
        Shown::settle();
    }
};

int indexIn(const auto& list, auto value) {
    return static_cast<int>(std::find(list.begin(), list.end(), value) - list.begin());
}

} // namespace

TEST_CASE("the Liberation preset asks first, then adds the lasers it was told",
          "[ui][trigger][liberation]") {
    // Choosing the Liberation preset asks how many lasers, and the rules come from the answers.
    // Driven as a person would: the menu, its entry, the boxes, ADD.
    LiberationEditor rig;
    RulesController& editor = rig.editor;
    auto& window = editor.window();
    const auto build = [&] {
        if (window.get_presets_open()) {
            window.window().dispatch_key_press_event(slint::SharedString("\x1b"));
            window.window().dispatch_key_release_event(slint::SharedString("\x1b"));
            Shown::settle();
        }
        if (editor.liberationOpen()) {
            editor.closeLiberation();
        }
        editor.setRules({});
        editor.tick();
        Shown::settle();
    };
    build();
    const Shown shown(editor);
    build();

    // The menu at the foot of the list, and in it the entry that opens the prompt: every other one
    // adds a rig there and then.
    const Spot menu = sweep(
        40.0f, 240.0f, 40.0f, 690.0f, 760.0f, 4.0f,
        [&](float x, float y) {
            shown.click(x, y);
            return window.get_presets_open();
        },
        [&] {
            if (window.get_presets_open() || !editor.rules().empty()) {
                build();
            }
        });
    REQUIRE(menu.found());
    float entryY = -1.0f;
    for (float y = 20.0f; y < 860.0f && entryY < 0.0f; y += 6.0f) {
        if (y > menu.y - 20.0f && y < menu.y + 20.0f) {
            continue;
        }
        shown.click(menu.x, menu.y);
        shown.click(menu.x, y);
        if (editor.liberationOpen()) {
            entryY = y;
        } else {
            build();
        }
    }
    INFO("the Liberation entry at " << entryY);
    REQUIRE(entryY >= 0.0f);
    CHECK(window.get_liberation_open());
    CHECK_FALSE(window.get_presets_open());
    CHECK(editor.rules().empty()); // asking is not adding
    CHECK_FALSE(rig.asked.has_value());

    const auto reopen = [&](int lasers) {
        if (!editor.rules().empty() || rig.asked) {
            editor.setRules({}); // a probe that found ADD
            editor.setPatch({});
            rig.asked.reset();
        }
        if (!editor.liberationOpen()) {
            editor.openLiberation(); // a probe that found CANCEL, or an Escape
        }
        rig.resetAsk(lasers);
    };
    rig.resetAsk(1);

    // "lasers": 2, typed into its box.
    const Spot lasers = sweep(
        150.0f, 330.0f, 20.0f, 250.0f, 370.0f, 6.0f,
        [&](float x, float y) {
            shown.click(x, y);
            shown.clearBox();
            shown.type("2");
            shown.enter();
            return editor.liberationAsk().lasers == 2;
        },
        [&] {
            if (editor.liberationAsk().lasers != 2 || !editor.liberationOpen()) {
                reopen(1);
            }
        });
    INFO("lasers box" << atPoint(lasers.x, lasers.y));
    REQUIRE(lasers.found());
    REQUIRE(window.get_lasers()->row_count() == 2);

    // Liberation's port, beside its IP: 7000, typed into its box. Before the clips, since a miss
    // here resets them.
    const Spot port = sweep(
        560.0f, 780.0f, 20.0f, 250.0f, 330.0f, 6.0f,
        [&](float x, float y) {
            shown.click(x, y);
            shown.clearBox();
            shown.type("7000");
            shown.enter();
            return editor.liberationAsk().port == 7000;
        },
        [&] {
            if (editor.liberationAsk().port != 7000 || !editor.liberationOpen() ||
                editor.liberationAsk().lasers != 2) {
                editor.setLiberationPort(6454);
                reopen(2);
            }
        });
    INFO("port box" << atPoint(port.x, port.y));
    REQUIRE(port.found());
    CHECK(window.get_liberation_port() == 7000);
    // And what to do in Liberation says so, since it is not the port Liberation starts on.
    CHECK(std::string(window.get_liberation_instructions()).find("port 7000") != std::string::npos);

    // Laser 2's clips end at 9-4: the "to" box of the second row.
    const Spot to = sweep(
        330.0f, 460.0f, 20.0f, 370.0f, 470.0f, 6.0f,
        [&](float x, float y) {
            shown.click(x, y);
            shown.clearBox();
            shown.type("9-4");
            shown.enter();
            return editor.liberationAsk().to[1] == "9-4";
        },
        [&] {
            if (editor.liberationAsk().to[1] != "9-4" || !editor.liberationOpen()) {
                reopen(2);
            }
        });
    INFO("laser 2's to box" << atPoint(to.x, to.y));
    REQUIRE(to.found());
    CHECK(std::string(window.get_lasers()->row_data(1)->clips) == "44 clips");
    CHECK(std::string(window.get_liberation_problem()).empty());

    // ADD.
    const Spot add = sweep(
        780.0f, 920.0f, 20.0f, 620.0f, 760.0f, 6.0f,
        [&](float x, float y) {
            shown.click(x, y);
            return !editor.rules().empty();
        },
        [] {});
    INFO("add" << atPoint(add.x, add.y));
    REQUIRE(add.found());

    CHECK_FALSE(editor.liberationOpen());
    CHECK_FALSE(window.get_liberation_open());
    // The zones, by whoever owns the patch and the outputs.
    REQUIRE(rig.asked.has_value());
    CHECK(rig.asked->artNetHost == "127.0.0.1");
    CHECK(rig.asked->artNetPort == 7000);
    REQUIRE(rig.asked->patch.size() == 2);
    for (std::size_t laser = 0; laser < 2; ++laser) {
        const takt4::dmx::Fixture& zone = rig.asked->patch[laser];
        CHECK(takt4::dmx::liberation::isZone(zone));
        CHECK(zone.universe == 0);
        CHECK(zone.address == 1 + 32 * laser);
    }
    // And a clip rule a laser, aimed at its own zone, on the stagger.
    REQUIRE(editor.rules().size() == 2);
    const Rule::Config& first = editor.rules()[0];
    const Rule::Config& second = editor.rules()[1];
    CHECK(first.dmx.effect == takt4::dmx::EffectKind::Clip);
    CHECK(first.dmx.fixtures == std::vector<std::string>{rig.asked->patch[0].id});
    CHECK(second.dmx.fixtures == std::vector<std::string>{rig.asked->patch[1].id});
    CHECK(first.trigger == Trigger::Beat);
    CHECK(first.every == 1);
    CHECK(second.trigger == Trigger::Beat);
    CHECK(second.every == 2);
    CHECK(first.dmx.clip.low == 6);
    CHECK(first.dmx.clip.high == 106);
    CHECK(second.dmx.clip.low == 6);
    CHECK(second.dmx.clip.high == takt4::dmx::liberation::indexOf({9, 4}));
    // On the output thread too, aimed at fixtures it has.
    CHECK(rig.rig.runner.triggers().ruleCount() == 2);
    CHECK(std::string(window.get_status()).find("Added 2 lasers") != std::string::npos);

    // And the keyboard is the window's again: the prompt took its focus with it when it went, and
    // Escape — PANIC — reached nothing until something was clicked.
    REQUIRE_FALSE(rig.rig.runner.panicked());
    shown.escape();
    CHECK(rig.rig.runner.panicked());
}

TEST_CASE("Escape closes the Liberation prompt without adding anything or panicking",
          "[ui][trigger][liberation]") {
    LiberationEditor rig;
    RulesController& editor = rig.editor;
    editor.tick();
    const Shown shown(editor);
    editor.openLiberation();
    Shown::settle();
    REQUIRE(editor.window().get_liberation_open());

    shown.escape();
    CHECK_FALSE(editor.liberationOpen());
    CHECK_FALSE(editor.window().get_liberation_open());
    CHECK(editor.rules().empty());
    CHECK_FALSE(rig.rig.runner.panicked());

    SECTION("from inside a box: the first Escape leaves the box, the second the prompt") {
        editor.openLiberation();
        Shown::settle();
        // The IP box, found by typing into it.
        const Spot host = sweep(
            420.0f, 600.0f, 20.0f, 250.0f, 370.0f, 6.0f,
            [&](float x, float y) {
                shown.click(x, y);
                shown.clearBox();
                shown.type("10.0.0.5");
                return editor.liberationAsk().host == "10.0.0.5";
            },
            [&] {
                if (editor.liberationAsk().host != "10.0.0.5") {
                    if (!editor.liberationOpen()) {
                        editor.openLiberation();
                    }
                    rig.resetAsk(1);
                }
            });
        INFO("IP box" << atPoint(host.x, host.y));
        REQUIRE(host.found());
        REQUIRE(editor.liberationOpen());
        shown.escape();
        shown.escape();
        CHECK_FALSE(editor.liberationOpen());
        CHECK_FALSE(rig.rig.runner.panicked());
        CHECK(editor.rules().empty());
    }
}

TEST_CASE("the Liberation prompt names a fixture in the way and adds nothing until it is moved",
          "[ui][trigger][liberation]") {
    LiberationEditor rig;
    RulesController& editor = rig.editor;
    takt4::dmx::Fixture par = takt4::dmx::fixtureFromMode("Bedroom RGB", 1, 0, 40);
    par.id = "f-par";
    editor.setPatch({par});
    editor.openLiberation();
    editor.setLaserCount(2);

    const std::string problem(editor.window().get_liberation_problem());
    CHECK(problem.find("laser 2") != std::string::npos);
    CHECK(problem.find("Bedroom RGB") != std::string::npos);
    editor.addLiberation();
    CHECK(editor.liberationOpen());
    CHECK(editor.rules().empty());
    CHECK_FALSE(rig.asked.has_value());

    // Liberation's universe 2, which is takt4's 1, and the way is clear.
    editor.setLiberationUniverse(2);
    CHECK(std::string(editor.window().get_liberation_problem()).empty());
    CHECK(std::string(editor.window().get_liberation_takt4_universe()).find("universe 1") !=
          std::string::npos);
    editor.addLiberation();
    REQUIRE(rig.asked.has_value());
    REQUIRE(rig.asked->patch.size() == 3);
    CHECK(rig.asked->patch[0].id == "f-par"); // left where it was
    CHECK(rig.asked->patch[1].universe == 1);
    CHECK(rig.asked->patch[2].universe == 1);
    CHECK(editor.rules().size() == 2);
}

TEST_CASE("a Liberation clip's chips read and show clips as Liberation names them",
          "[ui][trigger][liberation]") {
    LiberationEditor rig;
    RulesController& editor = rig.editor;
    editor.add();
    editor.pickSend(indexIn(takt4::trigger::kMessageKinds, takt4::trigger::Message::Kind::Dmx));
    editor.pickEffect(indexIn(takt4::dmx::kEffectKinds, takt4::dmx::EffectKind::Clip));
    const auto chip = [&editor](std::size_t at) {
        const auto rows = editor.window().get_slots();
        REQUIRE(rows->row_count() == 2);
        return *rows->row_data(at);
    };
    const auto clip = [&editor]() -> const takt4::trigger::Generator::Config& {
        return editor.rules().front().dmx.clip;
    };

    // A clip, then its intensity; no fade, no curve — a clip is a switch.
    CHECK(std::string(chip(0).label) == "clip");
    CHECK(chip(0).is_clip);
    CHECK(std::string(chip(0).range) == "1-1 to 21-1");
    CHECK(std::string(chip(1).label) == "dimmer");
    CHECK_FALSE(chip(1).is_clip);
    CHECK_FALSE(editor.window().get_effect_takes_duration());
    CHECK_FALSE(editor.window().get_effect_takes_curve());
    CHECK(editor.window().get_effect_takes_clip());

    editor.setSlotRange(0, "3-0 to 5-4");
    CHECK(clip().low == 15);
    CHECK(clip().high == 29);
    CHECK(std::string(chip(0).range) == "3-0 to 5-4");
    // A range is two clips: one written the way a number range is, is refused and said so.
    editor.setSlotRange(0, "3 - 5");
    CHECK(editor.window().get_status_is_error());
    CHECK(clip().low == 15);

    // One clip: the first of the range until another is typed.
    editor.pickSlotKind(0, indexIn(takt4::trigger::kGeneratorKinds, GeneratorKind::Fixed));
    CHECK(std::string(chip(0).fixed) == "3-0");
    editor.setSlotFixed(0, "21-1");
    CHECK(clip().fixed.asInt() == 106);
    CHECK(std::string(chip(0).fixed) == "21-1");
    editor.setSlotFixed(0, "21-9");
    CHECK(editor.window().get_status_is_error());
    CHECK(clip().fixed.asInt() == 106);

    // A list of them, in the order typed.
    editor.pickSlotKind(0, indexIn(takt4::trigger::kGeneratorKinds, GeneratorKind::Shuffle));
    editor.setSlotValues(0, "3-1, 7-2");
    REQUIRE(clip().values.size() == 2);
    CHECK(clip().values[0].asInt() == 16);
    CHECK(clip().values[1].asInt() == 37);
    CHECK(clip().pool == Pool::List);
    CHECK(std::string(chip(0).values) == "3-1, 7-2");
    editor.setSlotValues(0, "3-1, nope");
    CHECK(editor.window().get_status_is_error());
    CHECK(clip().values.size() == 2);

    // Nothing that computes a number is a clip.
    editor.pickSlotKind(0, indexIn(takt4::trigger::kGeneratorKinds, GeneratorKind::Live));
    CHECK(clip().kind == GeneratorKind::Shuffle);

    // Aimed at a lamp, it says it reaches nothing.
    takt4::dmx::Fixture par = takt4::dmx::fixtureFromMode("par", 1, 0, 1);
    par.id = "f-par";
    editor.setPatch({par});
    editor.setFixtureChosen("f-par", true);
    CHECK(std::string(editor.window().get_effect_clip_note()).find("reaches nothing") !=
          std::string::npos);
    // And beside a zone, that it misses the lamp.
    takt4::dmx::Fixture zone = takt4::dmx::liberation::zone("laser", 0, 10);
    zone.id = "f-zone";
    editor.setPatch({par, zone});
    editor.setFixtureChosen("f-zone", true);
    CHECK(std::string(editor.window().get_effect_clip_note()).find("1 of 2") != std::string::npos);
}

TEST_CASE("ticking list on a laser clip shows the clips of its range, and an empty list is refused",
          "[ui][trigger][liberation]") {
    // The list was seeded from the range only up to 64 values, and the default clip range is 101
    // clips: ticking "list" committed an empty list, which drew clip 0-0 at every fire. And a list
    // typed empty was taken as one.
    LiberationEditor rig;
    RulesController& editor = rig.editor;
    editor.add();
    editor.pickSend(indexIn(takt4::trigger::kMessageKinds, takt4::trigger::Message::Kind::Dmx));
    editor.pickEffect(indexIn(takt4::dmx::kEffectKinds, takt4::dmx::EffectKind::Clip));
    const auto clip = [&editor]() -> const takt4::trigger::Generator::Config& {
        return editor.rules().front().dmx.clip;
    };
    editor.pickSlotKind(0, indexIn(takt4::trigger::kGeneratorKinds, GeneratorKind::Shuffle));
    REQUIRE(clip().pool == Pool::Range);
    const int span = clip().high - clip().low + 1;
    REQUIRE(span > 64);

    editor.setSlotPool(0, true);
    CHECK(clip().pool == Pool::List);
    REQUIRE(clip().values.size() == static_cast<std::size_t>(span));
    CHECK(clip().values.front().asInt() == clip().low);
    CHECK(clip().values.back().asInt() == clip().high);

    editor.setSlotValues(0, "3-1, 7-2");
    REQUIRE(clip().values.size() == 2);
    editor.setSlotValues(0, "  ,  ");
    CHECK(editor.window().get_status_is_error());
    CHECK(clip().values.size() == 2); // kept, not emptied
    editor.setSlotValues(0, "");
    CHECK(clip().values.size() == 2);
}

TEST_CASE("the Liberation prompt's add, pressed again after it has said what adding costs, adds",
          "[ui][trigger][liberation]") {
    // A fixture import half done in the patch editor is dropped by the patch ADD lays. ADD says so
    // first and adds nothing — and stays a button that can be pressed: said as a problem, it was
    // switched off with it, and "add again" could not be done.
    LiberationEditor rig;
    rig.cost = "Adding drops the fixture import half done in the patch editor.";
    RulesController& editor = rig.editor;
    auto& window = editor.window();
    const Shown shown(editor);
    const auto ask = [&] {
        if (!editor.liberationOpen()) {
            editor.openLiberation(); // a probe that found CANCEL
        }
        rig.resetAsk(1);
    };
    ask();

    // ADD, found by what its first press does: the cost said, nothing added.
    const Spot add = sweep(
        700.0f, 960.0f, 10.0f, 520.0f, 800.0f, 6.0f,
        [&](float x, float y) {
            shown.click(x, y);
            return !std::string(window.get_liberation_warning()).empty();
        },
        ask);
    INFO("add" << atPoint(add.x, add.y));
    REQUIRE(add.found());
    CHECK(std::string(window.get_liberation_warning()) == rig.cost);
    CHECK(std::string(window.get_liberation_problem()).empty());
    CHECK(editor.liberationOpen());
    CHECK(editor.rules().empty());
    REQUIRE(rig.asked.has_value());
    CHECK_FALSE(rig.asked->goAhead);

    // Pressed again, where it was: it goes on.
    shown.click(add.x, add.y);
    CHECK_FALSE(editor.liberationOpen());
    CHECK(editor.rules().size() == 1);
    REQUIRE(rig.asked.has_value());
    CHECK(rig.asked->goAhead);
    CHECK(std::string(window.get_liberation_warning()).empty());

    SECTION("and the prompt opened again says it again before adding") {
        editor.openLiberation();
        rig.resetAsk(1);
        rig.asked.reset();
        shown.click(add.x, add.y);
        CHECK(editor.liberationOpen());
        CHECK(editor.rules().size() == 1);
        REQUIRE(rig.asked.has_value());
        CHECK_FALSE(rig.asked->goAhead);
    }
}

TEST_CASE("a rule added after one is deleted never takes its id", "[ui][trigger]") {
    // Rule ids were counted from the rules there were: delete rule3, add a rule, and it was
    // "rule3" — and a control surface's button aimed at the old one drove the new one. Random
    // now, as an output's and a fixture's are, and still a legal OSC address segment.
    Rig rig;
    RulesController editor(rig.runner, {});
    editor.add();
    editor.add();
    editor.add();
    REQUIRE(editor.rules().size() == 3);
    std::set<std::string> ids;
    for (const Rule::Config& rule : editor.rules()) {
        INFO(rule.id);
        CHECK(rule.id.size() == 10);
        CHECK(rule.id.rfind("r-", 0) == 0);
        CHECK(takt4::output::addressIsLegal("/" + rule.id));
        ids.insert(rule.id);
    }
    CHECK(ids.size() == 3);

    const std::string gone = editor.rules().back().id;
    editor.pick(2);
    editor.remove();
    REQUIRE(editor.rules().size() == 2);
    editor.add();
    REQUIRE(editor.rules().size() == 3);
    CHECK(editor.rules().back().id != gone);
    CHECK(ids.count(editor.rules().back().id) == 0);
}

TEST_CASE("a palette swatch's picker opens on its own rule's colour after another rule's moved",
          "[ui][trigger][dmx]") {
    // The palette's pickers hold where their sliders were dragged (`pickedPalette_`), as the slot
    // pickers do, and were not let go of with the rows: picking another rule opened its first
    // swatch's picker on the hue, saturation and brightness the last rule's was dragged to.
    Rig rig;
    RulesController editor(rig.runner, {});
    const auto paletteRule = [&editor] {
        editor.add();
        editor.pickSend(
            positionIn(takt4::trigger::kMessageKinds, takt4::trigger::Message::Kind::Dmx));
        editor.pickEffect(positionIn(takt4::dmx::kEffectKinds, takt4::dmx::EffectKind::Color));
        editor.addPaletteColor(); // a fixed color becomes a palette, which is what has swatches
        editor.tick();
    };
    paletteRule();
    paletteRule();
    REQUIRE(editor.rules().size() == 2);
    const auto palette = editor.window().get_palette();

    editor.pick(0);
    editor.tick();
    REQUIRE(palette->row_count() > 0);
    editor.setPaletteColor(0, 200.0f, 30.0f, 40.0f);
    editor.tick();
    REQUIRE(palette->row_data(0)->hue == Approx(200.0f));

    editor.pick(1);
    editor.tick();
    REQUIRE(palette->row_count() > 0);
    const auto own = takt4::dmx::parseColor(editor.rules()[1].dmx.color.values[0].text());
    REQUIRE(own.has_value());
    double hue = 0.0;
    double saturation = 1.0;
    double value = 1.0;
    takt4::dmx::toHsv(*own, hue, saturation, value);
    const auto row = *palette->row_data(0);
    INFO("the picker opened on " << row.hue << ", " << row.sat << ", " << row.val);
    CHECK(row.hue == Approx(hue).margin(0.5));
    CHECK(row.sat == Approx(saturation * 100.0).margin(0.5));
    CHECK(row.val == Approx(value * 100.0).margin(0.5));
}

TEST_CASE("a rule's reach counts only the fixtures in the show", "[ui][trigger][dmx]") {
    // A fixture the patch editor has left out of the show is sent nothing, and was counted as
    // reached: a rule aimed at it and nothing else said it reached a fixture.
    using takt4::trigger::Message;
    Rig rig;
    RulesController editor(rig.runner, {});
    editor.setTargets(oneOfEach());
    takt4::dmx::Fixture in = takt4::dmx::fixtureFromMode("wash L", 1, 0, 1);
    in.id = "f-in";
    takt4::dmx::Fixture out = takt4::dmx::fixtureFromMode("wash R", 1, 0, 4);
    out.id = "f-out";
    out.enabled = false;
    editor.setPatch({in, out});
    editor.add();
    editor.pickSend(positionIn(takt4::trigger::kMessageKinds, Message::Kind::Dmx));
    editor.setFixtureChosen("f-in", true);
    editor.setFixtureChosen("f-out", true);
    auto& window = editor.window();
    const auto said = [&window] { return std::string(window.get_fixtures_available()); };

    CHECK(said() == "reaches 1 fixture, 1 left out");
    CHECK_FALSE(window.get_fixtures_reaches_nothing());

    editor.setFixtureChosen("f-in", false);
    CHECK(said() == "its fixtures are left out of the show");
    CHECK(window.get_fixtures_reaches_nothing());

    // Back in the show, it is reached.
    out.enabled = true;
    editor.setPatch({in, out});
    CHECK(said() == "reaches 1 fixture");
    CHECK_FALSE(window.get_fixtures_reaches_nothing());
}

namespace {

using takt4::control::ControlAction;
using takt4::control::ControlTarget;
using takt4::control::MidiBinding;
using takt4::control::MidiEvent;

/// A MIDI control input for the editor's E, listening as far as `deliver` and `stop` can tell with
/// no port behind it — the test sandbox opens none.
struct Pads {
    explicit Pads(Rig& rig)
        : control(*rig.engine, hub, takt4::control::MidiControl::Config{}, &rig.runner) {}
    takt4::midi::MidiInputHub hub{[] { return std::int64_t{0}; }};
    takt4::control::MidiControl control;
};

MidiEvent pad(std::uint8_t number, std::uint8_t velocity) {
    MidiEvent event;
    event.kind = MidiEvent::Kind::Note;
    event.channel = 10;
    event.number = number;
    event.value = velocity;
    return event;
}

std::vector<RemoteRow> remoteRows(RulesController& editor) {
    std::vector<RemoteRow> rows;
    const auto model = editor.window().get_remote_rows();
    for (std::size_t i = 0; i < model->row_count(); ++i) {
        rows.push_back(*model->row_data(i));
    }
    return rows;
}

bool boundTo(const takt4::control::MidiControl& control, const std::string& id) {
    const std::vector<MidiBinding> bindings = control.bindings();
    return std::any_of(bindings.begin(), bindings.end(),
                       [&id](const MidiBinding& binding) { return binding.target.rule == id; });
}

} // namespace

TEST_CASE("a pad learned in a rule's own section drives that rule, and goes with it",
          "[ui][trigger][midi]") {
    // Binding a rule to a MIDI control was in the model with nothing on screen to ask for it: a
    // gesture says which pad, never which rule, so only the editor showing the rule can arm it.
    Rig rig;
    Pads pads(rig);
    RulesController editor(rig.runner, {});
    editor.setMidiControl(&pads.control);
    editor.add();
    const std::string id = editor.rules().front().id;
    const ControlTarget enabled(ControlAction::RuleEnable, id);
    editor.tick();

    // The rows: what each binds, in the editor's own words. Not "rate": a MIDI control sends a
    // rule 0 or 1, and a rate of 0 or 1 is no fader.
    std::vector<RemoteRow> rows = remoteRows(editor);
    REQUIRE(rows.size() == 7);
    CHECK(std::string(rows[0].label) == "enabled while held");
    CHECK(std::string(rows[1].label) == "turn on or off");
    CHECK(std::string(rows[2].label) == "switch to this one");
    CHECK(std::string(rows[3].label) == "muted while held");
    CHECK(std::string(rows[4].label) == "\xC3\xB7"
                                        "2 faster");
    CHECK(std::string(rows[5].label) == "\xC3\x97"
                                        "2 slower");
    CHECK(std::string(rows[6].label) == "rate as written");
    for (const RemoteRow& row : rows) {
        CHECK(std::string(row.reading) == "not bound");
        CHECK(row.words);
        CHECK_FALSE(row.bound);
    }
    CHECK(std::string(editor.window().get_remote_summary()) == "no MIDI control bound");
    // The OSC addresses, said once, with this rule's id in them.
    CHECK(std::string(editor.window().get_remote_osc()).find("/takt4/ctl/rule/" + id + "/") !=
          std::string::npos);

    // No MIDI input listening: nothing is armed, and the section says so.
    CHECK_FALSE(editor.window().get_remote_midi_on());
    editor.learnRemote(0);
    CHECK_FALSE(pads.control.learning().has_value());

    pads.control.listenWithoutPort();
    editor.tick();
    CHECK(editor.window().get_remote_midi_on());
    editor.learnRemote(0);
    REQUIRE(pads.control.learning() == enabled);
    editor.tick();
    rows = remoteRows(editor);
    CHECK(rows[0].armed);
    CHECK(rows[0].words);
    CHECK(std::string(rows[0].reading) == "waiting for a control\xE2\x80\xA6");

    // LEARN again gives up; once more arms it again.
    editor.learnRemote(0);
    CHECK_FALSE(pads.control.learning().has_value());
    editor.learnRemote(0);
    REQUIRE(pads.control.learning() == enabled);

    // The pad: bound on its press, and its release swallowed — learning a pad does not work it.
    CHECK(pads.control.dispatch(pad(36, 100)));
    CHECK(pads.control.dispatch(pad(36, 0)));
    editor.tick();
    rows = remoteRows(editor);
    CHECK_FALSE(rows[0].armed);
    CHECK(rows[0].bound);
    CHECK_FALSE(rows[0].words);
    CHECK(std::string(rows[0].reading) == "note 36 ch 10");
    CHECK(std::string(editor.window().get_remote_summary()) == "enabled while held: note 36 ch 10");
    REQUIRE(editor.rules().front().enabled);

    // And it works the rule: held, it is on; let go, it is off — a rule switched by a pad.
    CHECK(pads.control.dispatch(pad(36, 0)));
    editor.tick();
    CHECK_FALSE(editor.rules().front().enabled);
    CHECK(pads.control.dispatch(pad(36, 90)));
    editor.tick();
    CHECK(editor.rules().front().enabled);

    SECTION("FORGET lets the pad go, and it works the rule no more") {
        editor.forgetRemote(0);
        editor.tick();
        CHECK(std::string(remoteRows(editor)[0].reading) == "not bound");
        CHECK_FALSE(remoteRows(editor)[0].bound);
        CHECK_FALSE(boundTo(pads.control, id));
        CHECK_FALSE(pads.control.dispatch(pad(36, 0)));
        editor.tick();
        CHECK(editor.rules().front().enabled);
    }

    SECTION("a pad that latches: on with one press, off with the next") {
        editor.learnRemote(1);
        CHECK(pads.control.dispatch(pad(82, 127)));
        CHECK(pads.control.dispatch(pad(82, 0)));
        editor.tick();
        CHECK(std::string(remoteRows(editor)[1].reading) == "note 82 ch 10");
        CHECK(editor.rules().front().enabled);
        for (const bool on : {false, true, false}) {
            CHECK(pads.control.dispatch(pad(82, 127)));
            editor.tick();
            CHECK(editor.rules().front().enabled == on);
            CHECK(pads.control.dispatch(pad(82, 0)));
            editor.tick();
            CHECK(editor.rules().front().enabled == on); // let go of, and it stays
        }
        // Switched on in the editor, the next press turns it off: it goes by how the rule is.
        editor.setEnabled(true);
        CHECK(pads.control.dispatch(pad(82, 127)));
        editor.tick();
        CHECK_FALSE(editor.rules().front().enabled);
    }

    SECTION("pads that switch between rules leave one of them on, and others alone") {
        editor.add();
        editor.add();
        editor.add();
        for (int row = 0; row < 3; ++row) {
            editor.pick(row);
            editor.learnRemote(2);
            CHECK(pads.control.dispatch(pad(static_cast<std::uint8_t>(82 + row), 127)));
            CHECK(pads.control.dispatch(pad(static_cast<std::uint8_t>(82 + row), 0)));
        }
        const auto on = [&editor] {
            editor.tick();
            std::string which;
            for (const auto& rule : editor.rules()) {
                which += rule.enabled ? '1' : '0';
            }
            return which;
        };
        CHECK(on() == "1111");
        CHECK(pads.control.dispatch(pad(83, 127)));
        CHECK(on() == "0101"); // the fourth has no such pad
        CHECK(pads.control.dispatch(pad(83, 0)));
        CHECK(pads.control.dispatch(pad(83, 127)));
        CHECK(on() == "0101"); // pressed again: as it is
        CHECK(pads.control.dispatch(pad(84, 127)));
        CHECK(on() == "0011");
    }

    SECTION("another rule shown gives up a learn armed for this one") {
        editor.learnRemote(3);
        REQUIRE(pads.control.learning() == ControlTarget(ControlAction::RuleMute, id));
        editor.add();
        editor.tick();
        CHECK_FALSE(pads.control.learning().has_value());
        // A pad pressed now is bound to nothing: no rule nobody is looking at gets it.
        CHECK_FALSE(pads.control.dispatch(pad(40, 100)));
        CHECK_FALSE(boundTo(pads.control, editor.rules().back().id));
    }

    SECTION("closing the editor gives up a learn armed in it") {
        editor.show();
        editor.learnRemote(1);
        REQUIRE(pads.control.learning().has_value());
        editor.hide();
        CHECK_FALSE(pads.control.learning().has_value());
    }

    SECTION("a learn armed when the MIDI input stops listening is given up") {
        // Its LEARN goes off with the port, so nothing on screen could give it up otherwise, and
        // the row would wait for a control that cannot come.
        editor.learnRemote(1);
        REQUIRE(pads.control.learning().has_value());
        pads.control.stop();
        editor.tick();
        CHECK_FALSE(pads.control.learning().has_value());
        CHECK_FALSE(editor.window().get_remote_midi_on());
        CHECK_FALSE(remoteRows(editor)[1].armed);
    }

    SECTION("the main window's learn is not the editor's to give up") {
        pads.control.learn(ControlAction::Tap);
        editor.add();
        editor.tick();
        CHECK(pads.control.learning() == ControlTarget(ControlAction::Tap));
    }

    SECTION("deleting the rule forgets its pads, and a rule given its id later has none") {
        editor.learnRemote(1);
        CHECK(pads.control.dispatch(pad(37, 100)));
        REQUIRE(boundTo(pads.control, id));
        editor.pick(0);
        editor.remove();
        CHECK(editor.rules().empty());
        CHECK_FALSE(boundTo(pads.control, id));
        CHECK_FALSE(pads.control.dispatch(pad(36, 100)));
    }
}

TEST_CASE("a rule's pad is learned and forgotten with the section's own buttons",
          "[ui][trigger][midi]") {
    // The buttons themselves, found where the picture puts them: a pick the controller takes
    // proves the controller, not the markup.
    Rig rig;
    Pads pads(rig);
    pads.control.listenWithoutPort();
    RulesController editor(rig.runner, {});
    editor.setMidiControl(&pads.control);
    editor.add();
    const std::string id = editor.rules().front().id;
    const ControlTarget enabled(ControlAction::RuleEnable, id);
    // A, C and D folded and E open, so E is where its picture is, near the top.
    editor.toggleFold(0);
    editor.toggleFold(2);
    editor.toggleFold(3);
    editor.toggleFold(5);
    REQUIRE(editor.window().get_only_if_folded());
    REQUIRE_FALSE(editor.window().get_remote_folded());
    editor.tick();
    const Shown shown(editor);
    editor.tick();

    // LEARN on the first row: the first click that arms it.
    const Spot learn = sweep(
        560.0f, 760.0f, 8.0f, 270.0f, 640.0f, 6.0f,
        [&](float x, float y) {
            shown.click(x, y);
            editor.tick();
            return pads.control.learning() == enabled;
        },
        [&] {
            pads.control.cancelLearn();
            editor.tick();
        });
    REQUIRE(learn.found());
    INFO("LEARN at " << learn.x << ", " << learn.y);
    shown.click(learn.x, learn.y);
    editor.tick();
    REQUIRE(pads.control.learning() == enabled);
    CHECK(remoteRows(editor)[0].armed);
    // Clicked again, it gives up.
    shown.click(learn.x, learn.y);
    editor.tick();
    CHECK_FALSE(pads.control.learning().has_value());
    // And armed, the pad pressed is bound.
    shown.click(learn.x, learn.y);
    editor.tick();
    REQUIRE(pads.control.dispatch(pad(36, 100)));
    editor.tick();
    REQUIRE(boundTo(pads.control, id));

    // FORGET, on the same row to the right: the first click that lets the pad go. Bound again
    // after every miss, so each probe has something to forget.
    const Spot forget = sweep(
        learn.x + 40.0f, learn.x + 220.0f, 8.0f, learn.y - 4.0f, learn.y + 6.0f, 4.0f,
        [&](float x, float y) {
            shown.click(x, y);
            editor.tick();
            return !boundTo(pads.control, id);
        },
        [&] {
            if (!boundTo(pads.control, id)) {
                (void)pads.control.bind(MidiBinding{MidiEvent::Kind::Note, 10, 36, enabled});
            }
            editor.tick();
        });
    REQUIRE(forget.found());
    shown.click(forget.x, forget.y);
    editor.tick();
    CHECK_FALSE(boundTo(pads.control, id));
    CHECK(std::string(remoteRows(editor)[0].reading) == "not bound");
    // A FORGET with nothing bound is switched off: a click there forgets nothing and arms nothing.
    shown.click(forget.x, forget.y);
    editor.tick();
    CHECK_FALSE(pads.control.learning().has_value());
}

TEST_CASE("a color or a movement aimed where it cannot act says it reaches nothing", "[ui][dmx]") {
    // "reaches 2 fixtures" was said of a color swept over dimmers and of a movement aimed at pars,
    // which did nothing: the line counts what the effect can act on (`dmx::effectReaches`).
    Rig rig;
    std::vector<takt4::dmx::Fixture> patch = {takt4::dmx::fixtureFromMode("dim 1", 0, 0, 1),
                                              takt4::dmx::fixtureFromMode("dim 2", 0, 0, 2),
                                              takt4::dmx::fixtureFromMode("par", 1, 0, 3),
                                              takt4::dmx::fixtureFromMode("head", 6, 0, 10)};
    takt4::dmx::ensureFixtureIds(patch);
    Rule::Config color;
    color.id = "color";
    color.sendKind = takt4::trigger::Message::Kind::Dmx;
    color.dmx.effect = takt4::dmx::EffectKind::Color;
    color.dmx.fixtures = {patch[0].id, patch[1].id};
    Rule::Config move = color;
    move.id = "move";
    move.dmx.effect = takt4::dmx::EffectKind::Position;
    move.dmx.fixtures = {patch[2].id, patch[3].id};
    RulesController editor(rig.runner, {color, move});
    editor.setTargets(oneOfEach());
    editor.setPatch(patch);
    editor.pick(0);
    CHECK(std::string(editor.window().get_fixtures_available()) ==
          "its fixtures have no color channel \xE2\x80\x94 this reaches nothing");
    CHECK(editor.window().get_fixtures_reaches_nothing());
    editor.pick(1);
    CHECK(std::string(editor.window().get_fixtures_available()) ==
          "reaches 1 fixture, 1 cannot move");
    CHECK_FALSE(editor.window().get_fixtures_reaches_nothing());
}

TEST_CASE("with no rule picked the editor's controls hold nothing of the last one", "[ui]") {
    // Dashed and switched off, they went on showing the deleted rule's trigger, count, host preset
    // and reach: "bars · every 4", "Resolume 7 — clip", "reaches 1 output".
    Rig rig;
    Rule::Config rule;
    rule.id = "bars";
    rule.trigger = takt4::trigger::Trigger::Bar;
    rule.every = 4;
    rule.address = "/composition/layers/7/clips/1/connect";
    RulesController editor(rig.runner, {rule});
    editor.pick(0);
    REQUIRE(editor.window().get_trigger_index() >= 0);
    editor.setRules({});
    CHECK(editor.window().get_trigger_index() == -1);
    CHECK_FALSE(editor.window().get_trigger_takes_every());
    CHECK(editor.window().get_send_index() == -1);
    CHECK(editor.window().get_host_preset_index() == -1);
    CHECK(std::string(editor.window().get_outputs_available()).empty());
    CHECK_FALSE(editor.window().get_sends_osc());
    CHECK_FALSE(editor.window().get_sends_dmx());
}

TEST_CASE("TEST says why it sends nothing, under PANIC and on a rule that cannot fire", "[ui]") {
    // It sent nothing and said nothing: a button that looked broken.
    Rig rig;
    Rule::Config broken;
    broken.id = "broken";
    broken.address = "/clip/{}"; // a placeholder and nothing to fill it
    Rule::Config fine;
    fine.id = "fine";
    fine.address = "/cue";
    RulesController editor(rig.runner, {broken, fine});
    editor.pick(1);
    editor.panic();
    editor.test();
    CHECK(std::string(editor.window().get_status()).find("PANIC") != std::string::npos);
    CHECK(editor.window().get_status_is_error());
    editor.releasePanic();
    CHECK(std::string(editor.window().get_status()).empty()); // and gone with the PANIC
    editor.pick(0);
    const std::string problem = Rule(broken).problem();
    REQUIRE_FALSE(problem.empty());
    editor.test();
    CHECK(std::string(editor.window().get_status()) == "TEST sends nothing: " + problem);
}
