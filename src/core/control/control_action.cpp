#include "core/control/control_action.hpp"

#include "core/engine/control.hpp"

#include <array>
#include <cmath>

namespace takt4::control {
namespace {

/// What a `rule/<id>/…` verb reads as before the id. Kept here rather than spelled twice, so
/// `verbFor` and `targetOf` cannot drift apart about the shape they agree on.
constexpr std::string_view kRulePrefix = "rule/";

/// The tail of each `rule/<id>/…` verb. One table rather than a switch in each direction, for
/// the same reason: the two functions read the same rows.
struct RuleVerb {
    ControlAction action;
    std::string_view tail;
};

constexpr std::array<RuleVerb, 8> kRuleVerbs{{
    {ControlAction::RuleEnable, "enable"},
    {ControlAction::RuleMute, "mute"},
    {ControlAction::RuleDouble, "double"},
    {ControlAction::RuleHalve, "halve"},
    {ControlAction::RuleRate, "rate"},
    {ControlAction::RuleReset, "reset"},
    {ControlAction::RuleToggle, "toggle"},
    {ControlAction::RuleOnly, "only"},
}};

std::string_view ruleTailOf(ControlAction action) noexcept {
    for (const RuleVerb& verb : kRuleVerbs) {
        if (verb.action == action) {
            return verb.tail;
        }
    }
    return {};
}

/// The verb for everything that does not name a rule.
std::string_view plainVerbOf(ControlAction action) noexcept {
    switch (action) {
    case ControlAction::Tap:
        return "tap";
    case ControlAction::Downbeat:
        return "downbeat";
    case ControlAction::TempoHalve:
        return "tempo/halve";
    case ControlAction::TempoDouble:
        return "tempo/double";
    case ControlAction::Lock:
        return "lock";
    case ControlAction::Panic:
        return "panic";
    case ControlAction::PanicRelease:
        return "panic/release";
    case ControlAction::Manual:
        return "manual";
    case ControlAction::RuleEnable:
    case ControlAction::RuleMute:
    case ControlAction::RuleDouble:
    case ControlAction::RuleHalve:
    case ControlAction::RuleRate:
    case ControlAction::RuleReset:
    case ControlAction::RuleToggle:
    case ControlAction::RuleOnly:
        break;
    }
    return {};
}

} // namespace

std::string verbFor(const ControlTarget& target) {
    if (takesRuleId(target.action)) {
        return std::string(kRulePrefix) + target.rule + "/" +
               std::string(ruleTailOf(target.action));
    }
    return std::string(plainVerbOf(target.action));
}

std::optional<ControlTarget> targetOf(std::string_view verb) {
    for (const ControlAction action : kControlActions) {
        if (!takesRuleId(action) && verb == plainVerbOf(action)) {
            return ControlTarget(action);
        }
    }

    // Which leaves `rule/<id>/<tail>`. The id is one address segment by
    // `trigger::Rule::validate` — no '/' of its own — so the shape is exactly three parts and
    // splitting on the *last* '/' is what separates the tail from the id.
    if (!verb.starts_with(kRulePrefix)) {
        return std::nullopt;
    }
    const std::string_view rest = verb.substr(kRulePrefix.size());
    const std::size_t split = rest.rfind('/');
    // An empty id is not a rule any more than a missing one is, and `split == 0` is exactly
    // that: `rule//enable`, or `rule/enable` read as having no tail.
    if (split == std::string_view::npos || split == 0 || split + 1 >= rest.size()) {
        return std::nullopt;
    }
    const std::string_view id = rest.substr(0, split);
    const std::string_view tail = rest.substr(split + 1);
    // One segment, and the check is not academic: `rule/x/enable/enable` would otherwise name
    // a rule called `x/enable`. No rule can be called that — `Rule::validate` refuses a '/' —
    // so a message like it is one nothing here understands, and saying so is what keeps it out
    // of the "handled" count.
    if (id.find('/') != std::string_view::npos) {
        return std::nullopt;
    }
    for (const RuleVerb& known : kRuleVerbs) {
        if (tail == known.tail) {
            return ControlTarget(known.action, std::string(id));
        }
    }
    return std::nullopt;
}

bool takesArgument(ControlAction action) noexcept {
    // The four that are a *state* somebody can hold: the lock, a rule's arming, its mute, and
    // its rate. The rest are buttons, and the same reasoning applies to all of them — a toggle
    // depends on a state the sender cannot see, so a control surface that missed one message
    // would be inverted from then on.
    return action == ControlAction::Lock || action == ControlAction::RuleEnable ||
           action == ControlAction::RuleMute || action == ControlAction::RuleRate;
}

bool actsOnTheMusic(ControlAction action) noexcept {
    return action == ControlAction::Tap || action == ControlAction::Downbeat ||
           action == ControlAction::TempoHalve || action == ControlAction::TempoDouble ||
           action == ControlAction::Lock;
}

std::string_view labelOf(ControlAction action) noexcept {
    switch (action) {
    case ControlAction::Tap:
        return "tap tempo";
    case ControlAction::Downbeat:
        return "downbeat now";
    case ControlAction::TempoHalve:
        return "halve the tempo";
    case ControlAction::TempoDouble:
        return "double the tempo";
    case ControlAction::Lock:
        return "pin or release the lock";
    case ControlAction::Panic:
        return "panic — halt every rule";
    case ControlAction::RuleEnable:
        return "enable or disable a rule";
    case ControlAction::RuleMute:
        return "mute or unmute a rule";
    case ControlAction::RuleDouble:
        return "rule fires half as often";
    case ControlAction::RuleHalve:
        return "rule fires twice as often";
    case ControlAction::RuleRate:
        return "set how often a rule fires";
    case ControlAction::RuleReset:
        return "rule back to its written rate";
    case ControlAction::Manual:
        return "fire the manual rules";
    case ControlAction::PanicRelease:
        return "release panic";
    case ControlAction::RuleToggle:
        return "turn a rule on or off";
    case ControlAction::RuleOnly:
        return "switch to one rule of several";
    }
    return {};
}

std::string_view reasonFor(Outcome outcome) noexcept {
    switch (outcome) {
    case Outcome::NoValue:
        return "it needs a number with it: see takt4's README";
    case Outcome::NotFinite:
        return "its value is not a number";
    case Outcome::NotABar:
        return "a bar is a whole number, 1 or more";
    case Outcome::Following:
        return "takt4 is following Link, a MIDI clock or the CDJs, and the tempo is theirs";
    case Outcome::NothingHeard:
        return "takt4 hears nothing now: it is stopped, or its input or source is not there";
    case Outcome::Unreadable:
        return "takt4 reads int, float, boolean and text, and this has something else in it";
    case Outcome::NoSuchRule:
        return "no rule has this id: /ctl/rules lists them";
    case Outcome::Panicked:
        return "panic is on: no rule fires until it is released";
    case Outcome::Busy:
        return "busy: too many at once";
    case Outcome::NotWired:
        return "takt4 has no rules here";
    case Outcome::Unknown:
        return "takt4 has no such address: see its README";
    case Outcome::Done:
    case Outcome::LetGo:
    case Outcome::NotOurs:
        break;
    }
    return {};
}

ControlSurface::ControlSurface(engine::BeatSource& beats, RuleControl* rules) noexcept
    : beats_(beats), rules_(rules) {}

double ControlSurface::nowSeconds() const noexcept {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - started_).count();
}

