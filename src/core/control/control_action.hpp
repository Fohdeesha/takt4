#pragma once

#include "core/control/rule_control.hpp"
#include "core/engine/beat_source.hpp"
#include "core/tracking/tap_tempo.hpp"

#include <array>
#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace takt4::control {

/// One thing a control surface can ask for. (Loading a preset is not among them: it is remote
/// setup, `/ctl/preset`, carried out by the window — see `OscControl`.)
///
/// An *action* rather than an address string, because every one of these is also bindable
/// to a MIDI note or CC through a learn mode. A MIDI binding names what it does; it has no
/// address. Having the MIDI side synthesise `"/takt4/ctl/tap"` so it could reach the OSC
/// handler would be manufacturing a string for one surface out of a naming convention that
/// belongs to another, and the prefix is configurable, so the string it had to manufacture
/// would not even be constant.
///
/// **Five of these ask the tracker and the rest ask the rules.** That is the whole of why a
/// surface has two destinations: `engine::BeatSource::post` for the first five, and
/// `RuleControl` for the rest — PANIC and its release, the manual rules and the six
/// `rule/<id>/…` verbs — whose subject lives on the output thread.
///
/// New actions go on the **end**: a binding is stored as a verb, so the order is not part of
/// the file format — but a UI indexes this list, and inserting would silently move what a
/// picker's third row means.
enum class ControlAction : std::uint8_t {
    Tap,
    Downbeat,
    TempoHalve,
    TempoDouble,
    Lock,
    /// `/ctl/panic` — a global halt that stops every rule instantly. It only ever engages,
    /// whatever it is sent: letting go is `PanicRelease`, or the window's RELEASE.
    Panic,
    /// `/ctl/rule/<id>/enable <0|1>`. The first action that **names** something as well as
    /// doing it; see `ControlTarget`.
    RuleEnable,
    /// `/ctl/rule/<id>/mute <0|1>` — the rule keeps running and stops sending. Not a second
    /// spelling of `RuleEnable`: see `RuleControl::setRuleMuted` for why both exist.
    RuleMute,
    /// `/ctl/rule/<id>/double` — half as often, by doubling the interval. Bare, and
    /// *relative*, so pressing it twice is four times the interval.
    RuleDouble,
    /// `/ctl/rule/<id>/halve` — twice as often. Bare and relative, like `RuleDouble`.
    RuleHalve,
    /// `/ctl/rule/<id>/rate <f>` — the interval multiplier outright, for a fader that holds a
    /// position rather than a button that nudges.
    RuleRate,
    /// `/ctl/rule/<id>/reset` — back to the interval the rule was written with.
    RuleReset,
    /// `/ctl/manual` — fires every rule whose trigger is "manual hotkey". That trigger was
    /// offered by the editor and the README with nothing anywhere that could fire it, so a rule
    /// set to it was a rule that never did anything. A button, bare.
    Manual,
    /// `/ctl/panic/release` — lets go of a PANIC. Its own address, because a push button sends
    /// 1 on the press and 0 on the release, so a `panic 0` that released lasted only while the
    /// finger was down. A button, bare, like the window's RELEASE.
    PanicRelease,
    /// **A MIDI pad's press turns the rule on, and its next press off** — `rule/<id>/toggle`.
    /// A pad sends its press and its release and holds nothing, so one bound to `RuleEnable` had
    /// the rule on only while a finger was on it. **A pad's alone, never an OSC address** (see
    /// `isPadOnly`): over OSC an order says what shall be, since its sender cannot see what is.
    RuleToggle,
    /// **A MIDI pad's press turns the rule on and off goes every other rule that has a pad for
    /// this** — `rule/<id>/only`: one pattern out of several. Which rules those are is said by the
    /// pads learned, so nothing else has to be set up, and a rule with no such pad is not touched.
    /// Pressed again it changes nothing. A pad's alone, like `RuleToggle`.
    RuleOnly,
};

/// Every action, in the order a UI should offer them for binding.
inline constexpr std::array<ControlAction, 16> kControlActions{
    ControlAction::Tap,         ControlAction::Downbeat,     ControlAction::TempoHalve,
    ControlAction::TempoDouble, ControlAction::Lock,         ControlAction::Panic,
    ControlAction::RuleEnable,  ControlAction::RuleMute,     ControlAction::RuleDouble,
    ControlAction::RuleHalve,   ControlAction::RuleRate,     ControlAction::RuleReset,
    ControlAction::Manual,      ControlAction::PanicRelease, ControlAction::RuleToggle,
    ControlAction::RuleOnly};

