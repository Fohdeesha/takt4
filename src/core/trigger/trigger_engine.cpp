#include "core/trigger/trigger_engine.hpp"

#include <algorithm>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace takt4::trigger {

namespace {

/// What a message puts on or takes off that a release is owed for: a note — its channel and
/// number, on its outputs — or a laser zone's clip, on its fixtures.
enum class Hold : std::uint8_t { None, Note, Clip };

Hold holdOf(const Message& message) noexcept {
    if (message.kind == Message::Kind::MidiNote || message.kind == Message::Kind::MidiNoteOff) {
        return Hold::Note;
    }
    if (message.kind == Message::Kind::Dmx && message.payload.kind == dmx::EffectKind::Clip) {
        return Hold::Clip;
    }
    return Hold::None;
}

/// Whether `a` and `b` are about the same hold: one note on one channel, on an output both
/// reach, or the clip on a fixture both reach.
bool sameHold(const Message& a, const Message& b) noexcept {
    const Hold hold = holdOf(a);
    if (hold == Hold::None || hold != holdOf(b)) {
        return false;
    }
    if (hold == Hold::Note) {
        return a.channel == b.channel && a.number == b.number && (a.outputs & b.outputs) != 0;
    }
    return (a.fixtures & b.fixtures).any();
}

/// How soon after a press a release of the same hold is the last press's, owed first: the outputs'
/// own rule for two messages for one target (`output::kReleaseFirstSeconds`).
constexpr double kReleaseBeforeSeconds = 0.010;

/// Whether `message` takes its hold off: a Note Off, a Note On at velocity zero, no clip.
bool letsGoOf(const Message& message) noexcept {
    return message.kind == Message::Kind::MidiNoteOff ||
           (message.kind == Message::Kind::MidiNote && message.value == 0) ||
           (message.kind == Message::Kind::Dmx && message.payload.kind == dmx::EffectKind::Clip &&
            message.payload.clip == 0);
}

} // namespace

TriggerEngine::TriggerEngine(Sink& sink) noexcept : sink_(sink) {}

void TriggerEngine::setRules(const std::vector<Rule::Config>& rules, bool fresh) {
    // **A rule that keeps its id carries on**, by id.
    //
    // Every edit in the rule editor replaces the whole set — that is the command's stated
    // purpose — so without this, renaming a rule mid-set would unmute every muted rule, put
    // every ÷2 back, replay every shuffle bag from its seed and switch back on a rule a Stream
    // Deck had switched off. The operator would have made one edit and silently undone half a
    // dozen decisions made ten minutes earlier.
    //
    // By id rather than by position, for the reason `RulesController::firesSeen_` gives: a
    // rule deleted from the middle would otherwise shift every state below it onto a
    // different rule. And not at all for a set that was loaded (`fresh`): a preset is the show
    // and not somebody's half-played set, and it cannot be told apart by its ids — this said a
    // preset load brought new ids, and an import of a show whose rules were called what the
    // last show's were took their mutes and rates with it.
    std::vector<Rule> next;
    next.reserve(rules.size());
    for (const Rule::Config& config : rules) {
        next.emplace_back(config);
        if (fresh) {
            continue;
        }
        for (const Rule& previous : rules_) {
            if (previous.id() == config.id) {
                next.back().carryFrom(previous);
                break;
            }
        }
    }
    rules_ = std::move(next);
    // And nothing owed is paid early. A queued follow-up is a whole message with its own
    // routing, so it is still right when it comes due — including one owed by a rule this
    // replaced. See the header.
    //
    // A fire held for its rule's delay is another matter: it is the rule firing, and goes only
    // while the rule may. Its follow-ups go with it, never having been queued.
    std::erase_if(pending_, [this, fresh](const Pending& waiting) {
        if (!waiting.press) {
            return false;
        }
        const Rule* const rule = fresh ? nullptr : find(waiting.ruleId);
        return rule == nullptr || !rule->enabled() || rule->muted();
    });
}

