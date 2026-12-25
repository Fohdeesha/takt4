#include "core/dmx/dmx_engine.hpp"

#include "core/dmx/liberation.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <numbers>

namespace takt4::dmx {
namespace {

/// The roles a `Blackout` drives to zero: everything that emits light, and nothing that
/// configures the fixture. A shutter closed by a blackout would be a fixture that stays dark
/// when the next rule fires, which is the one thing worse than a blackout that does not work.
///
/// The one exception is a fixture with nothing but a shutter to darken it (`shutterOnly`).
///
/// `kEmitters` without the dimmer, which a blackout does want; the dimmer is added here.
constexpr std::array<Role, 7> kBlackoutRoles{Role::Dimmer, Role::Red,   Role::Green, Role::Blue,
                                             Role::White,  Role::Amber, Role::Uv};

/// A laser zone's channels that say whether it renders and what: a blackout, PANIC and the input
/// going quiet take all three to zero, and a clip effect writes all three. See `Role::Arm`.
constexpr std::array<Role, 3> kDisarmRoles{Role::Arm, Role::ClipBank, Role::ClipSelect};

double unitOfByte(std::uint8_t value) noexcept {
    return value / 255.0;
}

/// A track's start given as "wherever this channel is when the effect starts" — a fade's. Out of a
/// unit value's range, so no level can be mistaken for it. See `DmxEngine::buildFor`.
constexpr double kHere = -1.0;

/// A track's end given as "wherever this channel comes to rest" (`DmxEngine::restOf`) — a flash's
/// base under `Payload::baseIsCurrent`. **Not where it is**: a second IDENTIFY took the first
/// one's flash for where the lamp was, and left it lit.
constexpr double kRest = -2.0;

/// A `now` past the end of every TEST hold: what `composeVirtuals` is given where no hold can be
/// running — the patch replaced, the rig blacked out, both of which let every hold go first.
constexpr double kPastEveryHold = std::numeric_limits<double>::infinity();

/// The laser zone channels a TEST holds `DmxEngine::kZoneTestSeconds` at most: what arms a zone
/// and what picks its clip.
bool zoneSwitch(Role role) noexcept {
    return std::find(kDisarmRoles.begin(), kDisarmRoles.end(), role) != kDisarmRoles.end();
}

bool isEmitter(Role role) noexcept {
    return std::find(kEmitters.begin(), kEmitters.end(), role) != kEmitters.end();
}

/// Whether a channel of this role at zero is what makes a fixture dark: its dimmer, its colours,
/// and a laser zone's arm and clip. What `DmxEngine::blackout` takes to zero.
bool lights(Role role) noexcept {
    return role == Role::Dimmer || role == Role::ColorBlend || isEmitter(role) || zoneSwitch(role);
}

/// The part of its travel a fixture allows `role`, low to high, whichever way round the operator
/// set the two ends — all of it for a channel that is not pan or tilt.
struct Window {
    double low = 0.0;
    double high = 1.0;

