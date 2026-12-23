#pragma once

// The rule editor's words: parsing what an operator types into its boxes, and spelling
// rules, values, routing and follow-ups back in the words the editor shows. Pure functions
// over `trigger` and `output` types, with no window in them, so they can be read and tested
// on their own. Out of `rules_controller.cpp` since 2026-09-28.

#include "core/dmx/fixture.hpp"
#include "core/output/output_target.hpp"
#include "core/trigger/generator.hpp"
#include "core/trigger/rule.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace takt4::ui::rule_text {

using trigger::Rule;

std::string_view trim(std::string_view text) noexcept;

/// Everything between separators, trimmed, empties dropped. What turns "3, 7, 1, 12" into a
/// sequence and " 70 - 140 " into a range, which is the same job twice.
std::vector<std::string_view> split(std::string_view text, std::string_view separators);

/// A number typed into a box, or nothing. **Only a finite one**: `from_chars` reads "nan" and
/// "inf" as numbers, and a duration of inf made an effect that never ended, a hue of nan was
/// undefined behaviour in `fromHsv`, and a BPM range of nan never fired.
std::optional<double> readNumber(std::string_view text) noexcept;
/// Two numbers as an operator writes a range — "70-140", "70 - 140", "70 to 140", "70 140" — **a
/// minus in front of a number being its sign**: "-90 - 90" is -90 to 90, and "-1 - -1" is -1 to
/// -1. Every dash used to split, so "-90 - 90" was 90 to 90 and said nothing. Nothing for anything
/// else, and nothing that is not a number. In the order written.
std::optional<std::pair<double, double>> readRange(std::string_view text) noexcept;

/// A finite number as an `int32_t`, clamped to its range: converting one past it is
/// undefined behaviour, and "1e12" is a finite number.
std::int32_t clampedInt(double value) noexcept;

/// What a number box's keystrokes say it holds. The markup has already clamped it and spelled
/// it as a whole number (`Count::typed`), so anything else is a box nobody meant.
std::optional<int> typedNumber(std::string_view text) noexcept;

/// One entry of a list an operator typed.
///
/// **Type is inferred from how it is written**, which is the same rule the preset file uses
/// and the reason a list can hold more than clip numbers: `7` is an int, `0.5` a float,
/// `intro` text. Nothing here refuses — an entry that is not a number is a name, and names
/// are exactly what an address segment often is.
trigger::Value parseValue(std::string_view text);

/// The inverse, as the field shows it back: "3, 7, 1, 12".
std::string spellValues(const std::vector<trigger::Value>& values);

std::string spellValue(const trigger::Value& value);

/// A number with no trailing zeroes, for a field an operator will edit rather than read.
std::string spellNumber(double value);

/// A weighted generator's list as its box shows it: "7:3, 12:1".
std::string spellWeights(const std::vector<trigger::WeightedChoice>& choices);

/// **A Liberation clip as Liberation names it** — "21-1" — for a value held as its place in deck
/// order (`dmx::liberation::indexOf`). What a clip chip shows wherever another chip shows a
/// number: nobody can read clip 106 off Liberation's deck, and everybody can read 21-1.
std::string spellClip(const trigger::Value& value);
/// "3-1, 7-2, 12-0".
std::string spellClips(const std::vector<trigger::Value>& values);
/// "3-1:3, 7-2:1".
std::string spellClipWeights(const std::vector<trigger::WeightedChoice>& choices);
/// One clip read back from a box, as its place in deck order — nothing for anything that is not
/// a clip.
std::optional<trigger::Value> parseClipValue(std::string_view text);

/// **What ÷2 and ×2 have made of the rule**: "now every 2 bars", "now 3 in 4" — or empty while it
/// is as written, which a ÷2 on every bar leaves it. It said "2× faster" there, and "8× faster" for
/// an every 4 pressed three times, which fires four times as often.
std::string describeRate(const Rule::Config& rule, double rate);