Outcome ControlSurface::setBar(std::optional<double> argument) {
    if (rules_ == nullptr) {
        return Outcome::NotWired;
    }
    if (!argument) {
        return Outcome::NoValue;
    }
    if (!std::isfinite(*argument)) {
        return Outcome::NotFinite;
    }
    if (*argument == 0.0) {
        return Outcome::LetGo;
    }
    if (*argument < 1.0 || *argument > 2147483647.0 || std::floor(*argument) != *argument) {
        return Outcome::NotABar;
    }
    if (!hearing()) {
        return Outcome::NothingHeard;
    }
    rules_->setBar(static_cast<std::int64_t>(*argument));
    return Outcome::Done;
}

bool ControlSurface::apply(const ControlTarget& target, std::optional<double> argument) {
    return apply(target, argument, nowSeconds());
}

bool ControlSurface::apply(const ControlTarget& target, std::optional<double> argument,
                           double nowSeconds) {
    return order(target, argument, nowSeconds) == Outcome::Done;
}

Outcome ControlSurface::order(const ControlTarget& target, std::optional<double> argument,
                              double nowSeconds) {
    using engine::Command;
    // Queued for the tracker or for the rules, or their queue is full.
    const auto took = [](bool taken) { return taken ? Outcome::Done : Outcome::Busy; };

    if (takesArgument(target.action) && !argument) {
        return Outcome::NoValue;
    }
    // **A value that is not a number is not a message anybody meant**, and is refused rather
    // than read. Every state below is "anything but zero is on", which a NaN satisfies — so
    // `/ctl/lock nan` pinned the lock, and `/ctl/rule/x/rate nan` gave a rule an interval
    // that was a NaN cast to an integer. An OSC float can carry either; a MIDI message cannot,
    // so this only ever turns away a broken sender.
    if (argument && !std::isfinite(*argument)) {
        return Outcome::NotFinite;
    }

    // **A button's release is not a second press.** A pad in CC mode sends 127 on the press
    // and 0 on the release, and a TouchOSC push button sends 1 and then 0; every one of these
    // used to act on both, so a tap button tapped twice 120 ms apart, a ÷2 halved twice, and a
    // DOWNBEAT snapped late on the release. An explicit zero to a button is its release, and it
    // is accepted — the message was understood — and does nothing. The four actions that hold a
    // state read zero as "off" below, as they always did. PANIC is the exception: every message
    // to it engages, a 0 included — a 0 read as a release
    // is what let a push button's own release undo the halt.
    if (!takesArgument(target.action) && target.action != ControlAction::Panic && argument &&
        *argument == 0.0) {
        return Outcome::Done;
    }

    if (takesRuleId(target.action)) {
        if (rules_ == nullptr) {
            return Outcome::NotWired;
        }
        if (target.rule.empty() || !rules_->hasRule(target.rule)) {
            return Outcome::NoSuchRule;
        }
    }

    // A pin let go of where nothing is pinned — nothing heard, or a grid followed from elsewhere —
    // is as it should be already. A pad held for `lock` sends one each time it is let go of.
    const bool unpin = target.action == ControlAction::Lock && *argument == 0.0;
    if (actsOnTheMusic(target.action) && !hearing()) {
        return unpin ? Outcome::Done : Outcome::NothingHeard; // see `setHearing`
    }

    switch (target.action) {
    case ControlAction::Tap: {
        // Following a grid from somewhere else, a tap means nothing: not acted on, from the first
        // tap — it used to be counted as acted while the follower refused it.
        if (!beats_.takesTempo()) {
            return Outcome::Following;
        }
        const std::optional<double> tapped = taps_.tap(nowSeconds);
        if (tapped) {
            // A seed, not an override — the same thing
            // the window's TAP and the console's space bar do.
            return took(beats_.post(Command::seedTempo(*tapped)));
        }
        // The taps before the third say nothing, which is not the same as failing.
        return Outcome::Done;
    }
    case ControlAction::Downbeat:
        // With a source to follow and nothing of it there yet, the press points at no beat, and
        // the grid drops it (`timing::BeatGrid::advance`). A ÷2 or a ×2 it keeps.
        if (!beats_.takesTempo() && !beats_.state().acquired) {
            return Outcome::NothingHeard;
        }
        return took(beats_.post(Command::snapDownbeat()));
    case ControlAction::TempoHalve:
        return took(beats_.post(Command::halve()));
    case ControlAction::TempoDouble:
        return took(beats_.post(Command::redouble()));
    case ControlAction::Lock:
        // Anything a surface spells "true" with: OSC booleans arrive as 1 and 0, a fader
        // sends 1.0, and a MIDI pad sends 1 while held and 0 on its release (`argumentOf`),
        // so a pad pins while it is down — it used to send 1 and nothing, and pinned for good.
        // Refused, as a tap is, by a grid followed from elsewhere.
        if (!beats_.takesTempo()) {
            return unpin ? Outcome::Done : Outcome::Following;
        }
        return took(beats_.post(Command::setLockPinned(!unpin)));

    // The two that are not the tracker's. Refused outright where nothing is wired to the
    // rules: an app with no output runner has no rules to halt, and reporting that is what
    // puts "panic is not connected" in front of an operator instead of leaving them to find
    // out during a set.
    case ControlAction::Panic:
        if (rules_ == nullptr) {
            return Outcome::NotWired;
        }
        // Whatever it is sent — see `takesArgument`. It used to read a 0 as "let go", so a
        // TouchOSC push button, which sends 1 and then 0, held the halt only while it was
        // pressed. Letting go is `PanicRelease`.
        rules_->panic(true);
        return Outcome::Done;
    case ControlAction::PanicRelease:
        if (rules_ == nullptr) {
            return Outcome::NotWired;
        }
        rules_->panic(false);
        return Outcome::Done;
    case ControlAction::RuleEnable:
        return took(rules_->setRuleEnabled(target.rule, *argument != 0.0));
    case ControlAction::RuleToggle:
        return took(rules_->flipRule(target.rule));
    case ControlAction::RuleOnly:
        // The rules it takes over from are the MIDI control's to turn off, first: only it knows
        // which have a pad (`MidiControl::dispatch`).
        return took(rules_->setRuleEnabled(target.rule, true));
    case ControlAction::RuleMute:
        return took(rules_->setRuleMuted(target.rule, *argument != 0.0));
    case ControlAction::RuleDouble:
    case ControlAction::RuleHalve:
        // Relative, so a button can be pressed twice and mean four times the interval. Bare —
        // these are buttons, not switches. A zero is a release and never reaches here (see the
        // top of this function), and a MIDI note's release is a zero (`argumentOf`).
        return took(rules_->setRuleRate(
            target.rule, target.action == ControlAction::RuleDouble ? 2.0 : 0.5, true));
    case ControlAction::RuleRate:
        // Absolute: a fader holds a position, and sending it twice must not compound.
        return took(rules_->setRuleRate(target.rule, *argument, false));
    case ControlAction::RuleReset:
        return took(rules_->setRuleRate(target.rule, 1.0, false));
    case ControlAction::Manual:
        if (rules_ == nullptr) {
            return Outcome::NotWired;
        }
        if (rules_->halted()) {
            return Outcome::Panicked;
        }
        return took(rules_->fireManual());
    }
    return Outcome::Unknown;
}

} // namespace takt4::control