std::size_t TriggerEngine::heldFires() const noexcept {
    return static_cast<std::size_t>(
        std::count_if(pending_.begin(), pending_.end(), [](const Pending& p) { return p.press; }));
}

void TriggerEngine::dropHeldFires() noexcept {
    // The rules are not told, as `dropHeld` tells them: the input has gone, and the hunt after it
    // makes the next lock news of its own. Told, a tempo rule fired again into the outage.
    std::erase_if(pending_, [](const Pending& waiting) { return waiting.press; });
}

void TriggerEngine::dropHeld(const Pending& waiting) noexcept {
    if (Rule* const rule = find(waiting.ruleId)) {
        rule->changeNotSent();
    }
}

void TriggerEngine::dropOwedGestures() noexcept {
    std::erase_if(pending_,
                  [](const Pending& waiting) { return !waiting.press && waiting.message.gesture; });
}

void TriggerEngine::releaseRule(std::string_view id, double now) {
    std::vector<Pending> sending;
    std::size_t kept = 0;
    for (std::size_t i = 0; i < pending_.size(); ++i) {
        Pending& waiting = pending_[i];
        if (waiting.ruleId == id && (waiting.press || !isDmx(waiting.message.kind))) {
            // A gesture of its own is dropped with the press, not sent early: see
            // `Message::gesture`.
            if (!waiting.press && !waiting.message.gesture) {
                // Now — but about no earlier moment than its press's, which a target's delay may
                // still be holding back: a note off sent past its own note on is a note stuck on.
                // A TEST's release is about its press's own moment, as the output thread times a
                // hold it lets go of: out at once, or straight behind a press still held back —
                // timed now, the rig's offset held a muted rule's tested note on that much longer.
                waiting.message.moment =
                    waiting.testRelease
                        ? std::min(waiting.message.moment, waiting.pressMoment)
                        : std::min(waiting.message.moment, std::max(now, waiting.pressMoment));
                sending.push_back(std::move(waiting));
            } else if (waiting.press) {
                dropHeld(waiting);
            }
            continue; // a held fire is dropped: it has not gone, and now will not
        }
        if (kept != i) {
            pending_[kept] = std::move(waiting);
        }
        ++kept;
    }
    pending_.resize(kept);
    for (const Pending& owed : sending) {
        deliver(owed.message, owed.ruleId, true, {}, owed.testRelease);
    }
}

void TriggerEngine::dropLighting(const std::function<bool(std::string_view)>& stale) {
    std::erase_if(pending_, [&stale](const Pending& waiting) {
        return isDmx(waiting.message.kind) && stale(waiting.ruleId);
    });
}

bool TriggerEngine::owesLighting(std::string_view ruleId) const noexcept {
    return std::any_of(pending_.begin(), pending_.end(), [ruleId](const Pending& waiting) {
        return waiting.ruleId == ruleId && isDmx(waiting.message.kind);
    });
}

void TriggerEngine::narrowLighting(std::string_view ruleId, const dmx::FixtureSet& dropped) {
    for (Pending& waiting : pending_) {
        if (waiting.ruleId != ruleId) {
            continue;
        }
        if (isDmx(waiting.message.kind)) {
            waiting.message.fixtures &= ~dropped;
        }
        for (auto& [delay, follow] : waiting.owed) {
            if (isDmx(follow.kind)) {
                follow.fixtures &= ~dropped;
            }
        }
    }
    std::erase_if(pending_, [ruleId](const Pending& waiting) {
        return waiting.ruleId == ruleId && isDmx(waiting.message.kind) &&
               waiting.message.fixtures.none();
    });
}

void TriggerEngine::remapPending(const std::vector<int>& outputs,
                                 const std::vector<int>& fixtures) noexcept {
    const auto remap = [&](Message& message) {
        if (!outputs.empty()) {
            message.outputs = remapBits(message.outputs, outputs);
        }
        if (!fixtures.empty()) {
            message.fixtures = remapBits(message.fixtures, fixtures);
        }
    };
    for (Pending& waiting : pending_) {
        remap(waiting.message);
        for (auto& [delay, follow] : waiting.owed) {
            remap(follow);
        }
    }
}