/// The count `rule` fires on at that rate: `trigger::Rule::effectiveEvery`.
std::uint32_t steppedEvery(const Rule::Config& rule, double rate);

/// A comma-separated list, as the routing field shows it back.
std::string join(const std::vector<std::string>& names);

/// Whether a rule that sends `kind` can reach a target of `target`'s kind **at all**.
///
/// **A UI question with a wire answer.** `RuleSink::sendMidi` walks the targets and asks each
/// for a MIDI port; `sendOsc` asks `OscPublisher` which of them are OSC. So a MIDI rule routed
/// to an OSC target already sends nothing, and an Art-Net target is named by no rule at
/// all — `OutputTarget::Kind::ArtNet` says so: a lighting rule picks its *fixtures*, and the
/// fixture says which universe it is in, so the node never has to be chosen.
///
/// The editor did not know any of that and offered all three lists to all three kinds.
/// A choice that cannot do anything is worse than no choice: ticking it looks like routing
/// and is silence.
bool targetTakes(trigger::Message::Kind kind, const output::OutputTarget& target) noexcept;

/// What a rule's routing currently reaches, beside the field the names were typed into.
///
/// Three different things worth saying, and they are not interchangeable. A rule that names
/// nothing goes everywhere and should say which "everywhere" is, or an operator who has just
/// added a second output has no way to know the rule now hits it too. A name that matches
/// nothing is the one real mistake here — and is *kept* rather than corrected, because a
/// preset from another rig should still say what it meant (`Rule::Config::outputs`), so
/// saying so is the only way it gets noticed.
///
/// **A switched-off output is not reached**, and is said: it sends nothing, and counting it
/// said "reaches 2 outputs" over a rule that reached one.
std::string describeRouting(trigger::Message::Kind kind, const std::vector<std::string>& ids,
                            const std::vector<output::OutputTarget>& targets);

/// **Why a rule's messages would reach nothing on this rig**, or empty: "no MIDI output is on",
/// "the outputs it sends to are off or gone", "its fixtures cannot move". What its row in the list
/// says, what TEST and the log say, and what the main window names it for — a rule firing into
/// nothing looked exactly like one that works, green dot and rising count, and the main window's
/// "131470 rule messages reached no output" named none.
std::string reachesNothing(const trigger::Rule::Config& rule,
                           const std::vector<output::OutputTarget>& outputs,
                           const std::vector<dmx::Fixture>& patch);

/// Whether any Art-Net output is on, without which no light is sent anything.
bool lightingGoesOut(const std::vector<output::OutputTarget>& outputs) noexcept;

/// What a MIDI rule's value starts at: a velocity that is plainly heard without being the
/// loudest, and the centre of a pitch bend, which is no bend at all.
inline constexpr std::int32_t kVelocity = 100;

inline constexpr std::int32_t kBendRest = 8192;

/// What a kind calls the number it carries — "note 96" and "program 96" are different
/// instructions, and the label beside the box is the only thing that says which is about to
/// go out. Used by the generator chips and by the THEN SEND rows, so the two cannot disagree.
inline const char* numberLabelOf(trigger::Message::Kind kind) {
    switch (kind) {
    case trigger::Message::Kind::MidiCc:
        return "cc";
    case trigger::Message::Kind::MidiProgramChange:
        return "program";
    default:
        return "note"; // note on and note off are both a note
    }
}

/// And what it calls the value — a velocity, a bend, or just a value.
inline const char* valueLabelOf(trigger::Message::Kind kind) {
    switch (kind) {
    case trigger::Message::Kind::MidiNote:
    case trigger::Message::Kind::MidiNoteOff:
        return "velocity";
    case trigger::Message::Kind::MidiPitchBend:
        return "bend";
    case trigger::Message::Kind::Dmx:
        return "level"; // a lighting release's value is the brightness it lets go to
    default:
        return "value"; // OSC's argument and a CC's value are both just a value
    }
}

