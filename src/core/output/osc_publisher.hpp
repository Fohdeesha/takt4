#pragma once

#include "core/features/intensity.hpp"
#include "core/output/osc_message.hpp"
#include "core/output/osc_sender.hpp"
#include "core/output/output_target.hpp"
#include "core/tracking/tempo_tracker.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace takt4::output {

/// takt4's generic OSC namespace, published to any number of targets.
///
/// A generic namespace, the same whichever host preset is active, so anything can consume it
/// with zero configuration. These addresses are that namespace:
///
///     /takt4/bpm         float   the published tempo
///     /takt4/bar         int     which bar it is, 1 on the first locked downbeat; on downbeats
///     /takt4/phrase      int     which bar of its phrase that bar is, 1..L; on downbeats
///     /takt4/beat        int     1, on every beat
///     /takt4/beat/bar    int     which beat of the bar it was, 1..N
///     /takt4/downbeat    int     1, on downbeats only
///     /takt4/confidence  float   0 to 1
///     /takt4/contrast    float   0 to 1: the beats over the music between them
///                                (`TempoState::contrast`)
///     /takt4/locked      int     0 or 1
///     /takt4/meter       int     N, the detected beats per bar
///     /takt4/phrase_len  int     L, the bars a phrase is counted in (`setPhraseBars`)
///     /takt4/intensity   int     0 calm, 1 normal, 2 intense: the intensity classifier's
///     /takt4/resync      int     1, when the tracker has just re-found itself
///
/// And one more, with every beat after `/downbeat`:
///
///     /takt4/beat/timing float float int   ms since the beat, ms until the next, the run's
///                                          beats so far (see `publishBeat`)
///
/// **`/bar` and `/phrase` come before the `/beat` of the downbeat they number**, at its moment,
/// so a receiver knows which bar a downbeat is as the downbeat arrives. `/phrase` 1 is the first
/// bar of a phrase — bars 1, L + 1, 2L + 1 — which is what a show fires a phrase's cue on. The bars
/// are the output thread's count (`OutputRunner`), the one the rules count in and the window shows.
///
/// The six state addresses are sent on every beat, and between beats when a value changes —
/// the tempo by more than 0.005 BPM, the confidence by more than 0.005 — so a consumer that
/// started late is right again within a beat rather than waiting for the operator to touch
/// something. **Only while a run is locked** (`publishState`): nothing before the first lock,
/// nothing while stopped, and `/locked 0` once when the lock goes or the run stops.
///
/// To every target that wants them — `OutputTarget::sendsNamespace`, which an output has off
/// until it is asked for. A target with it off is sent the rules aimed at it and nothing of this.
///
/// Host presets (Resolume, TouchDesigner, QLC+) fill in address templates and belong
/// to the trigger engine; this is the layer underneath them, and is never a hardcoded code
/// path for any one host.
/// Whether `prefix` is one `OscPublisher` will take: it starts with '/', does not end with
/// one, and every address built from it is a legal OSC address.
///
/// Its own function so that a settings file can be checked **before** a publisher is built
/// from it. The constructor throws on a bad prefix, and it runs inside `Transports`'s — so a
/// hand-edited `"oscPrefix": "vj"` used to stop takt4 opening at all, with no window and no
/// message, on every launch until somebody found the file.
bool isValidOscPrefix(std::string_view prefix);

/// Whether a rule's message is a press or a release — what `OscPublisher::dropPresses` goes by.
enum class Gesture : bool { Release, Press };

/// What a held follow-up is owed on: its beat (`trigger::Message::beat`), or zero for anything
/// that is not one, and the moment of the press it follows. `OscPublisher::bringForward` goes by
/// it.
struct OwedOnBeat {
    std::uint64_t beat = 0;
    double pressMoment = 0.0;
};

class OscPublisher {
public:
    /// The namespace prefix, so a second instance on the same network can be told apart.
    /// "/takt4" by default; a trailing '/' is not wanted and not accepted — see
    /// `isValidOscPrefix`, which is the test this throws on.
    explicit OscPublisher(std::string prefix = "/takt4");

