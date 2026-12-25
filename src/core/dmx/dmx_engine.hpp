#pragma once

#include "core/dmx/artnet_packet.hpp"
#include "core/dmx/effect.hpp"
#include "core/dmx/fixture.hpp"

#include <array>
#include <bitset>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace takt4::dmx {

/// **Whether an effect of `kind` has anything to drive on `fixture`** — the engine's own test, so
/// the rule editor says what the effect will do rather than what it is aimed at: a color needs a
/// red, green or blue channel, a CMY head's flags, or — a fixed color — a white one; a movement a
/// pan or a tilt on a head it names (`heads`, a bit a head, 0 for all of them). A color on a
/// dimmer and a movement on a par start nothing there (`DmxEngine::missed`). True for every other
/// kind, which the editor judges by its role or its clip.
bool effectReaches(const Fixture& fixture, EffectKind kind, std::uint32_t heads = 0) noexcept;

/// The universe buffers and the effects running against them.
///
/// **This is the piece that makes DMX different from everything else takt4 sends, and it is
/// worth being blunt about why it exists.** OSC and MIDI are *events*: a rule fires, one
/// datagram or three bytes leave, and nothing is owed afterwards. DMX is *state*: a universe
/// is 512 levels that a controller re-sends continuously, and a fixture's brightness is
/// whatever the last frame said it was. There is no "send a fade" on the wire — a fade is the
/// controller sending a slightly different frame forty times a second until it arrives.
///
/// So a rule cannot hand a fade to a socket the way it hands an address to `OscPublisher`.
/// Something has to hold the levels between frames, advance every running effect on a clock,
/// and hand out finished frames; that something is this. `output::Transports` ticks it every
/// round and `ArtNetSender` sends what comes out.
///
/// Not thread-safe, and on the output thread by construction — the same rule `trigger::
/// TriggerEngine` states, and for the same reason: the runner owns that thread, the rules and
/// the transports, and this joins them. A patch edited from a window goes through the runner's
/// command queue exactly as a rule does.
///
/// It allocates when an effect starts (one small vector of tracks) and never in `tick`, which
/// is the call that happens a thousand times a second. Allocation is forbidden on the audio
/// thread and nowhere else, so this is a cost decision rather than a correctness one.
class DmxEngine {
public:
    /// A channel index that is not a channel — what `Track::fine` holds on an 8-bit fixture.
    static constexpr std::uint16_t kNoChannel = 0xFFFF;

    /// Replaces the patch.
    ///
    /// **Levels survive it where they still mean the same thing.** A channel that is patched
    /// before and after — same fixture, same position in it, same role, same parked level — keeps
    /// the byte it had, which is what lets an operator add a fixture or rename one during a set
    /// without the rig blinking: re-patching is an edit to the map, not an instruction to reset
    /// the lights. The same *fixture* and not only the same place: another show's par at the same
    /// address kept the last show's level, half way through being handed back, with nothing left to
    /// finish it.
    ///
    /// Everything else is put right. A channel newly patched, or whose role or parked level
    /// changed — a head re-moded from 8-bit to 16-bit, a parked shutter edited — takes its
    /// fixture's parked level; it used to keep the old byte until a restart, so the re-moded
    /// head inherited a closed shutter. And a channel no enabled fixture covers any more goes to
    /// **zero**: a fixture switched off or deleted used to go on transmitting its last levels,
    /// out of reach of every rule, Blackout included.
    ///
    /// **So does a whole universe the patch no longer uses.** A rig with one par on a node — an
    /// ordinary small rig — lost that universe from the patch when the par was switched off or
    /// deleted, and nothing ever sent it again: the node held its last frame, and the lamp
    /// stayed lit through Stop, quit and Blackout. Such a universe is `released()`: sent all
    /// zeros for `kReleasedSeconds`, a fresh frame at the 44 Hz ceiling so one dropped datagram
    /// costs nothing, and then left alone, so that anything else that
    /// takes the universe over is not fought for it.
    ///
    /// Running effects **carry on**, re-aimed at the same fixture — by `Fixture::id`, so a
    /// rename is not a different fixture — in the new patch; they were all cancelled, so every
    /// fade, strobe and path froze where it was whenever a name was typed. An effect on a fixture
    /// that has gone, or cannot take it any more, stops there. A channel TEST hold is let go, and
    /// its channel put back where it was.
    void setPatch(std::vector<Fixture> patch);
    const std::vector<Fixture>& patch() const noexcept { return patch_; }