/// True where the action needs a rule named as well — the eight `rule/<id>/…` verbs.
///
/// Worth a predicate rather than a comparison at each site, because what it really marks is
/// "a learn mode cannot bind this from a gesture alone": pressing a pad says *which button*,
/// never *which rule*. The rule editor is where that second half gets asked for.
inline constexpr bool takesRuleId(ControlAction action) noexcept {
    return action == ControlAction::RuleEnable || action == ControlAction::RuleMute ||
           action == ControlAction::RuleDouble || action == ControlAction::RuleHalve ||
           action == ControlAction::RuleRate || action == ControlAction::RuleReset ||
           action == ControlAction::RuleToggle || action == ControlAction::RuleOnly;
}

/// True for the two only a MIDI control asks for. What they do depends on what is already on,
/// which the hand on the pad can see and a program sending OSC cannot: one message lost and it
/// would have every rule the wrong way round from then on. `OscControl` does not know them.
inline constexpr bool isPadOnly(ControlAction action) noexcept {
    return action == ControlAction::RuleToggle || action == ControlAction::RuleOnly;
}

/// One action, and what it acts on where the action needs saying.
///
/// Most addresses are a verb and nothing else. The `rule/<id>/…` verbs name a rule in the
/// middle of the address, and a MIDI binding to one has to carry that id too — so the two
/// travel together rather than the id being threaded past every call that has no use for it.
struct ControlTarget {
    ControlTarget() = default;
    /// Implicit, deliberately: every action but the `rule/<id>/…` verbs *is* just an action,
    /// and a call site that names one should not have to say so twice.
    ControlTarget(ControlAction which) noexcept // NOLINT(google-explicit-constructor)
        : action(which) {}
    ControlTarget(ControlAction which, std::string id) : action(which), rule(std::move(id)) {}

    ControlAction action = ControlAction::Tap;
    /// Which rule, for `RuleEnable`. Empty and meaningless for the rest. A rule id is
    /// validated to be one legal OSC address segment (`trigger::Rule::validate`), so it can
    /// never contain the `/` that separates it from `enable`.
    std::string rule;

    friend bool operator==(const ControlTarget&, const ControlTarget&) = default;
};

/// The verb an address spells the target with, after `<prefix>/ctl/` — `"tap"`, `"tempo/halve"`,
/// `"rule/intro/enable"`. A saved binding is written with the same word, so a settings file
/// reads the way the OSC address does and an operator who knows one knows the other.
std::string verbFor(const ControlTarget& target);

/// The target a verb names, or nothing when it names none of them. Round-trips `verbFor`.
std::optional<ControlTarget> targetOf(std::string_view verb);

/// True where the action takes an argument it cannot do without — `lock <0|1>` and
/// `rule/<id>/enable <0|1>`. Those refuse to act without one rather than treating the
/// message as a toggle: a toggle depends on a state the sender cannot see, so a control
/// surface that missed a single message would be inverted from then on.
///
/// **`Panic` is deliberately not one of them.** The other two are written with `<0|1>` and
/// panic is written bare, and a panic button panics: it engages whatever it is sent, a 0
/// included. It used to read a 0 as "let go", so a push button — 1 on the press, 0 on the
/// release — held PANIC only while the finger was down. Panic is a latch, and an operator who
/// hit it from a Stream Deck lets go of it from the same Stream Deck with `panic/release`
/// (`PanicRelease`), a button of its own.
bool takesArgument(ControlAction action) noexcept;

/// The five that ask the tracker, about what it is hearing at the press: a tap, DOWNBEAT, ÷2, ×2
/// and the pin.
bool actsOnTheMusic(ControlAction action) noexcept;

/// A short label for a UI list or a console listing.
std::string_view labelOf(ControlAction action) noexcept;

/// What came of an order from a control surface: carried out, or why not. `OscControl` tells its
/// sender (`/status/refused`), who hears nothing otherwise and cannot see takt4's window.
enum class Outcome : std::uint8_t {
    /// Carried out — or a button let go of, which asks for nothing.
    Done,
    /// It needs a number and came without one: `lock`, `bar`, a rule's `enable`, `mute`, `rate`.
    NoValue,
    /// A NaN or an infinity, which nobody means.
    NotFinite,
    /// `bar` with something other than a whole number from 1 up.
    NotABar,
    /// `bar` with a 0, which is a button let go of. Nothing was asked for, so nothing is said of
    /// it; and it is not `Done`, or it would be counted as acted on.
    LetGo,
    /// What came with it is of no type takt4 reads: a double, say.
    Unreadable,
    /// A tap or a pin while the tempo is Link's, a MIDI clock's or the CDJs'.
    Following,
    /// A press that acts on what takt4 hears, with nothing to be heard: it is stopped, its input is
    /// gone or still being opened, or what it follows is not there yet.
    NothingHeard,
    /// No rule has the id it names.
    NoSuchRule,
    /// `manual` under PANIC.
    Panicked,
    /// More than takt4 takes at once.
    Busy,
    /// Nothing here to carry it out: a surface wired to no rules.
    NotWired,
    /// Under `/ctl/`, and nothing takt4 knows.
    Unknown,
    /// Not under `/ctl/` at all: another program's, which is none of takt4's to answer.
    NotOurs,
};