    /// Adds a target, at the next routing bit. Throws std::runtime_error only when a literal
    /// address cannot have a socket at all (`OscSender`): a name is looked up on a thread of its
    /// own, and one that does not resolve is the target's `problem()`, not a throw.
    ///
    /// `bit` is which bit of a rule's `Message::outputs` mask selects this one — the index
    /// of the target in `Transports`' own list, so that a rig with an OSC target, a MIDI
    /// target and another OSC target routes to bits 0 and 2 here rather than 0 and 1.
    /// Anything past `kMaxRoutableTargets` has no bit of its own: it receives everything a rule
    /// sends everywhere, and nothing routed (it used to be given every bit, and so every rule
    /// routed anywhere).
    /// `delaySeconds` offsets everything bound for this target — later when positive, earlier
    /// when negative, measured from the moment a message is about. See
    /// `OutputTarget::delaySeconds`.
    void addTarget(std::string_view host, std::uint16_t port, std::size_t bit,
                   double delaySeconds = 0.0);

    /// One target as `setTargets` wants it: which output it is (`OutputTarget::id`), where it
    /// sends, its routing bit, its delay and whether it is sent the namespace
    /// (`OutputTarget::sendsNamespace`). On here, as for `addTarget`: this class sends what it is
    /// told to whoever it is given, and `Transports` says for each output whether it wants it.
    struct TargetSpec {
        std::string id;
        std::string host;
        std::uint16_t port = 0;
        std::size_t bit = 0;
        double delaySeconds = 0.0;
        bool sendsNamespace = true;
    };
    /// Replaces the targets with `specs`, **keeping what did not change**.
    ///
    /// Every output edit used to clear every sender and build them all again, on the output
    /// thread: what was queued for a delayed target was dropped, releases included, so a clip
    /// was left latched; and a dragged delay slider did it on every pixel. Now a target keeps
    /// its sender while its id and its host and port are the same; one whose address was
    /// edited gets a new sender and keeps what is queued for it; and only what was queued for a
    /// target that is gone — deleted or switched off, which both mean *send it nothing* — is
    /// dropped. (`OutputRunner` sends it first, with `flushTo`: a release among it is what lets
    /// go of a clip that target was sent.)
    ///
    /// A target whose namespace is switched off loses what of the namespace is queued for it, and
    /// one switched on is told the state at the next round, as a new target is.
    ///
    /// Returns, for each spec whose sender could not be made at all, its bit and why.
    std::vector<std::pair<std::size_t, std::string>> setTargets(const std::vector<TargetSpec>& specs);

    /// Moves the delay of the target on routing bit `bit`, and nothing else. What the delay
    /// slider sends while it is dragged. What is already queued keeps the moment it was given.
    void setDelay(std::size_t bit, double delaySeconds) noexcept;

    /// Which output target `index` is — its routing bit, as `addTarget` and `setTargets` were
    /// given it.
    std::size_t outputOf(std::size_t index) const noexcept { return targets_[index].output; }
    /// Lets every target find its address and open its socket if it can — see
    /// `OscSender::ready`. Called now and then by the output thread, so a target nothing is
    /// being sent to still resolves, and still says when it cannot.
    void refresh() noexcept;

    /// The output thread's clock, which is what a delay is measured against. Set before
    /// anything is published so a message queued this round is due relative to *this* round.
    void setNow(double now) noexcept { now_ = now; }
    double now() const noexcept { return now_; }

    /// The rig-wide latency offset, added to every target's own before either is applied.
    ///
    /// The whole-rig control and the per-target one are the same quantity measured from two
    /// places — one says "everything downstream of me is this late", the other "this device
    /// is". They compose by adding, and the UI shows each row's total for that reason.
    void setOffsetSeconds(double seconds) noexcept { offsetSeconds_ = seconds; }

    /// Sends everything whose delay has run out. Called every round by `Transports::advance`
    /// — a delayed message is not waiting for the next beat, it is waiting for a clock.
    void flushDue();
    /// Sends everything waiting, now, whatever it was waiting for. For a stop: a release held back
    /// for a delayed target is still a release, and a rig told to halt must not be left latched on
    /// until the next Start. Called after `dropPresses` and `dropOwn`.
    void flushAll();
    /// The same of the rules' messages alone, for a PANIC: the namespace's go on at their time. A
    /// `/downbeat` sent ahead of its beat is a cue fired early.
    void flushRules();
    /// Forgets the namespace's messages still waiting: beats of a run that is over.
    void dropOwn() noexcept;
    /// **Forgets every rule's press still waiting out its target's delay**, and keeps the rest —
    /// releases and the namespace's own. For PANIC, STOP and quit, before `flushRules`: a press
    /// sent then was a rule firing after the button that says nothing fires — a Resolume clip
    /// started at STOP and left playing.
    void dropPresses() noexcept;
    /// Sends now everything waiting for the targets on routing bits `outputs`, and keeps the
    /// rest waiting. Before those targets go: `setTargets` drops what is queued for a target
    /// that is gone, and a release is among it.
    void flushTo(std::uint64_t outputs);