    /// Starts `payload` on every fixture `fixtures` selects, at `now`.
    ///
    /// **Last takes precedence, per channel.** A new effect that writes a channel removes that
    /// channel from whatever was already animating it, and an effect left with no channels is
    /// dropped. Highest-takes-precedence is what a lighting desk does between two *operators*;
    /// between two rules of one operator's own show, "the thing I just fired wins" is the only
    /// behaviour that is predictable from reading the rules — under HTP a fade to 20% would
    /// simply not happen while anything brighter was still running, and nothing on screen
    /// would say why.
    ///
    /// A payload aimed at channels no selected fixture has — a pan on a wash, a color on a
    /// dimmer — starts nothing and is counted in `missed()`. That is not an error: one rule
    /// aimed at a group holding both kinds of fixture is an ordinary thing to want.
    ///
    /// `owner` is the rule that sent it, or empty for an effect nobody's rule owns (one fired by
    /// hand). **Each channel remembers who drove it last** — so the last effect's owner, by the
    /// same precedence — which is what `release` gives back.
    void start(const FixtureSet& fixtures, const Payload& payload, double now,
               std::string_view owner = {});

    /// **Every channel a rule drove last, back to its fixture's parked level** — for the rules
    /// `stale` names (it is asked each owner's id). What muting, switching off or deleting a rule
    /// does: DMX is a state, and a rule that stopped sending used to leave its lights wherever its
    /// last effect put them, with nothing that would ever move them again. The rule's running
    /// effects stop where they are; its levels, colours and positions fade back over
    /// `kReleaseSeconds`, and every other channel it held — a laser zone's arm and clip, a gobo —
    /// switches at once. A channel another rule or a hand has driven since is not its any more,
    /// and stays.
    ///
    /// **A par with no dimmer whose dimmer rule lit it from dark goes back to dark**: the white
    /// the dimmer gave it goes back with the intensity (`Virtual::white`), and the two fade as
    /// one level — straight down from what it shows, with no glow on the way. A par a colour
    /// rule has coloured keeps that colour, at the full intensity it is parked at.
    void release(const std::function<bool(std::string_view)>& stale, double now);
    /// `release`, fixture by fixture: what `stale(owner, fixture)` names — `fixture` an index into
    /// the patch — goes back to parked, and the owner keeps the rest. Its running effects stop on
    /// those fixtures and go on on the others. **A rule aimed somewhere else lets go of the
    /// fixtures it no longer names**: re-aimed from "front" to "back", a fade to full left the
    /// front pars at full, still owned by a live rule, until STOP or another rule moved them.
    void releaseOn(const std::function<bool(std::string_view, std::size_t)>& stale, double now);
    /// **The light `owner` holds on `fixtures`, and nothing else it has set there**: their dimmers
    /// and colours back to parked. What its TEST put up on lamps its own effect lights nothing on
    /// (`parkForTest`, `litBy`) — under a look MANUAL puts up, nobody else would take it down.
    void releaseLights(std::string_view owner, const FixtureSet& fixtures, double now);
    /// How long a released rule's lights take to get back to parked.
    static constexpr double kReleaseSeconds = 0.5;

    /// Advances every running effect and writes the frames. Call every round, effect or no
    /// effect — that is what makes a duration mean seconds rather than rounds.
    void tick(double now);

