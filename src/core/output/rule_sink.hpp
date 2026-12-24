#pragma once

#include "core/output/transports.hpp"
#include "core/trigger/rule.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace takt4::output {

/// The status byte a kind and a channel put on the wire: `0x80` note off, `0x90` note on,
/// `0xB0` control change, `0xC0` program change, `0xE0` pitch bend, with the channel counted
/// from one by people and from zero on the wire.
///
/// Out here rather than inside the .cpp so a test can state the mapping directly. It is the
/// half of the note-off fix that a counter cannot see: a rule can decide to release and
/// still put `0x90` on the cable, which is exactly the bug that left a laser clip latched
/// on.
unsigned char midiStatusFor(trigger::Message::Kind kind, int channel) noexcept;

/// How many bytes that kind occupies. Program change is two; everything else is three.
std::size_t midiLengthFor(trigger::Message::Kind kind) noexcept;

/// The adapter between the rules and the transports: one `trigger::Message` becomes
/// one OSC datagram or one MIDI message.
///
/// **It exists so that neither side has to know the other.** `trigger` builds messages and
/// has no business owning a socket; `Transports` sends takt4's namespace and has no business
/// knowing what a rule is. This is the one file that includes both, which is what keeps
/// `core/output` out of `core/trigger`'s headers and lets a test drive the whole rule engine
/// against a recording sink instead.
///
/// On the output thread, like everything it touches. Nothing here throws: an OSC target that
/// has gone away or a MIDI port that has been unplugged is counted, not raised, because a
/// rule failing to reach one host must not stop it reaching the others.
///
/// **When each message goes is decided here, and only from `Message::moment`.** Every target
/// has a message at its moment plus the rig-wide offset plus the target's own delay, or at
/// once if that has already gone. OSC holds its datagrams in `OscPublisher`; MIDI and the start
/// of a lighting effect are held here, in `releaseDue`. The output thread fires a beat early —
/// on a prediction, by as much as the earliest target needs — so a negative offset lands before
/// the beat it belongs to rather than before the one after.
class RuleSink final : public trigger::Sink {
public:
    /// The transports must outlive this.
    explicit RuleSink(Transports& transports) noexcept;

    /// False when some of it was refused: a queue full (`kMaxQueued`), or lighting held back by
    /// `holdLighting`. A message that reached no output at all is still taken — it is counted as
    /// undeliverable, and nothing is waiting to be let go of on an output that is not there.
    bool send(const trigger::Message& message) override;
    /// The same, from a rule: a lighting effect remembers whose it is, so the rule's channels
    /// can be given back (`letGoOfLighting`).
    bool sendFrom(const trigger::Message& message, std::string_view ruleId) override;
    /// What is held on `beat` or before, MIDI, lighting and OSC, brought forward to `moment`: see
    /// `trigger::Sink::bringForward`.
    void bringForward(std::uint64_t beat, double moment) override;

    /// A Note Off that was waiting out an output's delay and then did not go, its device having
    /// gone meanwhile: the note is still on over there.
    struct UnsentOff {
        std::size_t target = 0; ///< the output's place in the list
        int channel = 1;
        int number = 0;
        double moment = 0.0;
    };
    /// Those since the last call, for `OutputRunner` to hold again.
    std::vector<UnsentOff> takeUnsentOffs() noexcept { return std::exchange(unsent_, {}); }
    /// **The lighting of the rules `stale` names, back to parked** — those rules muted, switched
    /// off or deleted. Their effects still held for their moment are dropped, and every channel
    /// one of them drove last goes back to its fixture's parked level (`dmx::DmxEngine::release`).
    void letGoOfLighting(const std::function<bool(std::string_view)>& stale, double now);
    /// The effects of rule `rule` still held for their moment, kept off the fixtures in `dropped`,
    /// and dropped where that is all of them.
    void narrowLighting(std::string_view rule, const dmx::FixtureSet& dropped);
    /// That, for fixtures it is aimed at no more, and its channels there back to parked
    /// (`dmx::DmxEngine::releaseOn`).
    void letGoOfFixtures(std::string_view rule, const dmx::FixtureSet& dropped, double now);
    /// Whether a lighting message of `rule` is still held for its moment.
    bool holdsLighting(std::string_view rule) const noexcept {
        return std::any_of(dmxQueue_.begin(), dmxQueue_.end(),
                           [rule](const HeldDmx& held) { return held.rule == rule; });
    }