Rule* TriggerEngine::find(std::string_view id) noexcept {
    for (Rule& rule : rules_) {
        if (rule.id() == id) {
            return &rule;
        }
    }
    return nullptr;
}

bool TriggerEngine::beatSatisfies(const Rule& rule, const Context& context) noexcept {
    const Rule::Config& config = rule.config();
    // `effectiveEvery` and not `config.every`: a rule's `double` and `halve` are a live gesture
    // on top of what the operator wrote, like the tempo ÷2 button, and they act here so that
    // the counting stays in phase — a rule on every 4 bars taken to every 8 still lands on
    // bar 1, because both are counted from the first bar rather than from when the gesture
    // was made.
    const std::uint64_t every = std::max<std::uint64_t>(1, rule.effectiveEvery());
    // Which beat of the bar the rule names, from 0 — see `Rule::Config::onBeat`.
    const std::uint32_t beatOfBar = std::clamp<std::uint32_t>(config.onBeat, 1, kMaxBeatOfBar);
    switch (config.trigger) {
    case Trigger::Beat: {
        // A beat at the place the last one had: fired there already, unless on every beat.
        if (context.repeatsPlace) {
            return every == 1;
        }
        // **On the bar's grid**, from the beat the rule names: every 2 beats from beat 2 is 2 and
        // 4 of every bar, whichever beat the tracker happened to call first — which is what
        // "which two beats" asks for, and what the count from the first beat could never say.
        // The beat's place on that grid is its bar's start plus its place in the bar, counted
        // from beat 1 of the first bar; before the first downbeat that is below zero, so the
        // remainder is taken the floor way.
        if (context.meter > 0 && context.beatInBar >= 1 && context.beatInBar <= context.meter) {
            const auto meter = static_cast<std::int64_t>(context.meter);
            const std::int64_t place = (static_cast<std::int64_t>(context.bars) - 1) * meter +
                                       static_cast<std::int64_t>(context.beatInBar - 1) -
                                       static_cast<std::int64_t>(beatOfBar - 1);
            const auto step = static_cast<std::int64_t>(every);
            return ((place % step) + step) % step == 0;
        }
        // No bar to count in yet: from the first beat, so "every 4 beats" is beats 1, 5, 9 — an
        // operator counting a phrase in starts at one, not at whichever beat the modulo lands on.
        return context.beats >= 1 && (context.beats - 1) % every == 0;
    }
    case Trigger::Bar:
        // A bar begins on the beat the tracker calls the bar's first, and `bars` has
        // already counted it by then — see tracking::TempoTracker::advanceBar. The rule fires on
        // the beat of it that it names: a bar too short to have that beat is not fired in.
        return context.beatInBar == beatOfBar && context.bars >= 1 &&
               (context.bars - 1) % every == 0;
    case Trigger::Downbeat:
        return context.beatInBar == 1;
    case Trigger::Euclid: {
        // A beat at the place the last one had: its step has been played (see `Beat`).
        if (context.repeatsPlace) {
            return false;
        }
        // **On the bar's grid**, as `Beat` is: the pattern's step 0 is beat 1 of a bar, so a
        // 3-in-8 lands on beats 1, 4 and 7 of every two bars of four, whichever beat the tracker
        // happened to call first. It was counted from the first beat called, so a run that began
        // on beat 3 played the whole pattern two beats late.
        std::uint64_t step = 0;
        if (context.meter > 0 && context.beatInBar >= 1 && context.beatInBar <= context.meter) {
            const auto meter = static_cast<std::int64_t>(context.meter);
            const std::int64_t place = (static_cast<std::int64_t>(context.bars) - 1) * meter +
                                       static_cast<std::int64_t>(context.beatInBar - 1);
            const auto length = static_cast<std::int64_t>(every);
            step = static_cast<std::uint64_t>(((place % length) + length) % length);
        } else if (context.beats >= 1) {
            // No bar to count in yet: from the first beat, as `Beat` does.
            step = (context.beats - 1) % every;
        } else {
            return false;
        }
        return euclidHit(static_cast<std::uint32_t>(step), config.pulses,
                         static_cast<std::uint32_t>(every));
    }
    default:
        return false;
    }
}