    /// Holds one raw channel at `level` for `seconds`, then puts it back where it was.
    ///
    /// **Addressed by channel and not by role**, which is what makes this the patch editor's
    /// and not a rule's. What an operator is checking from the truss is that *channel 72 is
    /// this fixture's blue* — and two channels of one fixture can carry the same role, or
    /// none at all, and `Role::Unused` is exactly the channel somebody wants to poke at to
    /// find out what it does. A role could not name any of those.
    ///
    /// It goes back on its own, which is the whole point of a test: pressing it during a set
    /// must not leave a channel somewhere the operator has to remember to undo. Nor is it held
    /// across a re-patch: `setPatch` lets go of it and puts the channel back first — a hold left
    /// running then was a TEST stuck on.
    ///
    /// **Where it goes back to is where the channel would have come to rest without it**
    /// (`restOf`), and the same for a flash that returns to "wherever the channel is" (IDENTIFY).
    /// Over another TEST or IDENTIFY, that is the level the first is going to put back: read as it
    /// stood, a second press left a dimmer at full or a laser zone armed. Over a fade — a rule's,
    /// or a lamp being handed back — it is the end of the fade, which this has cut short.
    ///
    /// **It is nobody's**, and so is IDENTIFY's flash: neither takes a channel from the rule that
    /// lit it, so muting that rule still gives the channel back.
    ///
    /// **A laser zone's arm and clip channels are held `kZoneTestSeconds` at most, and a second
    /// TEST on one never holds it past the first's end** — a TEST pressed again and again within
    /// the hold cannot keep a zone armed.
    void holdChannel(PortAddress universe, std::uint16_t channel, std::uint8_t level,
                     double seconds, double now);
    /// The longest a TEST holds a laser zone's Arm, ClipBank or ClipSelect channel. See
    /// `holdChannel`.
    static constexpr double kZoneTestSeconds = 3.0;

    /// Stops every effect and **holds the levels where they are** — PANIC: the lights freeze
    /// rather than going dark. A TEST, an IDENTIFY or a lamp part way through being handed back is
    /// not part of that look, and goes to where it was going at once (`settlePassing`).
    ///
    /// The reasoning is a live-show one. takt4 may be one source among
    /// several on a rig, and a node may be merging it with a desk; a panic button that drove
    /// every channel to zero would fight the desk down and black out a stage that was not
    /// takt4's to black out. Freezing gives back control without taking anything away. A
    /// blackout is available as an effect a rule can fire, which is where a deliberate one
    /// belongs.
    void cancelAll() noexcept;

    /// **Every laser zone disarmed and its clip taken off** — arm, clip bank and clip select to
    /// zero, at once, on every fixture that has them — and nothing else touched. What PANIC does
    /// to the lasers after freezing the lights, and what the input going quiet does to them: a
    /// frozen laser look is still a beam in the air, and a
    /// laser holding its last clip through a silence is a beam nobody is driving. Nothing at all
    /// for a patch with no laser zone. The next clip effect arms a zone again.
    void disarm(double now);

    /// **The shutter of every fixture that nothing else darkens** (`shutterOnly`) closed, at once —
    /// a laser with a shutter and no dimmer, whose beam PANIC and STOP both left on. What PANIC
    /// does to those after freezing the rest, for the reason `disarm` gives.
    void closeShutters() noexcept;
    /// Those shutters back where they are parked, unless a rule has driven one since — PANIC let go
    /// of. One parked open has no rule that would open it again. **Only the ones `closeShutters`
    /// closed**: one a rule had shut before PANIC stays shut, or letting go of PANIC opened a laser
    /// that was dark when it was pressed — and it is that rule's again, so muting the rule opens
    /// it.
    void parkShutters() noexcept;

    /// Every effect stopped and every light-emitting channel of every fixture taken to zero, with
    /// every laser zone disarmed and every shutter that is a fixture's only way to go dark closed —
    /// the whole patch at once, and nothing that configures a fixture: any other shutter, or a
    /// head's position, stays where it is. **Stop and quit**; PANIC is `cancelAll`, which freezes.
    /// Every channel it darkens is nobody's afterwards; see `parkUnowned`. **And the rig rests dark
    /// from here until that**: a fixture edited, or a lamp a TEST lets go of, goes to dark rather
    /// than to where it is parked, or a lamp parked lit came on with takt4 stopped.
    void blackout() noexcept;