    /// The output thread's clock, which is what every hold is measured against — and where on
    /// it a lighting effect starts, since an effect **starts** at an instant and runs for a
    /// duration.
    ///
    /// Set by `OutputRunner` at the top of every round and before every command it applies,
    /// before any rule is evaluated. The OSC publisher is told the same, so a datagram and a
    /// note sent in one round agree about what "now" is.
    void setNow(double now) noexcept;

    /// Sends every held MIDI message, and starts every held lighting effect, whose time has
    /// come. Every round, after the rules.
    void releaseDue(double now);
    /// Sends and starts everything held, now, whatever it was waiting for. For a PANIC, a stop
    /// and quitting, where a release held back for a delayed target must still go. (When the
    /// targets or the patch are replaced, what is held is moved instead: `remap`.)
    void flushQueued();
    /// Sends now every held MIDI message for the outputs in `outputs` (routing bits), and keeps
    /// the rest. For an output that is going: see `trigger::TriggerEngine::flushFollowUpsTo`.
    void flushQueuedTo(std::uint64_t outputs);
    /// Moves what is held after the outputs (`outputs`) or the patch (`fixtures`) changed —
    /// see `trigger::remapBits`. A held MIDI message follows its output to where it now sits,
    /// and is dropped with it when it is gone; a held effect's fixtures likewise. Empty leaves
    /// that half alone. It used to be flushed instead, so a note off owed a beat later went out
    /// the moment an output was renamed.
    void remap(const std::vector<int>& outputs, const std::vector<int>& fixtures);
    /// Forgets every held lighting effect without starting it. For a PANIC, which freezes the
    /// lights where they are: an effect started only to be frozen on its first frame would be a
    /// flash held at full.
    void dropQueuedLighting() noexcept { dmxQueue_.clear(); }
    /// Forgets, unsent, every held message that puts on what only a release takes off: a laser
    /// clip, and a MIDI Note On — a Liberation clip on a rig that drives it by MIDI. For the input
    /// going quiet (`OutputRunner::letGoOfTheRig`): the tracker calls beats until the moment it
    /// says "no signal", so the last beat's clip was often still waiting out the latency, and armed
    /// its zone after the disarm with nothing left to take it off.
    /// Releases stay held, and so do the lamps' cues — the lamps keep their levels through a
    /// silence.
    void dropQueuedHolds() noexcept;
    /// **Forgets, unsent, every press still waiting out an output's delay** — a rule's fire, or a
    /// follow-up that is a gesture of its own (`trigger::isPress`) — and keeps every release.
    /// For PANIC, STOP and quit, before the releases are paid out and the rest flushed: what was
    /// queued used to go at once, presses and all, so a STOP pressed within the latency after a
    /// beat sent that beat's clip press or Note On — a rule firing after the button that says
    /// nothing does. A release whose press is dropped goes anyway, to a receiver that never had
    /// the press, which lets go of nothing and harms nothing.
    void dropQueuedPresses() noexcept;
    /// While true, lighting is not sent: for the moment a PANIC pays out every release it owes,
    /// which it does so that a clip or a laser note lets go. The lights are to be frozen where
    /// they are, and a lighting release is the fired effect
    /// again at the release level — on a rule that snaps, a lamp turned off.
    /// Most are held here until their moment and dropped with `dropQueuedLighting`; this is
    /// for the rest — a release owed a little ahead on a rig whose offset is further ahead
    /// still, whose moment has already passed and which would otherwise be started at once.
    void holdLighting(bool held) noexcept { lightingHeld_ = held; }
    /// MIDI messages and lighting effects waiting for their time.
    std::size_t queued() const noexcept { return midiQueue_.size() + dmxQueue_.size(); }

    /// Messages handed to a transport that was actually switched on. A rule firing into an
    /// app with no OSC target and no MIDI port sends nothing, and says so here rather than
    /// looking like a rule that never fired.
    std::uint64_t delivered() const noexcept { return delivered_; }
    /// Messages with nowhere to go — no OSC target, or no MIDI port open.
    std::uint64_t undeliverable() const noexcept { return undeliverable_; }
    /// Held messages dropped because too many were already waiting. See `kMaxQueued`.
    std::uint64_t dropped() const noexcept { return dropped_; }