void TriggerEngine::deliver(const Message& message, std::string_view ruleId, bool followUp,
                            std::span<const Value> slots, bool testRelease) {
    // A note or a zone struck again, or let go of, by anything but a TEST's own release: that
    // TEST's release is not owed there any more (`supersedeTests`).
    if (!testRelease) {
        supersedeTests(message);
    }
    // The sink is told which it is (`Message::followUp`): a STOP drops a press still waiting out
    // an output's delay, and sends the releases. Marked where each is made, so this copies only
    // for one that was not.
    bool taken = false;
    if (message.followUp == followUp) {
        taken = sink_.sendFrom(message, ruleId);
    } else {
        Message marked = message;
        marked.followUp = followUp;
        taken = sink_.sendFrom(marked, ruleId);
    }
    ++sent_;
    if (observer_) {
        // After the sink, so what an observer is told about has already gone out. A UI
        // showing a message that then failed to send would be worse than one showing
        // nothing — `RuleSink`'s own counters are where "it went nowhere" is reported.
        observer_(ruleId, message, followUp, slots, false, taken);
    }
}

bool TriggerEngine::dispatch(Rule& rule, const Context& context, bool force) {
    std::optional<Message> message = rule.fire(context);
    if (!message) {
        ++dropped_;
        return false;
    }
    // What the message is about, and so what every target's offset is measured from: the
    // beat's own moment when one was given, and now for everything that happens as it is
    // judged. See `Message::moment`.
    message->moment = context.moment.value_or(context.now);
    if (rule.muted() && !force) {
        // **The rule has run.** Its generators advanced, its cooldown started and its fire
        // count moved, which is the whole difference between muted and disabled: unmuting
        // rejoins the music where it is rather than restarting a shuffle bag mid-set.
        //
        // The follow-ups are suppressed with the press, not delivered on their own. A press
        // that never left must not be followed by a release that does — on OSC that is a clip
        // switched off that was never switched on, and on DMX it is a fade to black out of
        // nowhere.
        ++muted_;
        if (observer_) {
            observer_(rule.id(), *message, false, rule.lastSlots(), true, false);
        }
        return true;
    }
    // Reused across fires, so a rule that owes two messages allocates nothing after the
    // first. Cleared here rather than by the callee, which appends.
    owed_.clear();
    rule.followUpsFor(context, *message, owed_);
    delayed_.clear();
    delayedBeats_.clear();
    for (auto& [index, follow] : owed_) {
        delayedBeats_.push_back(rule.followUpBeat(context, index));
        // Never in the past, however the delay was configured: a follow-up due before the
        // message it follows would be sent in the same round and read as a rule that sends
        // its release first. `Rule::followUpDelay` is what turns "two beats" into seconds,
        // and it does it here — against the tempo the press went out at, not the one playing
        // when the release comes due.
        delayed_.emplace_back(std::max(0.0, rule.followUpDelay(context, index)), std::move(follow));
    }
    // The rule's own wait, settled against the same tempo — but not for a test, which is pressed
    // to see where the message lands now.
    const double wait = force ? 0.0 : rule.fireDelay(context);
    if (wait > 0.0) {
        // Held, follow-ups and all: they are owed only once it has gone. About its moment plus
        // the wait, so every target hears it the wait after it would have.
        Pending held;
        held.due = context.now + wait;
        held.press = true;
        held.ruleId = rule.id();
        message->moment += wait;
        held.message = std::move(*message);
        held.slots.assign(rule.lastSlots().begin(), rule.lastSlots().end());
        held.owed = std::move(delayed_);
        delayed_ = {};
        pending_.push_back(std::move(held));
        return true;
    }
    deliver(*message, rule.id(), false, rule.lastSlots());
    const std::size_t first = pending_.size();
    queueFollowUps(delayed_, *message, context.now, rule.id());
    // Only a fire that went now is owed on a beat: one held for its rule's wait counts its
    // follow-ups from when it goes, which is not a beat.
    for (std::size_t i = first; i < pending_.size() && i - first < delayedBeats_.size(); ++i) {
        pending_[i].beat = delayedBeats_[i - first];
        pending_[i].message.beat = pending_[i].beat; // and on to the sink with it
    }
    return true;
}