/// What kind a *release* of `sent` actually goes out as — the one place the inheritance is
/// spelled, so the label, the value label and `Rule::followUpsFor` cannot drift apart. A note
/// on releases as a real Note Off (see `trigger::Message::Kind`); everything else releases as
/// itself with a different value.
constexpr trigger::Message::Kind releasedAs(trigger::Message::Kind sent) noexcept {
    return sent == trigger::Message::Kind::MidiNote ? trigger::Message::Kind::MidiNoteOff : sent;
}

/// The first entry of a follow-up row's kind dropdown, naming what it inherits: "release (same
/// note)" rather than "release". The parenthetical is the whole point of the entry — it is the
/// one choice that follows a number the rule *drew*, and a rig shuffling its notes could not
/// tell that from the word alone.
std::string releaseLabelOf(trigger::Message::Kind sent);

/// What a lighting rule's release does to the light, which depends on the effect it lets go of.
/// `Rule::followUpsFor` is the engine's half of this and the two must say the same thing: a
/// color comes back at the row's level, a flash, pulse, strobe or plain level becomes a plain
/// level on the rule's channel, and a move has no release at all and is skipped. That last one
/// is a row that sends nothing, so it has to say so rather than look like it works.
std::string describeDmxRelease(const trigger::DmxSend& send);

/// What a follow-up row will *really* send, beside the row that configures it.
///
/// A release is the whole reason this exists. The row says "release", and what that means
/// depends on the rule it hangs off — a note off on the note that was drawn, the same address
/// with a different argument, the same CC with a different value. Without this the editor
/// looked like it made note on and note off exclusive. They are not, and this
/// is the line that says so.
///
/// Blank for an explicit kind, whose own row already spells out everything it sends — except
/// for the one explicit kind that is a release with the inheritance taken out. A rule that
/// *draws* its note and is followed by a hand-typed note off releases a note it never played,
/// and the row cannot show that by listing its fields: both boxes are filled in and look
/// right. And the fixed box reads as though a note off to whatever note was just sent were
/// absent. It is not absent; it is the entry above, and this says so.
std::string describeFollowUp(const trigger::FollowUp& entry, const Rule::Config& rule);

/// A Euclidean pattern as something a person can hear before it plays: "x..x..x.".
///
/// Two numbers are not a rhythm anybody can read, and this is the cheapest way to make them
/// one — it is the same `euclidHit` the engine fires on, so the picture cannot disagree with
/// the playing. At the steps `rate` has made of it: ÷2 on 3 in 8 plays 3 in 4, "x.xx".
std::string spellEuclid(const Rule::Config& rule, double rate = 1.0);

// --- what a folded section says ------------------------------------------------------------
//
// Every section of the rule editor folds, and **folded it reads what it holds in one line** — so
// a folded section still reports, as the main window's do. Each is the words the open section
// would be read as, in the order it lays them out.

/// A — when: "every 4 bars, counting from the first", "onset · at most once every 250 ms",
/// "manual (M key) · no limit"; and the rate a surface has moved it to, `rate` being the live
/// interval multiplier (`describeRate`), where the trigger counts.
std::string describeWhen(const Rule::Config& rule, double rate);

/// B — only if: "off — fires every time A comes round" while its tick is off; otherwise what
/// each condition that excludes anything asks: "confidence over 0.7 · 90% · normal, intense ·
/// 120 - 140 BPM".
std::string describeOnlyIf(const Rule::Config& rule);

/// C — send: "OSC to deck · /composition/layers/{layer}/clips/{clip}/connect", "MIDI note ch 10
/// to every output", "color on heads, lasers". Names as the rig has them now; a routing to
/// something gone says so.
std::string describeSend(const Rule::Config& rule, const std::vector<output::OutputTarget>& targets,
                         const std::vector<dmx::Fixture>& patch);

/// D — then send: "release after 1 beat · MIDI CC 21 after 2 bars", or "nothing — this trigger
/// sends once and is done".
std::string describeThen(const Rule::Config& rule);

} // namespace takt4::ui::rule_text