    /// **Every channel no rule holds, back where its fixture is parked** — what START does, after a
    /// STOP darkened the rig (`blackout`). A par parked white, so that a dimmer rule alone lights
    /// it, came back from a STOP with no colour, and that rule lit nothing until takt4 was opened
    /// again. A channel an effect is moving is left to it.
    void parkUnowned() noexcept;

    /// **The dimmers and colours of the fixtures in `fixtures` back where they are parked**, for a
    /// TEST pressed while takt4 is stopped: `blackout` took them to zero with the rest, and a
    /// dimmer rule's TEST then raised the dimmer over no colour, and a colour rule's set a colour
    /// under no dimmer. **They are `owner`'s, the rule being tested, as if it had lit them**, so
    /// letting go of its lights lets go of these: nobody's, a lamp the rule cannot reach at all, or
    /// one another rule still pointed somewhere, stayed lit.
    ///
    /// The last rule tested on a lamp has it: what another TEST lit there (`tested` says whose
    /// those are) is taken, still moving or on its way out — and **left as bright as it was, where
    /// that is brighter than it is parked**: most lamps are parked at nothing, and a dimmer tested
    /// after a colour came up over none. Not what the effect coming sets itself, its dimmer or its
    /// colours: a fade up from the light the last TEST left was no fade at all.
    /// Not what anything else holds: a look MANUAL put up, a channel's TEST, an IDENTIFY. Never a
    /// shutter: a TEST of a laser's pattern does not open its beam.
    ///
    /// And for a look MANUAL puts up over a TEST, on the lamps it lights (`litBy`): the end of the
    /// TEST is not the end of that.
    /// `kind` and `aimed` are the effect's that is coming, and its role's.
    void parkForTest(const FixtureSet& fixtures, std::string_view owner, EffectKind kind,
                     Role aimed, const std::function<bool(std::string_view)>& tested);

    /// Those of `fixtures` whose light an effect of `kind`, aimed at `role` if it is one that is,
    /// has a say in: a colour on a lamp that mixes one, a level on a dimmer or an emitter.
    FixtureSet litBy(const FixtureSet& fixtures, EffectKind kind, Role role) const noexcept;

    /// Every level back to its fixture's parked value, and every effect stopped. **Only the
    /// tests call it**, to start a case from the rig as patched: a preset load goes through
    /// `setPatch`, and panic is `cancelAll`.
    void reset();

    /// The universes the patch uses, ascending. Stable between `setPatch` calls.
    const std::vector<PortAddress>& universes() const noexcept { return universes_; }

    /// How long a universe that has left the patch goes on being sent zeros. Three seconds is
    /// about 130 frames: any node that is listening hears one. See `setPatch`.
    static constexpr double kReleasedSeconds = 3.0;
    /// The universes that have left the patch and are still being sent zeros — see `setPatch`.
    /// `levels` and `revision` answer for them as for any other; `tick` lets each go
    /// `kReleasedSeconds` after the first tick that saw it released.
    const std::vector<PortAddress>& released() const noexcept { return releasedUniverses_; }

    /// One universe's 512 levels — all zero for a released one — or an empty span when the patch
    /// does not use it.
    std::span<const std::uint8_t> levels(PortAddress universe) const noexcept;

    /// How many times this universe's levels have changed: what a delayed node's history keeps a
    /// frame for, and skips an unchanged one by. A released universe's moves on every tick.
    std::uint64_t revision(PortAddress universe) const noexcept;