void TriggerEngine::queueFollowUps(std::vector<std::pair<double, Message>>& owed,
                                   const Message& message, double due,
                                   const std::string& ruleId) {
    for (auto& [delay, follow] : owed) {
        // Handed over a delay after the press was, and *about* a moment a delay after the
        // press's — so every target, however it is offset, hears the release exactly `delay`
        // after it heard the press. Measuring the release from the round that sends it instead
        // would put it ahead of its own press on a target offset later than the earliest one.
        follow.moment = message.moment + delay;
        follow.followUp = true;
        follow.pressMoment = message.moment;
        Pending waiting;
        waiting.due = due + delay;
        waiting.message = std::move(follow);
        waiting.ruleId = ruleId;
        waiting.pressMoment = message.moment;
        pending_.push_back(std::move(waiting));
    }
}

void TriggerEngine::drainDue(double now) {
    if (pending_.empty()) {
        return;
    }
    // In the order queued, which for follow-ups of the same rule is the order they were
    // fired in. Two rules whose delays interleave come out interleaved, which is what the
    // clock says and what a receiver expects.
    std::vector<Pending> due;
    std::size_t kept = 0;
    for (std::size_t i = 0; i < pending_.size(); ++i) {
        if (pending_[i].due <= now) {
            due.push_back(std::move(pending_[i]));
        } else {
            if (kept != i) {
                pending_[kept] = std::move(pending_[i]);
            }
            ++kept;
        }
    }
    pending_.resize(kept);
    for (std::size_t i = 0; i < due.size(); ++i) {
        Pending& waiting = due[i];
        if (waiting.sent) {
            continue; // ahead of the press it would have cut
        }
        if (!waiting.press) {
            deliver(waiting.message, waiting.ruleId, true, {}, waiting.testRelease);
            continue;
        }
        // A held fire goes only while its rule may still fire: one muted while it waited is
        // a muted fire, and one switched off or deleted is no fire at all.
        const Rule* const rule = find(waiting.ruleId);
        if (rule == nullptr || !rule->enabled() || panicked_) {
            dropHeld(waiting);
            continue;
        }
        if (rule->muted()) {
            dropHeld(waiting);
            ++muted_;
            if (observer_) {
                observer_(waiting.ruleId, waiting.message, false, waiting.slots, true, false);
            }
            continue;
        }
        releaseBefore(waiting.message, waiting.ruleId, waiting.due,
                      std::span<Pending>(due).subspan(i + 1));
        deliver(waiting.message, waiting.ruleId, false, waiting.slots);
        // Its follow-ups from when it was due, not from this round, which can be a
        // millisecond later.
        queueFollowUps(waiting.owed, waiting.message, waiting.due, waiting.ruleId);
    }
}

void TriggerEngine::releaseBefore(const Message& press, const std::string& ruleId, double now,
                                  std::span<Pending> round) {
    if (holdOf(press) == Hold::None || letsGoOf(press)) {
        return;
    }
    const auto goesFirst = [&](const Pending& waiting) {
        return !waiting.sent && !waiting.press && waiting.ruleId == ruleId &&
               waiting.due <= now + kReleaseBeforeSeconds && letsGoOf(waiting.message) &&
               sameHold(waiting.message, press);
    };
    const auto about = [&press](Pending& waiting) {
        waiting.message.moment =
            std::max(waiting.pressMoment, std::min(waiting.message.moment, press.moment));
    };
    std::vector<Pending> owed;
    for (Pending& waiting : round) {
        if (goesFirst(waiting)) {
            about(waiting);
            owed.push_back(waiting);
            waiting.sent = true;
        }
    }
    std::size_t kept = 0;
    for (std::size_t i = 0; i < pending_.size(); ++i) {
        Pending& waiting = pending_[i];
        if (goesFirst(waiting)) {
            about(waiting);
            owed.push_back(std::move(waiting));
            continue;
        }
        if (kept != i) {
            pending_[kept] = std::move(waiting);
        }
        ++kept;
    }
    pending_.resize(kept);
    for (const Pending& waiting : owed) {
        deliver(waiting.message, waiting.ruleId, true, {}, waiting.testRelease);
    }
}