    /// How many held messages may wait at once, of each kind. A second of delay on a rule
    /// firing every 32nd note at 215 BPM is 115; past this something upstream is wrong, and
    /// dropping the newest with a count beats growing a queue on the thread with a MIDI clock.
    ///
    /// **A release is refused only at twice this**: a Note Off or a clip taken off dropped is a
    /// note or a beam left on, where a press dropped is a cue missed. And one refused even so
    /// leaves its hold in place for the next PANIC, Stop or silence to let go of (`send`).
    static constexpr std::size_t kMaxQueued = 512;

private:
    bool sendOsc(const trigger::Message& message);
    bool sendMidi(const trigger::Message& message);
    bool sendDmx(const trigger::Message& message, std::string_view rule);
    /// Starts one effect at `at` — now, or the moment it was held for — counting whether it
    /// reached a real channel. `rule` is whose it is, empty for nobody's.
    void startDmx(const dmx::FixtureSet& fixtures, const dmx::Payload& payload, double at,
                  std::string_view rule);

    Transports& transports_;
    /// See `setNow`. Zero until the first round, which only matters offline: an effect started
    /// at zero runs its duration from zero, and the first `tick` is at zero too.
    double now_ = 0.0;
    std::uint64_t delivered_ = 0;
    std::uint64_t undeliverable_ = 0;
    std::uint64_t dropped_ = 0;
    bool lightingHeld_ = false;

    /// One MIDI message held for one target. The target's index rather than its port: the
    /// port is looked up again when it goes, and `remap` moves the index when the list changes,
    /// so it still names the device it was meant for.
    ///
    /// **Its moment, not a time it is due**: when it goes is worked out as it is looked at, from
    /// the rig's offset and the target's delay as they are then. A due time fixed as it was held
    /// let a delay dragged shorter send a note off held after it ahead of the note on held
    /// before — Note Off, then Note On, and the note stuck on past PANIC, which had nothing left
    /// to release. Two messages about two moments now go in that order whatever the delay does.
    struct HeldMidi {
        double moment = 0.0;
        std::size_t target = 0;
        std::array<unsigned char, 3> bytes{};
        std::size_t length = 0;
        /// A press rather than a release: see `dropQueuedPresses`.
        bool press = false;
        /// A follow-up's beat and its press's moment: see `bringForward`.
        std::uint64_t beat = 0;
        double pressMoment = 0.0;
    };
    /// One lighting effect held until its start, by its moment for the same reason.
    struct HeldDmx {
        double moment = 0.0;
        dmx::FixtureSet fixtures{};
        dmx::Payload payload;
        /// The rule that sent it, or empty.
        std::string rule;
        /// A press rather than a release: see `dropQueuedPresses`.
        bool press = false;
        /// A follow-up's beat and its press's moment: see `bringForward`.
        std::uint64_t beat = 0;
        double pressMoment = 0.0;
    };
    /// When each goes, as things are now.
    double dueOf(const HeldMidi& held) const noexcept;
    double dueOf(const HeldDmx& held) const noexcept;
    /// Sends one held message to its device, and remembers a Note Off that did not go.
    void sendHeld(const HeldMidi& held);
    /// Sends now every MIDI message held for `target` due by `until`, in the order held — before
    /// a message for it that is going at once, so it cannot overtake them.
    void sendHeldMidi(std::size_t target, double until);
    /// The same for the lighting held.
    void startHeldDmx(double until);
    /// Tells the Art-Net nodes which universes have a cue held, and when it starts.
    void sayUpcomingCues();
    /// In the order queued, and released in that order among whatever has come due — the rule
    /// `OscPublisher` keeps for its own queue, for the same reason — with whatever was held
    /// before a message for its target, due within `kReleaseFirstSeconds` after it, going ahead
    /// of it.
    std::vector<HeldMidi> midiQueue_;
    std::vector<HeldDmx> dmxQueue_;
    /// See `takeUnsentOffs`.
    std::vector<UnsentOff> unsent_;
    /// Reused for `sayUpcomingCues`.
    std::vector<std::pair<dmx::PortAddress, double>> upcoming_;
};

} // namespace takt4::output