    /// Effects currently animating.
    std::size_t running() const noexcept { return running_.size(); }
    /// Whether any of them is `owner`'s.
    bool animating(std::string_view owner) const noexcept;
    /// Effects started since construction.
    std::uint64_t started() const noexcept { return started_; }
    /// Effects that reached no channel — aimed at fixtures that have not got them, or at no
    /// fixture at all. Counted rather than silent, for the reason `RuleSink::undeliverable`
    /// gives: a rule firing into nothing looks exactly like a rule that never fires.
    std::uint64_t missed() const noexcept { return missed_; }

private:
    /// A fixture index that is not one — a TEST hold, which is addressed by channel.
    static constexpr std::uint16_t kNoFixture = 0xFFFF;
    /// `Track::component` for a virtual dimmer's intensity; a color component is 1 + its
    /// index in `kEmitters`.
    static constexpr std::uint8_t kIntensity = 0;

    /// One channel an effect is driving, in unit terms so that 8-bit and 16-bit are the same
    /// arithmetic everywhere but the write — or one half of a **virtual** fixture's state.
    struct Track {
        std::uint32_t buffer = 0;
        /// 0-based within the universe. `channelOf` hands out 1-based DMX numbers; this is
        /// the one place they are turned into indices.
        std::uint16_t channel = 0;
        /// The low byte of a 16-bit pair, or `kNoChannel`.
        std::uint16_t fine = kNoChannel;
        double from = 0.0;
        double to = 0.0;
        /// Which color component this track carries, for `HueSweep` — which computes a
        /// color per round rather than interpolating three independent numbers.
        Role role = Role::Unused;
        /// Which fixture of the patch it was built for, and the role it addressed there — what
        /// lets `setPatch` re-aim it at the same fixture in a new patch. `kNoFixture` for a
        /// channel TEST hold.
        std::uint16_t fixture = kNoFixture;
        Role source = Role::Unused;
        /// Which of the fixture's channels carrying `source` this is (`channelOf`'s `nth`): a
        /// bar of cells has a track per cell — as many as a universe holds, not the 256 a byte
        /// counted to, which left the rest of a long dimmer strip dark.
        std::uint16_t nth = 0;
        /// Whether this drives a virtual fixture's state (`Virtual`) rather than a channel, and
        /// which part of it: `kIntensity`, or 1 + a `kEmitters` index.
        bool isVirtual = false;
        std::uint8_t component = 0;
        /// **A switch, not a fade**: `from` for as long as the effect runs and `to` the moment
        /// it ends. A laser zone's arm and clip channels under a blackout — the clip number
        /// faded would play every clip between, and the zone disarmed at the start would hide
        /// the fade it is the end of.
        bool step = false;
    };

    /// A pan and tilt pair, driven together. Movement cannot be expressed as two independent
    /// tracks: a circle is one figure in two channels, and interpolating them separately would
    /// make it a diagonal line. One per head of a fixture with several (`headsOf`).
    struct Move {
        /// See `Track::fixture`.
        std::uint16_t fixture = kNoFixture;
        /// Which head: the fixture's nth pan and nth tilt (`channelOf`'s `nth`), so `setPatch`
        /// re-aims it at the same head. See `Track::nth`.
        std::uint8_t nth = 0;
        /// How far this head trails the first the move reached on its fixture, 0 to 1 — a turn
        /// of a path, or the move's duration of a position (`Payload::spread`).
        double lag = 0.0;
        std::uint32_t buffer = 0;
        std::uint16_t pan = kNoChannel;
        std::uint16_t panFine = kNoChannel;
        std::uint16_t tilt = kNoChannel;
        std::uint16_t tiltFine = kNoChannel;
        /// Where the head was when the effect started, as a fraction of its **whole** travel.
        double fromPan = 0.0;
        double fromTilt = 0.0;
        /// Where it is going, or the centre a path orbits — same units.
        double toPan = 0.0;
        double toTilt = 0.0;
        /// This fixture's own movement window, same units. A path's radius is scaled by it, so
        /// one rule aimed at six heads with six different limits stays inside all six.
        double panLow = 0.0;
        double panHigh = 1.0;
        double tiltLow = 0.0;
        double tiltHigh = 1.0;
    };