void TriggerEngine::sendFollowUpsAbout(double moment, std::uint64_t beat, double beatMoment) {
    // What was owed on this beat and has already been handed over, first: it went to the sink
    // when its seconds came due, which on a beat fired ahead on a prediction can be before a beat
    // that then came sooner than the tempo said.
    if (beat != 0) {
        sink_.bringForward(beat, beatMoment);
    }
    if (pending_.empty()) {
        return;
    }
    std::vector<Pending> owed;
    std::size_t kept = 0;
    for (std::size_t i = 0; i < pending_.size(); ++i) {
        Pending& waiting = pending_[i];
        const bool onThisBeat = beat != 0 && waiting.beat != 0 && waiting.beat <= beat;
        if (!waiting.press && (waiting.message.moment <= moment || onThisBeat)) {
            if (onThisBeat) {
                // About this beat, as its press is: a queue sends a release before a press it
                // shares a moment with.
                waiting.message.moment =
                    std::max(waiting.pressMoment, std::min(waiting.message.moment, beatMoment));
            }
            owed.push_back(std::move(waiting));
            continue;
        }
        if (kept != i) {
            pending_[kept] = std::move(pending_[i]);
        }
        ++kept;
    }
    pending_.resize(kept);
    for (const Pending& waiting : owed) {
        deliver(waiting.message, waiting.ruleId, true, {}, waiting.testRelease);
    }
}

void TriggerEngine::flushPending() {
    // Every follow-up, now; a fire held for its rule's delay is a press, and goes nowhere.
    std::vector<Pending> owed;
    owed.swap(pending_);
    for (const Pending& waiting : owed) {
        // The releases, and not a gesture of its own, which is dropped rather than sent early
        // (`Message::gesture`).
        if (!waiting.press && !waiting.message.gesture) {
            deliver(waiting.message, waiting.ruleId, true, {}, waiting.testRelease);
        } else if (waiting.press) {
            dropHeld(waiting);
        }
    }
}

void TriggerEngine::flushFollowUpsTo(std::uint64_t outputs) {
    if (outputs == 0) {
        return;
    }
    std::size_t kept = 0;
    for (std::size_t i = 0; i < pending_.size(); ++i) {
        Pending& waiting = pending_[i];
        if (waiting.press && !isDmx(waiting.message.kind)) {
            // A held fire will not reach an output that has gone, and neither will what it owes.
            waiting.message.outputs &= ~outputs;
            for (auto& [delay, follow] : waiting.owed) {
                follow.outputs &= ~outputs;
            }
            if (waiting.message.outputs == 0) {
                continue;
            }
        } else if (!isDmx(waiting.message.kind) && (waiting.message.outputs & outputs) != 0) {
            // Split: the leaving outputs' half now, the rest when it is due. One release routed
            // to two synths is two releases, and only one of the synths is going. A gesture of
            // its own is not a release, and the leaving outputs' half of it is dropped rather
            // than sent early (`Message::gesture`).
            if (!waiting.message.gesture) {
                Message now = waiting.message;
                now.outputs &= outputs;
                deliver(now, waiting.ruleId, true, {}, waiting.testRelease);
            }
            waiting.message.outputs &= ~outputs;
            if (waiting.message.outputs == 0) {
                continue; // all of it has gone
            }
        }
        if (kept != i) {
            pending_[kept] = std::move(waiting);
        }
        ++kept;
    }
    pending_.resize(kept);
}

void TriggerEngine::setListening(bool on) noexcept {
    if (on && !listening_) {
        for (Rule& rule : rules_) {
            rule.forgetLock();
        }
    }
    listening_ = on;
}

