#pragma once

#include "core/remote/remote.hpp"

#include <cstdint>
#include <string_view>
#include <vector>

namespace takt4::control {

/// What a control surface can ask of the trigger engine's rules.
///
/// Five of the control addresses are questions for the tracker and reach it through
/// `engine::BeatSource::post`; the rest — PANIC and its release, the manual rules and the
/// `rule/<id>/…` verbs — are questions for the *rules*, which live on the output thread
/// behind `output::OutputRunner`'s own queue. So a surface needs two destinations rather than
/// one, and this is the second.
///
/// **An interface rather than a reference to the runner**, for the reasons `trigger::Sink`
/// is one. `core/control` has no business pulling in a Link session, three sockets and a
/// MIDI port to set two booleans — and a test has to be able to say exactly what a surface
/// asked for, which a recording implementation gives it and a live output thread does not.
///
/// Called from whichever thread the surface runs on: RtMidi's callback, the OSC receiver's,
/// or the UI's. An implementation must be safe there. `OutputRunner::post` is, which is the
/// whole reason it is a queue.
class RuleControl {
public:
    virtual ~RuleControl() = default;

    RuleControl(const RuleControl&) = delete;
    RuleControl& operator=(const RuleControl&) = delete;

    /// `/ctl/panic` (`true`), and letting go of it — `/ctl/panic/release`, or the
    /// window's RELEASE (`false`). Panic is a global halt that stops every rule instantly,
    /// non-negotiable for live use, and it is a latch.
    virtual void panic(bool engaged) = 0;

    /// `/ctl/rule/<id>/enable <0|1>`. False when it was not taken: as many orders as may be are
    /// waiting for the rules already. The same from the others here that return a `bool`.
    ///
    /// A rule that is not there is **not an error here.** The implementation is the only
    /// thing that knows what rules exist, and a Stream Deck holding a button for a rule the
    /// current preset no longer has is an ordinary state of the world. A surface that can tell
    /// its sender so asks `hasRule` first.
    ///
    /// `id` may be `output::kAllRules` — "all" — meaning every rule at once.
    virtual bool setRuleEnabled(std::string_view id, bool enabled) = 0;

    /// On if it is off, off if it is on: a MIDI pad's press (`ControlAction::RuleToggle`). Asked as
    /// one order rather than read and then set, because the rules are another thread's: two quick
    /// presses would both have read the same state, and the second would have done nothing.
    virtual bool flipRule(std::string_view id) = 0;

    /// `/ctl/rule/<id>/mute <0|1>`, for live per-rule control from a control surface.
    ///
    /// **Not the same as disabling, and both are wanted.** A disabled rule stops running: its
    /// shuffle bag stands still and it restarts when it comes back. A muted rule keeps running
    /// and stops *sending*, so unmuting rejoins the music in phase. Dropping a layer out for
    /// eight bars is the second one; taking a rule out of the show is the first. See
    /// `trigger::Rule::muted`.
    virtual bool setRuleMuted(std::string_view id, bool muted) = 0;

    /// `/ctl/rule/<id>/double`, `halve`, `rate <f>` and `reset` — how often the rule
    /// fires, as a multiplier on the interval it was written with.
    ///
    /// `relative` is what separates the four spellings from each other. `double` is `2.0`
    /// relative, so pressing it twice gives four; `rate 2` is `2.0` absolute, so a Stream Deck
    /// fader can hold a position; `reset` is `1.0` absolute. A factor at or below zero is
    /// clamped rather than refused — `trigger::Rule::setRate` says to what, and why a rule
    /// that fires every zero bars is not a thing that may be allowed to exist.
    virtual bool setRuleRate(std::string_view id, double factor, bool relative) = 0;

    /// `/ctl/manual` — fires every rule whose trigger is "manual hotkey", conditions and all.
    virtual bool fireManual() = 0;
    /// `/ctl/bar <n>` — the bar playing is bar `bar`, 1 or more, and the next downbeat starts the
    /// one after: what the rules count bars in and `/takt4/bar` says from then on.
    virtual void setBar(std::int64_t bar) = 0;

    /// Whether an order for the rule `id` would find it, "all" always. **False only when that is
    /// certain**: while a rule set is still on its way to the rules, an order sent after it may
    /// find its rule there, and one refused must never be one that was carried out.
    virtual bool hasRule(std::string_view id) const = 0;
    /// Whether PANIC holds, as the orders given so far leave it: `fireManual` then fires nothing.
    virtual bool halted() const = 0;
    /// Every rule as it stands, for `/ctl/rules`: **with every order given before the question
    /// carried out**, so it may wait a moment for the rules to get to them.
    virtual std::vector<remote::RuleRow> ruleRows() = 0;

protected:
    RuleControl() = default;
    RuleControl(RuleControl&&) = default;
    RuleControl& operator=(RuleControl&&) = default;
};

} // namespace takt4::control