    /// Datagrams waiting on a delay, and those dropped because too many were. The queue is
    /// bounded: a target delayed a second while a rule fires on every 32nd note holds tens
    /// of messages, not thousands, and something has gone wrong upstream if it holds more.
    std::size_t pending() const noexcept { return pending_.size(); }
    std::uint64_t dropped() const noexcept { return dropped_; }
    /// Datagrams that were waiting for a target deleted, switched off or told to stop taking the
    /// namespace — dropped because that is what was asked, which is not a queue too full and is
    /// not counted with one (`dropped`).
    std::uint64_t discarded() const noexcept { return discarded_; }

    /// Removes every target, and forgets what was last published with them.
    ///
    /// The forgetting is the point: only changed values are sent between beats, so a
    /// target added after this has never been told the tempo and would otherwise wait for
    /// it to move before learning it. An operator who types an address mid-set expects
    /// the next message, not the next tempo change.
    void clearTargets() noexcept;

    std::size_t targetCount() const noexcept { return targets_.size(); }
    const OscSender& target(std::size_t index) const noexcept { return *targets_[index].sender; }
    OscSender& target(std::size_t index) noexcept { return *targets_[index].sender; }

    /// Publishes one beat, and any state that changed with it. `moment` is when the beat is in
    /// the music, on the clock `setNow` is given — ahead of now when the output thread fires it
    /// on a prediction — and each target has it at that moment plus its offset. Unset is now.
    ///
    /// And with it `/beat/timing f ms_since_beat f ms_until_next i count`: how long after the
    /// beat — its moment plus the rig's latency, where the
    /// operator means it to land — the datagram is sent, which for each output is its own delay
    /// plus any lateness, and negative when it goes ahead; how long until the next beat, from the
    /// tempo; and `count`, the run's beats so far, so a dropped datagram is told from a missed
    /// beat. Worked out as each output's copy goes, not when the beat was fired.
    ///
    /// `bar`, on a downbeat, is the bar it starts, and is said with its place in its phrase
    /// before the beat itself; zero says nothing of either.
    void publishBeat(const tracking::BeatEvent& event, std::optional<double> moment = std::nullopt,
                     std::uint64_t count = 0, std::uint64_t bar = 0);

    /// A bar a DOWNBEAT press started on a beat already sent as another: `/bar`, `/phrase` and
    /// `/downbeat` now, late by the press, with no `/beat` — that went out. A receiver numbering
    /// bars went 6, 8 while the rules counted 6, 7, 8.
    void publishBar(std::uint64_t bar);

    /// How many bars a phrase is, which `/phrase` counts round and `/phrase_len` says: 1 to
    /// `kMaxPhraseBars`.
    void setPhraseBars(std::uint32_t bars) noexcept;
    std::uint32_t phraseBars() const noexcept { return phraseBars_; }
    static constexpr std::uint32_t kMaxPhraseBars = 256;

    /// The intensity classifier's level, `/intensity`, sent with the state; `std::nullopt` says
    /// nothing, as before any is known.
    void setIntensity(std::optional<features::Intensity> level) noexcept { intensity_ = level; }

    /// `packet` to every output that takes takt4's own messages, **now**: no delay, no offset, no
    /// queue. The heartbeat and the status (`remote`), which are about takt4 and not about a beat
    /// — a monitor told takt4 is alive should be told it when it is.
    void sendNow(std::span<const std::byte> packet);

    /// Publishes state that changed since the last call, without a beat — **only a run's lock**:
    /// `running` and `state.locked` both. Before a lock the tempo is
    /// the hunt's, flipping octaves or read off beatless sound; stopped, the state is the last
    /// run's, or another source's after the picker was flipped. What is said then is that the lock
    /// is gone: `/locked 0`, once — at STOP, and when a run loses its lock. Cheap to call every
    /// frame: when nothing has changed it sends nothing.
    void publishState(const tracking::TempoState& state, bool running = true);

    /// `/resync`: tell downstream to snap. Sent by itself whenever the published lock goes
    /// from off to on — see `sendChangedState` — and callable for anything else that means the
    /// same.
    void publishResync();