    struct Running {
        Payload payload;
        double start = 0.0;
        double duration = 0.0;
        std::vector<Track> tracks;
        std::vector<Move> moves;
        /// Who started it: an index into `owners_`, 0 for nobody. See `start`.
        std::uint16_t owner = 0;
        /// **Passing through rather than part of the look**: a TEST or an IDENTIFY, which puts back
        /// what it found, and a lamp being handed back to parked. It takes no channel over
        /// (`claim`), and nothing that stops the effects leaves one part way (`settlePassing`).
        bool passing = false;
    };

    /// Where a move has a head at `now`, each as a fraction of its whole travel.
    struct Aim {
        double pan = 0.0;
        double tilt = 0.0;
    };
    static Aim aimAt(const Running& running, const Move& move, double now) noexcept;
    /// How much of `running` has gone by `now`: 0 to 1, and 1 exactly from the moment `tick` ends
    /// it.
    static double progressAt(const Running& running, double now) noexcept;

    /// One universe's channels, a bit each.
    using ChannelSet = std::bitset<kChannelsPerUniverse>;

    /// What the patch says a channel is: which fixture it belongs to, its place in it, its role and
    /// its parked level. A channel whose meaning moved is re-parked by `setPatch`; one that kept it
    /// keeps its level.
    struct Meaning {
        bool covered = false;
        /// An index into the patch it was read from — `setPatch` compares two through `mapped`.
        std::uint16_t fixture = kNoFixture;
        std::uint16_t position = 0;
        Role role = Role::Unused;
        std::uint8_t parked = 0;
        friend bool operator==(const Meaning&, const Meaning&) = default;
    };

    struct Buffer {
        PortAddress universe = 0;
        std::array<std::uint8_t, kChannelsPerUniverse> levels{};
        /// What the patch makes of each channel — see `Meaning` and `setPatch`.
        std::array<Meaning, kChannelsPerUniverse> meaning{};
        /// Who drove each channel last — an index into `owners_`, 0 for nobody. See `start`.
        std::array<std::uint16_t, kChannelsPerUniverse> owner{};
        /// The shutters `closeShutters` found open and closed: the ones `parkShutters` opens.
        ChannelSet shut;
        /// And whose each one it found shut already was, 0 for nobody's: `parkShutters` gives it
        /// back. Not left in `owner`, or that rule muted under PANIC opened the laser.
        std::array<std::uint16_t, kChannelsPerUniverse> shutBy{};
        std::uint64_t revision = 0;
    };

    /// **A fixture with no dimmer channel that emits light** — the LED par — has its brightness
    /// kept here, apart from its color, and its emitter channels written as color × intensity.
    ///
    /// It used to take the hue for a dimmer effect from the channels' *current* levels, so once
    /// a flash had decayed to zero the fixture read as dark and was taken as white: a color rule
    /// and a beat flash gave the chosen color on the first flash and white on every one after.
    /// A color effect now moves the color and a dimmer effect the intensity, and neither forgets
    /// the other.
    struct Virtual {
        bool active = false;
        double intensity = 1.0;
        std::array<double, kEmitters.size()> color{};
        /// Whether the channels need writing again from the two above.
        bool dirty = false;
        /// **Whether its colour is the white a dimmer gave it** — a dimmer effect aimed at it while
        /// it had no colour (`buildFor`'s `addIntensity`) — rather than a colour a rule or a hand
        /// chose. Such a white belongs with the intensity: it goes back to parked when whoever
        /// drives the intensity is released (`release`). It was owned by nobody, so muting or
        /// deleting a dimmer rule brought the intensity back up to full and left the white there:
        /// a dark par faded up to full white and stayed. Cleared by any colour effect that leaves
        /// a colour of its own (`claim`), and by everything that takes the colour to parked.
        bool white = false;
        /// Who drove the intensity (0) and each colour (1 + its `kEmitters` index) last, as
        /// `Buffer::owner` does a channel.
        std::array<std::uint16_t, kEmitters.size() + 1> owner{};
        /// Each emitter's channels, 0-based in the fixture's universe, every cell's in order —
        /// laid out with the patch (`layOut`). Found again with `channelOf` on every round, a pixel
        /// bar cost cells × channels each time it was written: a square of its size, a thousand
        /// times a second.
        std::array<std::vector<std::uint16_t>, kEmitters.size()> channels;
    };
    /// Fills `state.channels` from `fixture`.
    static void layOut(Virtual& state, const Fixture& fixture);