/// Why, for whoever sent it: "no rule has this id". Empty where there is nothing to say: `Done`,
/// `LetGo` and `NotOurs`.
std::string_view reasonFor(Outcome outcome) noexcept;

/// One control surface's route in: the actions it can ask for, and nothing else.
///
/// The five tracker actions reach the beat source's `post`, so they are applied by its own
/// thread exactly as the window's buttons and the console's keys are. Its
/// two rule actions reach `RuleControl`, which is the output thread's queue for the same
/// reason. Neither destination is touched directly; that is what makes a surface safe to run
/// on RtMidi's callback thread or a socket's.
///
/// **One of these per surface, deliberately.** Each owns its own tap set, because a Stream
/// Deck's tap button, a MIDI pad and the window's TAP are three surfaces: interleaving
/// their taps into one set would give an operator using two of them a tempo neither of
/// them meant. Nothing else here holds state, so a single shared instance would work in
/// every other respect — that one reason is enough.
class ControlSurface {
public:
    /// The beat source must outlive this. `rules` may be null — an app with no output runner
    /// still taps and snaps, and the two rule addresses are then refused rather than
    /// silently accepted, which is what tells an operator their panic button is not wired.
    /// It must outlive this too where it is not.
    explicit ControlSurface(engine::BeatSource& beats, RuleControl* rules = nullptr) noexcept;

    /// Where `panic` and `rule/<id>/enable` go, or null for nowhere.
    ///
    /// A setter as well as a constructor argument because an owner often builds the surface
    /// before the output runner exists — `ui::WindowController` did until the two swapped
    /// places, and a headless mode will have the same ordering problem.
    void setRuleControl(RuleControl* rules) noexcept { rules_ = rules; }
    RuleControl* ruleControl() const noexcept { return rules_; }

    /// **Whether takt4 is hearing anything now**, its input or what it follows, asked on the
    /// surface's own thread at each press that acts on it: a tap, DOWNBEAT, ÷2, ×2, a pin, a bar's
    /// number. While it is not, those are refused here and go no further. START would drop them;
    /// but passed on, three taps while stopped, or while the input was still being opened, moved
    /// the BPM window of the run after. Set before the surface listens, and to stay callable until
    /// it has stopped; not set, as in a test of the actions alone, every press is passed on.
    void setHearing(std::function<bool()> hearing) { hearing_ = std::move(hearing); }

    /// Acts on one target, reading this object's own steady clock for anything that needs
    /// a time. False when the action needed an argument and was not given one, or needed a
    /// rule control and has none; true otherwise — including a tap that only counts towards
    /// a tempo rather than making one, because the surface understood it either way.
    bool apply(const ControlTarget& target, std::optional<double> argument);

    /// The same with the time supplied, which is how `tracking::TapTempo` is built to be
    /// driven and what lets a test tap out a tempo without spending it in real time.
    bool apply(const ControlTarget& target, std::optional<double> argument, double nowSeconds);

    /// The same again, saying why it was not carried out. **What is refused has not been passed
    /// on**, to the tracker or the rules: a sender told so may well ask again.
    Outcome order(const ControlTarget& target, std::optional<double> argument, double nowSeconds);

    /// `/ctl/bar <n>`: the bar playing is bar `n` (`RuleControl::setBar`). A whole number, 1 or
    /// more, as an int or a float with nothing after the point; anything else is refused rather
    /// than rounded, and so is the address where nothing is wired to the rules. Not a
    /// `ControlAction`: each of those is offered to a MIDI pad, whose value would be a bar number
    /// nobody meant.
    Outcome setBar(std::optional<double> argument);

    /// Seconds since this surface was created, on its own steady clock.
    double nowSeconds() const noexcept;

    const tracking::TapTempo& taps() const noexcept { return taps_; }
    void resetTaps() noexcept { taps_.reset(); }

private:
    bool hearing() const { return !hearing_ || hearing_(); }

    engine::BeatSource& beats_;
    RuleControl* rules_ = nullptr;
    std::function<bool()> hearing_;
    tracking::TapTempo taps_;
    const std::chrono::steady_clock::time_point started_ = std::chrono::steady_clock::now();
};

} // namespace takt4::control