    /// One address of the trigger engine's own choosing, to every target. The rules build their
    /// addresses from templates and aim them at a host's namespace — Resolume's
    /// `/composition/layers/3/clips/7/connect` — so **the prefix is deliberately not
    /// applied**: it names this app inside the generic namespace, and a rule's address
    /// belongs to whatever is listening.
    ///
    /// A malformed address sends nothing and counts a failure, because `OscMessage` refuses
    /// it. Rules validate their templates and check the filled result, so reaching here with
    /// one should not happen; counting it is what makes it visible if it does.
    /// To every target, whether or not it takes the namespace: this is an address of a rule's.
    void sendAddress(std::string_view address);
    void sendAddress(std::string_view address, std::int32_t value);
    void sendAddress(std::string_view address, float value);
    void sendAddress(std::string_view address, std::string_view value);

    /// The same, to the targets `outputs` selects — a rule's own subset of them. `kAllOutputs`
    /// is every one of them and is what an unrouted rule carries.
    ///
    /// `moment` is when the thing the message is about happens — `trigger::Message::moment` —
    /// and each target has it at that moment plus the rig's offset plus its own, or now if that
    /// has already gone. Unset is now.
    ///
    /// False when the message cannot be encoded at all — an address or a string OSC cannot
    /// carry, or more than a datagram holds — which reaches no target and is counted as failed.
    ///
    /// `gesture` says whether it is a rule's press or a release (`trigger::isPress`): a press
    /// still waiting out a target's delay when PANIC, STOP or quit comes is forgotten
    /// (`dropPresses`). Its own type rather than a `bool`, which a moment would convert to.
    ///
    /// `owed` is a follow-up's beat and its press's moment (`trigger::Message::beat`), which
    /// `bringForward` goes by; nothing for anything else.
    bool sendAddressTo(std::uint64_t outputs, std::string_view address,
                       std::optional<double> moment = std::nullopt,
                       Gesture gesture = Gesture::Release, OwedOnBeat owed = {});
    bool sendAddressTo(std::uint64_t outputs, std::string_view address, std::int32_t value,
                       std::optional<double> moment = std::nullopt,
                       Gesture gesture = Gesture::Release, OwedOnBeat owed = {});
    bool sendAddressTo(std::uint64_t outputs, std::string_view address, float value,
                       std::optional<double> moment = std::nullopt,
                       Gesture gesture = Gesture::Release, OwedOnBeat owed = {});
    bool sendAddressTo(std::uint64_t outputs, std::string_view address, std::string_view value,
                       std::optional<double> moment = std::nullopt,
                       Gesture gesture = Gesture::Release, OwedOnBeat owed = {});

    /// **Beat `beat` fires at `moment`**: every message held that is owed on that beat or before
    /// is brought forward to `moment`, and never before its own press — so a rule's release goes
    /// ahead of the beat's press however much sooner than the tempo said the beat came. See
    /// `trigger::Sink::bringForward`.
    void bringForward(std::uint64_t beat, double moment) noexcept;

    /// Whether any target is selected by `outputs`. What tells "the rule sent nothing
    /// because it is routed nowhere" from "the rule never fired", which look identical.
    bool anyTargetIn(std::uint64_t outputs) const noexcept;

    std::uint64_t messagesSent() const noexcept { return sent_; }
    std::uint64_t messagesFailed() const noexcept { return failed_; }

private:
    /// One assembled message to the selected targets, counting what each one did with it.
    /// The only place a datagram leaves this class.
    ///
    /// Each target has it at `moment` plus the rig's offset plus its own delay, or at once
    /// when that has already gone. **Nothing else decides when**: this used to turn a negative
    /// offset into "hold for what is left of a beat" and apply it to every message, so a bar-1
    /// clip cue landed just before beat 2 and a manual cue nearly a beat late. A message about a
    /// beat the output thread is firing ahead of time now carries that beat's own moment, and
    /// "earlier" means earlier than it; a message about now goes now.
    ///
    /// `own` is a message of the namespace's, which skips a target that does not take it. `press`
    /// is a rule's press, which `dropPresses` forgets rather than sends.
    bool sendPacket(OscMessage& message, std::uint64_t outputs, double moment, bool own,
                    bool press = false, OwedOnBeat owed = {});
    bool sendInt(std::string_view address, std::int32_t value, std::uint64_t outputs, double moment,
                 bool own, bool press = false, OwedOnBeat owed = {});
    bool sendFloat(std::string_view address, float value, std::uint64_t outputs, double moment,
                   bool own, bool press = false, OwedOnBeat owed = {});
    /// Sends the state addresses whose value has moved, and remembers them.
    void sendChangedState(double bpm, double confidence, double contrast, bool locked,
                          std::uint32_t meter, bool force, double moment);
    /// What the last value of each sent was, forgotten: a target that has never been told the
    /// state is told it whole.
    void forgetSentState() noexcept;