void TriggerEngine::onBeat(const Context& context) {
    if (panicked_ || !listening_) {
        return;
    }
    for (Rule& rule : rules_) {
        if (!rule.enabled() || !rule.valid()) {
            continue;
        }
        if (rule.config().trigger == Trigger::LockDownbeat) {
            onBeatAfterLock(rule, context);
            continue;
        }
        if (!beatSatisfies(rule, context)) {
            continue;
        }
        if (!rule.conditionsHold(context)) {
            continue;
        }
        dispatch(rule, context);
    }
}

void TriggerEngine::onBeatAfterLock(Rule& rule, const Context& context) {
    rule.watchLock(context); // a lock and this beat may both have come since the last round
    if (rule.lockWaitsFor(context) && rule.conditionsHold(context)) {
        dispatch(rule, context);
        rule.takeChange(context);
    }
}

void TriggerEngine::advance(const Context& context) {
    // Before the panic check: a follow-up already owed is sent whatever else has happened,
    // which is the same argument panic() itself makes about not leaving a rig latched on.
    drainDue(context.now);
    for (Rule& rule : rules_) {
        switch (rule.config().trigger) {
        case Trigger::TempoChange:
        case Trigger::LockChange:
        case Trigger::IntensityChange:
            break;
        case Trigger::LockDownbeat:
            // Sent on a beat (`onBeat`); only kept up with here.
            rule.watchLock(context);
            if (!rule.enabled() || !rule.valid() || !listening_) {
                rule.takeChange(context);
            }
            continue;
        default:
            continue;
        }
        // Every round, enabled or not, panicked or not: what a rule remembers is how it
        // tells a change from a value it has already seen, and one that stopped watching
        // would fire the moment it was switched back on. See Rule::seesChange.
        if (!rule.seesChange(context)) {
            continue;
        }
        if (!rule.enabled() || !rule.valid() || !listening_) {
            rule.takeChange(context); // not watching: where it is when it is switched on
            continue;
        }
        if (panicked_ || !context.acquired || !rule.conditionsHold(context)) {
            continue; // a tempo waits (`Rule::seesChange`), and goes when it may
        }
        (void)dispatch(rule, context);
        rule.takeChange(context);
    }
}

void TriggerEngine::onOnset(const Context& context) {
    // Not before a lock: an onset in the hunt is whatever is playing, and nothing else reaches
    // the rig then (`Context::acquired`).
    if (panicked_ || !listening_ || !context.acquired) {
        return;
    }
    for (Rule& rule : rules_) {
        if (rule.config().trigger != Trigger::Onset || !rule.enabled() || !rule.valid()) {
            continue;
        }
        if (!rule.conditionsHold(context)) {
            continue;
        }
        dispatch(rule, context);
    }
}

void TriggerEngine::onBarDeclared(const Context& context) {
    if (panicked_ || !listening_) {
        return;
    }
    for (Rule& rule : rules_) {
        const Trigger trigger = rule.config().trigger;
        if (!rule.enabled() || !rule.valid()) {
            continue;
        }
        if (trigger != Trigger::Bar && trigger != Trigger::Downbeat) {
            continue; // `Trigger::LockDownbeat` too: see `onBeatAfterLock`
        }
        if (!beatSatisfies(rule, context) || !rule.conditionsHold(context)) {
            continue;
        }
        dispatch(rule, context);
    }
}

void TriggerEngine::manual(const Context& context,
                           const std::function<void(std::string_view)>& pressed) {
    if (panicked_) {
        return;
    }
    for (Rule& rule : rules_) {
        if (rule.config().trigger != Trigger::Manual || !rule.enabled() || !rule.valid()) {
            continue;
        }
        if (!rule.conditionsHold(context)) {
            continue;
        }
        if (dispatch(rule, context) && !rule.muted() && pressed) {
            pressed(rule.id());
        }
    }
}