    /// Whether the rig rests dark: `blackout` has gone and `parkUnowned` has not come since.
    bool dark_ = false;
    /// Where the channel at `position` of `fixture`, one of `patch`, rests when no rule holds it:
    /// parked — or, in a rig resting dark, dark, if it is one of those that light the fixture.
    std::uint8_t restingAt(const std::vector<Fixture>& patch, const Fixture& fixture,
                           std::size_t position) const noexcept;

    /// The index of `universe` in `buffers_`, or `npos`.
    std::size_t bufferOf(PortAddress universe) const noexcept;
    /// Writes one channel, 8-bit or 16-bit, from a unit value. Bumps the buffer's revision
    /// only when a byte really moved.
    void writeChannel(std::uint32_t buffer, std::uint16_t channel, std::uint16_t fine,
                      double unit) noexcept;
    /// Reads one channel back as a unit value — where a fade starts from.
    double readChannel(std::uint32_t buffer, std::uint16_t channel,
                       std::uint16_t fine) const noexcept;
    /// Fills `running`'s tracks and moves for one fixture — the `index`th of the patch. False
    /// when this fixture has none of the channels the payload needs.
    bool buildFor(std::size_t index, const Payload& payload, Running& running);
    /// Applies one running effect at `now`.
    void evaluate(const Running& running, double now);
    /// Writes one track's value, to its channel or to its virtual fixture's state.
    void writeTrack(const Track& track, double unit) noexcept;
    /// Writes every virtual fixture whose state moved to its channels, as color × intensity —
    /// **except a channel a TEST is holding at `now`** (`holdChannel`): rewritten every round a
    /// par animated, a TEST on its red channel showed the animation rather than the test level,
    /// and read as the wrong channel. Rewritten once the hold lets go (`tick`).
    void composeVirtuals(double now) noexcept;
    /// The end of `track` the effect leaves it at: `from` for one that goes out and comes back.
    static double& endOf(const Running& running, Track& track) noexcept;
    /// The level that is: what `track` of `running` is left at when the effect ends.
    static double finalOf(const Running& running, const Track& track) noexcept;
    /// A channel's level as it would stand **without a TEST hold on it**: the level the hold is
    /// keeping to put back, or the channel as it is. Where a fade starts. `fine` is read as it is
    /// (a TEST holds one byte).
    double hereOf(std::uint32_t buffer, std::uint16_t channel, std::uint16_t fine) const noexcept;
    /// **Where a channel comes to rest once what is moving it has finished** — a TEST let go, an
    /// IDENTIFY decayed, a fade arrived — or where it is, when nothing is. What an effect that puts
    /// a channel back puts back: read as it stood, the channel was left at whatever level the first
    /// of two happened to be passing through.
    double restOf(std::uint32_t buffer, std::uint16_t channel, std::uint16_t fine) const noexcept;
    /// The same for one half of virtual fixture `fixture` (`Track::component`). With `passingOnly`,
    /// only a passing effect is looked past (`Running::passing`): a rule's own fade is read where
    /// it is.
    double restOfVirtual(std::size_t fixture, std::uint8_t component,
                         bool passingOnly) const noexcept;
    /// Marks the virtual fixture whose colour `channel` of `buffer` carries, if there is one, to be
    /// written again by `composeVirtuals`.
    void rewriteVirtualOn(std::uint32_t buffer, std::uint16_t channel) noexcept;
    /// A virtual fixture's state, read from its channels as they stand — for a new patch.
    Virtual virtualFromLevels(const Fixture& fixture) const;
    /// Drops the channels `running` is about to drive from every effect already driving them.
    void preempt(const Running& running);
    /// Calls `act(buffer, channel, fixture, position)` for the shutter channels of every fixture
    /// nothing else darkens: `shutterOnly`, and the other half of a fixture with two start
    /// addresses has no dimmer or colour either.
    template <typename Act>
    void forLoneShutters(Act&& act) noexcept;
    /// Lets go of every channel TEST hold (`holdChannel`), each channel put back where its
    /// hold found it. A patch change does this first.
    void releaseTestHolds() noexcept;
    /// **Every passing effect (`Running::passing`) at its end at once**: a TEST put back, an
    /// IDENTIFY over, a lamp being handed back at its parked level. PANIC and STOP do this first:
    /// each stops every effect where it is, and nothing would ever have moved these again.
    void settlePassing() noexcept;
    /// Empties `staging_` for a new effect. **Every field, in the one place**: a TEST that filled
    /// some of them by hand kept the owner of whatever had been launched last.
    void stage(const Payload& payload, double now, double duration, std::uint16_t owner);
    /// `start`, on the fixtures `fixtures` names — or, with `everyFixture`, on every enabled
    /// fixture of the patch, past the `kMaxRoutableFixtures` a mask can name. `disarm`'s.
    void launch(const Payload& payload, double now, const FixtureSet& fixtures, bool everyFixture,
                std::uint16_t owner = 0);
    /// Marks every channel and virtual part `running` drives as its owner's — unless it puts back
    /// what it found, and so takes nothing over.
    void claim(const Running& running) noexcept;
    /// `owner`'s index in `owners_`, added if it is new; 0 for empty.
    std::uint16_t ownerIndex(std::string_view owner);
    /// The half of `release` and `releaseOn` that hands back: every channel and virtual part on
    /// fixture `i` whose owner `goes(owner, i)`, faded or switched back to parked — only those that
    /// light it, for `releaseLights`.
    void handBack(const std::function<bool(std::uint16_t, std::size_t)>& goes, double now,
                  bool lightsOnly = false);
    /// Re-aims every running effect at the new patch, by fixture — see `setPatch`.
    /// `mapped[i]` is where the old patch's fixture `i` is in the new one, or `kNoFixture`, and
    /// `reparked` the channels of each of `buffers_` just put back to their parked level.
    void retarget(const std::vector<std::uint16_t>& mapped,
                  const std::vector<ChannelSet>& reparked);

    std::vector<Fixture> patch_;
    /// One per fixture of `patch_`; see `Virtual`.
    std::vector<Virtual> virtuals_;
    std::vector<Buffer> buffers_;
    std::vector<PortAddress> universes_;
    /// A universe that has left the patch, being sent zeros — see `released`.
    struct Released {
        PortAddress universe = 0;
        /// When it stops being sent; negative until the first `tick` after it was released,
        /// which is the first moment this object knows the time.
        double until = -1.0;
        std::uint64_t revision = 0;
    };
    std::vector<Released> released_;
    /// `released_`'s universes, in the same order, for `released()` to hand out whole.
    std::vector<PortAddress> releasedUniverses_;
    std::vector<Running> running_;
    /// Where `start` builds an effect's tracks before deciding whether it reached anything.
    /// Kept as a member so that the *building* reuses one buffer; the effect that survives is
    /// copied into `running_`, which is the one allocation a fire costs.
    Running staging_;
    std::uint64_t started_ = 0;
    std::uint64_t missed_ = 0;
    /// The rules that have started an effect, by id; index 0 is nobody. Indexes rather than
    /// strings on every channel, and never shrunk, so an index stays its rule's.
    std::vector<std::string> owners_{std::string{}};
};

} // namespace takt4::dmx