    std::string prefix_;
    std::string timingAddress_;
    // The addresses, built once so publishing never touches a string.
    std::string bpmAddress_;
    std::string beatAddress_;
    std::string barAddress_;
    std::string downbeatAddress_;
    std::string confidenceAddress_;
    std::string contrastAddress_;
    std::string lockedAddress_;
    std::string meterAddress_;
    std::string resyncAddress_;
    std::string barNumberAddress_;
    std::string phraseAddress_;
    std::string phraseBarsAddress_;
    std::string intensityAddress_;
    std::uint32_t phraseBars_ = 8;
    std::optional<features::Intensity> intensity_;

    /// A sender and the routing bit that selects it; see `addTarget`.
    struct Target {
        std::unique_ptr<OscSender> sender;
        std::uint64_t bit = 0;
        double delaySeconds = 0.0;
        /// The routing bit's number, and the index of the output in `Transports`' list.
        std::size_t output = 0;
        /// `OutputTarget::id`, which is what `setTargets` recognises a target by. Empty for one
        /// added with `addTarget`.
        std::string id;
        /// `OutputTarget::sendsNamespace`.
        bool sendsNamespace = true;
    };
    std::vector<Target> targets_;

    /// One datagram waiting for its target's delay to run out. The bytes are copied rather
    /// than the message kept, because `OscMessage`'s buffer is reused by the next send and a
    /// held span would be rewritten under the queue.
    ///
    /// **Its moment, not a time it is due**: when it goes is worked out as it is looked at, from
    /// the rig's offset and the target's delay as they are then — so a delay dragged shorter
    /// cannot send a release held after its press ahead of it. See `RuleSink::HeldMidi`.
    /// A `/beat/timing`'s own numbers: the beat's period and its count. See `publishBeat`.
    struct BeatTiming {
        double period = 0.0;
        std::int32_t count = 0;
    };
    struct Pending {
        double moment = 0.0;
        std::size_t target = 0;
        std::vector<std::byte> packet;
        /// One of the namespace's, dropped if its target stops taking the namespace first.
        bool own = false;
        /// A `/beat/timing`, whose packet is made as it goes: its numbers are about then.
        std::optional<BeatTiming> timing;
        /// A rule's press: forgotten by `dropPresses`.
        bool press = false;
        /// A follow-up's beat and its press's moment: see `bringForward`.
        OwedOnBeat owed;
    };
    /// When `item` goes, as things are now; never for a target that is gone.
    double dueOf(const Pending& item) const noexcept;
    /// `item` sent to its target now — a timing's packet made first — and counted.
    void sendItem(Pending& item);
    /// A `/beat/timing` about the beat at `moment`, as sent now.
    std::vector<std::byte> timingPacket(double moment, const BeatTiming& timing) const;
    /// The timing of the beat at `moment` to every target taking the namespace, each at its own
    /// delay — `sendPacket`'s, with the packet made as each copy goes.
    void sendTiming(double moment, const BeatTiming& timing);
    /// `/bar` and `/phrase` for the bar `bar`; nothing for zero, before the first counted one.
    void sendBarNumber(std::uint64_t bar, double at);
    /// Sends now everything held for target `index` due by `until`, in the order held — before a
    /// datagram for it that is going at once, so it cannot overtake them.
    void sendHeld(std::size_t index, double until);
    /// Kept in the order queued, and sent in that order among whatever has come due. Two
    /// messages about the same moment to one target — a beat's state and then the beat —
    /// keep their order, which is the whole point of delaying rather than dropping. A message
    /// about *now* can overtake one about a beat still to come, and should: the beat has not
    /// happened yet.
    std::vector<Pending> pending_;
    /// Reused by `flushDue`.
    std::vector<std::size_t> lastDue_;
    double now_ = 0.0;
    double offsetSeconds_ = 0.0;
    std::uint64_t dropped_ = 0;
    std::uint64_t discarded_ = 0;

    // What was last published, so an unchanged value is not resent between beats.
    double lastBpm_ = -1.0;
    double lastConfidence_ = -1.0;
    double lastContrast_ = -1.0;
    int lastLocked_ = -1;
    std::uint32_t lastMeter_ = 0;
    std::uint32_t lastPhraseBars_ = 0;
    int lastIntensity_ = -1;
    std::uint64_t sent_ = 0;
    std::uint64_t failed_ = 0;
};

} // namespace takt4::output