bool TriggerEngine::test(std::string_view id, const Context& context) {
    Rule* rule = find(id);
    if (rule == nullptr || !rule->valid()) {
        return false;
    }
    // Deliberately past the trigger, the conditions and even `enabled` — see the header.
    // Not past panic, which means what it says.
    if (panicked_) {
        return false;
    }
    // Past `muted` too, and for the same reason it is past `enabled`: an operator pressing
    // [test] has asked to see where the message lands, and a test button that silently did
    // nothing because of a state set from a Stream Deck ten minutes ago would be the least
    // debuggable control in the app.
    if (!dispatch(*rule, context, true)) {
        return false;
    }
    // **And let go of a moment later, unless the rule's own next press takes over first** — see
    // the header. A beam left in the air by a button that says "test" is a hazard. It used to be
    // skipped for a rule that was switched on, not muted and listening, on the reasoning that
    // such a rule would fire again; but nothing fires before a lock, nor a manual rule until its
    // key, nor a rule whose conditions do not hold — so a TEST at soundcheck left the zone armed
    // until STOP. Now it is owed unless the rule owes a release of its own, and dropped when
    // anything strikes or lets go of the same hold first (`supersedeTests`): a rule firing again
    // has it back in its own hands, and a hold let go of needs letting go of no more.
    const Rule::Config& config = rule->config();
    const bool note = config.sendKind == Message::Kind::MidiNote;
    const bool clip = config.sendKind == Message::Kind::Dmx &&
                      dmx::takesClip(config.dmx.effect);
    if (!note && !clip) {
        return true;
    }
    // The press just sent is the newest message this rule made: rebuilt from what it drew
    // rather than kept, since `dispatch` does not hand it back.
    Message release;
    release.kind = note ? Message::Kind::MidiNoteOff : Message::Kind::Dmx;
    release.outputs = rule->outputMask();
    release.channel = std::clamp(config.channel, 1, 16);
    if (note) {
        const std::span<const Value> drawn = rule->lastSlots();
        release.number = drawn.empty() ? 0 : std::clamp(drawn.front().asInt(), 0, 127);
        release.value = 0;
    } else {
        release.fixtures = rule->fixtureMask();
        release.payload.kind = dmx::EffectKind::Clip;
        release.payload.clip = 0;
    }
    // **Not when the rule owes a release of that hold of its own** — a note off a bar on, a clip
    // taken off after two beats, from this press or one before it: that is what lets go of it,
    // as the rule was built.
    for (const Pending& owed : pending_) {
        if (owed.ruleId == rule->id() && !owed.press && !owed.testRelease &&
            !owed.message.gesture && letsGoOf(owed.message) && sameHold(owed.message, release)) {
            return true;
        }
    }
    const double hold = std::max(kTestHoldSeconds, secondsPerBeat(context));
    const double moment = context.moment.value_or(context.now);
    release.moment = moment + hold;
    release.followUp = true;
    Pending waiting;
    waiting.due = context.now + hold;
    waiting.message = std::move(release);
    waiting.ruleId = rule->id();
    waiting.pressMoment = moment;
    waiting.testRelease = true;
    pending_.push_back(std::move(waiting));
    return true;
}

void TriggerEngine::supersedeTests(const Message& message) {
    const Hold hold = holdOf(message);
    if (hold == Hold::None) {
        return;
    }
    // Each TEST release narrowed by what this one reaches — the outputs of a note, the fixtures
    // of a clip — and dropped once nothing is left of it: a note let go of on one of two outputs
    // is still owed its release on the other.
    std::erase_if(pending_, [&](Pending& waiting) {
        if (!waiting.testRelease || holdOf(waiting.message) != hold) {
            return false;
        }
        Message& release = waiting.message;
        if (hold == Hold::Note) {
            if (release.channel != message.channel || release.number != message.number) {
                return false;
            }
            release.outputs &= ~message.outputs;
            return release.outputs == 0;
        }
        release.fixtures &= ~message.fixtures;
        return release.fixtures.none();
    });
}

void TriggerEngine::panic(const Context& context) {
    (void)context; // the clock is not consulted: everything owed goes now, not when due
    panicked_ = true;
    flushPending();
}

} // namespace takt4::trigger