    double hold(double unit) const noexcept { return std::clamp(unit, low, high); }
};

Window windowOf(const Fixture& fixture, Role role) noexcept {
    if (role != Role::Pan && role != Role::Tilt) {
        return {};
    }
    const bool pan = role == Role::Pan;
    const double a = std::clamp(pan ? fixture.panMin : fixture.tiltMin, 0.0, 1.0);
    const double b = std::clamp(pan ? fixture.panMax : fixture.tiltMax, 0.0, 1.0);
    return {std::min(a, b), std::max(a, b)};
}

/// The level the fixture's channel at `position` is parked at.
std::uint8_t parkedAt(const Fixture& fixture, std::size_t position) noexcept {
    return position < fixture.parked.size() ? fixture.parked[position] : std::uint8_t{0};
}

/// The level that shuts the shutter at `position`, for a fixture nothing else darkens.
std::uint8_t closedAt(const Fixture& fixture, std::size_t position) noexcept {
    return position < fixture.closed.size() ? fixture.closed[position] : std::uint8_t{0};
}

/// `shutterOnly`, and nor does the other half of a fixture with two start addresses darken it.
bool darkByShutter(const std::vector<Fixture>& patch, const Fixture& fixture) noexcept {
    return shutterOnly(fixture) &&
           (fixture.profile.pair.empty() ||
            std::none_of(patch.begin(), patch.end(), [&fixture](const Fixture& other) {
                return other.profile.pair == fixture.profile.pair &&
                       (has(other, Role::Dimmer) || emits(other));
            }));
}

/// The color a hue sweep is at, `progress` of the way through it.
Color sweptAt(const Payload& payload, double progress) noexcept {
    const double shaped = curveAt(payload.curve, progress);
    const double hue = static_cast<double>(payload.hueFrom) +
                       static_cast<double>(payload.hueTo - payload.hueFrom) * shaped;
    double baseHue = 0.0;
    double saturation = 1.0;
    double value = 1.0;
    toHsv(payload.color, baseHue, saturation, value);
    // A color with no saturation — white, which is what a rule's color is until somebody
    // picks one — would sweep the hue of white, which is white: an effect that changed
    // nothing while the editor offered its hue range. It sweeps at full saturation instead,
    // at the color's own brightness; a grey sweep is not a thing anybody means.
    if (saturation <= 0.0) {
        saturation = 1.0;
    }
    return fromHsv(hue, saturation, value);
}

/// What a hue sweep at `swept` writes to the channel carrying `role`.
double sweptUnit(Role role, const Color& swept) noexcept {
    switch (role) {
    case Role::Red:
        return unitOfByte(swept.r);
    case Role::Green:
        return unitOfByte(swept.g);
    case Role::Blue:
        return unitOfByte(swept.b);
    case Role::Cyan:
        return 1.0 - unitOfByte(swept.r);
    case Role::Magenta:
        return 1.0 - unitOfByte(swept.g);
    case Role::Yellow:
        return 1.0 - unitOfByte(swept.b);
    case Role::ColorBlend:
        return 1.0;
    default:
        return 0.0;
    }
}

/// Whether an effect leaves what it drives where it found it: a flash, pulse or strobe whose
/// base is "wherever it rests" — IDENTIFY's. Such an effect takes nothing over: the lamp is
/// still whoever's it was (`DmxEngine::claim`).
bool endsWhereItStarted(const Payload& payload) noexcept {
    return payload.baseIsCurrent &&
           (payload.kind == EffectKind::Flash || payload.kind == EffectKind::Pulse ||
            payload.kind == EffectKind::Strobe);
}

/// Where in a repeating effect's cycle we are, 0 to 1. Kept as its own function because
/// `Pulse` and `Strobe` differ only in what they do with it.
double cyclePhase(double progress, double cycles) noexcept {
    const double turns = progress * (cycles > 0.0 ? cycles : 1.0);
    // At the very end a repeating effect should land on the *end* of its last cycle rather
    // than wrapping back to the start of a new one — otherwise a two-cycle pulse finishes at
    // its low point and jumps, which reads as a glitch on the last frame.
    if (progress >= 1.0) {
        return 1.0;
    }
    return turns - std::floor(turns);
}

} // namespace

std::size_t DmxEngine::bufferOf(PortAddress universe) const noexcept {
    for (std::size_t i = 0; i < buffers_.size(); ++i) {
        if (buffers_[i].universe == universe) {
            return i;
        }
    }
    return static_cast<std::size_t>(-1);
}

void DmxEngine::setPatch(std::vector<Fixture> patch) {
    // Where each fixture of the old patch is in the new one — by id, which a rename does not
    // move, and by name only for fixtures that have no id (one built in code rather than by the
    // patch editor). Each new fixture is taken once, in order, so two fixtures of one name keep
    // their order rather than both landing on the first. This is what lets a running effect and
    // a virtual fixture's state carry on across an edit.
    std::vector<std::uint16_t> mapped(patch_.size(), kNoFixture);
    {
        std::vector<bool> taken(patch.size(), false);
        for (std::size_t i = 0; i < patch_.size(); ++i) {
            for (std::size_t j = 0; j < patch.size() && j < kNoFixture; ++j) {
                const bool same = !patch[j].id.empty() || !patch_[i].id.empty()
                                      ? patch[j].id == patch_[i].id
                                      : patch[j].name == patch_[i].name;
                if (!taken[j] && same) {
                    mapped[i] = static_cast<std::uint16_t>(j);
                    taken[j] = true;
                    break;
                }
            }
        }
    }

    // Before the patch is laid over the levels, so a channel the new patch re-parks is
    // re-parked from what it really was rather than from the test's level.
    releaseTestHolds();

    const std::vector<PortAddress> universes = universesOf(patch);
    std::vector<Buffer> rebuilt;
    rebuilt.reserve(universes.size());
    for (const PortAddress universe : universes) {
        Buffer buffer;
        buffer.universe = universe;
        const std::size_t old = bufferOf(universe);
        if (old != static_cast<std::size_t>(-1)) {
            buffer.levels = buffers_[old].levels;
            buffer.meaning = buffers_[old].meaning;
            buffer.owner = buffers_[old].owner;
            buffer.shut = buffers_[old].shut;
            buffer.shutBy = buffers_[old].shutBy;
            buffer.revision = buffers_[old].revision;
        }
        rebuilt.push_back(buffer);
    }

    // What the new patch makes of every channel.
    std::vector<std::array<Meaning, kChannelsPerUniverse>> after(rebuilt.size());
    for (const Fixture& fixture : patch) {
        if (!fixture.enabled || fixture.channels.empty()) {
            continue; // switched off contributes no channels — see `Fixture::enabled`
        }
        std::size_t index = static_cast<std::size_t>(-1);
        for (std::size_t i = 0; i < rebuilt.size(); ++i) {
            if (rebuilt[i].universe == fixture.universe) {
                index = i;
                break;
            }
        }
        if (index == static_cast<std::size_t>(-1)) {
            continue;
        }
        for (std::size_t i = 0; i < fixture.channels.size(); ++i) {
            const std::size_t channel = std::size_t{fixture.address} + i;
            if (channel < 1 || channel > kChannelsPerUniverse) {
                continue;
            }
            Meaning& meaning = after[index][channel - 1];
            meaning.covered = true;
            meaning.fixture = static_cast<std::uint16_t>(std::min<std::size_t>(
                static_cast<std::size_t>(&fixture - patch.data()), kNoFixture));
            meaning.position = static_cast<std::uint16_t>(i);
            meaning.role = fixture.channels[i];
            meaning.parked = parkedAt(fixture, i);
        }
    }
    // And each channel put right against what it was. See the header.
    std::vector<ChannelSet> reparked(rebuilt.size());
    for (std::size_t b = 0; b < rebuilt.size(); ++b) {
        Buffer& buffer = rebuilt[b];
        for (std::size_t at = 0; at < kChannelsPerUniverse; ++at) {
            Meaning was = buffer.meaning[at];
            was.fixture = was.fixture < mapped.size() ? mapped[was.fixture] : kNoFixture;
            const Meaning& now = after[b][at];
            if (now.covered && now != was) {
                // Newly patched, patched to mean something else, or another fixture's now: parked,
                // and nobody's.
                reparked[b].set(at);
                const std::uint8_t rests = now.fixture < patch.size()
                                               ? restingAt(patch, patch[now.fixture], now.position)
                                               : now.parked;
                if (buffer.levels[at] != rests) {
                    buffer.levels[at] = rests;
                    ++buffer.revision;
                }
                buffer.owner[at] = 0;
                buffer.shut.reset(at);
                buffer.shutBy[at] = 0;
            } else if (!now.covered && was.covered) {
                // Nobody's any more: released, which is zero.
                if (buffer.levels[at] != 0) {
                    buffer.levels[at] = 0;
                    ++buffer.revision;
                }
                buffer.owner[at] = 0;
                buffer.shut.reset(at);
                buffer.shutBy[at] = 0;
            }
            buffer.meaning[at] = now;
        }
    }

    // Each virtual fixture's state carried across, or read from its channels as they now stand.
    std::vector<Virtual> carried(patch.size());
    std::vector<bool> carries(patch.size(), false);
    for (std::size_t i = 0; i < mapped.size(); ++i) {
        if (mapped[i] != kNoFixture && i < virtuals_.size() && virtuals_[i].active) {
            carried[mapped[i]] = virtuals_[i];
            carries[mapped[i]] = true;
        }
    }

    // A universe the new patch no longer uses is released rather than forgotten, and one it uses
    // again is the patch's once more — see the header.
    for (const PortAddress was : universes_) {
        const bool kept = std::find(universes.begin(), universes.end(), was) != universes.end();
        const bool already = std::any_of(released_.begin(), released_.end(),
                                         [was](const Released& one) { return one.universe == was; });
        if (!kept && !already) {
            // Its revision moves on, so its first zero frame is a change to a delayed node's
            // history.
            released_.push_back(Released{was, -1.0, revision(was) + 1});
        }
    }
    std::erase_if(released_, [&universes](const Released& one) {
        return std::find(universes.begin(), universes.end(), one.universe) != universes.end();
    });
    releasedUniverses_.clear();
    for (const Released& one : released_) {
        releasedUniverses_.push_back(one.universe);
    }

    patch_ = std::move(patch);
    universes_ = universes;
    buffers_ = std::move(rebuilt);
    std::vector<Virtual> virtuals(patch_.size());
    for (std::size_t j = 0; j < patch_.size(); ++j) {
        const Fixture& fixture = patch_[j];
        if (!fixture.enabled || has(fixture, Role::Dimmer) || !emits(fixture)) {
            continue;
        }
        virtuals[j] = carries[j] ? carried[j] : virtualFromLevels(fixture);
        virtuals[j].active = true;
        virtuals[j].dirty = carries[j];
        layOut(virtuals[j], fixture);
        // **A colour nobody holds is where it is parked, as a channel is**: carried across, a
        // parked colour edited in the patch changed nothing on the lamp until a STOP and a START.
        const std::size_t in = bufferOf(fixture.universe);
        for (std::size_t e = 0;
             carries[j] && in != static_cast<std::size_t>(-1) && e < kEmitters.size(); ++e) {
            const std::uint16_t channel = channelOf(fixture, kEmitters[e]);
            if (channel != 0 && reparked[in].test(std::size_t{channel} - 1) &&
                virtuals[j].owner[virtuals[j].white ? kIntensity : e + 1] == 0) {
                virtuals[j].color[e] = unitOfByte(restingAt(
                    patch_, fixture, std::size_t{channel} - std::size_t{fixture.address}));
            }
        }
    }
    virtuals_ = std::move(virtuals);

    retarget(mapped, reparked);
    composeVirtuals(kPastEveryHold); // every hold was let go of above
}

void DmxEngine::retarget(const std::vector<std::uint16_t>& mapped,
                         const std::vector<ChannelSet>& reparked) {
    const auto target = [&](std::uint16_t fixture) -> const Fixture* {
        if (fixture >= mapped.size() || mapped[fixture] == kNoFixture) {
            return nullptr;
        }
        const Fixture& found = patch_[mapped[fixture]];
        return found.enabled ? &found : nullptr;
    };
    for (Running& running : running_) {
        std::erase_if(running.tracks, [&](Track& track) {
            const Fixture* fixture = target(track.fixture);
            if (fixture == nullptr) {
                return true; // the fixture has gone, or is switched off
            }
            const std::uint16_t moved = mapped[track.fixture];
            const bool nowVirtual = moved < virtuals_.size() && virtuals_[moved].active;
            if (track.isVirtual) {
                if (!nowVirtual) {
                    return true;
                }
                track.fixture = moved;
                const std::uint16_t emitter = track.component == kIntensity
                                                  ? std::uint16_t{0}
                                                  : channelOf(*fixture, track.source);
                const std::size_t in = bufferOf(fixture->universe);
                if (running.passing && emitter != 0 && in != static_cast<std::size_t>(-1) &&
                    reparked[in].test(std::size_t{emitter} - 1) &&
                    virtuals_[moved].owner[virtuals_[moved].white ? kIntensity : track.component] ==
                        0) {
                    // As a channel's, below: on its way back to a colour that has just been
                    // parked somewhere else, and that is where it goes.
                    endOf(running, track) = virtuals_[moved].color[track.component - 1u];
                }
                return false;
            }
            const std::uint16_t channel = channelOf(*fixture, track.source, track.nth);
            const std::size_t buffer = bufferOf(fixture->universe);
            if (channel == 0 || buffer == static_cast<std::size_t>(-1) ||
                (nowVirtual && isEmitter(track.source))) {
                // No such channel any more — or it has become a virtual fixture's emitter, whose
                // level is written from its color and intensity rather than driven raw.
                return true;
            }
            track.fixture = moved;
            track.buffer = static_cast<std::uint32_t>(buffer);
            track.channel = static_cast<std::uint16_t>(channel - 1);
            if (running.passing) {
                if (reparked[buffer].test(track.channel)) {
                    // On its way back to where the channel used to be parked, and the channel has
                    // just been put where it is parked now: that is where it goes instead.
                    endOf(running, track) = unitOfByte(buffers_[buffer].levels[track.channel]);
                }
            } else {
                if (reparked[buffer].test(track.channel)) {
                    // Parked, and nobody's — but this goes on driving it, and its rule muted has to
                    // give it back: edited in the middle of a TEST's fade, a lamp stayed lit.
                    buffers_[buffer].owner[track.channel] = running.owner;
                }
                // The window as the new patch has it, so a limit just tightened holds at once — on
                // a level as on a move, below. Not on a lamp going back to parked.
                const Window window = windowOf(*fixture, track.source);
                track.to = window.hold(track.to);
                if (takesBase(running.payload.kind)) {
                    track.from = window.hold(track.from);
                }
            }
            const Role partner = track.source == Role::Pan    ? Role::PanFine
                                 : track.source == Role::Tilt ? Role::TiltFine
                                                              : Role::Unused;
            if (partner != Role::Unused) {
                const std::uint16_t fine = channelOf(*fixture, partner, track.nth);
                track.fine = fine == 0 ? kNoChannel : static_cast<std::uint16_t>(fine - 1);
            }
            return false;
        });
        std::erase_if(running.moves, [&](Move& move) {
            const Fixture* fixture = target(move.fixture);
            if (fixture == nullptr) {
                return true;
            }
            // The same head of it: its nth pan and tilt, as the move was built.
            const std::uint16_t pan = channelOf(*fixture, Role::Pan, move.nth);
            const std::uint16_t tilt = channelOf(*fixture, Role::Tilt, move.nth);
            const std::size_t buffer = bufferOf(fixture->universe);
            if ((pan == 0 && tilt == 0) || buffer == static_cast<std::size_t>(-1)) {
                return true;
            }
            move.fixture = mapped[move.fixture];
            move.buffer = static_cast<std::uint32_t>(buffer);
            const std::uint16_t panFine = channelOf(*fixture, Role::PanFine, move.nth);
            const std::uint16_t tiltFine = channelOf(*fixture, Role::TiltFine, move.nth);
            // An axis something else has taken over since (`preempt`) stays with that.
            if (move.pan != kNoChannel) {
                move.pan = pan == 0 ? kNoChannel : static_cast<std::uint16_t>(pan - 1);
                move.panFine = panFine == 0 ? kNoChannel : static_cast<std::uint16_t>(panFine - 1);
            }
            if (move.tilt != kNoChannel) {
                move.tilt = tilt == 0 ? kNoChannel : static_cast<std::uint16_t>(tilt - 1);
                move.tiltFine =
                    tiltFine == 0 ? kNoChannel : static_cast<std::uint16_t>(tiltFine - 1);
            }
            if (move.pan == kNoChannel && move.tilt == kNoChannel) {
                return true;
            }
            // The window as the new patch has it, so a limit just tightened holds at once.
            const Window panned = windowOf(*fixture, Role::Pan);
            const Window tilted = windowOf(*fixture, Role::Tilt);
            move.panLow = panned.low;
            move.panHigh = panned.high;
            move.tiltLow = tilted.low;
            move.tiltHigh = tilted.high;
            move.toPan = panned.hold(move.toPan);
            move.toTilt = tilted.hold(move.toTilt);
            for (const std::uint16_t at : {move.pan, move.panFine, move.tilt, move.tiltFine}) {
                if (!running.passing && at < kChannelsPerUniverse && reparked[buffer].test(at)) {
                    buffers_[buffer].owner[at] = running.owner; // as a track's, above
                }
            }
            return false;
        });
    }
    std::erase_if(running_, [](const Running& r) { return r.tracks.empty() && r.moves.empty(); });
}

DmxEngine::Virtual DmxEngine::virtualFromLevels(const Fixture& fixture) const {
    // As the channels stand, at full intensity: color × intensity is then exactly what is being
    // sent, so taking a fixture over changes nothing a node can see.
    Virtual state;
    const std::size_t buffer = bufferOf(fixture.universe);
    for (std::size_t e = 0; e < kEmitters.size(); ++e) {
        const std::uint16_t channel = channelOf(fixture, kEmitters[e]);
        if (channel != 0 && buffer != static_cast<std::size_t>(-1)) {
            state.color[e] = readChannel(static_cast<std::uint32_t>(buffer),
                                         static_cast<std::uint16_t>(channel - 1), kNoChannel);
        }
    }
    return state;
}

void DmxEngine::layOut(Virtual& state, const Fixture& fixture) {
    for (std::vector<std::uint16_t>& channels : state.channels) {
        channels.clear();
    }
    for (std::size_t i = 0; i < fixture.channels.size(); ++i) {
        const auto e = std::find(kEmitters.begin(), kEmitters.end(), fixture.channels[i]);
        const std::size_t channel = std::size_t{fixture.address} + i;
        // A channel past the universe's end is "no such channel", as `channelOf` answers it.
        if (e != kEmitters.end() && channel >= 1 && channel <= kChannelsPerUniverse) {
            state.channels[static_cast<std::size_t>(e - kEmitters.begin())].push_back(
                static_cast<std::uint16_t>(channel - 1));
        }
    }
}

void DmxEngine::rewriteVirtualOn(std::uint32_t buffer, std::uint16_t channel) noexcept {
    for (std::size_t index = 0; index < virtuals_.size() && index < patch_.size(); ++index) {
        Virtual& state = virtuals_[index];
        if (!state.active || state.dirty || bufferOf(patch_[index].universe) != buffer) {
            continue;
        }
        for (const std::vector<std::uint16_t>& channels : state.channels) {
            if (std::find(channels.begin(), channels.end(), channel) != channels.end()) {
                state.dirty = true;
                break;
            }
        }
    }
}

void DmxEngine::composeVirtuals(double now) noexcept {
    // Whether a TEST is holding `channel` of `buffer` at `now` — and so is not to be written over.
    // TEST holds are rare and few, so the walk is over nothing at all on almost every round.
    const auto testHeld = [this, now](std::uint32_t buffer, std::uint16_t channel) {
        for (const Running& running : running_) {
            if (running.duration <= 0.0 || now >= running.start + running.duration) {
                continue; // let go of this round: what it put back is to be written over
            }
            for (const Track& track : running.tracks) {
                if (track.fixture == kNoFixture && !track.isVirtual && track.buffer == buffer &&
                    track.channel == channel) {
                    return true;
                }
            }
        }
        return false;
    };
    const bool anyTest = std::any_of(running_.begin(), running_.end(), [](const Running& running) {
        return std::any_of(running.tracks.begin(), running.tracks.end(),
                           [](const Track& track) { return track.fixture == kNoFixture; });
    });
    for (std::size_t index = 0; index < virtuals_.size() && index < patch_.size(); ++index) {
        Virtual& state = virtuals_[index];
        if (!state.active || !state.dirty) {
            continue;
        }
        state.dirty = false;
        const Fixture& fixture = patch_[index];
        const std::size_t buffer = bufferOf(fixture.universe);
        if (buffer == static_cast<std::size_t>(-1)) {
            continue;
        }
        const auto b = static_cast<std::uint32_t>(buffer);
        for (std::size_t e = 0; e < kEmitters.size(); ++e) {
            // Every cell of a bar that has several (`channelOf`'s `nth`).
            for (const std::uint16_t channel : state.channels[e]) {
                if (anyTest && testHeld(b, channel)) {
                    continue;
                }
                writeChannel(b, channel, kNoChannel, state.color[e] * state.intensity);
            }
        }
    }
}

double& DmxEngine::endOf(const Running& running, Track& track) noexcept {
    const EffectKind kind = running.payload.kind;
    // A TEST hold is one long strobe, and lets go to its low end.
    return kind == EffectKind::Pulse || kind == EffectKind::Strobe ? track.from : track.to;
}

double DmxEngine::finalOf(const Running& running, const Track& track) noexcept {
    if (running.payload.kind == EffectKind::HueSweep) {
        return sweptUnit(track.role, sweptAt(running.payload, 1.0));
    }
    Track copy = track;
    return std::clamp(endOf(running, copy), 0.0, 1.0);
}

double DmxEngine::hereOf(std::uint32_t buffer, std::uint16_t channel,
                         std::uint16_t fine) const noexcept {
    for (const Running& running : running_) {
        for (const Track& track : running.tracks) {
            if (track.fixture == kNoFixture && !track.isVirtual && track.buffer == buffer &&
                track.channel == channel) {
                return restOf(buffer, channel, fine);
            }
        }
    }
    return readChannel(buffer, channel, fine);
}

double DmxEngine::restOf(std::uint32_t buffer, std::uint16_t channel,
                         std::uint16_t fine) const noexcept {
    // Where what drives it ends, for one byte or both.
    const auto ending = [&](double end, bool drivesBoth) {
        const bool wantsBoth = fine < kChannelsPerUniverse && buffer < buffers_.size();
        if (wantsBoth == drivesBoth) {
            return end;
        }
        if (wantsBoth) {
            // A TEST holds one byte: that byte put back, with the fine one as it stands.
            const auto high = static_cast<std::uint32_t>(std::lround(end * 255.0));
            return static_cast<double>(high << 8 | buffers_[buffer].levels[fine]) / 65535.0;
        }
        // And of a 16-bit move, the coarse byte it ends on.
        return unitOfByte(static_cast<std::uint8_t>(std::lround(end * 65535.0) >> 8));
    };
    for (const Running& running : running_) {
        for (const Track& track : running.tracks) {
            if (!track.isVirtual && track.buffer == buffer && track.channel == channel) {
                return ending(finalOf(running, track), track.fine < kChannelsPerUniverse);
            }
        }
        // A head on its way somewhere comes to rest where the move ends: a TEST of its pan put it
        // back where the TEST had caught it, half way there, and left it there.
        for (const Move& move : running.moves) {
            if (move.buffer != buffer || channel == kNoChannel ||
                (move.pan != channel && move.tilt != channel)) {
                continue;
            }
            const Aim end = aimAt(running, move, running.start + running.duration);
            return move.pan == channel ? ending(end.pan, move.panFine < kChannelsPerUniverse)
                                       : ending(end.tilt, move.tiltFine < kChannelsPerUniverse);
        }
    }
    return readChannel(buffer, channel, fine);
}

double DmxEngine::restOfVirtual(std::size_t fixture, std::uint8_t component,
                                bool passingOnly) const noexcept {
    for (const Running& running : running_) {
        if (passingOnly && !running.passing) {
            continue;
        }
        for (const Track& track : running.tracks) {
            if (track.isVirtual && track.fixture == fixture && track.component == component) {
                return finalOf(running, track);
            }
        }
    }
    const Virtual& state = virtuals_[fixture];
    return component == kIntensity ? state.intensity : state.color[component - 1u];
}

void DmxEngine::writeTrack(const Track& track, double unit) noexcept {
    if (!track.isVirtual) {
        writeChannel(track.buffer, track.channel, track.fine, unit);
        return;
    }
    if (track.fixture >= virtuals_.size()) {
        return;
    }
    Virtual& state = virtuals_[track.fixture];
    const double clamped = std::clamp(unit, 0.0, 1.0);
    double& slot =
        track.component == kIntensity ? state.intensity : state.color[track.component - 1u];
    if (slot != clamped) {
        slot = clamped;
        state.dirty = true;
    }
}

void DmxEngine::releaseTestHolds() noexcept {
    for (Running& running : running_) {
        for (const Track& track : running.tracks) {
            if (track.fixture == kNoFixture && !track.isVirtual && track.buffer < buffers_.size() &&
                track.channel < kChannelsPerUniverse) {
                buffers_[track.buffer].levels[track.channel] = static_cast<std::uint8_t>(
                    std::lround(std::clamp(track.from, 0.0, 1.0) * 255.0));
                ++buffers_[track.buffer].revision;
            }
        }
        std::erase_if(running.tracks,
                      [](const Track& track) { return track.fixture == kNoFixture; });
    }
}

void DmxEngine::settlePassing() noexcept {
    for (const Running& running : running_) {
        if (!running.passing) {
            continue;
        }
        for (const Track& track : running.tracks) {
            writeTrack(track, finalOf(running, track));
            if (!track.isVirtual) {
                // A colour a rule gave a par with no dimmer while a TEST held one of its channels.
                rewriteVirtualOn(track.buffer, track.channel);
            }
        }
    }
    std::erase_if(running_, [](const Running& running) { return running.passing; });
    composeVirtuals(kPastEveryHold);
}

void DmxEngine::cancelAll() noexcept {
    // What is only passing is not part of the look being frozen. Frozen part way, a TEST, an
    // IDENTIFY and a lamp being handed back each held a level nothing would ever have moved again.
    settlePassing();
    running_.clear();
}

void DmxEngine::disarm(double now) {
    const bool lasers = std::any_of(patch_.begin(), patch_.end(), [](const Fixture& fixture) {
        return fixture.enabled && (has(fixture, Role::Arm) || has(fixture, Role::ClipSelect));
    });
    if (!lasers) {
        return; // nothing to disarm, and nothing started that `missed()` would count
    }
    Payload none;
    none.kind = EffectKind::Clip;
    none.clip = 0;
    launch(none, now, 0, true);
}

std::uint8_t DmxEngine::restingAt(const std::vector<Fixture>& patch, const Fixture& fixture,
                                  std::size_t position) const noexcept {
    if (dark_ && position < fixture.channels.size()) {
        const Role role = fixture.channels[position];
        if (lights(role)) {
            return 0;
        }
        if (role == Role::Strobe && darkByShutter(patch, fixture)) {
            return closedAt(fixture, position);
        }
    }
    return parkedAt(fixture, position);
}

template <typename Act>
void DmxEngine::forLoneShutters(Act&& act) noexcept {
    for (const Fixture& fixture : patch_) {
        const std::size_t found = bufferOf(fixture.universe);
        if (!fixture.enabled || found == static_cast<std::size_t>(-1) ||
            !darkByShutter(patch_, fixture)) {
            continue;
        }
        for (std::size_t position = 0; position < fixture.channels.size(); ++position) {
            const std::size_t dmx = std::size_t{fixture.address} + position;
            if (fixture.channels[position] == Role::Strobe && dmx >= 1 &&
                dmx <= kChannelsPerUniverse) {
                act(static_cast<std::uint32_t>(found), static_cast<std::uint16_t>(dmx - 1), fixture,
                    position);
            }
        }
    }
}

void DmxEngine::closeShutters() noexcept {
    forLoneShutters([this](std::uint32_t buffer, std::uint16_t at, const Fixture& fixture,
                           std::size_t position) {
        for (Running& running : running_) {
            std::erase_if(running.tracks, [&](const Track& track) {
                return !track.isVirtual && track.buffer == buffer && track.channel == at;
            });
        }
        const std::uint8_t closed = closedAt(fixture, position);
        const std::uint8_t level = buffers_[buffer].levels[at];
        // Shut already at its closed level, or past it: `closed` is one level of the band that
        // shuts it, and a rule may have written another, zero.
        const bool wasShut =
            parkedAt(fixture, position) >= closed ? level <= closed : level >= closed;
        if (!wasShut) {
            buffers_[buffer].shut.set(at); // open until now: see `parkShutters`
        } else if (buffers_[buffer].owner[at] != 0) {
            buffers_[buffer].shutBy[at] = buffers_[buffer].owner[at];
        }
        writeChannel(buffer, at, kNoChannel, unitOfByte(closed));
        buffers_[buffer].owner[at] = 0;
    });
    std::erase_if(running_, [](const Running& r) { return r.tracks.empty() && r.moves.empty(); });
}

void DmxEngine::parkShutters() noexcept {
    forLoneShutters([this](std::uint32_t buffer, std::uint16_t at, const Fixture& fixture,
                           std::size_t position) {
        Buffer& in = buffers_[buffer];
        if (in.owner[at] != 0) {
            return;
        }
        if (in.shut.test(at)) {
            writeChannel(buffer, at, kNoChannel, unitOfByte(parkedAt(fixture, position)));
        } else {
            in.owner[at] = in.shutBy[at];
        }
    });
    for (Buffer& buffer : buffers_) {
        buffer.shut.reset();
        buffer.shutBy.fill(0);
    }
}

void DmxEngine::blackout() noexcept {
    // As `cancelAll`: a channel under TEST goes back first, so a channel the blackout does not
    // reach — a shutter, a head's pan — is not left at the test level.
    settlePassing();
    running_.clear();
    // Every fixture of the patch — not through a mask, which names the first
    // `kMaxRoutableFixtures` only. The patch is not capped there, only warned about, and a
    // blackout that stopped at the mask's end left the rest lit through Stop and quit.
    //
    // **Everything that emits, at zero**, wherever it is parked — a colour parked up on a fixture
    // with a dimmer too, which the Blackout effect leaves parked: this is the rig dark for certain.
    // `parkUnowned` puts back what is parked when takt4 starts again.
    for (const Fixture& fixture : patch_) {
        const std::size_t found = bufferOf(fixture.universe);
        if (!fixture.enabled || found == static_cast<std::size_t>(-1)) {
            continue;
        }
        for (std::size_t position = 0; position < fixture.channels.size(); ++position) {
            const Role role = fixture.channels[position];
            const std::size_t dmx = std::size_t{fixture.address} + position;
            if (dmx < 1 || dmx > kChannelsPerUniverse || !lights(role)) {
                continue;
            }
            writeChannel(static_cast<std::uint32_t>(found), static_cast<std::uint16_t>(dmx - 1),
                         kNoChannel, 0.0);
            buffers_[found].owner[dmx - 1] = 0;
        }
    }
    // And every virtual fixture back to neutral — dark, and at full intensity — so the rig
    // comes back on the rules alone after a Start: a color rule lights an LED par again, as it
    // did before the stop. Intensity left at a flash's zero would keep it dark until a dimmer
    // rule happened to fire.
    for (Virtual& state : virtuals_) {
        if (state.active) {
            state.intensity = 1.0;
            state.color.fill(0.0);
            state.white = false;
            state.owner.fill(0);
            state.dirty = true;
        }
    }
    composeVirtuals(kPastEveryHold); // every hold was let go of above
    closeShutters();
    for (Buffer& buffer : buffers_) {
        buffer.shutBy.fill(0); // nobody's, as every channel here
    }
    dark_ = true;
}

void DmxEngine::parkUnowned() noexcept {
    if (dark_) {
        dark_ = false;
        // What is on its way to dark is on its way to where it is parked now: a lamp a TEST has
        // just let go of is parked with the rest below, and what a TEST or an IDENTIFY is holding
        // comes back to there. Left as they were, a lamp parked lit stayed dark through the START.
        for (Running& running : running_) {
            if (!running.passing) {
                continue;
            }
            const bool handedBack = running.payload.kind == EffectKind::Level;
            std::erase_if(running.tracks, [&](Track& track) {
                std::size_t fixture = track.fixture;
                std::size_t position = 0;
                if (track.isVirtual) {
                    if (track.component == kIntensity) {
                        return handedBack;
                    }
                    const std::uint16_t channel =
                        channelOf(patch_[fixture], kEmitters[track.component - 1u]);
                    if (channel == 0) {
                        return handedBack;
                    }
                    position = std::size_t{channel} - std::size_t{patch_[fixture].address};
                } else {
                    const Meaning& meaning = buffers_[track.buffer].meaning[track.channel];
                    if (!meaning.covered || meaning.fixture >= patch_.size() ||
                        (!lights(meaning.role) && meaning.role != Role::Strobe)) {
                        return false;
                    }
                    fixture = meaning.fixture;
                    position = meaning.position;
                }
                if (!handedBack) {
                    endOf(running, track) = unitOfByte(parkedAt(patch_[fixture], position));
                }
                return handedBack;
            });
        }
        std::erase_if(running_,
                      [](const Running& r) { return r.tracks.empty() && r.moves.empty(); });
    }
    // What is on its way somewhere is left to get there: a TEST, an IDENTIFY, a lamp handed back.
    const auto moving = [this](std::uint32_t buffer, std::uint16_t channel) {
        return std::any_of(running_.begin(), running_.end(), [&](const Running& running) {
            return std::any_of(running.tracks.begin(), running.tracks.end(),
                               [&](const Track& track) {
                                   return !track.isVirtual && track.buffer == buffer &&
                                          (track.channel == channel || track.fine == channel);
                               });
        });
    };
    const auto movingPart = [this](std::size_t fixture, std::uint8_t component) {
        return std::any_of(running_.begin(), running_.end(), [&](const Running& running) {
            return std::any_of(running.tracks.begin(), running.tracks.end(),
                               [&](const Track& track) {
                                   return track.isVirtual && track.fixture == fixture &&
                                          track.component == component;
                               });
        });
    };
    for (std::size_t i = 0; i < patch_.size(); ++i) {
        const Fixture& fixture = patch_[i];
        const std::size_t found = bufferOf(fixture.universe);
        if (!fixture.enabled || found == static_cast<std::size_t>(-1)) {
            continue;
        }
        const auto buffer = static_cast<std::uint32_t>(found);
        const bool isVirtualFixture = i < virtuals_.size() && virtuals_[i].active;
        for (std::size_t position = 0; position < fixture.channels.size(); ++position) {
            const std::size_t dmx = std::size_t{fixture.address} + position;
            if (dmx < 1 || dmx > kChannelsPerUniverse ||
                (isVirtualFixture && isEmitter(fixture.channels[position]))) {
                continue; // a virtual fixture's emitters are its colour, below
            }
            const auto at = static_cast<std::uint16_t>(dmx - 1);
            // One PANIC found shut by a rule is that rule's still: see `Buffer::shutBy`.
            if (buffers_[found].owner[at] == 0 && buffers_[found].shutBy[at] == 0 &&
                !moving(buffer, at)) {
                writeChannel(buffer, at, kNoChannel, unitOfByte(parkedAt(fixture, position)));
            }
        }
        if (!isVirtualFixture) {
            continue;
        }
        Virtual& state = virtuals_[i];
        if (state.owner[kIntensity] == 0 && !movingPart(i, kIntensity)) {
            state.intensity = 1.0;
            state.dirty = true;
        }
        for (std::size_t e = 0; e < kEmitters.size(); ++e) {
            const auto component = static_cast<std::uint8_t>(e + 1);
            const std::uint16_t channel = channelOf(fixture, kEmitters[e]);
            // The white a dimmer gave it is whoever's the intensity is (`Virtual::white`).
            const std::uint16_t owner = state.owner[state.white ? kIntensity : component];
            if (channel == 0 || owner != 0 || movingPart(i, component)) {
                continue;
            }
            state.color[e] =
                unitOfByte(parkedAt(fixture, std::size_t{channel} - std::size_t{fixture.address}));
            state.dirty = true;
        }
        if (state.owner[kIntensity] == 0) {
            state.white = false;
        }
    }
    for (Buffer& buffer : buffers_) {
        buffer.shut.reset(); // parked with the rest: nothing left for `parkShutters` to open
    }
    composeVirtuals(kPastEveryHold);
}

void DmxEngine::parkForTest(const FixtureSet& fixtures, std::string_view owner, EffectKind kind,
                            Role aimed, const std::function<bool(std::string_view)>& tested) {
    const std::uint16_t tester = ownerIndex(owner);
    const bool setsColour = takesColor(kind) || (takesRole(kind) && isEmitter(aimed));
    const bool setsDimmer = takesRole(kind) && aimed == Role::Dimmer;
    const auto free = [&](std::uint16_t who) { return who == 0 || tested(owners_[who]); };
    // Where a dimmer or a colour goes, a TEST having left it at `now` if `left`.
    const auto taken = [&](bool left, Role part, double now, double parked) {
        const bool lit =
            left && ((part == Role::Dimmer && !setsDimmer) || (isEmitter(part) && !setsColour));
        return lit ? std::max(now, parked) : parked;
    };
    // A lamp being handed back, or a TEST's own effect. What passes otherwise is nobody's to take.
    const auto goingOut = [](const Running& running) {
        return running.passing && running.payload.kind == EffectKind::Level;
    };
    const auto gives = [&](const Running& running) {
        return running.passing ? goingOut(running) : running.owner != 0 && free(running.owner);
    };
    // Whether what `on` picks out is a TEST's: still its owner's, or nobody's again and fading.
    const auto isLeft = [&](std::uint16_t who, const auto& on) {
        return who != 0 || std::any_of(running_.begin(), running_.end(), [&](const Running& one) {
                   return goingOut(one) && std::any_of(one.tracks.begin(), one.tracks.end(), on);
               });
    };
    // Whether nothing else is moving what `on` picks out; and then nothing is.
    const auto take = [&](const auto& on) {
        const bool held = std::any_of(running_.begin(), running_.end(), [&](const Running& one) {
            return !gives(one) && std::any_of(one.tracks.begin(), one.tracks.end(), on);
        });
        for (Running& one : running_) {
            if (!held) {
                std::erase_if(one.tracks, on);
            }
        }
        return !held;
    };
    for (std::size_t i = 0; i < std::min(patch_.size(), kMaxRoutableFixtures); ++i) {
        const Fixture& fixture = patch_[i];
        const std::size_t found = bufferOf(fixture.universe);
        if (!fixtures.test(i) || !fixture.enabled || found == static_cast<std::size_t>(-1)) {
            continue;
        }
        Buffer& buffer = buffers_[found];
        const bool isVirtualFixture = i < virtuals_.size() && virtuals_[i].active;
        for (std::size_t position = 0; position < fixture.channels.size(); ++position) {
            const Role role = fixture.channels[position];
            const std::size_t dmx = std::size_t{fixture.address} + position;
            if (!lights(role) || zoneSwitch(role) || (isVirtualFixture && isEmitter(role)) ||
                dmx < 1 || dmx > kChannelsPerUniverse || !free(buffer.owner[dmx - 1])) {
                continue;
            }
            const auto at = static_cast<std::uint16_t>(dmx - 1);
            const auto here = [&](const Track& track) {
                return !track.isVirtual && track.buffer == found && track.channel == at;
            };
            const bool left = isLeft(buffer.owner[at], here);
            if (take(here)) {
                writeChannel(static_cast<std::uint32_t>(found), at, kNoChannel,
                             taken(left, role, unitOfByte(buffer.levels[at]),
                                   unitOfByte(parkedAt(fixture, position))));
                buffer.owner[at] = tester;
            }
        }
        if (!isVirtualFixture) {
            continue;
        }
        // A lamp whose brightness is its colour: each of the two may be somebody else's.
        Virtual& state = virtuals_[i];
        const auto of = [i](std::uint8_t component) {
            return [i, component](const Track& track) {
                return track.isVirtual && track.fixture == i && track.component == component;
            };
        };
        const auto part = [&](std::uint8_t component) {
            return free(state.owner[component]) && take(of(component));
        };
        const bool white = state.white; // what a dimmer gave it, and goes with the dimmer
        if (part(kIntensity)) {
            state.intensity = 1.0;
            state.white = false;
            state.owner[kIntensity] = 0;
        } else if (white) {
            continue;
        }
        for (std::size_t e = 0; e < kEmitters.size(); ++e) {
            const auto component = static_cast<std::uint8_t>(e + 1);
            const std::uint16_t channel = channelOf(fixture, kEmitters[e]);
            const bool left = !white && isLeft(state.owner[component], of(component));
            if (channel == 0 || (!white && !part(component))) {
                continue;
            }
            state.color[e] = taken(
                left, kEmitters[e], state.color[e],
                unitOfByte(parkedAt(fixture, std::size_t{channel} - std::size_t{fixture.address})));
            state.owner[component] = tester;
        }
        state.dirty = true;
    }
    std::erase_if(running_, [](const Running& r) { return r.tracks.empty() && r.moves.empty(); });
    composeVirtuals(kPastEveryHold);
}

FixtureSet DmxEngine::litBy(const FixtureSet& fixtures, EffectKind kind, Role role) const noexcept {
    FixtureSet out;
    for (std::size_t i = 0; i < std::min(patch_.size(), kMaxRoutableFixtures); ++i) {
        const Fixture& fixture = patch_[i];
        const bool colour = emits(fixture) || has(fixture, Role::Cyan) ||
                            has(fixture, Role::Magenta) || has(fixture, Role::Yellow);
        const bool level = takesRole(kind) && (role == Role::Dimmer || isEmitter(role));
        out.set(i, fixtures.test(i) && (takesColor(kind) ? colour : level && aims(fixture, role)));
    }
    return out;
}

void DmxEngine::reset() {
    running_.clear();
    for (Buffer& buffer : buffers_) {
        buffer.levels.fill(0);
        buffer.meaning.fill(Meaning{});
        buffer.owner.fill(0);
        buffer.shut.reset();
        buffer.shutBy.fill(0);
        ++buffer.revision;
    }
    dark_ = false;
    // Nothing carried over: a reset is the rig from nothing.
    for (Virtual& state : virtuals_) {
        state.active = false;
    }
    // Re-laying the patch puts every parked level back, which is what "reset" means: the rig
    // as it sits before anything has fired, shutters open and dimmers down.
    setPatch(std::move(patch_));
}

std::span<const std::uint8_t> DmxEngine::levels(PortAddress universe) const noexcept {
    const std::size_t index = bufferOf(universe);
    if (index == static_cast<std::size_t>(-1)) {
        // A released universe is dark: every channel zero, until it is let go.
        static constexpr std::array<std::uint8_t, kChannelsPerUniverse> kDark{};
        for (const Released& one : released_) {
            if (one.universe == universe) {
                return std::span<const std::uint8_t>(kDark.data(), kChannelsPerUniverse);
            }
        }
        return {};
    }
    return std::span<const std::uint8_t>(buffers_[index].levels.data(), kChannelsPerUniverse);
}

std::uint64_t DmxEngine::revision(PortAddress universe) const noexcept {
    const std::size_t index = bufferOf(universe);
    if (index == static_cast<std::size_t>(-1)) {
        for (const Released& one : released_) {
            if (one.universe == universe) {
                return one.revision;
            }
        }
        return 0;
    }
    return buffers_[index].revision;
}

void DmxEngine::writeChannel(std::uint32_t buffer, std::uint16_t channel, std::uint16_t fine,
                             double unit) noexcept {
    if (buffer >= buffers_.size()) {
        return;
    }
    Buffer& target = buffers_[buffer];
    const double clamped = std::clamp(unit, 0.0, 1.0);
    if (fine == kNoChannel) {
        const auto value = static_cast<std::uint8_t>(std::lround(clamped * 255.0));
        if (channel < kChannelsPerUniverse && target.levels[channel] != value) {
            target.levels[channel] = value;
            ++target.revision;
        }
        return;
    }
    const auto word = static_cast<std::uint32_t>(std::lround(clamped * 65535.0));
    const auto high = static_cast<std::uint8_t>((word >> 8) & 0xFF);
    const auto low = static_cast<std::uint8_t>(word & 0xFF);
    if (channel < kChannelsPerUniverse && target.levels[channel] != high) {
        target.levels[channel] = high;
        ++target.revision;
    }
    if (fine < kChannelsPerUniverse && target.levels[fine] != low) {
        target.levels[fine] = low;
        ++target.revision;
    }
}

double DmxEngine::readChannel(std::uint32_t buffer, std::uint16_t channel,
                              std::uint16_t fine) const noexcept {
    if (buffer >= buffers_.size() || channel >= kChannelsPerUniverse) {
        return 0.0;
    }
    const Buffer& target = buffers_[buffer];
    if (fine == kNoChannel || fine >= kChannelsPerUniverse) {
        return unitOfByte(target.levels[channel]);
    }
    const auto word = static_cast<std::uint32_t>(target.levels[channel]) << 8 | target.levels[fine];
    return word / 65535.0;
}

bool DmxEngine::buildFor(std::size_t index, const Payload& payload, Running& running) {
    const Fixture& fixture = patch_[index];
    const std::size_t found = bufferOf(fixture.universe);
    if (found == static_cast<std::size_t>(-1)) {
        return false;
    }
    const auto buffer = static_cast<std::uint32_t>(found);
    const auto fixtureIndex = static_cast<std::uint16_t>(index);
    /// Whether this fixture's brightness is kept apart from its color — see `Virtual`.
    const bool isVirtualFixture = index < virtuals_.size() && virtuals_[index].active;
    const auto emitterOf = [](Role role) -> std::size_t {
        const auto at = std::find(kEmitters.begin(), kEmitters.end(), role);
        return at == kEmitters.end() ? kEmitters.size()
                                     : static_cast<std::size_t>(at - kEmitters.begin());
    };

    /// One of this fixture's emitters as a track on its virtual color, or nothing when the
    /// fixture is not virtual or has not got that emitter.
    const auto addVirtualColor = [&](Role role, double from, double to, Role tag) {
        const std::size_t emitter = emitterOf(role);
        if (!isVirtualFixture || emitter == kEmitters.size() || !has(fixture, role)) {
            return false;
        }
        Track track;
        track.isVirtual = true;
        track.component = static_cast<std::uint8_t>(emitter + 1);
        track.fixture = fixtureIndex;
        track.source = role;
        track.role = tag;
        track.from = std::clamp(from, 0.0, 1.0);
        track.to = std::clamp(to, 0.0, 1.0);
        running.tracks.push_back(track);
        return true;
    };

    /// Every channel of this fixture carrying `role` as a track — one per cell of a bar that
    /// has several (`channelOf`'s `nth`) — or nothing when it has not got it. `fine` picks up
    /// the 16-bit partner where there is one, so a `Level` aimed at pan is smooth on a head
    /// that can be and stepped on one that cannot, without the rule saying which.
    ///
    /// An end given as `kHere` is wherever that channel is when the effect starts — a fade's
    /// start — and one given as `kRest` wherever it comes to rest: a flash's base under
    /// `Payload::baseIsCurrent`. Each cell has its own.
    ///
    /// **An end given as a level is held inside the fixture's window** on pan and tilt, at the
    /// edge of it: the window is what keeps a beam off the audience, and a level, a flash or a
    /// strobe aimed at pan went past it.
    ///
    /// On a virtual fixture an emitter is its color, not its channel: see `Virtual`.
    const auto addChannels = [&](Role role, double from, double to, Role tag) {
        const auto endFor = [&](double given, double here, double rest) {
            return given == kHere   ? here
                   : given == kRest ? rest
                                    : windowOf(fixture, role).hold(given);
        };
        if (isVirtualFixture && emitterOf(role) != kEmitters.size()) {
            const double here = virtuals_[index].color[emitterOf(role)];
            const double rest =
                restOfVirtual(index, static_cast<std::uint8_t>(emitterOf(role) + 1), false);
            return addVirtualColor(role, endFor(from, here, rest), endFor(to, here, rest), tag);
        }
        const Role partner = role == Role::Pan    ? Role::PanFine
                             : role == Role::Tilt ? Role::TiltFine
                                                  : Role::Unused;
        bool any = false;
        for (std::size_t nth = 0; nth < fixture.channels.size(); ++nth) {
            const std::uint16_t channel = channelOf(fixture, role, nth);
            if (channel == 0) {
                break;
            }
            Track track;
            track.buffer = buffer;
            track.channel = static_cast<std::uint16_t>(channel - 1);
            track.role = tag;
            track.fixture = fixtureIndex;
            track.source = role;
            track.nth = static_cast<std::uint16_t>(nth);
            if (partner != Role::Unused) {
                const std::uint16_t fine = channelOf(fixture, partner, nth);
                track.fine = fine == 0 ? kNoChannel : static_cast<std::uint16_t>(fine - 1);
            }
            const double here = hereOf(track.buffer, track.channel, track.fine);
            const double rest = restOf(track.buffer, track.channel, track.fine);
            track.from = endFor(from, here, rest);
            track.to = endFor(to, here, rest);
            running.tracks.push_back(track);
            any = true;
        }
        return any;
    };

    /// A move to `to` from wherever each channel is.
    const auto addTrack = [&](Role role, double to, Role tag) {
        return addChannels(role, kHere, to, tag);
    };

    /// The same with both ends given — a flash, a pulse, a strobe.
    const auto addSweep = [&](Role role, double from, double to) {
        return addChannels(role, from, to, Role::Unused);
    };

    /// **A dimmer aimed at a fixture that has not got one** drives its virtual intensity.
    ///
    /// Most LED pars have no master intensity channel at all: their brightness *is* their
    /// color, scaled. `Role::Dimmer` has said so since it was written — *"a fixture without
    /// one has its color scaled instead"* — and nothing implemented it, so the commonest rig
    /// in the world (an RGB par, the default effect, the default channel) fired and the lamp
    /// stayed dark.
    ///
    /// The color is kept apart and scaled by this (`Virtual`), so "fade to half" on a fixture
    /// lit red is half red, and a flash after a flash is still red. A fixture that has no color
    /// at all — dark, never given one — is taken as **white**: its white LED where it has one,
    /// its color LEDs where it has not, which is what an operator aiming a dimmer at an unlit
    /// par means and the only reading under which the lamp comes on. And one with neither — an
    /// amber or a UV blinder — is every emitter it has: left at nothing, a dimmer rule the editor
    /// said would drive its color lit nothing at all.
    ///
    /// **That white is the dark the fixture was in, at no intensity**: a dark par is colour 0 at
    /// any intensity, and the intensity it sits at is 1 (`blackout`, `Virtual`), so a fade in took
    /// its start from 1 and was at full from its first frame, and a fade out flashed full white
    /// before it fell. Either end given as `kHere` is the intensity as it stands after that.
    /// And the white is the dimmer's (`Virtual::white`): it goes back with the intensity.
    ///
    /// **A par whose colour is on its way out is dark too**: one being handed back, or flashed by
    /// IDENTIFY from dark. Taken as coloured, it was given no white, and the colour went on fading
    /// to nothing under the new rule: a par at 0 while the rule held it at full. It is given the
    /// white at the brightness it is showing, so a fade carries on from there. Not a colour a
    /// *rule* is fading out, which a flash on the dimmer is shown in to the last; and not for an
    /// effect that puts back what it found, which is IDENTIFY's own dimmer over its own colours.
    const auto addIntensity = [&](double from, double to) {
        Virtual& state = virtuals_[index];
        const bool takesOver = !endsWhereItStarted(payload);
        bool colorless = true;
        double showing = 0.0;
        for (std::size_t e = 0; e < kEmitters.size(); ++e) {
            showing = std::max(showing, state.color[e] * state.intensity);
            const double kept = takesOver
                                    ? restOfVirtual(index, static_cast<std::uint8_t>(e + 1), true)
                                    : state.color[e];
            colorless = colorless && kept <= 0.0;
        }
        if (colorless) {
            for (Running& older : running_) {
                std::erase_if(older.tracks, [&](const Track& track) {
                    return track.isVirtual && track.fixture == fixtureIndex &&
                           track.component != kIntensity;
                });
            }
            const bool white = has(fixture, Role::White);
            const bool rgb = std::any_of(kEmitters.begin(), kEmitters.end(), [&](Role role) {
                return isColor(role) && has(fixture, role);
            });
            for (std::size_t e = 0; e < kEmitters.size(); ++e) {
                const Role role = kEmitters[e];
                if (has(fixture, role)) {
                    state.color[e] = white ? (role == Role::White ? 1.0 : 0.0)
                                     : rgb ? (isColor(role) ? 1.0 : 0.0)
                                           : 1.0;
                }
            }
            state.intensity = showing;
            state.white = true;
            state.dirty = true;
        }
        const double rest = restOfVirtual(index, kIntensity, false);
        Track track;
        track.isVirtual = true;
        track.component = kIntensity;
        track.fixture = fixtureIndex;
        track.source = Role::Dimmer;
        const auto endFor = [&](double given) {
            return given == kHere   ? state.intensity
                   : given == kRest ? rest
                                    : std::clamp(given, 0.0, 1.0);
        };
        track.from = endFor(from);
        track.to = endFor(to);
        running.tracks.push_back(track);
        return true;
    };

    /// Whether this payload's role is the virtual dimmer. A "level on pan" aimed at a wash still
    /// reaches nothing, which is `missed()`'s job to count.
    const bool virtualDimmer = payload.role == Role::Dimmer && isVirtualFixture;

    /// A sweep's low end: `base`, or with `baseIsCurrent` wherever it comes to rest (`kRest`) —
    /// each channel its own, and a virtual dimmer its intensity, read by `addIntensity` once it
    /// has decided what a dark fixture's intensity is.
    const auto baseOf = [&]() { return payload.baseIsCurrent ? kRest : unitOfByte(payload.base); };

    /// One head's pan/tilt pair — the fixture's `nth` pan and tilt, each with its `nth` fine —
    /// with the fixture's own window, which every head shares, trailing the first by `lag`. A pan
    /// or tilt the heads share (one pan, two tilting bars) is the first head's: it is the first
    /// pan, and no other head has one — so two rules on two heads never fight over it.
    const auto addHead = [&](std::size_t nth, double lag, double toPanUnit, double toTiltUnit,
                             bool windowRelative) {
        const std::uint16_t pan = channelOf(fixture, Role::Pan, nth);
        const std::uint16_t tilt = channelOf(fixture, Role::Tilt, nth);
        Move move;
        move.fixture = fixtureIndex;
        move.nth = static_cast<std::uint8_t>(nth);
        move.lag = lag;
        move.buffer = buffer;
        move.pan = pan == 0 ? kNoChannel : static_cast<std::uint16_t>(pan - 1);
        move.tilt = tilt == 0 ? kNoChannel : static_cast<std::uint16_t>(tilt - 1);
        const std::uint16_t panFine = channelOf(fixture, Role::PanFine, nth);
        const std::uint16_t tiltFine = channelOf(fixture, Role::TiltFine, nth);
        move.panFine = panFine == 0 ? kNoChannel : static_cast<std::uint16_t>(panFine - 1);
        move.tiltFine = tiltFine == 0 ? kNoChannel : static_cast<std::uint16_t>(tiltFine - 1);

        const Window panned = windowOf(fixture, Role::Pan);
        const Window tilted = windowOf(fixture, Role::Tilt);
        move.panLow = panned.low;
        move.panHigh = panned.high;
        move.tiltLow = tilted.low;
        move.tiltHigh = tilted.high;

        // From where each is apart from any TEST on it, as a fade starts (`hereOf`).
        move.fromPan = move.pan == kNoChannel ? 0.0 : hereOf(buffer, move.pan, move.panFine);
        move.fromTilt = move.tilt == kNoChannel ? 0.0 : hereOf(buffer, move.tilt, move.tiltFine);
        // A target given as a fraction *of the window* is what makes one rule mean the same
        // gesture on six differently-limited heads. See `Payload::pan`.
        move.toPan = windowRelative ? move.panLow + std::clamp(toPanUnit, 0.0, 1.0) *
                                                        (move.panHigh - move.panLow)
                                    : std::clamp(toPanUnit, 0.0, 1.0);
        move.toTilt = windowRelative ? move.tiltLow + std::clamp(toTiltUnit, 0.0, 1.0) *
                                                          (move.tiltHigh - move.tiltLow)
                                     : std::clamp(toTiltUnit, 0.0, 1.0);
        running.moves.push_back(move);
    };

    /// Every head's pan/tilt pair, or the ones `Payload::heads` names (`headsOf`), each trailing
    /// the one before by `Payload::spread` over their number. Nothing when the fixture cannot
    /// move, or has none of those heads.
    const auto addMove = [&](double toPanUnit, double toTiltUnit, bool windowRelative) {
        // `Move::nth` is a byte; no fixture has 256 heads, and one that claimed to moves 256.
        const std::size_t heads = std::min<std::size_t>(
            headsOf(fixture), std::size_t{std::numeric_limits<std::uint8_t>::max()} + 1);
        // The heads this moves here, first to last: every one, or those named — a head past the
        // 32nd only as every head. On the stack: no fixture has more than a few.
        std::array<std::uint8_t, 256> chosen{};
        std::size_t count = 0;
        for (std::size_t nth = 0; nth < heads; ++nth) {
            const bool named = payload.heads == 0 ||
                               (nth < 32 && (payload.heads & (std::uint32_t{1} << nth)) != 0);
            if (named && (channelOf(fixture, Role::Pan, nth) != 0 ||
                          channelOf(fixture, Role::Tilt, nth) != 0)) {
                chosen[count++] = static_cast<std::uint8_t>(nth);
            }
        }
        const double spread = std::clamp(static_cast<double>(payload.spread), 0.0, 1.0);
        for (std::size_t k = 0; k < count; ++k) {
            addHead(chosen[k], spread * static_cast<double>(k) / static_cast<double>(count),
                    toPanUnit, toTiltUnit, windowRelative);
        }
        return count > 0;
    };

    switch (payload.kind) {
    case EffectKind::Level:
        if (virtualDimmer) {
            return addIntensity(kHere, unitOfByte(payload.level));
        }
        return addTrack(payload.role, unitOfByte(payload.level), Role::Unused);
    case EffectKind::Flash:
        // Starts *at* the peak: `from` is the peak and `to` is the base, so evaluating at
        // progress zero writes full immediately and the duration is the decay.
        if (virtualDimmer) {
            return addIntensity(unitOfByte(payload.level), baseOf());
        }
        return addSweep(payload.role, unitOfByte(payload.level), baseOf());
    case EffectKind::Pulse:
    case EffectKind::Strobe:
        if (virtualDimmer) {
            return addIntensity(baseOf(), unitOfByte(payload.level));
        }
        return addSweep(payload.role, baseOf(), unitOfByte(payload.level));
    case EffectKind::Color: {
        bool any = false;
        // A laser zone tints its clip towards the RGB only as far as its color blend says, and
        // it sits at the clip's own colours — so a color aimed at one raises the blend with it,
        // or the color would change nothing anybody could see. Not counted as reaching the
        // fixture: a blend with no RGB beside it has no color to blend towards.
        addTrack(Role::ColorBlend, 1.0, Role::ColorBlend);
        // An RGBW fixture makes a far better white from its white LED than from three
        // colored ones, and a far worse *color* if some white is left mixed into it. So a
        // neutral grey goes to White and nothing else, and every other color goes to RGB with
        // White driven to zero. Predictable in both directions, and the only case it treats
        // specially is the one where the two are unambiguously the same instruction.
        //
        // **Only where the fixture actually has a white channel.** Without that guard, asking
        // an ordinary RGB par for white would route the level to a channel it has not got and
        // drive its three real ones to zero — a fixture that goes dark on the one color an
        // operator is most likely to try first.
        const bool neutral = has(fixture, Role::White) && payload.color.r == payload.color.g &&
                             payload.color.g == payload.color.b && payload.color.r != 0;
        any |= addTrack(Role::Red, neutral ? 0.0 : unitOfByte(payload.color.r), Role::Red);
        any |= addTrack(Role::Green, neutral ? 0.0 : unitOfByte(payload.color.g), Role::Green);
        any |= addTrack(Role::Blue, neutral ? 0.0 : unitOfByte(payload.color.b), Role::Blue);
        any |= addTrack(Role::White, neutral ? unitOfByte(payload.color.r) : 0.0, Role::White);
        // **A CMY head's flags, as the complement of the color** — cyan takes the red out of a
        // white beam, so full red is no cyan and no red is a cyan flag all the way in. Written
        // wherever the fixture has them, beside RGB where it has that. A fade is a straight line
        // in these as it is in RGB, and the same line: 1 - x is linear in x.
        any |= addTrack(Role::Cyan, 1.0 - unitOfByte(payload.color.r), Role::Cyan);
        any |= addTrack(Role::Magenta, 1.0 - unitOfByte(payload.color.g), Role::Magenta);
        any |= addTrack(Role::Yellow, 1.0 - unitOfByte(payload.color.b), Role::Yellow);
        return any;
    }
    case EffectKind::HueSweep: {
        bool any = false;
        // The targets are recomputed every round from the swept hue; these are here for their
        // `from` and for the channels they name. `role` tags which component each carries.
        any |= addTrack(Role::Red, 0.0, Role::Red);
        any |= addTrack(Role::Green, 0.0, Role::Green);
        any |= addTrack(Role::Blue, 0.0, Role::Blue);
        addTrack(Role::White, 0.0, Role::White);
        addTrack(Role::ColorBlend, 1.0, Role::ColorBlend); // as `Color` does
        // And a CMY head's flags, each the complement of the component it removes (see `Color`).
        any |= addTrack(Role::Cyan, 1.0, Role::Cyan);
        any |= addTrack(Role::Magenta, 1.0, Role::Magenta);
        any |= addTrack(Role::Yellow, 1.0, Role::Yellow);
        return any;
    }
    case EffectKind::Blackout: {
        // Every emitter to zero — on a virtual fixture its color, so the next dimmer effect
        // finds it colorless and comes up white rather than in a hue from before the blackout.
        //
        // **Under a dimmer of its own, the colours go back to where they are parked**, once the
        // dimmer is down: a par parked white so that a dimmer rule alone lights it came out of a
        // blackout with no colour, and that rule lit nothing for the rest of the set. As switches
        // at the end, so the fade out is not seen to change colour.
        bool any = false;
        const bool dimmed = has(fixture, Role::Dimmer);
        for (const Role role : kBlackoutRoles) {
            const std::size_t first = running.tracks.size();
            any |= addTrack(role, 0.0, Role::Unused);
            for (std::size_t t = first; dimmed && isEmitter(role) && t < running.tracks.size();
                 ++t) {
                Track& track = running.tracks[t];
                const std::size_t position =
                    std::size_t{track.channel} + 1 - std::size_t{fixture.address};
                track.to = unitOfByte(parkedAt(fixture, position));
                track.step = true;
            }
        }
        // And a laser zone disarmed, with its clip taken off and its colours its clip's own — as
        // switches at the end, so the fade is seen. See `EffectKind::Blackout`.
        const std::size_t before = running.tracks.size();
        for (const Role role : kDisarmRoles) {
            any |= addTrack(role, 0.0, Role::Unused);
        }
        any |= addTrack(Role::ColorBlend, 0.0, Role::Unused);
        // And the shutter of a fixture nothing else darkens, shut — a switch too: faded, a shutter
        // strobes on its way.
        if (darkByShutter(patch_, fixture)) {
            const std::size_t first = running.tracks.size();
            any |= addTrack(Role::Strobe, 0.0, Role::Unused);
            for (std::size_t t = first; t < running.tracks.size(); ++t) {
                Track& track = running.tracks[t];
                track.to = unitOfByte(closedAt(fixture, std::size_t{track.channel} + 1 -
                                                            std::size_t{fixture.address}));
            }
        }
        for (std::size_t t = before; t < running.tracks.size(); ++t) {
            running.tracks[t].step = true;
        }
        return any;
    }
    case EffectKind::Clip: {
        // Every channel a snap (`evaluate`), and the clip's two bytes exactly: a byte b handed
        // over as the unit b / 255 is written back as b.
        if (payload.clip == 0) {
            bool any = false;
            for (const Role role : kDisarmRoles) {
                any |= addTrack(role, 0.0, Role::Unused);
            }
            return any;
        }
        if (!has(fixture, Role::ClipSelect)) {
            return false; // not a laser zone: nothing here selects a clip
        }
        const liberation::Gobo gobo = liberation::goboOf(payload.clip - 1);
        addTrack(Role::Arm, 1.0, Role::Unused);
        addTrack(Role::Dimmer, unitOfByte(payload.level), Role::Unused);
        addTrack(Role::ClipBank, unitOfByte(gobo.bank), Role::Unused);
        addTrack(Role::ClipSelect, unitOfByte(gobo.select), Role::Unused);
        return true;
    }
    case EffectKind::Position:
        return addMove(static_cast<double>(payload.pan), static_cast<double>(payload.tilt), true);
    case EffectKind::Home:
        return addMove(0.5, 0.5, true);
    case EffectKind::Path:
        // A path orbits the middle of the window; `size` scales its radius against the
        // window's half-width, so the figure stays inside the limits whatever they are.
        return addMove(0.5, 0.5, true);
    }
    return false;
}

void DmxEngine::preempt(const Running& running) {
    // Which channels — or which half of which virtual fixture — the new effect is about to
    // drive. Small and on the stack in every real case: a color is three, a head is two, and
    // the biggest is a blackout's seven.
    const auto collides = [&running](const Track& older) {
        for (const Track& track : running.tracks) {
            if (older.isVirtual || track.isVirtual) {
                if (older.isVirtual && track.isVirtual && older.fixture == track.fixture &&
                    older.component == track.component) {
                    return true;
                }
                continue;
            }
            if (track.buffer == older.buffer &&
                (track.channel == older.channel || track.fine == older.channel)) {
                return true;
            }
        }
        for (const Move& move : running.moves) {
            if (!older.isVirtual && move.buffer == older.buffer &&
                (move.pan == older.channel || move.panFine == older.channel ||
                 move.tilt == older.channel || move.tiltFine == older.channel)) {
                return true;
            }
        }
        return false;
    };
    // A move gives up the axis that is taken and carries on with the other, as a fade of two
    // channels does: a TEST of a head's pan stopped its tilt where it had got to, for good.
    const auto giveUp = [&running](Move& older) {
        const auto hits = [&](std::uint16_t channel) {
            if (channel == kNoChannel) {
                return false;
            }
            for (const Track& track : running.tracks) {
                if (!track.isVirtual && track.buffer == older.buffer &&
                    (track.channel == channel || track.fine == channel)) {
                    return true;
                }
            }
            for (const Move& move : running.moves) {
                if (move.buffer == older.buffer &&
                    (move.pan == channel || move.panFine == channel || move.tilt == channel ||
                     move.tiltFine == channel)) {
                    return true;
                }
            }
            return false;
        };
        if (hits(older.pan)) {
            older.pan = kNoChannel;
            older.panFine = kNoChannel;
        }
        if (hits(older.tilt)) {
            older.tilt = kNoChannel;
            older.tiltFine = kNoChannel;
        }
        return older.pan == kNoChannel && older.tilt == kNoChannel;
    };

    for (Running& older : running_) {
        std::erase_if(older.tracks, collides);
        std::erase_if(older.moves, giveUp);
    }
    std::erase_if(running_, [](const Running& r) { return r.tracks.empty() && r.moves.empty(); });
}

bool effectReaches(const Fixture& fixture, EffectKind kind, std::uint32_t heads) noexcept {
    if (takesColor(kind)) {
        // `buildFor`'s `Color` and `HueSweep`: what each counts as reaching the fixture.
        return has(fixture, Role::Red) || has(fixture, Role::Green) || has(fixture, Role::Blue) ||
               has(fixture, Role::Cyan) || has(fixture, Role::Magenta) ||
               has(fixture, Role::Yellow) ||
               (kind == EffectKind::Color && has(fixture, Role::White));
    }
    if (takesMovement(kind)) {
        // `buildFor`'s `addMove`: a head it names, with a pan or a tilt of its own.
        const std::size_t count = headsOf(fixture);
        for (std::size_t nth = 0; nth < count; ++nth) {
            const bool named = heads == 0 || (nth < 32 && (heads & (std::uint32_t{1} << nth)) != 0);
            if (named && (channelOf(fixture, Role::Pan, nth) != 0 ||
                          channelOf(fixture, Role::Tilt, nth) != 0)) {
                return true;
            }
        }
        return false;
    }
    return true;
}

void DmxEngine::start(const FixtureSet& fixtures, const Payload& payload, double now,
                      std::string_view owner) {
    launch(payload, now, fixtures, false, ownerIndex(owner));
}

std::uint16_t DmxEngine::ownerIndex(std::string_view owner) {
    if (owner.empty()) {
        return 0;
    }
    const auto found = std::find(owners_.begin() + 1, owners_.end(), owner);
    if (found != owners_.end()) {
        return static_cast<std::uint16_t>(found - owners_.begin());
    }
    if (owners_.size() >= 0xFFFF) {
        return 0; // sixty-five thousand rule ids in one run: owned by nobody rather than wrapped
    }
    owners_.emplace_back(owner);
    return static_cast<std::uint16_t>(owners_.size() - 1);
}

bool DmxEngine::animating(std::string_view owner) const noexcept {
    return std::any_of(running_.begin(), running_.end(), [&](const Running& running) {
        return running.owner != 0 && owners_[running.owner] == owner;
    });
}

void DmxEngine::claim(const Running& running) noexcept {
    // **Not by an effect that puts back what it found**: the lamp is still whoever's it was.
    // IDENTIFY took it for nobody's, so muting the rule that had lit it no longer gave it back.
    if (running.passing) {
        return;
    }
    for (const Track& track : running.tracks) {
        if (track.isVirtual) {
            if (track.fixture < virtuals_.size() && track.component < kEmitters.size() + 1) {
                Virtual& state = virtuals_[track.fixture];
                if (track.component != kIntensity && state.white) {
                    // A colour somebody chose. **What is left of the dimmer's white is still the
                    // dimmer's**: nobody's, it stayed lit under a chosen red once both rules had
                    // been muted, with nothing left to put it out.
                    state.white = false;
                    std::fill(state.owner.begin() + 1, state.owner.end(), state.owner[kIntensity]);
                }
                state.owner[track.component] = running.owner;
            }
            continue;
        }
        if (track.buffer >= buffers_.size()) {
            continue;
        }
        Buffer& buffer = buffers_[track.buffer];
        if (track.channel < kChannelsPerUniverse) {
            buffer.owner[track.channel] = running.owner;
        }
        if (track.fine < kChannelsPerUniverse) {
            buffer.owner[track.fine] = running.owner;
        }
    }
    for (const Move& move : running.moves) {
        if (move.buffer >= buffers_.size()) {
            continue;
        }
        Buffer& buffer = buffers_[move.buffer];
        for (const std::uint16_t channel : {move.pan, move.panFine, move.tilt, move.tiltFine}) {
            if (channel < kChannelsPerUniverse) {
                buffer.owner[channel] = running.owner;
            }
        }
    }
}

void DmxEngine::release(const std::function<bool(std::string_view)>& stale, double now) {
    std::vector<bool> going(owners_.size(), false);
    bool any = false;
    for (std::size_t i = 1; i < owners_.size(); ++i) {
        going[i] = stale(owners_[i]);
        any = any || going[i];
    }
    if (!any) {
        return;
    }
    // Its effects stop where they are: one left running would go on moving what is handed back.
    std::erase_if(running_, [&going](const Running& running) { return going[running.owner]; });
    handBack([&going](std::uint16_t owner, std::size_t) { return going[owner]; }, now);
}

void DmxEngine::releaseOn(const std::function<bool(std::string_view, std::size_t)>& stale,
                          double now) {
    const auto goes = [this, &stale](std::uint16_t owner, std::size_t fixture) {
        return owner != 0 && owner < owners_.size() && stale(owners_[owner], fixture);
    };
    // Its effects stop where they are on those fixtures, and go on on the rest: an effect keeps
    // its tracks and moves on the fixtures still its owner's, and stops once none is left. A TEST
    // hold is nobody's (`stage`) and stays.
    for (std::size_t r = running_.size(); r-- > 0;) {
        Running& running = running_[r];
        if (running.owner == 0) {
            continue;
        }
        const std::size_t had = running.tracks.size() + running.moves.size();
        std::erase_if(running.tracks,
                      [&](const Track& track) { return goes(running.owner, track.fixture); });
        std::erase_if(running.moves,
                      [&](const Move& move) { return goes(running.owner, move.fixture); });
        if (had != 0 && running.tracks.empty() && running.moves.empty()) {
            running_.erase(running_.begin() + static_cast<std::ptrdiff_t>(r));
        }
    }
    handBack(goes, now);
}

void DmxEngine::releaseLights(std::string_view owner, const FixtureSet& fixtures, double now) {
    const std::uint16_t who = ownerIndex(owner);
    if (who == 0 || fixtures.none()) {
        return;
    }
    handBack(
        [who, &fixtures](std::uint16_t holder, std::size_t fixture) {
            return holder == who && fixture < fixtures.size() && fixtures.test(fixture);
        },
        now, true);
}

void DmxEngine::stage(const Payload& payload, double now, double duration, std::uint16_t owner) {
    staging_.tracks.clear();
    staging_.moves.clear();
    staging_.payload = payload;
    staging_.start = now;
    staging_.duration = duration;
    staging_.owner = owner;
    staging_.passing = endsWhereItStarted(payload);
}

void DmxEngine::handBack(const std::function<bool(std::uint16_t, std::size_t)>& goes, double now,
                         bool lightsOnly) {
    Payload back;
    back.kind = EffectKind::Level;
    back.curve = Curve::EaseInOut;
    stage(back, now, kReleaseSeconds, 0);
    staging_.passing = true;
    // What fades back: a level, a colour, a position. The rest — a laser zone's arm and clip, a
    // gobo, a shutter — is a switch, and a clip number faded would play every clip between.
    const auto fades = [](Role role) {
        return role == Role::Dimmer || role == Role::Pan || role == Role::Tilt ||
               role == Role::Cyan || role == Role::Magenta || role == Role::Yellow ||
               role == Role::ColorBlend || isEmitter(role);
    };
    for (std::size_t i = 0; i < patch_.size(); ++i) {
        const Fixture& fixture = patch_[i];
        const std::size_t found = bufferOf(fixture.universe);
        if (!fixture.enabled || found == static_cast<std::size_t>(-1)) {
            continue;
        }
        const auto b = static_cast<std::uint32_t>(found);
        Buffer& buffer = buffers_[b];
        std::array<std::uint16_t, kRoles.size()> seen{}; // how many of each role so far
        for (std::size_t position = 0; position < fixture.channels.size(); ++position) {
            const Role role = fixture.channels[position];
            const std::uint16_t nth = seen[static_cast<std::size_t>(role)]++;
            const std::size_t dmx = std::size_t{fixture.address} + position;
            if (dmx < 1 || dmx > kChannelsPerUniverse || (lightsOnly && !lights(role))) {
                continue;
            }
            const auto at = static_cast<std::uint16_t>(dmx - 1);
            if (goes(buffer.shutBy[at], i)) {
                // A laser PANIC found this rule had shut, and the rule has let go of it: nothing
                // keeps it shut now but PANIC, so letting go of that parks it.
                buffer.shutBy[at] = 0;
                buffer.shut.set(at);
            }
            if (!goes(buffer.owner[at], i)) {
                continue;
            }
            buffer.owner[at] = 0;
            if (isFine(role)) {
                continue; // goes back with its coarse byte
            }
            Track track;
            track.buffer = b;
            track.channel = at;
            track.fixture = static_cast<std::uint16_t>(i);
            track.source = role;
            track.nth = nth;
            double parked = unitOfByte(restingAt(patch_, fixture, position));
            const Role partner = role == Role::Pan    ? Role::PanFine
                                 : role == Role::Tilt ? Role::TiltFine
                                                      : Role::Unused;
            if (partner != Role::Unused) {
                if (const std::uint16_t fine = channelOf(fixture, partner, nth); fine != 0) {
                    track.fine = static_cast<std::uint16_t>(fine - 1);
                    buffer.owner[track.fine] = 0;
                    const std::size_t finePosition =
                        std::size_t{fine} - std::size_t{fixture.address};
                    parked =
                        (parkedAt(fixture, position) * 256.0 + parkedAt(fixture, finePosition)) /
                        65535.0;
                }
            }
            track.to = parked;
            track.from = fades(role) ? readChannel(b, track.channel, track.fine) : parked;
            staging_.tracks.push_back(track);
        }
        // A fixture whose brightness is its colour: its colour and intensity, as parked — the
        // colour its emitters are parked at, at full intensity, which is how it starts.
        if (i < virtuals_.size() && virtuals_[i].active) {
            Virtual& state = virtuals_[i];
            // Which parts go back. The white a dimmer gave it goes with the intensity, whoever has
            // flashed it since (IDENTIFY puts back what it found); any other colour goes with
            // whoever chose it.
            const bool intensityGoing = goes(state.owner[kIntensity], i);
            std::array<bool, kEmitters.size() + 1> parts{};
            parts[kIntensity] = intensityGoing;
            for (std::size_t component = 1; component < parts.size(); ++component) {
                parts[component] = state.white ? intensityGoing : goes(state.owner[component], i);
            }
            // **The two as one level, when both go.** Faded apart — the colour down from the
            // white, the intensity up from a flash's dark — the par glowed a quarter white half
            // way and went out again. With the intensity folded into the colour first, what it
            // shows fades straight to parked. Only when every colour it is showing goes: a colour
            // that stays is shown at the intensity it is parked at, coming back up to it.
            bool folds = intensityGoing && state.intensity < 1.0;
            for (std::size_t e = 0; e < kEmitters.size() && folds; ++e) {
                if (state.color[e] > 0.0 && !parts[e + 1]) {
                    folds = false;
                }
            }
            if (folds) {
                for (double& component : state.color) {
                    component *= state.intensity; // what it shows, unchanged
                }
                state.intensity = 1.0;
                state.dirty = true;
            }
            if (intensityGoing) {
                state.white = false; // given back with it: what is left is parked or chosen
            }
            for (std::size_t component = 0; component < state.owner.size(); ++component) {
                if (!parts[component]) {
                    continue;
                }
                state.owner[component] = 0;
                Track track;
                track.isVirtual = true;
                track.fixture = static_cast<std::uint16_t>(i);
                track.component = static_cast<std::uint8_t>(component);
                if (component == kIntensity) {
                    track.source = Role::Dimmer;
                    track.from = state.intensity;
                    track.to = 1.0;
                } else {
                    const Role emitter = kEmitters[component - 1];
                    track.source = emitter;
                    track.from = state.color[component - 1];
                    const std::uint16_t channel = channelOf(fixture, emitter);
                    track.to = channel == 0
                                   ? 0.0
                                   : unitOfByte(restingAt(patch_, fixture,
                                                          std::size_t{channel} -
                                                              std::size_t{fixture.address}));
                }
                staging_.tracks.push_back(track);
            }
        }
    }
    if (staging_.tracks.empty()) {
        return;
    }
    preempt(staging_);
    running_.push_back(staging_);
    evaluate(running_.back(), now);
    composeVirtuals(now);
}

void DmxEngine::launch(const Payload& payload, double now, const FixtureSet& fixtures,
                       bool everyFixture, std::uint16_t owner) {
    stage(payload, now,
          payload.durationSeconds > 0.0f && takesDuration(payload.kind)
              ? static_cast<double>(payload.durationSeconds)
              : 0.0,
          owner);

    const std::size_t count =
        everyFixture ? patch_.size() : std::min(patch_.size(), kMaxRoutableFixtures);
    for (std::size_t i = 0; i < count; ++i) {
        if (!everyFixture && !fixtures.test(i)) {
            continue;
        }
        if (!patch_[i].enabled) {
            continue;
        }
        buildFor(i, payload, staging_);
    }

    ++started_;
    if (staging_.tracks.empty() && staging_.moves.empty()) {
        ++missed_;
        return;
    }
    // A move whose heads start one after another runs until the last has arrived.
    if (payload.kind == EffectKind::Position || payload.kind == EffectKind::Home) {
        double latest = 0.0;
        for (const Move& move : staging_.moves) {
            latest = std::max(latest, move.lag);
        }
        staging_.duration *= 1.0 + latest;
    }

    preempt(staging_);
    claim(staging_);
    running_.push_back(staging_);
    // Evaluated once here, so the levels are this moment's at once: a snap is in the next frame
    // made and a flash is at full in it, rather than waiting for the next round to evaluate it.
    // A round is a millisecond; a frame missed for want of it is 23 ms.
    evaluate(running_.back(), now);
    composeVirtuals(now);
}

double DmxEngine::progressAt(const Running& running, double now) noexcept {
    // Over is all of it, by the same sum that ends the effect: `(start + duration) - start` can
    // come a hair short of `duration`, and a square path a hair short of its end is at another
    // corner.
    if (running.duration <= 0.0 || now >= running.start + running.duration) {
        return 1.0;
    }
    return std::clamp((now - running.start) / running.duration, 0.0, 1.0);
}

DmxEngine::Aim DmxEngine::aimAt(const Running& running, const Move& move, double now) noexcept {
    const Payload& payload = running.payload;
    if (payload.kind != EffectKind::Path) {
        // Each head's move takes the payload's duration, starting its `lag` of that duration
        // after the first (`Payload::spread`); `Running::duration` covers the last of them.
        const double each =
            payload.durationSeconds > 0.0f ? static_cast<double>(payload.durationSeconds) : 0.0;
        const double mine =
            each > 0.0 && now < running.start + running.duration
                ? std::clamp((now - running.start - move.lag * each) / each, 0.0, 1.0)
                : 1.0;
        const double shaped = curveAt(payload.curve, mine);
        return {move.fromPan + (move.toPan - move.fromPan) * shaped,
                move.fromTilt + (move.toTilt - move.fromTilt) * shaped};
    }
    const double progress = progressAt(running, now);
    const double turns =
        progress * static_cast<double>(payload.cycles > 0.0f ? payload.cycles : 1.0f);
    const double size = std::clamp(static_cast<double>(payload.size), 0.0, 1.0);
    // Each head that much of a turn behind the first (`Payload::spread`).
    const double here = turns - move.lag;
    const double angle = 2.0 * std::numbers::pi * here;
    // The radius is half the window times `size`, so a full-size circle just touches
    // the operator's own limits and never crosses them.
    const double panRadius = (move.panHigh - move.panLow) * 0.5 * size;
    const double tiltRadius = (move.tiltHigh - move.tiltLow) * 0.5 * size;
    double panOffset = 0.0;
    double tiltOffset = 0.0;
    switch (payload.shape) {
    case PathShape::Circle:
        panOffset = std::cos(angle) * panRadius;
        tiltOffset = std::sin(angle) * tiltRadius;
        break;
    case PathShape::Figure8:
        // Tilt at twice pan's rate: a lissajous 8 lying on its side, which is the one
        // that reads as a head looking around rather than nodding.
        panOffset = std::sin(angle) * panRadius;
        tiltOffset = std::sin(2.0 * angle) * tiltRadius * 0.5;
        break;
    case PathShape::Sweep:
        panOffset = std::sin(angle) * panRadius;
        break;
    case PathShape::Square: {
        const double side = (here - std::floor(here)) * 4.0;
        const int corner = static_cast<int>(side) & 3;
        panOffset = (corner == 0 || corner == 3) ? panRadius : -panRadius;
        tiltOffset = (corner < 2) ? tiltRadius : -tiltRadius;
        break;
    }
    }
    return {std::clamp(move.toPan + panOffset, move.panLow, move.panHigh),
            std::clamp(move.toTilt + tiltOffset, move.tiltLow, move.tiltHigh)};
}

void DmxEngine::evaluate(const Running& running, double now) {
    const Payload& payload = running.payload;
    const double progress = progressAt(running, now);

    switch (payload.kind) {
    case EffectKind::Pulse: {
        const double phase = cyclePhase(progress, static_cast<double>(payload.cycles));
        // A cosine rather than a sine so the effect starts at its low end: a pulse that began
        // half way up would flash on every fire.
        const double wave = 0.5 - 0.5 * std::cos(2.0 * std::numbers::pi * phase);
        for (const Track& track : running.tracks) {
            writeTrack(track,
                         track.from + (track.to - track.from) * wave);
        }
        return;
    }
    case EffectKind::Strobe: {
        const double phase = cyclePhase(progress, static_cast<double>(payload.cycles));
        const double duty = std::clamp(static_cast<double>(payload.duty), 0.0, 1.0);
        // The last frame lands on the low end rather than mid-flash, so a strobe that has
        // finished leaves the fixture off rather than wherever the square wave happened to be.
        const bool on = progress < 1.0 && phase < duty;
        for (const Track& track : running.tracks) {
            writeTrack(track, on ? track.to : track.from);
        }
        return;
    }
    case EffectKind::HueSweep: {
        const Color swept = sweptAt(payload, progress);
        for (const Track& track : running.tracks) {
            writeTrack(track, sweptUnit(track.role, swept));
        }
        return;
    }
    case EffectKind::Path:
    case EffectKind::Position:
    case EffectKind::Home:
        for (const Move& move : running.moves) {
            const Aim aim = aimAt(running, move, now);
            if (move.pan != kNoChannel) {
                writeChannel(move.buffer, move.pan, move.panFine, aim.pan);
            }
            if (move.tilt != kNoChannel) {
                writeChannel(move.buffer, move.tilt, move.tiltFine, aim.tilt);
            }
        }
        return;
    case EffectKind::Clip:
        // A switch: the clip, the arm and the intensity land together, now.
        for (const Track& track : running.tracks) {
            writeTrack(track, track.to);
        }
        return;
    case EffectKind::Level:
    case EffectKind::Color:
    case EffectKind::Flash:
    case EffectKind::Blackout:
        break;
    }

    const double shaped = curveAt(payload.curve, progress);
    for (const Track& track : running.tracks) {
        if (track.step) {
            writeTrack(track, progress >= 1.0 ? track.to : track.from);
            continue;
        }
        writeTrack(track,
                     track.from + (track.to - track.from) * shaped);
    }
}

void DmxEngine::holdChannel(PortAddress universe, std::uint16_t channel, std::uint8_t level,
                            double seconds, double now) {
    const std::size_t index = bufferOf(universe);
    if (index == static_cast<std::size_t>(-1) || channel < 1 || channel > kChannelsPerUniverse) {
        return;
    }

    // **A strobe of one cycle at full duty**, which is a hold that lets go: `evaluate` writes
    // `to` for every round the effect is running and `from` on the round it ends — see
    // `EffectKind::Strobe`, where landing on the low end at the finish is deliberate so a
    // strobe leaves the fixture off rather than mid-flash. That is exactly *hold, then put it
    // back*, so this needs no machinery of its own and cannot drift from the rest.
    const auto buffer = static_cast<std::uint32_t>(index);
    const auto at = static_cast<std::uint16_t>(channel - 1);
    double length = seconds > 0.0 ? seconds : 0.0;
    // **A laser zone's arm and clip: three seconds at most, and never longer than a TEST already
    // holding it has left** — pressed again and again, TEST kept a zone armed for as long as the
    // presses came.
    const Meaning& meaning = buffers_[index].meaning[at];
    const bool zone = meaning.covered && zoneSwitch(meaning.role);
    if (zone) {
        length = std::min(length, kZoneTestSeconds);
        for (const Running& running : running_) {
            for (const Track& held : running.tracks) {
                if (held.fixture == kNoFixture && !held.isVirtual && held.buffer == buffer &&
                    held.channel == at) {
                    length = std::min(length,
                                      std::max(0.0, running.start + running.duration - now));
                }
            }
        }
    }

    // **Nobody's**, whoever launched last: held under a rule's name, it was dropped with that
    // rule's effects when the rule was muted, and the channel — a zone's arm — stayed up for good.
    Payload held;
    held.kind = EffectKind::Strobe;
    held.cycles = 1.0f;
    held.duty = 1.0f;
    stage(held, now, length, 0);
    staging_.passing = true;

    Track track;
    track.buffer = buffer;
    track.channel = at;
    // Put back where the channel comes to rest without this: what a TEST already on it is keeping,
    // and the end of a fade this cuts short, rather than half way down it.
    track.from = restOf(track.buffer, track.channel, kNoChannel);
    track.to = unitOfByte(level);
    staging_.tracks.push_back(track);

    ++started_;
    preempt(staging_);
    running_.push_back(staging_);
    evaluate(running_.back(), now);
}

void DmxEngine::tick(double now) {
    for (const Running& running : running_) {
        evaluate(running, now);
    }
    // **A channel held on its own that lets go on a fixture with no dimmer** puts back what the
    // channel had when it was taken — a channel TEST (`holdChannel`) — and a colour a rule set on
    // that fixture meanwhile was overwritten with it: the lamp left the wrong colour until the
    // next rule. Such a fixture is written again from its colour and intensity, below.
    for (const Running& running : running_) {
        if (running.duration <= 0.0 || now >= running.start + running.duration) {
            for (const Track& track : running.tracks) {
                if (!track.isVirtual) {
                    rewriteVirtualOn(track.buffer, track.channel);
                }
            }
        }
    }
    // Every virtual fixture an effect moved this round, written once from its color and its
    // intensity — after every effect, so a color change and a flash in the same round compose
    // rather than the later one's write replacing the earlier one's. A channel a TEST still holds
    // is left to the TEST.
    composeVirtuals(now);
    // Finished effects leave their last value in the buffer and are dropped. Holding rather
    // than releasing is what makes a fade to 40% *stay* at 40% — a lighting level is a state,
    // and an effect that undid itself when it ended would be a fade that flickered back.
    std::erase_if(running_, [now](const Running& running) {
        return running.duration <= 0.0 || now >= running.start + running.duration;
    });
    // Every released universe: a fresh zero frame this round, and let go once its time is up.
    // See `setPatch`.
    if (!released_.empty()) {
        for (Released& one : released_) {
            if (one.until < 0.0) {
                one.until = now + kReleasedSeconds;
            }
            ++one.revision;
        }
        const std::size_t before = released_.size();
        std::erase_if(released_, [now](const Released& one) { return now >= one.until; });
        if (released_.size() != before) {
            releasedUniverses_.clear();
            for (const Released& one : released_) {
                releasedUniverses_.push_back(one.universe);
            }
        }
    }
}

} // namespace takt4::dmx
