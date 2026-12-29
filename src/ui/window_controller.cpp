#include "ui/window_controller.hpp"

#include "core/assets/embedded.hpp"
#include "core/audio/asio_scan.hpp"
#include "core/audio/channel_picker.hpp"
#include "core/audio/hop_meter.hpp"
#include "core/audio/input_stream.hpp"
#include "core/audio/portaudio_session.hpp"
#include "core/audio/rates.hpp"
#include "core/build_info.hpp"
#include "core/dmx/artnet_packet.hpp"
#include "core/engine/beat_engine.hpp"
#include "core/engine/control.hpp"
#include "core/io/atomic_file.hpp"
#include "core/io/utf8.hpp"
#include "core/output/midi_ports.hpp"
#include "core/sandbox.hpp"
#include "core/settings/presets.hpp"
#include "ui/file_dialog.hpp"
#include "ui/model_rows.hpp"
#include "ui/native_window.hpp"
#include "ui/rule_text.hpp"
#include "ui/status_line.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <utility>

#if defined(_WIN32)
#include <windows.h>
#include <shellapi.h> // ShellExecuteW, which WIN32_LEAN_AND_MEAN leaves out of windows.h
#else
#include <spawn.h>
#include <sys/types.h>
#include <sys/wait.h>

#include <thread>
#include <vector>

extern char** environ; // the process's environment, which <unistd.h> leaves undeclared
#endif

namespace takt4::ui {
namespace {

using Options = tracking::TempoTracker::Options;

/// Every string this window shows, made safe to show. See `io::validUtf8`: device and port
/// names come from drivers through ANSI APIs and exceptions carry whatever their library
/// wrote, and one byte Slint cannot decode is an abort rather than a garbled character.
slint::SharedString shared(const std::string& text) {
    return slint::SharedString(io::validUtf8(text));
}

/// The card the settings pick for the CDJs, or nothing for the one they are heard on. A hardware
/// address the file does not have, or not as one, leaves the card found by its address alone.
std::optional<timing::prolink::CardPick> cardPickOf(const settings::MachineSettings& machine) {
    const std::optional<std::uint32_t> ip = timing::prolink::parseAddress(machine.proLinkInterface);
    if (!ip) {
        return std::nullopt;
    }
    timing::prolink::CardPick pick;
    pick.ip = *ip;
    pick.mac =
        timing::prolink::parseMac(machine.proLinkInterfaceMac).value_or(timing::prolink::Mac{});
    pick.name = timing::prolink::cardName(machine.proLinkInterfaceName);
    return pick;
}

/// Whether the engine has taken the settings the window sent it.
///
/// Only the five fields the window can change. Comparing the rest would leave a control
/// frozen over a difference this window did not cause and cannot fix — and exact equality
/// is the right test for all five, because what comes back is the value that was posted,
/// stored and read back, never a number arrived at by arithmetic.
bool sameSettings(const Options& a, const Options& b) noexcept {
    return a.octaveFold == b.octaveFold && a.minBpm == b.minBpm && a.maxBpm == b.maxBpm &&
           a.latencyOffsetSeconds == b.latencyOffsetSeconds &&
           a.keepOctaveShift == b.keepOctaveShift;
}

/// The preset's OSC prefix if `OscPublisher` will take it, and the default if not.
///
/// `settings::fromJson` already refuses a bad one, so this only matters for settings built
/// some other way — but the publisher throws from inside the runner's constructor, which runs
/// inside this class's, and a throw there is an application that does not open.
std::string usablePrefix(const settings::Settings& settings) {
    return output::isValidOscPrefix(settings.preset.oscPrefix) ? settings.preset.oscPrefix
                                                               : settings::Preset{}.oscPrefix;
}

/// What the last run was sending, as the transports want it **at construction** — which is
/// everything that cannot fail.
///
/// **Not the outputs** — Link and the MIDI clocks among them since 2026-09-25. An output can
/// name something that is not here today: a USB MIDI interface left at home, a media server whose
/// hostname does not resolve yet because the network is still coming up. `Transports` throws for
/// those, from inside `OutputRunner`'s constructor, from inside this class's member initialisers —
/// and nothing above that caught it, so takt4 died within seconds of every launch with no window
/// and no message (reproduced with the Release build). The only way out was to hand-edit
/// `settings.json`. So both are applied once the window exists, through the same `post` an
/// operator's edit takes, and a failure lands on the status line like any other.
output::Transports::Config transportConfig(const settings::Settings& settings,
                                           const Options& tempo) {
    output::Transports::Config config;
    config.oscPrefix = usablePrefix(settings);
    config.patch = settings.preset.fixtures;
    config.latencySeconds = tempo.latencyOffsetSeconds;
    return config;
}

/// A port number a person typed. -1 for anything that is not one, which `setOscControlPort`
/// reports rather than acting on: a field that silently ignored "70o1" would leave an
/// operator pointing a control surface at a port nobody is listening on.
int readPort(const std::string& text) {
    std::string_view view(text);
    while (!view.empty() && (view.front() == ' ' || view.front() == '\t')) {
        view.remove_prefix(1);
    }
    while (!view.empty() && (view.back() == ' ' || view.back() == '\t')) {
        view.remove_suffix(1);
    }
    if (view.empty()) {
        return -1;
    }
    int value = 0;
    const char* const begin = view.data();
    const char* const end = begin + view.size();
    const std::from_chars_result result = std::from_chars(begin, end, value);
    if (result.ec != std::errc{} || result.ptr != end) {
        return -1;
    }
    return value;
}

/// `TAKT4_TICK_PROBE`, or empty. See `WindowController::writeTickProbe`.
std::string environmentPath(const char* name) {
#if defined(_MSC_VER)
    // Not std::getenv: MSVC deprecates it, and the buffer it returns is not ours.
    std::size_t size = 0;
    if (getenv_s(&size, nullptr, 0, name) != 0 || size == 0) {
        return {};
    }
    std::string value(size, '\0');
    if (getenv_s(&size, value.data(), size, name) != 0) {
        return {};
    }
    value.resize(size == 0 ? 0 : size - 1); // getenv_s counts the terminator
    return value;
#else
    const char* const value = std::getenv(name);
    return value == nullptr ? std::string{} : std::string(value);
#endif
}

std::string_view trim(std::string_view text) noexcept {
    while (!text.empty() && (std::isspace(static_cast<unsigned char>(text.front())) != 0)) {
        text.remove_prefix(1);
    }
    while (!text.empty() && (std::isspace(static_cast<unsigned char>(text.back())) != 0)) {
        text.remove_suffix(1);
    }
    return text;
}

/// One target's worth of text at a time, from a field that may hold several.
///
/// A row's address box holds one address — that is the point of there being rows — but a
/// line pasted from the field this list replaced holds the whole rig, and `setOscTargets`
/// still takes one. Both end up here, and both end up as rows.
/// Whether `part` ends in an Art-Net universe list so far — " u0" or " u0,1" as its last word —
/// so that a comma after it is the list's, not a new target. See `splitTargets`.
bool endsInUniverseList(std::string_view part) noexcept {
    const std::size_t space = part.find_last_of(" \t");
    if (space == std::string_view::npos || part.find("artnet") == std::string_view::npos) {
        return false;
    }
    const std::string_view last = part.substr(space + 1);
    if (last.size() < 2 || last[0] != 'u') {
        return false;
    }
    return last.substr(1).find_first_not_of("0123456789,") == std::string_view::npos;
}

/// Whether `part` begins with a plain number as its whole first word: the next universe of a
/// list that a comma split, with perhaps the target's delay and id after it.
bool startsWithUniverse(std::string_view part) noexcept {
    const std::size_t end = part.find_first_of(" \t");
    const std::string_view first = part.substr(0, end);
    return !first.empty() && first.find_first_not_of("0123456789") == std::string_view::npos;
}

/// The next comma or line break at or after `at` that is not inside a quoted name — the way a
/// name is written when it has one of those in it (`output::formatOutputTarget`). `npos` when
/// there is none.
std::size_t nextSeparator(std::string_view text, std::size_t at) {
    bool quoted = false;
    for (std::size_t i = at; i < text.size(); ++i) {
        const char c = text[i];
        if (quoted && c == '\\') {
            ++i; // the character after it is the name's, whatever it is
        } else if (c == '"') {
            quoted = !quoted;
        } else if (!quoted && (c == ',' || c == '\n')) {
            return i;
        }
    }
    return std::string_view::npos;
}

std::vector<std::string_view> splitTargets(std::string_view text) {
    std::vector<std::string_view> parts;
    std::size_t at = 0;
    while (at <= text.size()) {
        const std::size_t next = nextSeparator(text, at);
        const std::string_view part = trim(
            text.substr(at, next == std::string_view::npos ? std::string_view::npos : next - at));
        if (!part.empty()) {
            // **A comma inside an Art-Net universe list is the list's.** `artnet h:6454 u0,1,4`
            // is one target, and splitting it at every comma left "1" and "4" as targets that
            // would not parse — so the whole row was refused and a node fed more than one
            // universe was never sent anything (found while fixing universe parsing). Joined
            // back onto the target it belongs to, as the text it was: the views are into `text`.
            if (!parts.empty() && text[at - 1] == ',' && endsInUniverseList(parts.back()) &&
                startsWithUniverse(part)) {
                const std::size_t begin =
                    static_cast<std::size_t>(parts.back().data() - text.data());
                const std::size_t end = static_cast<std::size_t>(part.data() - text.data()) +
                                        part.size();
                parts.back() = text.substr(begin, end - begin);
            } else {
                parts.push_back(part);
            }
        }
        if (next == std::string_view::npos) {
            break;
        }
        at = next + 1;
    }
    return parts;
}

/// What a row's port box holds when the operator has not said otherwise.
///
/// Not `OutputTarget::port`'s own 7000, which is Resolume's: this is the number the *box* is
/// pre-filled with when [+ ADD OUTPUT] makes a row.
/// A prefilled port is worth having at all because it is the half of an OSC
/// destination that has a conventional answer, where the host does not.
constexpr std::uint16_t kNewTargetPort = 9000;

/// How long SAVE waits for the file system before the window goes on without it.
constexpr std::chrono::milliseconds kSaveByHand{1500};

/// How long between looks for an input that is not there, while stopped (`lookForMissingInput`).
constexpr double kLookSeconds = 30.0;

/// How long what the window met on the way up stays on the status line, joined by what it finds
/// out on its own, before anything may replace it. Long enough to be read.
constexpr double kStartupHoldSeconds = 15.0;

/// START and STOP as the button presses them (see `WindowController::requestToggleRun`). Long
/// enough for the window to draw "OPENING…" before the driver takes the thread — a frame is
/// 16 ms — and a press after it is carried out that is refused, because a click made while the
/// window could not draw arrives only then.
constexpr std::chrono::milliseconds kRunDrawFirst{40};
constexpr double kRunGraceSeconds = 0.3;

/// Where a row's MIDI dropdown sits for this device — an index into `ports`, the names behind the
/// window's `output-devices` after its entry 0, its own "not chosen yet" label.
///
/// `ports` is `WindowController::deviceNames_`: the MIDI outputs this machine has, and after them
/// every device a row names that it has not — a preset from another rig, an interface left at
/// home — marked in the list as not plugged in. So the row shows the device it is trying to open
/// rather than "select a MIDI device", which read as a row with no device at all. Zero only for a
/// name in neither, which is a row still being filled in.
int deviceIndexOf(const std::vector<std::string>& ports, const std::string& device) {
    for (std::size_t i = 0; i < ports.size(); ++i) {
        if (ports[i] == device) {
            return static_cast<int>(i) + 1;
        }
    }
    return 0;
}

/// `text` without `prefix` at its start, when it has one.
std::string withoutPrefix(std::string text, std::string_view prefix) {
    return text.rfind(prefix, 0) == 0 ? text.substr(prefix.size()) : text;
}

/// Why the MIDI control input would not open `port`, in the words its line shows — from inside
/// the `catch` that caught what opening it threw. Not on the machine and held by another program
/// are told apart, as they are for an output row: they have different fixes.
std::string midiControlProblem(const std::string& port) {
    try {
        throw;
    } catch (const output::MidiPortMissing&) {
        return "\"" + port + "\" is not on this machine \xE2\x80\x94 plug it in";
    } catch (const output::MidiPortBusy& e) {
        return e.reason();
    } catch (const std::exception& e) {
        return withoutPrefix(e.what(), "MIDI control: ");
    }
}

/// Why the OSC control socket would not bind, in the words its line shows: the port's reason
/// alone, without the "OSC control: cannot listen" the line already says by being red.
std::string oscControlProblem(const std::exception& e) {
    return withoutPrefix(withoutPrefix(e.what(), "OSC control: "), "cannot listen: ");
}

/// A target as the boxes of its row hold it.
///
/// The name box is left **empty** when the target is named after its own address, which is
/// what an unnamed one is called (`parseOutputTarget`). Filling it in with the address would
/// be true and useless: it is the box the operator types a name into, and it would come back
/// holding a copy of the box beside it every time they did not.
OutputRow rowOf(const output::OutputTarget& target, const std::vector<std::string>& midiPorts) {
    OutputRow row{};
    row.id = shared(target.id);
    const std::string address = output::formatOutputAddress(target);
    // Through `shared`: a MIDI target is named after its device unless somebody named it, and
    // the device's name is RtMidi's, in whatever encoding the driver gave it.
    row.name = shared(target.name == address ? std::string{} : target.name);
    row.address = shared(address);
    const bool device = target.kind == output::OutputTarget::Kind::Midi ||
                        target.kind == output::OutputTarget::Kind::MidiClock;
    row.kind_index = static_cast<int>(target.kind);
    row.host = shared(target.host);
    row.port = shared(std::to_string(target.port));
    row.device_index = device ? deviceIndexOf(midiPorts, target.device) : 0;
    row.enabled = target.enabled;
    row.sends_namespace = target.sendsNamespace;
    row.delay_ms = static_cast<float>(target.delaySeconds * 1000.0);
    return row;
}

/// The one string that says a row's whole destination, from the fields that are now edited
/// separately — `output::parseOutputTarget`'s own input, which is what `applyTargets` reads
/// and what a settings file holds.
///
/// Empty for a row that is not a destination yet: no host typed, or MIDI with no device
/// picked. Empty is how `applyTargets` already spells "this row is being filled in", so an
/// unfinished row costs no error message and sends nothing.
std::string addressOf(const OutputRow& row, const std::vector<std::string>& midiPorts) {
    if (row.kind_index == static_cast<int>(output::OutputTarget::Kind::Link)) {
        return "link"; // there is nothing to ask: Link finds its peers itself
    }
    if (row.kind_index == static_cast<int>(output::OutputTarget::Kind::Midi) ||
        row.kind_index == static_cast<int>(output::OutputTarget::Kind::MidiClock)) {
        const auto device = static_cast<std::size_t>(row.device_index);
        if (row.device_index <= 0 || device > midiPorts.size()) {
            return {};
        }
        const bool clock =
            row.kind_index == static_cast<int>(output::OutputTarget::Kind::MidiClock);
        return (clock ? "midiclock " : "midi ") + midiPorts[device - 1];
    }
    const std::string host(row.host);
    if (host.empty()) {
        return {};
    }
    const bool artnet = row.kind_index == static_cast<int>(output::OutputTarget::Kind::ArtNet);
    const std::string port(row.port);
    const std::string where =
        host + ":" +
        (port.empty() ? std::to_string(artnet ? dmx::kArtNetPort : kNewTargetPort) : port);
    // Every node is fed every universe the patch uses since 2026-09-25: a node sends on the
    // universes it is set up for and ignores the rest, so there is no list to ask for.
    return artnet ? "artnet " + where : where;
}

/// What keeps a row from being an output, in a few words: "70o0" is not a port, no MIDI device
/// picked.
std::string rowTrouble(const OutputRow& row) {
    if (row.kind_index == static_cast<int>(output::OutputTarget::Kind::Midi) ||
        row.kind_index == static_cast<int>(output::OutputTarget::Kind::MidiClock)) {
        return "no MIDI device is picked";
    }
    const std::string host(trim(std::string_view(row.host)));
    const std::string port(trim(std::string_view(row.port)));
    if (host.empty()) {
        return "no address is typed";
    }
    int number = 0;
    const auto [end, error] = std::from_chars(port.data(), port.data() + port.size(), number);
    if (!port.empty() && (error != std::errc{} || end != port.data() + port.size() || number < 1 ||
                          number > 65535)) {
        return "\"" + port + "\" is not a port (1 to 65535)";
    }
    return "\"" + std::string(row.address) + "\" is not an address";
}

/// Where an output sends, as an operator would say it: "10.0.0.5:7000", or the MIDI device's name.
std::string whereTo(const output::OutputTarget& target) {
    switch (target.kind) {
    case output::OutputTarget::Kind::Midi:
    case output::OutputTarget::Kind::MidiClock:
        return target.device;
    case output::OutputTarget::Kind::Link:
        return "Link";
    default:
        return target.host + ":" + std::to_string(target.port);
    }
}

/// A whole destination back into the fields that edit it, as far as the text allows.
///
/// The parts are the truth now and `addressOf` composes from them — but two ways in still
/// carry the destination whole: a line pasted into a row, and a settings file. Both come
/// through here so the boxes show what arrived rather than staying on whatever they held.
void splitAddress(OutputRow& row, const std::vector<std::string>& midiPorts) {
    const std::string address(row.address);
    output::OutputTarget target;
    if (output::parseOutputTarget(address, target)) {
        const bool device = target.kind == output::OutputTarget::Kind::Midi ||
                            target.kind == output::OutputTarget::Kind::MidiClock;
        const bool link = target.kind == output::OutputTarget::Kind::Link;
        row.kind_index = static_cast<int>(target.kind);
        row.host = shared(device || link ? std::string{} : target.host);
        row.port = shared(device || link ? std::string{} : std::to_string(target.port));
        row.device_index = device ? deviceIndexOf(midiPorts, target.device) : 0;
        return;
    }
    // Not a target — a row half-way through being typed, or one whose text was refused. The
    // kind is still readable from the shape of it, and for OSC so is as much of the host and
    // port as has been typed, which is what the boxes should go on showing.
    std::string_view text = trim(address);
    if (text.rfind("midiclock", 0) == 0) {
        row.kind_index = static_cast<int>(output::OutputTarget::Kind::MidiClock);
        return;
    }
    if (text.rfind("midi ", 0) == 0 || text == "midi") {
        row.kind_index = static_cast<int>(output::OutputTarget::Kind::Midi);
        return;
    }
    if (text.rfind("artnet ", 0) == 0 || text == "artnet") {
        row.kind_index = static_cast<int>(output::OutputTarget::Kind::ArtNet);
        text = trim(text.substr(text.size() > 6 ? 7 : 6));
    } else {
        row.kind_index = static_cast<int>(output::OutputTarget::Kind::Osc);
    }
    const std::size_t colon = text.rfind(':');
    if (colon == std::string_view::npos) {
        row.host = shared(std::string(text));
        return;
    }
    row.host = shared(std::string(text.substr(0, colon)));
    row.port = shared(std::string(text.substr(colon + 1)));
}

/// The OSC control input's listening socket, from the machine half — a port on this box, never
/// a preset's.
///
/// `enabled` is carried across but the socket is not opened here: the constructor builds
/// this and `setOscControlEnabled` starts it, after the window exists, so a port that is
/// already taken reports on a status line instead of throwing out of a constructor.
control::OscControl::Config oscControlConfig(const settings::Settings& settings) {
    control::OscControl::Config config;
    config.enabled = settings.machine.oscControlEnabled;
    config.port = settings.machine.oscControlPort;
    config.localOnly = settings.machine.oscControlLocalOnly;
    // One namespace in both directions: the outputs publish `<prefix>/bpm` and the control
    // input listens on `<prefix>/ctl/…`, and an operator who has learned one has learned the
    // other. The prefix is the portable half's — it describes the app, not the box — while
    // whether to listen at all is machine-local. The same checked prefix the transports get, so
    // the two directions cannot disagree about a bad one.
    config.prefix = usablePrefix(settings);
    return config;
}

/// "1 hop" or "12 hops", with what it means after it.
std::string counted(std::uint64_t n, const char* one, const char* many, const std::string& meaning) {
    return std::to_string(n) + " " + (n == 1 ? one : many) + " — " + meaning;
}

/// Those of `rules` that would fire if their moment came. A rule switched off and one that cannot
/// fire are both not going to, and counting them would make the TRIGGERS row lie in the direction
/// that matters — and so is one that fires only on what the audio says, while a source is
/// `following`.
std::vector<const trigger::Rule::Config*>
firingRules(const std::vector<trigger::Rule::Config>& rules, bool following) {
    std::vector<const trigger::Rule::Config*> firing;
    for (const trigger::Rule::Config& config : rules) {
        if (config.enabled && trigger::Rule(config).valid() &&
            !(following && trigger::needsBeatDetection(config))) {
            firing.push_back(&config);
        }
    }
    return firing;
}

/// How many of `rules`, switched on and otherwise able to fire, fire only on what the audio says.
int rulesNeedingAudio(const std::vector<trigger::Rule::Config>& rules) {
    int need = 0;
    for (const trigger::Rule::Config& config : rules) {
        if (config.enabled && trigger::Rule(config).valid() &&
            trigger::needsBeatDetection(config)) {
            ++need;
        }
    }
    return need;
}

/// The counters that are not zero, joined for one line of the window.
std::string joined(const std::vector<std::string>& parts) {
    std::string out;
    for (const std::string& part : parts) {
        out += out.empty() ? part : "  ·  " + part;
    }
    return out;
}

/// What beats per bar offers beat detection, in the picker's order: four alone — the default, and
/// the better for 4/4 — then three or four, for a set with waltzes in it, then three alone.
constexpr std::array<std::array<std::uint8_t, 4>, 3> kMeterChoices{
    {{4, 0, 0, 0}, {3, 4, 0, 0}, {3, 0, 0, 0}}};

/// "4", "3 or 4", "2, 3 or 4": a list of bar lengths as the picker says it.
std::string meterLabel(const std::array<std::uint8_t, 4>& meters) {
    std::vector<std::string> parts;
    for (const std::uint8_t meter : meters) {
        if (meter != 0) {
            parts.push_back(std::to_string(static_cast<int>(meter)));
        }
    }
    std::string out;
    for (std::size_t i = 0; i < parts.size(); ++i) {
        out += (i == 0 ? "" : i + 1 == parts.size() ? " or " : ", ") + parts[i];
    }
    return out;
}

} // namespace

WindowController::WindowController(engine::LiveTracker& tracker)
    : WindowController(tracker, settings::Settings{}) {}

namespace {

settings::Settings withIds(settings::Settings settings) {
    // Link and the MIDI clock as outputs, as a file this build read would have them — settings
    // built some other way (a test, `takt4-shot`) may still hold them the old way.
    settings::migrateTransportOutputs(settings);
    settings::assignIds(settings.preset);
    return settings;
}

} // namespace

WindowController::WindowController(engine::LiveTracker& tracker, const settings::Settings& settings)
    : WindowController(tracker, withIds(settings), IdsAssigned{}) {}

WindowController::WindowController(engine::LiveTracker& tracker, const settings::Settings& settings,
                                   IdsAssigned)
    : tracker_(tracker), window_(MainWindow::create()), trace_(kTraceLength),
      traceModel_(
          std::make_shared<slint::VectorModel<TracePoint>>(std::vector<TracePoint>(kTraceLength))),
      targetModel_(std::make_shared<slint::VectorModel<OutputRow>>()),
      peerModel_(std::make_shared<slint::VectorModel<LinkPeer>>()), source_(tracker.engine()),
      // Whatever the last run was sending, switched back on. With no settings that is
      // nothing, which is what an app nobody has configured should send.
      runner_(source_, transportConfig(settings, tracker.engine().tempoOptions())),
      // Every MIDI input message stamped on Link's clock, which the runner owns.
      inputs_([this] { return runner_.transports().link().now().count(); }),
      // A MIDI clock, if one is picked, listens through the same hub; it opens nothing until
      // START.
      clockFollower_(inputs_),
      // The CDJs' network, listened to only once they are picked; on the runner's Link clock.
      cdjs_(std::make_unique<timing::prolink::Network>(cdjConfig())),
      cdjFollower_(std::make_unique<timing::ProLinkFollower>(*cdjs_)),
      // Both built disabled; `setMidiControlPort` and `setOscControlEnabled` are what open
      // a port, so a machine with a controller plugged in is not listened to — and no
      // socket is bound — until somebody says to. The runner is each one's second
      // destination: `panic` and `rule/<id>/enable` are questions for the rules,
      // which live on the output thread behind that queue.
      control_(source_, inputs_, control::MidiControl::Config{}, &runner_),
      oscControl_(source_, oscControlConfig(settings), &runner_),
      // The rule editor, built with the window and shown on demand. It is given the rules
      // straight from the preset rather than through `setRules`, because the runner has
      // not been told about them yet — the constructor body does that below, once.
      editor_(runner_, settings.preset.rules),
      // And the lighting patch, the same way. The runner was built with it (see
      // `transportConfig`), so this one really is only the editor's copy.
      patch_(runner_, settings.preset.fixtures, settings.preset.library) {
    // The host-time stamp is taken on the audio thread, so the clock has to be installed before a
    // stream is opened. Handing it to the tracker rather than to the engine is what makes
    // that ordering `LiveTracker::start`'s business instead of this class's.
    tickProbe_ = environmentPath("TAKT4_TICK_PROBE");
    meters_ = settings.preset.meters;
    remembered_ = settings.machine;
    tracker_.setHostTimeSource(&runner_.hostTimeClock());
    // Before anything below opens the port or the socket either surface listens on.
    control_.setHearing([this] { return hearing(); });
    oscControl_.setHearing([this] { return hearing(); });
    midiPorts_ = output::listMidiOutputPorts();
    midiInputPorts_ = output::listMidiInputPorts();

    window_->set_trace(traceModel_);
    window_->set_outputs_list(targetModel_);
    window_->set_link_peer_list(peerModel_);
    // Set once and never again: the build does not change while it runs. It reaches the
    // title bar and the corner of the status bar, so "which build is this?" is answerable
    // at a glance and stays answerable — the opening status line used to be the only place
    // it was said, and the first status after it took the answer away.
    window_->set_version(slint::SharedString(versionLabel(buildInfo())));
    window_->set_version_short(
        slint::SharedString(shortVersionLabel(buildInfo().version, buildInfo().commit)));
    // The prefix an OSC row's tick names. Once: a new one takes a restart (`pendingPrefix_`).
    window_->set_osc_prefix(shared(usablePrefix(settings)));

    // The output targets as the last run left them, into the rows that edit them. Seeded once:
    // the drafts are the window's copy from here on, because `publishOutputs` runs thirty
    // times a second while the tracker does and would otherwise replace a row mid-word.
    // From the settings rather than the runner, which has none yet — see `transportConfig`;
    // they reach it below, once there is a status line to report a failure on.
    (void)listDevicesFor(settings.preset.outputs);
    for (const output::OutputTarget& target : settings.preset.outputs) {
        targetDrafts_.push_back(rowOf(target, deviceNames_));
    }
    appliedTargets_ = settings.preset.outputs;
    publishTargetRows();

    // A pick from the pickers is the operator's choice, which is what makes it the one saved
    // rather than the remembered interface a launch without it fell back from.
    // **Not once it runs**, though the list was opened before: a START takt4 makes for itself can
    // come up under it, and the pick was then shown, and saved, over the input being listened to.
    const auto stopFirst = [this] {
        if (!running()) {
            return false;
        }
        // And the boxes back on it: they show a pick before they report it.
        window_->set_device_index(device_);
        selectChannel(channel_);
        window_->set_input_mono(mono_);
        setStatus("Stop first: the input can only be changed while stopped.", true);
        return true;
    };
    window_->on_device_picked([this, stopFirst](int index) {
        if (stopFirst()) {
            return;
        }
        inputChosen();
        pickDevice(index);
    });
    window_->on_channel_picked([this, stopFirst](int index) {
        if (device_ < 0 || stopFirst()) {
            return; // the missing input's own, the only one listed
        }
        inputChosen();
        pickChannel(index);
    });
    window_->on_input_mono_toggled([this, stopFirst](bool mono) {
        if (stopFirst()) {
            return;
        }
        if (device_ >= 0) {
            inputChosen();
        }
        setMono(mono);
    });
    window_->on_input_gain_changed([this](float db) { setInputGainDb(static_cast<double>(db)); });
    window_->on_input_gain_typed(
        [this](const slint::SharedString& text) { setInputGainTyped(std::string(text)); });
    window_->on_toggle_run([this] { requestToggleRun(); });
    window_->on_rescan_clicked([this] { rescanDevices(); });
    window_->on_messages_opened([this] { publishMessages(); });
    window_->on_start_listening_toggled([this](bool on) { setStartListening(on); });
    window_->on_event_log_toggled([this](bool on) { setEventLog(on); });
    window_->on_event_log_opened([this] { openEventLog(); });

    window_->on_halve([this] { halve(); });
    window_->on_redouble([this] { redouble(); });
    window_->on_tap([this] { tap(); });
    window_->on_snap_downbeat([this] { snapDownbeat(); });
    window_->on_manual_fired([this] { runner_.post(output::OutputCommand::manual()); });
    window_->on_pin_changed([this](bool pinned) { setPinned(pinned); });
    window_->on_fold_on_changed([this](bool on) { setFoldEnabled(on); });
    window_->on_fold_min_changed([this](float bpm) { setFoldMin(static_cast<double>(bpm)); });
    window_->on_fold_max_changed([this](float bpm) { setFoldMax(static_cast<double>(bpm)); });
    window_->on_latency_changed([this](float ms) { setLatencyMs(static_cast<double>(ms)); });
    window_->on_latency_typed(
        [this](const slint::SharedString& text) { setLatencyTyped(std::string(text)); });
    window_->on_keep_shift_changed([this](bool keep) { setKeepShift(keep); });

    window_->on_link_peers_toggled([this] { toggleLinkPeers(); });
    window_->on_fold_clicked([this](int section) { toggleFold(section); });
    // A box's own commit counts only if it was typed into the list of outputs it now lands on —
    // see `outputsGeneration_`.
    window_->on_output_name_edited([this](int index, const slint::SharedString& name) {
        typedOutputs_ = outputsGeneration_;
        setTargetName(index, std::string(name), false);
    });
    window_->on_output_name_accepted([this](int index, const slint::SharedString& name) {
        if (typedOutputs_ == outputsGeneration_) {
            setTargetName(index, std::string(name), true);
        }
    });
    window_->on_output_host_edited([this](int index, const slint::SharedString& host) {
        typedOutputs_ = outputsGeneration_;
        setTargetHost(index, std::string(host), false);
    });
    window_->on_output_host_accepted([this](int index, const slint::SharedString& host) {
        if (typedOutputs_ == outputsGeneration_) {
            setTargetHost(index, std::string(host), true);
        }
    });
    window_->on_output_port_edited([this](int index, const slint::SharedString& port) {
        typedOutputs_ = outputsGeneration_;
        setTargetPort(index, std::string(port), false);
    });
    window_->on_output_port_accepted([this](int index, const slint::SharedString& port) {
        if (typedOutputs_ == outputsGeneration_) {
            setTargetPort(index, std::string(port), true);
        }
    });
    window_->on_output_kind_changed([this](int index, int kind) { setTargetKind(index, kind); });
    window_->on_output_device_picked(
        [this](int index, int device) { setTargetDevice(index, device); });
    window_->on_output_added([this] { addTarget(); });
    window_->on_save_now([this] { saveNow(); });
    // The answer comes on the UI thread — at once on Windows and macOS, a moment later on Linux,
    // where the dialog is another program (`FileDialogs`) — so what is exported is the settings
    // as they are when it comes. An empty path is a cancel, which `exportTo` and `importFrom`
    // do nothing with; a dialog that could not be shown says why.
    window_->on_export_settings([this] {
        fileDialogs_.save("Export takt4 settings", "takt4-settings.json",
                          [this](const FileChoice& choice) {
                              if (!choice.problem.empty()) {
                                  setStatus(choice.problem, true);
                                  return;
                              }
                              exportTo(choice.path);
                          });
    });
    window_->on_import_settings([this] {
        // **A show that is saved nowhere else is not replaced by one press.** A second within a few
        // seconds is the one that means it; anything else done meanwhile lets go of the first. With
        // what is still being typed in it, or it was judged without it, and lost.
        applyDrafts();
        if (showUnsaved() && !replacing_.press("import", nowSeconds())) {
            setStatus("This show is not saved as a preset or a file. Press IMPORT again to replace "
                      "it, or EXPORT it first.",
                      true);
            (void)replacing_.press("import", nowSeconds()); // `setStatus` lets go of it
            window_->set_import_armed(true);
            return;
        }
        disarmReplacing();
        fileDialogs_.open("Import takt4 settings", FileKind::Preset,
                          [this](const FileChoice& choice) {
                              if (!choice.problem.empty()) {
                                  setStatus(choice.problem, true);
                                  return;
                              }
                              importFrom(choice.path);
                          });
    });
    // Anything else touched in this window lets go of a press waiting for its second.
    window_->global<Hands>().on_touched([this] {
        disarmReplacing();
        disarmOutput();
    });
    // A double-click on × is one deletion: the row below moves up under the pointer and
    // would take the second click (`DeleteGuard`).
    // **And two presses delete it**, as they do a preset and a fixture: the × is beside the delay's
    // number, which is clicked to type in, and with the row went the id every rule is routed by.
    window_->on_output_removed([this](int index) {
        if (!outputMarks_.press(index) || index < 0 ||
            static_cast<std::size_t>(index) >= targetDrafts_.size()) {
            return;
        }
        const OutputRow& row = targetDrafts_[static_cast<std::size_t>(index)];
        const std::string id(row.id);
        if (outputArmed_.press(id, nowSeconds())) {
            removeTarget(index);
            return;
        }
        const auto routed =
            std::count_if(rules_.begin(), rules_.end(), [&id](const trigger::Rule::Config& rule) {
                return std::find(rule.outputs.begin(), rule.outputs.end(), id) !=
                       rule.outputs.end();
            });
        const std::string name(!std::string(row.name).empty() ? row.name : row.address);
        setStatus("Press \xC3\x97 again to delete " +
                      (name.empty() ? std::string("this output") : "\"" + name + "\"") +
                      (routed == 0
                           ? std::string(".")
                           : ": " + std::to_string(routed) +
                                 (routed == 1 ? " rule is" : " rules are") + " routed to it."),
                  true);
        (void)outputArmed_.press(id, nowSeconds()); // `setStatus` lets go of it
        publishTargetRows();
    });
    window_->on_output_enabled_changed([this](int index, bool on) { setTargetEnabled(index, on); });
    window_->on_output_namespace_changed(
        [this](int index, bool on) { setTargetNamespace(index, on); });
    window_->on_outputs_namespace_all([this](bool on) { setAllNamespace(on); });
    window_->on_output_delay_changed([this](int index, float ms) { setTargetDelay(index, ms); });
    window_->on_output_delay_keyed([this](int) { typedOutputs_ = outputsGeneration_; });
    window_->on_output_delay_typed([this](int index, const slint::SharedString& text) {
        if (typedOutputs_ == outputsGeneration_) {
            setTargetDelayTyped(index, std::string(text));
        }
    });

    window_->on_midi_in_picked([this](int index) { pickMidiControlPort(index); });
    window_->on_timing_picked([this](int index) { pickTiming(index); });
    window_->on_clock_in_picked([this](int index) { pickClockPort(index); });
    window_->on_clock_obey_toggled([this](bool obey) { setClockObey(obey); });
    window_->on_timing_beats_per_bar_edited([this](int beats) { setExternalBeatsPerBar(beats); });
    window_->on_phrase_bars_edited([this](int bars) { setPhraseBars(bars); });
    window_->on_meter_picked([this](int index) { pickMeters(index); });
    window_->on_cdj_follow_picked([this](int index) { pickCdjFollow(index); });
    window_->on_cdj_card_picked([this](int index) { pickCdjCard(index); });
    // The banner's CHANGE: the timing row, which is in "02 inputs", folded or not.
    window_->on_timing_change_clicked([this] {
        if (window_->get_inputs_folded()) {
            toggleFold(0);
        }
    });
    window_->on_learn_action_picked([this](int index) { pickLearnAction(index); });
    window_->on_learn_clicked([this] { toggleLearn(); });
    window_->on_forget_clicked([this] { forgetLearned(); });

    window_->on_osc_control_toggled([this](bool on) { setOscControlEnabled(on); });
    window_->on_osc_control_port_typed(
        [this](const slint::SharedString& text) { oscPortTyped_ = std::string(text); });
    window_->on_osc_control_port_edited([this](const slint::SharedString& text) {
        oscPortTyped_.reset();
        setOscControlPort(readPort(std::string(text)));
    });
    window_->on_osc_control_network_toggled([this](bool on) { setOscControlNetwork(on); });
    window_->on_osc_remote_setup_toggled([this](bool on) { setRemoteSetup(on); });
    window_->on_osc_remote_from_typed(
        [this](const slint::SharedString& text) { remoteFromTyped_ = std::string(text); });
    window_->on_osc_remote_from_edited([this](const slint::SharedString& text) {
        remoteFromTyped_.reset();
        setRemoteFrom(std::string(text));
    });

    window_->on_rules_clicked([this] {
        openEditor();
        // With no rules the button reads "add a rule", so that is what it does: one added and
        // picked, ready to fill in. It used to open an empty editor, which added nothing.
        if (editor_.rules().empty()) {
            editor_.add();
        }
    });
    window_->on_about_opened([this] { openAbout(); });
    window_->on_presets_opened([this] { openPresets(); });
    window_->on_fixtures_clicked([this] { patch_.show(); });
    window_->on_panic_clicked([this] { engagePanic(); });
    window_->on_panic_released([this] { releasePanic(); });

    // The editor owns the editing and this owns the file, so a change there comes back
    // here rather than the editor knowing where settings live.
    editor_.setRulesChanged([this](const std::vector<trigger::Rule::Config>& rules) {
        rules_ = rules;
        countRules();
    });
    // Its E, remote control, learns a rule's own controls on this window's MIDI input — declared
    // before the editor, so it outlives it.
    editor_.setMidiControl(&control_);
    // The same for the patch — and one more thing: the rule editor's "lights" list shows every
    // fixture and group by name, so it has to be rebuilt whenever the patch changes or it will
    // go on offering a fixture under a name it no longer has. (A rule aims at a fixture by id,
    // so a rename moves no routing.)
    patch_.setPatchChanged([this](const std::vector<dmx::Fixture>& fixtures) {
        fixtures_ = fixtures;
        editor_.setPatch(fixtures_);
        countRules();
    });
    // The Liberation preset's zones, its Art-Net output and Link, which are this window's and the
    // patch editor's to hold — asked for by the rule editor before it adds the rules.
    editor_.setRigNeeded(
        [this](const RulesController::RigSetup& setup) { return applyRig(setup); });
    // The library an import adds to, or a re-import replaces, comes back the same way.
    patch_.setLibraryChanged(
        [this](const std::vector<fixtures::FixtureProfile>& library) { library_ = library; });

    publishControlLimits(*window_);
    setInputGainDb(settings.machine.inputGainDb);
    window_->set_tap_needs(static_cast<int>(taps_.options().needTaps));

    publishPortLists();

    auto kinds = std::make_shared<slint::VectorModel<slint::SharedString>>();
    // In `output::OutputTarget::Kind`'s own order, which is what `OutputRow::kind-index` is.
    kinds->push_back(shared("OSC"));
    kinds->push_back(shared("MIDI"));
    kinds->push_back(shared("Art-Net"));
    kinds->push_back(shared("MIDI clock"));
    window_->set_output_kinds(kinds);

    // Everything a gesture can bind on its own. The six `rule/<id>/…` verbs are what cannot:
    // pressing a pad says which button, never which rule. They are learned in the rule editor's
    // remote section, which is the rule's own and so knows which (`MidiControl::learn` takes a
    // whole target, rule and all).
    learnActionLabels_ = std::make_shared<slint::VectorModel<slint::SharedString>>();
    for (const control::ControlAction action : control::kControlActions) {
        if (control::takesRuleId(action)) {
            continue;
        }
        learnActions_.push_back(action);
        learnActionLabels_->push_back(shared(std::string(control::labelOf(action))));
    }
    window_->set_learn_actions(learnActionLabels_);

    // Whatever was learned last time, restored. A line this build cannot read is skipped
    // rather than refused: `settings` keeps the text it was given, so a file written by a
    // later build with an action this one does not have still loads the rest.
    std::vector<control::MidiBinding> bindings;
    for (const std::string& text : settings.machine.midiBindings) {
        if (const std::optional<control::MidiBinding> binding = control::parseMidiBinding(text)) {
            bindings.push_back(*binding);
        }
    }
    control_.setBindings(std::move(bindings));

    // The source picked, known before the inputs are listed: a source followed does not open the
    // audio, so a machine with no input has nothing to be told about it (`refreshDevices`).
    // Applied below, after the outputs.
    timing_ = timingOf(settings.machine.timingSource);
    refreshDevices(settings.machine);
    // A file from before there was a choice listened to one input: it is heard as the pair that
    // input is in now, and the operator is told so, once, with the way back (2026-09-28). Said
    // at the end, so nothing else the constructor says writes it away.
    std::string stereoNotice;
    if (settings.machine.stereoFromMono && !deviceFallback_ && selection().count == 2) {
        const audio::ChannelSelection pair = selection();
        stereoNotice = "Listening to In " + std::to_string(pair.channels[0] + 1) + " + " +
                       std::to_string(pair.channels[1] + 1) +
                       " as a stereo pair now: takt4 hears the average of the two, which tracks "
                       "as well as the better one alone and better on downbeats. Tick mono to go "
                       "back to In " +
                       std::to_string(settings.machine.channel + 1) + " alone.";
    }
    // The outputs, after the pickers, so one that has gone missing since the last run reports on
    // a status line the window already has rather than during construction. Posted whole,
    // exactly as they were saved: `Transports::setOutputs` opens every target it can and names
    // the ones it could not, so one missing MIDI interface or one hostname that does not resolve
    // yet costs that one output and says so, and the rest of the rig is sending. Link and every
    // MIDI clock are among them.
    if (!settings.preset.outputs.empty()) {
        runner_.post(output::OutputCommand::outputs(settings.preset.outputs));
        const std::string error = runner_.lastError();
        outputErrorShown_ = error;
        if (!error.empty()) {
            raiseTrouble(StatusLine::Trouble::Outputs, "outputs: " + error);
        }
    }
    if (usablePrefix(settings) != settings.preset.oscPrefix) {
        setStatus("The OSC prefix \"" + settings.preset.oscPrefix +
                      "\" is not an address, so " + usablePrefix(settings) + " is used instead.",
                  true);
    }
    if (!settings.machine.midiControlPort.empty()) {
        setMidiControlPort(settings.machine.midiControlPort);
    }
    // The rules from the preset half, handed to the output thread. Before the OSC
    // socket, so a control surface that comes up listening cannot enable a rule that has
    // not been loaded yet.
    if (!settings.preset.rules.empty()) {
        setRules(settings.preset.rules);
    }
    // The patch is already on the output thread — `transportConfig` gave it to the runner's
    // constructor, so the universes exist before the first frame. What is left is this
    // class's own copy for saving, and the rule editor's list of what a rule may aim at.
    fixtures_ = settings.preset.fixtures;
    library_ = settings.preset.library;
    editor_.setPatch(fixtures_);
    // **Where the beats come from**, as the last run left it — picked, and not started: START is
    // pressed as ever. After the outputs, which Link's hand-over and the clock's refusal act on.
    clockPort_ = settings.machine.midiClockInPort;
    clockObey_ = settings.machine.midiClockObeyStartStop;
    startListening_ = settings.machine.startListening;
    window_->set_start_listening(startListening_);
    eventLog_.setOn(settings.machine.eventLog);
    window_->set_event_log(eventLog_.on());
    clockFollower_.setObeyStartStop(clockObey_);
    externalBeatsPerBar_ = settings.preset.externalBeatsPerBar;
    timingLatency_ = settings.preset.timingLatency;
    setPhraseBars(static_cast<int>(settings.preset.phraseBars));
    // The engine was built with these (`app.cpp`); handed over again for an engine built some
    // other way — a test's, `takt4-shot`'s — and said in the picker either way.
    (void)tracker_.setMeters(meters_);
    publishMeters();
    cdjFollow_ = settings.machine.proLinkFollow;
    cdjPick_ = cardPickOf(settings.machine);
    cdjs_->setFollow(cdjFollow_);
    cdjs_->setInterface(cdjPick_);
    applyTiming();
    // **Remote status and control**, before the control socket opens and the output thread
    // starts: the board this window writes as it redraws — which the heartbeat and the socket's
    // answers read — the queue commands reach this window on, and the lines it says.
    oscControl_.setRemote(&remoteBoard_, &remoteCommands_);
    runner_.setRemote(&remoteBoard_, &remoteLog_);
    usePresetsFolder(settings::presetsDirectory()); // which `/ctl/presets` lists
    loadRemoteSetup(settings.machine);
    if (settings.machine.oscControlEnabled) {
        // The socket is bound here rather than in the member initialiser, for the same
        // reason the MIDI port is: a port another application has taken throws, and by now
        // there is a status line to say so on.
        //
        // `setOscControlEnabled` reads `running()`, which is false, so this really does
        // start it rather than seeing the config flag and returning.
        setOscControlEnabled(true);
    }
    publishStopped();
    publishOutputs();
    publishControl();

    // **Closing this window closes takt4.** Slint's event loop runs until the *last* window
    // is hidden, and the rule editor is a window of its own — so closing the main window with
    // the editor up left the process alive with nothing but the editor on screen, and the
    // settings unwritten, since `ui::run` only saves once the loop has returned. An operator
    // who has just closed the app and been told nothing was kept has met the one failure the
    // SAVE button was added for.
    //
    // **Every other window, not only the editor** — the patch editor is a window of its own
    // too, and closing the main window with PATCH LIGHTS open left takt4 running with nothing
    // on screen but that: the ASIO device, Link and the ports still held, nothing saved, and
    // a relaunch finding the interface busy. And the About box, which is a window of its own
    // as well and was left out.
    window_->window().on_close_requested([this] {
        // What is being typed is finished first, as a click anywhere else finishes it: the
        // settings are saved once the loop has returned, and a name or a port typed and closed on
        // was not in them.
        applyDrafts();
        editor_.hide();
        patch_.hide();
        if (about_) {
            (*about_)->hide();
        }
        if (presetsWindow_) {
            (*presetsWindow_)->hide();
        }
        return slint::CloseRequestResponse::HideWindow;
    });

    // Before the first `show()`, which is what makes it stick — see `kMainWindowWidth`. The
    // markup's `preferred-width` does not size a Slint window; its content does, and with a
    // couple of output rows the content wanted more height than the window had, so the status
    // bar — which is where the version lives — was cut off the bottom.
    // And no taller than the screen has room for — see `fitToScreen`.
    const LogicalExtent opening = fitToScreen({kMainWindowWidth, kMainWindowHeight});
    window_->window().set_size(slint::LogicalSize({opening.width, opening.height}));
    opening_ = {opening.width, opening.height};
    // Folded as it was left. The height that goes with it is `show`'s to work out.
    window_->set_inputs_folded(settings.machine.inputsFolded);
    window_->set_outputs_folded(settings.machine.outputsFolded);
    // And the rule editor's folds and its log, and the patch editor's folds, which are remembered
    // with these.
    editor_.applyLayout(settings.machine);
    patch_.applyLayout(settings.machine);

    // **The outputs from now until the window goes**, not from Start to Stop.
    // Last, after every setting above has been applied on this thread: a
    // `post` to a running runner is taken by its thread a millisecond later, and the lines above
    // read `lastError()` straight after posting.
    //
    // Caught, because this is the constructor of the window an operator is about to see: a
    // failure here is said on the status line rather than taking the application with it.
    try {
        runner_.start();
    } catch (const std::exception& e) {
        setStatus(std::string("Cannot start the outputs: ") + e.what(), true);
    }

    // **Every error the window met on the way up, not only the last.** Each `setStatus` replaces
    // the one before, so a launch that found the MIDI clock port missing and the OSC control
    // port taken said only the second, and the first was never seen.
    //
    // **And one as well as several**: a single error was left where it was, and the
    // constructor's own later news — "Control input on …", "pick an input and press Start" —
    // wrote over it before the window was up. The ASIO scan's problem, "N rules will not fire"
    // and a bad OSC prefix were each lost that way.
    constructing_ = false;
    if (!startupErrors_.empty()) {
        std::string all;
        for (const std::string& error : startupErrors_) {
            all += (all.empty() ? "" : "  ·  ") + error;
        }
        showNotice(all);
    }
    startupErrors_.clear();
    if (!stereoNotice.empty()) {
        report(stereoNotice, false); // joins the startup errors when there are any
    }

    timer_.start(slint::TimerMode::Repeated, kRedrawInterval, [this] { tick(); });
}

WindowController::~WindowController() {
    // Nothing may call back into this from Windows' timer once it starts to go.
    stopPumping(modalPump_);
    // The timing input's thread reads a follower that goes before it does: stopped first.
    stopFollowing();
    // Before any member goes: `runner_` owns the clock the audio thread reads on every hop,
    // and it is destroyed long before `tracker_`, which is not this class's. `ui::run` stops
    // the tracker itself before letting go of the window; a test that fails half-way through a
    // run does not, and that was a use-after-free on the audio thread.
    tracker_.stop();
    tracker_.setHostTimeSource(nullptr);
    tracker_.engine().setHostTimeSource(nullptr);
    // And the outputs, dark, before anything below that a folder can hold.
    runner_.stop();
    eventLog_.write(false, "takt4 closed.");
    keepAwake(false); // one that goes while it runs would leave the PC awake for good
    // The windows of its own, hidden: a Slint window that is showing keeps itself alive, so one
    // still open when this goes — a test's, which never closes the main window the way a person
    // does (that hides them) — outlived it, every allocation of it a leak (linux-asan, 2026-10-27).
    if (presetsWindow_) {
        (*presetsWindow_)->hide();
    }
    if (about_) {
        (*about_)->hide();
    }
}

void WindowController::endSession() {
    eventLog_.write(false, "Windows is closing takt4.");
    stopFollowing();
    runner_.stop();
    (void)eventLog_.wait(std::chrono::milliseconds(500)); // the process ends once this has answered
}

void WindowController::setListening(bool on) {
    runner_.setTracking(on);
    keepAwake(on);
    if (!on) {
        eventLog_.write(false, "Stopped.");
    }
}

void WindowController::devicesChanged() {
    // One cable is told of several times over, and a device is listed a moment after the first.
    constexpr double kSettleSeconds = 0.5;
    const double soon = nowSeconds() + kSettleSeconds;
    inputsCheckAt_ = std::min(inputsCheckAt_, soon);
    if (midiControlRetryAt_ >= 0.0) {
        midiControlRetryAt_ = std::min(midiControlRetryAt_, soon);
    }
}

void WindowController::systemSleeps(bool asleep) {
    if (!running()) {
        return;
    }
    if (!asleep) {
        runner_.setTracking(true);
        return;
    }
    // Applied, and then a few frames given time to go: the thread that sends them is stopped with
    // everything else when this message is answered.
    (void)runner_.postAndWait(output::OutputCommand::tracking(false),
                              output::OutputRunner::kWaitForApply);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
}

void WindowController::show() {
    window_->show();
    // The sections the settings left folded, folded again from the opening height exactly as a
    // click on each arrow folds them — so opening one gives back what its fold took here too.
    // Opened for a moment first, to measure what each fold takes; nothing is drawn before the
    // event loop runs.
    const bool inputs = window_->get_inputs_folded();
    const bool outputs = window_->get_outputs_folded();
    slint::Window& handle = window_->window();
    if ((!inputs && !outputs) || handle.is_maximized() || handle.is_fullscreen()) {
        return;
    }
    window_->set_inputs_folded(false);
    window_->set_outputs_folded(false);
    float height = opening_[1];
    if (inputs) {
        height = refold(0, true, opening_[0], height);
    }
    if (outputs) {
        height = refold(1, true, opening_[0], height);
    }
    if (height != opening_[1]) {
        handle.set_size(slint::LogicalSize({opening_[0], height}));
    }
}

void WindowController::run() {
    show();
    superviseThroughModalLoops();
    slint::run_event_loop();
    // **And no more supervising**: the event loop has ended, and a message box on the way out — a
    // save that failed, `ui::run`'s — runs a loop of its own that served this timer, so a silent
    // input could begin an outage and reopen the device while takt4 quit.
    stopPumping(std::exchange(modalPump_, 0));
    window_->hide();
    // Quiet before `ui::run` stops the tracker on the way out, as STOP is: that stop can wait on
    // the driver, and the outputs would go on firing the beats they predict meanwhile.
    if (running()) {
        setListening(false);
    }
}

void WindowController::listDevices() {
    // The table first: one that changes between the two is listed again, rather than missed.
    listedTable_ = tracker_.deviceTable();
    devices_ = tracker_.devices();
    auto names = std::make_shared<slint::VectorModel<slint::SharedString>>();
    for (const audio::InputDevice& device : devices_) {
        names->push_back(shared(describeDevice(device)));
    }
    window_->set_devices(names);
}

namespace {

/// "In 11" — an input as the window names it in a sentence, without the driver's own name, which
/// can be long.
std::string inputName(int channel) {
    return "In " + std::to_string(channel + 1);
}

} // namespace

void WindowController::relistDuringOutage() {
    if (openedInput() == nullptr) {
        return;
    }
    // The list PortAudio has just read, and **the device the outage is about found in it again
    // by name**. This used to replace the list and keep the old position — so the picker, STOP
    // and START, and the settings file all meant whatever now sat where the interface used to be.
    const audio::InputDevice wanted = openedInput()->device;
    const int channel = openedInput()->selection.channels.front();
    listDevices();
    if (const std::optional<std::size_t> i =
            audio::findInput(devices_, wanted.name, wanted.hostApiName)) {
        // Found, so not the missing one any more: left standing, a look before this one that had
        // not found it made it "not here" after a STOP, with it in the box and START refused.
        deviceFallback_ = false;
        window_->set_device_index(static_cast<int>(*i));
        pickDevice(static_cast<int>(*i));
        if (channel > 0 && channel < devices_[*i].maxInputChannels) {
            selectChannel(channel);
        }
        return;
    }
    // Not on the machine at the moment. Nothing else is selected in its place: START would open
    // that instead, and the settings would save it. It is still the one wanted — remembered as a
    // launch that could not find it remembers it (`deviceFallback_`), so it is what is saved and
    // what RESCAN looks for, and it is found again by name when it comes back.
    remembered_.deviceName = wanted.name;
    remembered_.hostApiName = wanted.hostApiName;
    remembered_.channel = channel;
    remembered_.mono = mono_; // or it came back as the pair, and was saved as one
    deviceFallback_ = true;
    deviceChosen_ = false;
    showMissingInput();
}

void WindowController::showMissingInput() {
    device_ = -1;
    channel_ = remembered_.channel;
    missingShown_ = true;
    window_->set_input_missing(true);
    // Last in the list, after what there is, and picked: a MIDI port in the same state is named in
    // its box the same way.
    auto names = std::make_shared<slint::VectorModel<slint::SharedString>>();
    for (const audio::InputDevice& device : devices_) {
        names->push_back(shared(describeDevice(device)));
    }
    // Without its driver's kind: the box is short, and what matters is at the end.
    names->push_back(shared(remembered_.deviceName + " \xE2\x80\x94 not found"));
    window_->set_devices(names);
    window_->set_device_index(static_cast<int>(devices_.size()));
    auto channels = std::make_shared<slint::VectorModel<slint::SharedString>>();
    const int first = channel_ - channel_ % 2;
    channels->push_back(
        shared(mono_ ? inputName(channel_) : inputName(first) + " + " + inputName(first + 1)));
    window_->set_channels(channels);
    window_->set_channel_index(0);
    window_->set_input_mono(mono_);
}

void WindowController::publishMissingReason() {
    // Only while stopped: a run's own trouble says why there is no audio (`InputSession`).
    std::string reason;
    if (inputMissing() && !running() && !following()) {
        reason = audio::asioRefusal(remembered_.deviceName);
        if (reason.empty()) {
            reason = audio::asioScanCause();
        } else {
            reason = remembered_.deviceName + ": " + reason;
        }
    }
    if (reason != missingReason_) {
        missingReason_ = reason;
        publishInputTrouble();
    }
}

std::string WindowController::noInputWords() const {
    const std::string& problem = tracker_.audioProblem();
    if (problem.empty()) {
        return "No input device. Connect an interface and press RESCAN.";
    }
    return "Audio did not start, so there are no inputs. takt4 tries again every 30 seconds" +
           std::string(startWhenFound_ ? " and starts listening when it can" : "") + ". (" +
           problem + ")";
}

void WindowController::sayInputMissing() {
    if (!tracker_.audioProblem().empty()) {
        setStatus(noInputWords(), true);
        return;
    }
    const std::string& name = remembered_.deviceName;
    std::string said = name + " is not here";
    if (device_ < 0 || static_cast<std::size_t>(device_) >= devices_.size()) {
        said += startWhenFound_ ? " yet. takt4 starts listening as soon as it is."
                                : ". Switch it on, press RESCAN, then START.";
    } else if (startWhenFound_) {
        said += " yet. takt4 starts listening as soon as it is.";
    } else {
        said +=
            ", so " + devices_[static_cast<std::size_t>(device_)].name + " is picked until it is.";
    }
    setStatus(said, true);
}

void WindowController::inputChosen() {
    deviceChosen_ = true;
    startWhenFound_ = false;
}

void WindowController::startAfterLook(bool wanted) {
    if (!wanted || running() || following()) {
        return;
    }
    if (runPending_ || window_->get_run_busy()) {
        // The press itself is what the button is still busy with: a look that ended within the
        // third of a second after it lost it, over "Looking for devices first, then starting".
        startAfterLook_ = true;
        return;
    }
    requestToggleRun();
}

void WindowController::stopWaiting() {
    const bool pressed = std::exchange(startAfterLook_, false);
    const bool waiting = std::exchange(startWhenFound_, false);
    if ((pressed || waiting) && !running()) {
        sayHowToStart();
    }
}

void WindowController::startUnasked() {
    if (runPending_) {
        return; // somebody has just pressed it
    }
    if (device_ < 0 || static_cast<std::size_t>(device_) >= devices_.size()) {
        requestToggleRun();
        return;
    }
    beginQuietStart();
}

void WindowController::beginQuietStart() {
    const audio::InputDevice& device = devices_[static_cast<std::size_t>(device_)];
    try {
        tracker_.beginStart(device, selection());
    } catch (const std::exception&) {
        return; // the driver is stuck, which is said, or is busy; the next look tries again
    }
    // As a press is: the button says so, and takes none meanwhile.
    quietStart_ = true;
    runPending_ = true;
    window_->set_run_busy(true);
    window_->set_run_busy_text(shared("OPENING\xE2\x80\xA6"));
}

void WindowController::pollQuietStart(double now) {
    if (!quietStart_) {
        return;
    }
    std::string error;
    const engine::LiveTracker::Progress progress = tracker_.pollStart(error);
    if (progress == engine::LiveTracker::Progress::Pending) {
        return;
    }
    quietStart_ = false;
    runPending_ = false;
    runSettledAt_ = now;
    window_->set_run_busy_text(shared(""));
    // Still wanted: another input or a source picked meanwhile, or the box unticked, is not this.
    const bool wanted = startWhenFound_ && !following();
    if (progress == engine::LiveTracker::Progress::Done) {
        if (wanted) {
            runBegan({});
        } else {
            tracker_.stop();
        }
        return;
    }
    if (progress != engine::LiveTracker::Progress::Failed || !wanted || device_ < 0 ||
        static_cast<std::size_t>(device_) >= devices_.size() ||
        (startRefusal_ == error && !remoteRun_)) { // a START from the network is told every time
        return;
    }
    startRefusal_ = error;
    const std::string& name = devices_[static_cast<std::size_t>(device_)].name;
    // Another program is not what a driver that never answered points at: see `toggleRun`.
    setStatus(tracker_.stuck()
                  ? "Cannot open " + name + ": " + error + "."
                  : "Cannot open " + name +
                        ". If another program has it, pick what its output is playing, or a spare "
                        "input.",
              true);
    inputReason_ = "would not open: " + error + "; takt4 tries again every 30 s";
    publishInputTrouble();
}

void WindowController::lookForMissingInput(double now) {
    pollQuietStart(now);
    publishMissingReason();
    const bool waiting = startWhenFound_ && !inputMissing();
    const bool noAudio = !tracker_.audioProblem().empty();
    if (running() || runPending_ || following() || (!inputMissing() && !waiting && !noAudio)) {
        nextLookAt_ = -1.0;
        return;
    }
    if (nextLookAt_ < 0.0) {
        nextLookAt_ = now + kLookSeconds;
        return;
    }
    // Not under a list the operator has open, which what is found replaces; nor while a driver has
    // the thread it would be asked on.
    if (now < nextLookAt_ || rescanKeep_ || window_->get_hand_on() || tracker_.stuck() ||
        tracker_.busy()) {
        return;
    }
    nextLookAt_ = now + kLookSeconds;
    if (waiting) {
        if (device_ >= 0 && static_cast<std::size_t>(device_) < devices_.size()) {
            beginQuietStart(); // it is here, and would not open the last time
        }
        return;
    }
    try {
        if (!tracker_.beginRescan()) {
            return;
        }
    } catch (const std::exception&) {
        return; // the driver is stuck, which is said
    }
    rescanKeep_ = remembered_;
    quietLook_ = true;
    lookForAudio_ = noAudio;
}

void WindowController::finishQuietLook(const settings::MachineSettings& keep) {
    refreshDevices(keep);
    const bool audioUp = std::exchange(lookForAudio_, false) && tracker_.audioProblem().empty();
    const bool pressed = std::exchange(startAfterLook_, false);
    if (running() || following()) {
        return; // started on something else meanwhile, or about to be: nothing here is news
    }
    if (inputMissing()) {
        if (pressed) {
            startAfterLook(true);
        } else if (audioUp) {
            sayInputMissing(); // no longer for want of the audio
        }
        return;
    }
    if (audioUp && devices_.empty()) {
        sayHowToStart();
    }
    publishMissingReason();
    if (device_ >= 0 && static_cast<std::size_t>(device_) < devices_.size() && !deviceChosen_) {
        setStatus(devices_[static_cast<std::size_t>(device_)].name +
                      (pressed || startWhenFound_ ? " is here now."
                                                  : " is here now: press Start to listen to it."),
                  false);
    }
    if (pressed) {
        startAfterLook(true);
    } else if (startWhenFound_) {
        startUnasked();
    }
}

void WindowController::startAtLaunch() {
    if (!startListening_ || running()) {
        return;
    }
    if (following()) {
        // What it needs and has not got is on the status line already (`sayHowToStart`). Kept up
        // until it is following (`retryControls`): a clock's interface switched on after the PC
        // was tried once, and then left for somebody to find.
        if (window_->get_timing_ready()) {
            startWhenFound_ = true;
            requestToggleRun();
        }
        return;
    }
    // **On the input saved, and no other**: with none saved there is nothing anybody asked to be
    // listened to, and one that is not there is waited for.
    if (remembered_.deviceName.empty()) {
        return;
    }
    startWhenFound_ = true;
    if (inputMissing()) {
        sayInputMissing();
        return;
    }
    startUnasked();
}

void WindowController::setStartListening(bool on) {
    startListening_ = on;
    window_->set_start_listening(on);
    if (!on && std::exchange(startWhenFound_, false) && !running()) {
        sayHowToStart();
    }
}

void WindowController::keepEventLogIn(const std::filesystem::path& file) {
    eventLog_.keepIn(file);
    eventLog_.write(false, "takt4 " + std::string(window_->get_version()) + " opened.");
}

void WindowController::setEventLog(bool on) {
    window_->set_event_log(on);
    if (on == eventLog_.on()) {
        return;
    }
    if (!on) {
        eventLog_.write(false, "Switched off.");
        eventLog_.setOn(false);
        return;
    }
    eventLog_.setOn(true);
    eventLogFailed_ = false;
    if (eventLog_.file().empty()) {
        setStatus("There is nowhere to keep a file on this machine.", true);
        eventLog_.setOn(false);
        window_->set_event_log(false);
        return;
    }
    eventLog_.write(false, "Switched on, in takt4 " + std::string(window_->get_version()) + ".");
    if (!eventLog_.wait(std::chrono::milliseconds(500))) {
        setStatus("What takt4 says here is to be kept in " + io::pathText(eventLog_.file()) +
                      ", but its folder is not answering yet.",
                  true);
    } else if (eventLog_.failed()) {
        eventLogFailed_ = true;
        setStatus("Could not write " + io::pathText(eventLog_.file()) + ".", true);
    } else {
        setStatus("What takt4 says here is kept in " + io::pathText(eventLog_.file()) + ".", false);
    }
}

void WindowController::sayEventLogTrouble() {
    if (eventLog_.failed() && !std::exchange(eventLogFailed_, true)) {
        line_.say("Could not write " + io::pathText(eventLog_.file()) +
                      ", so what takt4 says is not being kept.",
                  true, nowSeconds());
        refreshStatus();
    }
}

void WindowController::publishMessages() {
    auto rows = std::make_shared<slint::VectorModel<StatusEntry>>();
    const double now = nowSeconds();
    const auto clock = std::chrono::system_clock::now();
    for (const StatusLine::Said& said : line_.recent()) {
        if (said.line.text == statusShown_.text) {
            continue; // over the list already, whole
        }
        const auto ago = std::chrono::duration_cast<std::chrono::system_clock::duration>(
            std::chrono::duration<double>(now - said.at));
        StatusEntry row{};
        // The day, for one from another: a rig left up all week says when.
        row.time = shared(io::localTime(
            clock - ago, ago > std::chrono::hours(12) ? io::LocalTime::Day : io::LocalTime::Time));
        row.text = shared(said.line.text);
        row.is_error = said.line.error;
        rows->push_back(row);
    }
    window_->set_status_recent(rows);
}

void WindowController::refreshDevices(const settings::MachineSettings& remembered) {
    mono_ = remembered.mono;
    const bool wasMissing = std::exchange(missingShown_, false);
    window_->set_input_missing(false);
    listDevices();
    // Said whenever it is true, and last, so nothing below talks over it: an interface missing
    // from the list for a reason the operator cannot see would otherwise read as unplugged.
    const std::string asioProblem = audio::asioScanProblem();

    // **An input picked by hand that this look has missed is still the one wanted**, as a launch's
    // is: remembered as such, and shown as missing. Another was selected in its place, saved, and
    // opened by the next START — for an interface that had only been a moment too slow.
    const auto stillWanted = [&] {
        remembered_.deviceName = remembered.deviceName;
        remembered_.hostApiName = remembered.hostApiName;
        remembered_.channel = remembered.channel;
        remembered_.mono = remembered.mono;
        deviceChosen_ = false;
    };
    if (devices_.empty()) {
        // No input at all, so nothing is selected, and the remembered one is still the one
        // wanted: saved, and looked for by RESCAN. Left unset, the next save wrote no input and
        // forgot the interface that had only been switched off.
        deviceFallback_ = !remembered.deviceName.empty();
        if (deviceFallback_) {
            stillWanted();
        }
        device_ = -1;
        window_->set_channels(std::make_shared<slint::VectorModel<slint::SharedString>>());
        if (deviceFallback_) {
            showMissingInput();
        }
        if (quietLook_) {
            return; // nothing new, and nobody asked
        }
        // **Not said while a source is followed**, which does not open the audio: a show PC that
        // follows Link with nothing plugged in can have no input at all, and was told to connect
        // one. What START needs is said instead, and this again when the audio is picked.
        if (!asioProblem.empty()) {
            setStatus(asioProblem, true);
        } else if (!following()) {
            setStatus(noInputWords(), true);
        }
        return;
    }

    // What the last run was on, if it is still plugged in. By name and host API rather
    // than by index, because an index means something different the moment anything else
    // is connected — and restoring the wrong interface is worse than restoring none.
    std::size_t chosen = devices_.size();
    if (!remembered.deviceName.empty()) {
        chosen = audio::findInput(devices_, remembered.deviceName, remembered.hostApiName)
                     .value_or(devices_.size());
    }

    const bool restored = chosen != devices_.size();
    // Only a fallback when there was something to fall back *from*. See `deviceFallback_`.
    deviceFallback_ = !restored && !remembered.deviceName.empty();
    if (deviceFallback_ && (wasMissing || deviceChosen_)) {
        // It went away under a run, or a look before this one did not find it either, or somebody
        // picked it: still the one wanted, and not to be swapped for whatever else there is.
        stillWanted();
        showMissingInput();
        if (!asioProblem.empty() && !quietLook_) {
            setStatus(asioProblem, true);
        }
        return;
    }
    if (!restored) {
        // Nothing remembered, or it is not here any more. The most useful device to land
        // on: a real input before a loopback of the speakers (loopback is offered as a way
        // round a busy interface, not as the normal path), then a host API that can pick
        // channels natively, then the machine's own default input, then the most inputs.
        const auto rank = [](const audio::InputDevice& device) {
            return std::make_tuple(!device.isLoopback, audio::hasNativeChannelSelection(device),
                                   device.isDefaultInput, device.maxInputChannels);
        };
        chosen = 0;
        for (std::size_t i = 1; i < devices_.size(); ++i) {
            if (rank(devices_[i]) > rank(devices_[chosen])) {
                chosen = i;
            }
        }
    }

    window_->set_device_index(static_cast<int>(chosen));
    pickDevice(static_cast<int>(chosen));

    // The channel only after the device, because picking a device resets it to the first
    // input. And only when the device it was remembered *for* is the one we landed on: a
    // channel number means nothing on a different interface, and "input 6" of whatever
    // happened to be second in the list is exactly the wrong kind of restored setting.
    if (restored && remembered.channel > 0 &&
        remembered.channel < devices_[static_cast<std::size_t>(device_)].maxInputChannels) {
        selectChannel(remembered.channel);
    }
    if (!asioProblem.empty() && !quietLook_) {
        setStatus(asioProblem, true);
    }
}

std::string WindowController::applyMachine(const settings::MachineSettings& machine) {
    std::string said;
    // **Where the beats come from**, first: a file that follows a source does not want the audio
    // started again below. Another source than the one in use is stopped and picked, as STOP and
    // a pick would — and said, since START is the operator's to press.
    setClockObey(machine.midiClockObeyStartStop);
    startListening_ = machine.startListening;
    window_->set_start_listening(startListening_);
    startWhenFound_ = false; // it was for the input before this one
    eventLog_.setOn(machine.eventLog && !eventLog_.file().empty());
    window_->set_event_log(eventLog_.on());
    setCdjFollow(machine.proLinkFollow);
    // The card, even while running: a run keeps the card it joined on, and the next START takes
    // this one — which the card list says as soon as it is not open.
    if (std::optional<timing::prolink::CardPick> pick = cardPickOf(machine); pick != cdjPick_) {
        cdjPick_ = std::move(pick);
        cdjs_->setInterface(cdjPick_);
    }
    const Timing wanted = timingOf(machine.timingSource);
    if (wanted != timing_ || machine.midiClockInPort != clockPort_) {
        const bool wasRunning = running();
        // Another source, or another input for the clock being followed: stopped first.
        const bool stopping = wasRunning && (wanted != timing_ || timing_ == Timing::MidiClock);
        if (stopping) {
            toggleRun();
            timing_ = wanted;
            clockPort_ = machine.midiClockInPort;
            said = "Stopped: the file takes the beats from " + timingName() +
                   " "
                   "\xE2\x80\x94"
                   " press START.";
        }
        timing_ = wanted;
        clockPort_ = machine.midiClockInPort;
        // **Applied only to a source that is not running.** The same source running, with only a
        // clock input it does not use changed, needs nothing applied — and applying it opened the
        // Link listener or the CDJs' network on this thread while the timing worker had them.
        // The input is remembered for the clock's next START.
        if (!wasRunning || stopping) {
            applyTiming();
        }
    }
    // **The input**, found by name as a launch finds it — and left alone when it is the one in
    // use, so importing this rig's own file interrupts nothing. Another one, while listening, is
    // listened to instead: stopped, switched, started again on it, as STOP, a pick and START would.
    setInputGainDb(machine.inputGainDb);
    const settings::MachineSettings now = currentSettings().machine;
    const bool sameInput = now.deviceName == machine.deviceName &&
                           now.hostApiName == machine.hostApiName &&
                           now.channel == machine.channel && now.mono == machine.mono;
    if (!sameInput) {
        const bool listening = session_.wanted() || tracker_.running();
        if (listening) {
            toggleRun();
        }
        // What is wanted from here on, as if takt4 had been launched with this file: an input
        // that is not on this machine falls back as a launch does and is still the one saved and
        // looked for (`deviceFallback_`), not the fallback.
        remembered_.deviceName = machine.deviceName;
        remembered_.hostApiName = machine.hostApiName;
        remembered_.channel = machine.channel;
        remembered_.mono = machine.mono;
        deviceChosen_ = false;
        refreshDevices(machine);
        // And what a RESCAN going on lands on, by the file's names — found or not.
        if (rescanKeep_) {
            rescanKeep_->deviceName = machine.deviceName;
            rescanKeep_->hostApiName = machine.hostApiName;
            rescanKeep_->channel = machine.channel;
            rescanKeep_->mono = machine.mono;
        }
        // **And said**: an import that took the show off its input and put it on another — or on
        // none, the input not being on this machine — said only how many rules it brought.
        // Started again only on an input there is: with none at all — the list empty, the file
        // naming none — it says so rather than that it is listening to nothing.
        const bool picked = device_ >= 0 && static_cast<std::size_t>(device_) < devices_.size();
        if (listening && following()) {
            // Taken off the audio by the source above, and said there.
        } else if (listening && !deviceFallback_ && picked) {
            requestToggleRun();
            said = "Now listening to " + devices_[static_cast<std::size_t>(device_)].name +
                   ", as the file has it.";
        } else if (listening && deviceFallback_) {
            said = "Stopped listening: " + machine.deviceName +
                   " is not on this machine, so pick an input and press START.";
        } else if (listening) {
            said = "Stopped listening: there is no input. Connect an interface and press RESCAN.";
        }
    }

    // **MIDI control**: what was learned, then the port it was learned on — `setPort` keeps the
    // bindings it is given, and an empty port is no control input.
    std::vector<control::MidiBinding> bindings;
    for (const std::string& text : machine.midiBindings) {
        if (const std::optional<control::MidiBinding> binding = control::parseMidiBinding(text)) {
            bindings.push_back(*binding);
        }
    }
    control_.setBindings(std::move(bindings));
    if (machine.midiControlPort != control_.config().port) {
        setMidiControlPort(machine.midiControlPort);
    }

    // **OSC control**: switched off first when the file has it off, so the port and the network
    // are then only numbers; switched on last when it has it on, so it opens once, where the file
    // says.
    if (!machine.oscControlEnabled) {
        setOscControlEnabled(false);
    }
    setOscControlNetwork(!machine.oscControlLocalOnly);
    setOscControlPort(machine.oscControlPort);
    if (machine.oscControlEnabled) {
        setOscControlEnabled(true);
    }
    loadRemoteSetup(machine);

    // **The layout**: the main window's folds, through the arrow's own path so the window's
    // height follows; and the rule editor's and the patch editor's.
    if (window_->get_inputs_folded() != machine.inputsFolded) {
        toggleFold(0);
    }
    if (window_->get_outputs_folded() != machine.outputsFolded) {
        toggleFold(1);
    }
    editor_.applyLayout(machine);
    patch_.applyLayout(machine);
    publishControl();
    return said;
}

void WindowController::publishPortLists() {
    // The first entry of each list is "nothing picked". **It says so in words**: it used to
    // be an empty string, and a dropdown showing nothing at all does not read as a list
    // nobody has chosen from — it reads as a box the application failed to fill in.
    // The control input's picker had that hole, and so did the clock picker.
    //
    // The MIDI outputs, as a MIDI row's and a MIDI clock row's dropdown offers them — the ones
    // this machine has, and after them any a row names that it has not, said to be missing
    // (`deviceNames_`).
    auto devices = std::make_shared<slint::VectorModel<slint::SharedString>>();
    devices->push_back(
        shared(midiPorts_.empty() ? "no MIDI outputs on this machine" : "select a MIDI device"));
    for (std::size_t i = 0; i < deviceNames_.size(); ++i) {
        devices->push_back(shared(i < midiPorts_.size() ? deviceNames_[i]
                                                        : deviceNames_[i] + " \xE2\x80\x94 not plugged in"));
    }
    // A MIDI row's dropdown shows the entry its row names, from whichever list this is: it never
    // answers a new list by picking for itself, as std's ComboBox did, which had every MIDI row
    // built again here.
    window_->set_output_devices(devices);

    publishMidiInputList();
    publishClockPortList();
}

std::vector<std::string> WindowController::midiInputChoices() const {
    std::vector<std::string> choices = midiInputPorts_;
    const std::string& wanted = control_.config().port;
    // By the rule the control input finds its port by, so a name saved from another numbering
    // of the same device is that device, not a second entry.
    if (!wanted.empty() && !output::findMidiPort(midiInputPorts_, wanted)) {
        choices.push_back(wanted);
    }
    return choices;
}

void WindowController::publishMidiInputList() {
    const std::vector<std::string> choices = midiInputChoices();
    auto inputs = std::make_shared<slint::VectorModel<slint::SharedString>>();
    inputs->push_back(
        shared(midiInputPorts_.empty() ? "no MIDI inputs on this machine" : "select input"));
    for (std::size_t i = 0; i < choices.size(); ++i) {
        inputs->push_back(shared(i < midiInputPorts_.size()
                                     ? choices[i]
                                     : choices[i] + " \xE2\x80\x94 not plugged in"));
    }
    window_->set_midi_in_ports(inputs);
}

bool WindowController::listDevicesFor(const std::vector<output::OutputTarget>& targets) {
    std::vector<std::string> names = midiPorts_;
    for (const output::OutputTarget& target : targets) {
        const bool device = target.kind == output::OutputTarget::Kind::Midi ||
                            target.kind == output::OutputTarget::Kind::MidiClock;
        if (device && !target.device.empty() &&
            std::find(names.begin(), names.end(), target.device) == names.end()) {
            names.push_back(target.device);
        }
    }
    if (names == deviceNames_) {
        return false;
    }
    deviceNames_ = std::move(names);
    return true;
}

void WindowController::rescanDevices() {
    if (running()) {
        setStatus("Stop first: devices can only be looked for again while nothing is open.", true);
        return;
    }
    // What to land on afterwards: what the operator chose, or — when the last read fell back
    // from the remembered interface and nobody picked another — the remembered one, which is
    // the whole point of looking again after powering it on.
    settings::MachineSettings keep = remembered_;
    if ((!deviceFallback_ || deviceChosen_) && device_ >= 0 &&
        static_cast<std::size_t>(device_) < devices_.size()) {
        keep.deviceName = devices_[static_cast<std::size_t>(device_)].name;
        keep.hostApiName = devices_[static_cast<std::size_t>(device_)].hostApiName;
        keep.channel = channel_;
        keep.mono = mono_;
    }
    if (rescanKeep_) {
        // Looking already; by itself, it is the operator's look from here on.
        if (std::exchange(quietLook_, false)) {
            window_->set_rescanning(true);
            setStatus("Looking for devices\xE2\x80\xA6", false);
        }
        return;
    }
    try {
        if (!tracker_.beginRescan()) {
            setStatus("Could not look for devices again: an input is still being opened.", true);
            return;
        }
    } catch (const std::exception& e) {
        setStatus(std::string("Could not look for devices again: ") + e.what(), true);
        return;
    }
    rescanKeep_ = keep;
    window_->set_rescanning(true);
    setStatus("Looking for devices\xE2\x80\xA6", false);
}

void WindowController::pollRescanAsked() {
    if (!rescanKeep_) {
        return;
    }
    // **Never under the operator's hand** (`MainWindow.hand-on`): what it found replaces the
    // input and MIDI lists, and an output row's, outright, under a list open on one of them.
    // Asked after on the redraw once it is let go of; a scan that has finished is still there.
    if (window_->get_hand_on()) {
        return;
    }
    std::string error;
    const engine::LiveTracker::Progress progress = tracker_.pollRescan(error);
    if (progress == engine::LiveTracker::Progress::Pending) {
        return;
    }
    const settings::MachineSettings keep = *std::exchange(rescanKeep_, std::nullopt);
    window_->set_rescanning(false);
    if (quietLook_) {
        if (progress == engine::LiveTracker::Progress::Done ||
            tracker_.deviceTable() != listedTable_) {
            finishQuietLook(keep);
        } else {
            startAfterLook(std::exchange(startAfterLook_, false)); // on the list there is
        }
        quietLook_ = false;
        return;
    }
    if (progress != engine::LiveTracker::Progress::Done) {
        // A table that went with it is listed again — nothing in it, when PortAudio did not come
        // back up — before the reason is said over what listing it says.
        if (tracker_.deviceTable() != listedTable_) {
            refreshDevices(keep);
        }
        setStatus("Could not look for devices again: " +
                      (error.empty() ? std::string("the drivers did not say why") : error),
                  true);
        answerRemoteRescan(false,
                           error.empty() ? std::string("the drivers did not say why") : error);
        startAfterLook_ = false; // said why nothing came of it
        return;
    }
    finishRescan(keep);
    answerRemoteRescan(true, std::to_string(devices_.size()) + " inputs");
    // A START pressed while takt4 looked by itself, and RESCAN after it: it was told it would be
    // carried out, and was — by the next look that finished, hours later.
    startAfterLook(std::exchange(startAfterLook_, false));
}

void WindowController::answerRemoteRescan(bool done, const std::string& note) {
    if (remoteRescan_) {
        oscControl_.answer(*std::exchange(remoteRescan_, std::nullopt), done, note);
    }
}

void WindowController::followDeviceTable() {
    // Only with nothing in hand that lists it itself: a RESCAN or an outage's look, each of
    // which reads the list when it is told the drivers have answered.
    if (listedTable_ == tracker_.deviceTable() || rescanKeep_ || tracker_.stuck() ||
        session_.asking()) {
        return;
    }
    if (session_.lost()) {
        relistDuringOutage();
        return;
    }
    if (session_.wanted() || tracker_.running()) {
        return; // listed when it stops; nothing is opened from the list meanwhile
    }
    settings::MachineSettings keep = remembered_;
    if ((!deviceFallback_ || deviceChosen_) && device_ >= 0 &&
        static_cast<std::size_t>(device_) < devices_.size()) {
        keep.deviceName = devices_[static_cast<std::size_t>(device_)].name;
        keep.hostApiName = devices_[static_cast<std::size_t>(device_)].hostApiName;
        keep.channel = channel_;
        keep.mono = mono_;
    }
    refreshDevices(keep);
}

void WindowController::finishRescan(const settings::MachineSettings& keep) {
    refreshDevices(keep);

    // RtMidi enumerates afresh on every call, so these are simply read again. The target rows
    // are re-derived from their names by `applyTargets` below, which is what keeps a row on
    // its device when the list reorders.
    midiPorts_ = output::listMidiOutputPorts();
    midiInputPorts_ = output::listMidiInputPorts();
    (void)listDevicesFor(runner_.snapshot().outputs);
    publishPortLists();

    // Whatever was remembered and missing may be here now — a MIDI clock's device among the
    // outputs `applyTargets` reapplies below.
    if (!control_.running() && !control_.config().port.empty()) {
        setMidiControlPort(control_.config().port);
    }
    applyTargets();
    publishControl();
    // An ASIO scan that fell over again is said again, and last: pressing RESCAN is what that
    // message told the operator to do, and the steps above say things of their own over it.
    if (const std::string asioProblem = audio::asioScanProblem(); !asioProblem.empty()) {
        setStatus(asioProblem, true);
    } else if (inputMissing() && !following()) {
        sayInputMissing(); // pressed for it, and it is not here
    } else if (!line_.lastWasError()) {
        setStatus("Found " + std::to_string(devices_.size()) + " inputs, " +
                      std::to_string(midiPorts_.size()) + " MIDI outputs and " +
                      std::to_string(midiInputPorts_.size()) + " MIDI inputs.",
                  false);
    }
}

void WindowController::pickDevice(int index) {
    if (index < 0 || static_cast<std::size_t>(index) >= devices_.size()) {
        // The missing input's own entry, last in the list: it is wanted again.
        if (index >= 0 && deviceFallback_ && !running()) {
            deviceChosen_ = false;
            if (rescanKeep_) {
                rescanKeep_ = remembered_;
            }
            showMissingInput();
            sayInputMissing();
        }
        return;
    }
    missingShown_ = false;
    window_->set_input_missing(false);
    device_ = index;
    channel_ = 0;
    publishChannels();
    keepPickForRescan();
    // Whatever went wrong was about the device that is no longer selected — while stopped. A
    // device picked while running is an outage's relisting finding its interface again, and the
    // outage's own line ("No audio from…, reopening it") is what is true then.
    if (statusShown_.error && !running()) {
        sayHowToStart();
    }
}

void WindowController::publishChannels() {
    window_->set_input_mono(mono_);
    auto names = std::make_shared<slint::VectorModel<slint::SharedString>>();
    if (device_ >= 0 && static_cast<std::size_t>(device_) < devices_.size()) {
        const audio::InputDevice& device = devices_[static_cast<std::size_t>(device_)];
        if (mono_ || device.maxInputChannels < 2) {
            for (int c = 0; c < device.maxInputChannels; ++c) {
                names->push_back(shared(describeChannel(device, c)));
            }
        } else {
            // The pairs an interface numbers its inputs in — 1 and 2, 3 and 4 — which is how a
            // stereo feed is patched into one. An odd one out at the end is offered alone.
            for (int c = 0; c < device.maxInputChannels; c += 2) {
                names->push_back(shared(c + 1 < device.maxInputChannels
                                            ? describePair(device, c)
                                            : describeChannel(device, c)));
            }
        }
    }
    window_->set_channels(names);
    selectChannel(channel_);
}

void WindowController::selectChannel(int channel) {
    channel_ = std::max(channel, 0);
    const bool pairs = !mono_ && device_ >= 0 &&
                       static_cast<std::size_t>(device_) < devices_.size() &&
                       devices_[static_cast<std::size_t>(device_)].maxInputChannels >= 2;
    window_->set_channel_index(pairs ? channel_ / 2 : channel_);
}

void WindowController::pickChannel(int index) {
    const bool pairs = !mono_ && device_ >= 0 &&
                       static_cast<std::size_t>(device_) < devices_.size() &&
                       devices_[static_cast<std::size_t>(device_)].maxInputChannels >= 2;
    channel_ = std::max(pairs ? index * 2 : index, 0);
    keepPickForRescan();
}

void WindowController::keepPickForRescan() {
    if (!rescanKeep_ || device_ < 0 || static_cast<std::size_t>(device_) >= devices_.size()) {
        return;
    }
    rescanKeep_->deviceName = devices_[static_cast<std::size_t>(device_)].name;
    rescanKeep_->hostApiName = devices_[static_cast<std::size_t>(device_)].hostApiName;
    rescanKeep_->channel = channel_;
    rescanKeep_->mono = mono_;
}

void WindowController::setInputGainDb(double db) {
    double clamped = audio::clampInputGainDb(db);
    if (std::abs(clamped) < 1e-9) {
        clamped = 0.0;
    }
    if (clamped != inputGainDb_) {
        musicLevel_.reset();
    }
    inputGainDb_ = clamped;
    tracker_.setInputGainDb(clamped);
    window_->set_input_gain_db(static_cast<float>(clamped));
}

void WindowController::setInputGainTyped(const std::string& text) {
    const std::optional<double> db = readDecibels(text);
    if (!db) {
        const int shown = static_cast<int>(std::lround(inputGainDb_));
        setStatus("\"" + text + "\" is not a number of decibels, so the gain was left at " +
                      (shown > 0 ? "+" : "") + std::to_string(shown) + " dB.",
                  true);
        return;
    }
    setInputGainDb(*db);
}

void WindowController::setMono(bool mono) {
    if (mono == mono_) {
        window_->set_input_mono(mono_);
        return;
    }
    // The input stays: a pair's first alone, or the pair a single input is in.
    mono_ = mono;
    if (missingShown_) {
        remembered_.mono = mono; // what is wanted of it when it is back
        if (rescanKeep_) {
            rescanKeep_->mono = mono; // and when the look going on finds it
        }
        showMissingInput();
        return;
    }
    publishChannels();
    keepPickForRescan();
}

audio::ChannelSelection WindowController::selection() const {
    if (device_ < 0 || static_cast<std::size_t>(device_) >= devices_.size()) {
        return audio::ChannelSelection::single(channel_);
    }
    const audio::InputDevice& device = devices_[static_cast<std::size_t>(device_)];
    const int first = channel_ - channel_ % 2;
    if (mono_ || first + 1 >= device.maxInputChannels) {
        return audio::ChannelSelection::single(channel_);
    }
    return audio::ChannelSelection::pair(first, first + 1);
}

void WindowController::superviseStereo(const audio::StereoSums& sums, double now) {
    const audio::StereoCheck::Reading reading = stereoCheck_.observe(sums, now);
    refreshStatus(now); // "fine again" is over in its own time
    std::string problem;
    if (openedInput() != nullptr && openedInput()->selection.count == 2) {
        problem = audio::StereoCheck::describe(reading.verdict,
                                               inputName(openedInput()->selection.channels[0]),
                                               inputName(openedInput()->selection.channels[1]));
    }
    if (problem == stereoProblem_) {
        return;
    }
    stereoProblem_ = problem;
    // On the status line, and under the meter with whatever else the input has (`InputTrouble`),
    // for as long as it lasts.
    if (!problem.empty()) {
        raiseTrouble(StatusLine::Trouble::Stereo, problem + ".");
        return;
    }
    // **"Fine again" goes too**, once it has been up this long: the line gets back what it said.
    constexpr double kStereoFineSeconds = 10.0;
    if (clearTrouble(StatusLine::Trouble::Stereo) && openedInput() != nullptr &&
        openedInput()->selection.count == 2) {
        line_.sayFor(inputName(openedInput()->selection.channels[0]) + " and " +
                         inputName(openedInput()->selection.channels[1]) + " are fine again.",
                     kStereoFineSeconds, now);
        refreshStatus(now);
    }
}

void WindowController::requestToggleRun() {
    // Opening an ASIO driver, and closing one, holds this thread for as long as the driver
    // likes — seconds, on some — and nothing is drawn meanwhile, so the button went on saying
    // START with no sign it had been pressed. A click made in that time is delivered once the
    // thread is free, and pressed STOP on an input that had only just opened. So: say it on the
    // button, give the window a frame to show it, carry it out, and take no press until a moment
    // after — the button is disabled for all of it.
    if (runPending_ || window_->get_run_busy()) {
        return;
    }
    const bool stopping = running();
    runPending_ = true;
    window_->set_run_busy(true);
    window_->set_run_busy_text(shared(stopping ? "STOPPING\xE2\x80\xA6" : "OPENING\xE2\x80\xA6"));
    runTimer_.start(slint::TimerMode::SingleShot, kRunDrawFirst, [this] {
        toggleRun();
        runPending_ = false;
        runSettledAt_ = nowSeconds();
        window_->set_run_busy_text(shared(""));
    });
}

void WindowController::toggleRun() {
    // What an import said, for the START it asked for and no other: one that fails says why
    // instead, and the next one says what it opened. See `importFrom`.
    const std::string importSaid = std::exchange(importSaid_, std::string{});
    startAfterLook_ = false; // this press is that one, or takes it back
    // **Following a source**, nothing about the audio is touched, START or STOP: no stream, no
    // outage, no supervision: the session is the audio's.
    if (followed_.running()) {
        setListening(false);
        stopFollowing();
        publishStopped();
        return;
    }
    if (following()) {
        if (!startFollowing()) {
            publishStopped();
            return;
        }
        followingBegan(importSaid);
        return;
    }
    // By what was asked for, not by whether a stream is open: during an outage the tracker is
    // stopped between attempts to reopen it, and STOP has to mean stop — not "start".
    if (session_.wanted() || tracker_.running()) {
        // A restart's reopen is given up with the rest (`LiveTracker::stop`), and one asked for
        // remotely is told so.
        answerRemoteRestart(false, "stopped: STOP was pressed while it was being reopened");
        // **And what the window says about the run goes with it**: an outage's "Trying again in 16
        // s" stayed on the status line, with nothing trying.
        session_.stopped();
        stereoProblem_.clear();
        (void)clearTrouble(StatusLine::Trouble::Stereo);
        inputTroubleShown_ = {};
        publishInputTrouble();
        // **The runner first**, then the tracker. The runner goes on — it runs for the
        // application's whole life — and is told the tracker is stopping: nothing fires after
        // that, not the beats the tracker calls on its way down nor any it would have predicted,
        // what is owed to a clip or a laser goes out at once, the MIDI clock stops, and the lights
        // go out. The other way round, the runner heard only once the tracker had stopped — which
        // waits on the driver — and went on firing the beats it predicted meanwhile.
        setListening(false);
        tracker_.stop();
        publishStopped();
        return;
    }
    // Not while the devices are being looked for: the list is about to be another one.
    if (rescanKeep_) {
        if (quietLook_) {
            publishStopped();
            startAfterLook_ = true;
            setStatus("Looking for devices first, then starting\xE2\x80\xA6", false);
            return;
        }
        setStatus("Still looking for devices \xE2\x80\x94 press Start when that has finished.",
                  true);
        publishStopped();
        return;
    }
    // Nothing selected — the machine has no inputs, or the one being used went away and nothing
    // was put in its place — or a position the list no longer has, which used to be read anyway.
    if (device_ < 0 || static_cast<std::size_t>(device_) >= devices_.size()) {
        if (inputMissing()) {
            sayInputMissing();
            publishStopped();
            return;
        }
        setStatus(devices_.empty() ? noInputWords() : "Pick an input, then press Start.", true);
        publishStopped();
        return;
    }
    const audio::InputDevice& device = devices_[static_cast<std::size_t>(device_)];
    try {
        tracker_.start(device, selection());
    } catch (const audio::DriverNotAnswering& e) {
        // Not the busy-interface advice below: nothing says another program has it, and the way
        // round is time, or a restart — see `publishDriverState`.
        setStatus("Cannot open " + device.name + ": " + e.what() + ".", true);
        publishStopped();
        return;
    } catch (const audio::PortAudioError& e) {
        // Most ASIO drivers are single-client, and a busy interface is the exact situation
        // takt4 exists for. A PortAudio error code is no use to anyone standing at a laptop,
        // so say what it means and what the ways round it are.
        // What the driver said goes under the meter, whole, where it stays until the next START.
        setStatus("Cannot open " + device.name +
                      ". If another program has it, pick what its output is playing, or a spare "
                      "input.",
                  true);
        startRefusal_ = e.what();
        inputReason_ = "would not open: " + startRefusal_ +
                       (startWhenFound_ ? "; takt4 tries again every 30 s" : "");
        publishInputTrouble();
        publishStopped();
        return;
    } catch (const std::exception& e) {
        setStatus("Cannot open " + device.name + ": " + e.what(), true);
        publishStopped();
        return;
    }
    runBegan(importSaid);
}

void WindowController::followingBegan(const std::string& importSaid) {
    std::fill(trace_.begin(), trace_.end(), TracePoint{});
    publishTrace();
    // After the follower, so nothing ticks for a run that would not start.
    setListening(true);
    window_->set_running(true);
    startWhenFound_ = false;
    startRefusal_.clear();
    setStatus(importSaid.empty() ? "following " + timingName() + "." : importSaid, false);
}

void WindowController::runBegan(const std::string& importSaid) {
    std::fill(trace_.begin(), trace_.end(), TracePoint{});
    publishTrace();
    peak_ = 0.0f;
    // After the tracker, so the MIDI clock does not tick for a run that failed to open.
    setListening(true);
    startWhenFound_ = false;
    startRefusal_.clear();
    missingReason_.clear();
    session_.started(nowSeconds());
    window_->set_running(true);
    publishOpenStream(importSaid);
}

bool WindowController::running() const noexcept {
    return session_.wanted() || tracker_.running() || followed_.running();
}

bool WindowController::hearing() const noexcept {
    // **By what the outputs have been told**, which is once an input has opened or a source is
    // followed, and until STOP. Not by the engine, which runs from before that, for the seconds a
    // driver can take: START puts the bars back to 1 after them. Told, and not yet acted on: an
    // order that comes now is carried out behind that one.
    return runner_.trackingPosted() && !inputGone_.load(std::memory_order_acquire);
}

// --- what the input's session needs of the window ----------------------------------------------

const std::vector<audio::InputDevice>& WindowController::SessionHost::inputs() const {
    return window->devices_;
}

void WindowController::SessionHost::inputsLookedFor() {
    window->relistDuringOutage();
}

void WindowController::SessionHost::inputOpened() {
    window->stereoCheck_.reset();
    window->stereoProblem_.clear();
    (void)window->clearTrouble(StatusLine::Trouble::Stereo);
    window->musicLevel_.reset();
    window->hopsSinceOpened_ = 0;
    window->soundSinceOpened_ = false;
    window->inputTroubleShown_ = {};
    window->publishInputTrouble();
}

void WindowController::SessionHost::letGoOfTheRig() {
    // Ahead of the driver, which can take seconds over closing it: see `hearing`. Until
    // `inputTrouble` says it is back.
    window->inputGone_.store(true, std::memory_order_release);
    window->runner_.post(output::OutputCommand::inputLost());
}

void WindowController::SessionHost::meterSays(const std::string& word) {
    // To nothing rather than holding its last reading: it is the first thing an operator looks at
    // to see whether sound is arriving, and it used to say it was.
    window->peak_ = 0.0f;
    window->window_->set_input_level(0.0f);
    window->window_->set_input_peak(0.0f);
    window->window_->set_input_reading(shared(word));
}

void WindowController::SessionHost::inputSays(const std::string& text) {
    window->setStatus(text, false);
}

void WindowController::SessionHost::inputTrouble(const std::string& now,
                                                 const std::string& reason) {
    if (reason != window->inputReason_ && !reason.empty()) {
        window->eventLog_.write(false, "Why: " + reason);
    }
    window->inputReason_ = reason;
    if (now.empty()) {
        (void)window->clearTrouble(StatusLine::Trouble::Input);
    } else {
        window->raiseTrouble(StatusLine::Trouble::Input, now);
    }
    window->window_->set_input_lost(window->session_.lost());
    window->inputGone_.store(window->session_.lost(), std::memory_order_release);
    window->publishInputTrouble();
}

void WindowController::SessionHost::restarted(bool done, const std::string& note) {
    window->answerRemoteRestart(done, note);
}

std::string WindowController::SessionHost::latencyFigures() const {
    return window->latencyLine();
}

std::string WindowController::SessionHost::whyMissing(const std::string& device) const {
    const std::string refused = audio::asioRefusal(device);
    return refused.empty() ? audio::asioScanCause() : refused;
}

void WindowController::answerRemoteRestart(bool done, const std::string& note) {
    if (remoteRestart_) {
        oscControl_.answer(*std::exchange(remoteRestart_, std::nullopt), done, note);
    }
}

void WindowController::beginOutageOn(const engine::LiveTracker::Running& input, double now) {
    session_.loseForTests(input, now);
    window_->set_running(true);
}

void WindowController::assumeRunningOn(const engine::LiveTracker::Running& input, double now) {
    session_.runForTests(input, now);
    window_->set_running(true);
}

void WindowController::publishDriverState() {
    const bool stuck = tracker_.stuck();
    if (stuck == line_.raised(StatusLine::Trouble::Driver)) {
        return;
    }
    if (stuck) {
        // **Said, and gone on from**: the window used to be frozen by now, PANIC and all. The
        // stream was detached before it was handed over, so nothing the driver sends reaches the
        // tracker; the outputs carry the last tempo on.
        driverReason_ = "the audio driver has not answered since it was asked to " +
                        tracker_.stuckOn() +
                        " \xE2\x80\x94 the outputs keep the last tempo, and no input can be opened "
                        "until it does";
#if defined(__APPLE__)
        // **Or it is waiting for an answer itself**: the first time an output is opened to be
        // heard, macOS asks, and the open waits. "Restart takt4" was the wrong thing to say of
        // that.
        askingMac_ = tracker_.stuckOn() == "open" && device_ >= 0 &&
                     static_cast<std::size_t>(device_) < devices_.size() &&
                     !devices_[static_cast<std::size_t>(device_)].capture.empty();
#endif
        if (askingMac_) {
            driverReason_.clear();
        }
        raiseTrouble(StatusLine::Trouble::Driver,
                     askingMac_ ? "If macOS is asking whether takt4 may record this computer's "
                                  "audio, allow it, then "
                                  "press START again."
                                : "The audio driver has stopped answering. If it doesn't come "
                                  "back, restart takt4.");
    } else {
        driverReason_.clear();
        (void)clearTrouble(StatusLine::Trouble::Driver);
        report(std::exchange(askingMac_, false) ? "macOS is done asking: press START again."
                                                : "The audio driver is answering again.",
               false);
    }
    publishInputTrouble();
}

void WindowController::superviseInput(const audio::InputWatchdog::Reading& reading,
                                      const audio::AsioDriverEvents& events, double now) {
    session_.supervise(reading, events, now);
    if (session_.phase() != InputSession::Phase::Running &&
        session_.phase() != InputSession::Phase::Quiet) {
        return;
    }
    // The interface's overflows, and what the engine lost after them: the engine counted every
    // hop, frame and beat it dropped and nothing showed one. All of them start again with the
    // run, like the overflows.
    const engine::BeatEngine& engine = tracker_.engine();
    InputTrouble trouble;
    trouble.overflows = reading.inputOverflows;
    trouble.resyncs = session_.resyncs();
    trouble.hopsDropped = engine.activations().hopsDropped();
    trouble.framesDropped = engine.activations().framesDropped();
    trouble.beatsDropped = engine.beatsDropped();
    // Repaired where the stream picks its channel, and so never seen by the engine, whose own
    // repair is for audio that did not come through a stream.
    trouble.samplesRepaired =
        engine.activations().samplesRepaired() +
        (tracker_.stream() != nullptr ? tracker_.stream()->counters().samplesRepaired : 0);
    trouble.stereo = stereoProblem_;
    const bool loopback = openedInput() != nullptr && openedInput()->device.isLoopback;
    trouble.quiet = quietNote(musicLevel_.dbfs(), !inputTroubleShown_.quiet.empty(), loopback);
#if defined(__APPLE__)
    if (loopback) {
        trouble.unheard = unheardNote(hopsSinceOpened_, soundSinceOpened_);
    }
#endif
    if (trouble != inputTroubleShown_) {
        inputTroubleShown_ = trouble;
        publishInputTrouble();
    }
}

void WindowController::publishInputTrouble() {
    const InputTrouble& trouble = inputTroubleShown_;
    std::vector<std::string> parts;
    // Why there is no audio, first: the status line says only that there is none.
    for (const std::string& reason : {driverReason_, inputReason_, missingReason_}) {
        if (!reason.empty()) {
            parts.push_back(reason);
        }
    }
    if (!trouble.stereo.empty()) {
        parts.push_back(trouble.stereo); // first: the one an operator can fix at the desk
    }
    if (!trouble.quiet.empty()) {
        parts.push_back(trouble.quiet); // and the other: the gain
    }
    if (!trouble.unheard.empty()) {
        parts.push_back(trouble.unheard);
    }
    if (trouble.overflows != 0) {
        parts.push_back(counted(trouble.overflows, "input overflow", "input overflows",
                                "the interface dropped audio"));
    }
    if (trouble.hopsDropped != 0) {
        parts.push_back(counted(trouble.hopsDropped, "hop dropped", "hops dropped",
                                "the model fell behind the audio"));
    }
    if (trouble.framesDropped != 0) {
        parts.push_back(counted(trouble.framesDropped, "frame dropped", "frames dropped",
                                "the tracker fell behind the model"));
    }
    if (trouble.beatsDropped != 0) {
        parts.push_back(counted(trouble.beatsDropped, "beat dropped", "beats dropped",
                                "the outputs fell behind the tracker"));
    }
    if (trouble.resyncs != 0) {
        parts.push_back(counted(trouble.resyncs, "driver resync", "driver resyncs",
                                "the interface lost its place for a moment"));
    }
    if (trouble.samplesRepaired != 0) {
        parts.push_back(counted(trouble.samplesRepaired, "sample", "samples",
                                "not a number, heard as silence"));
    }
    window_->set_input_trouble(shared(joined(parts)));
}

void WindowController::toggleLinkPeers() {
    if (linkPeersShown_) {
        linkPeersShown_ = false;
        linkPeers_.close();
        peerModel_->clear();
    } else {
        std::string problem;
        if (!linkPeers_.open(problem)) {
            // On the Link row as well as the status line, until the list is asked for again or
            // opens: a port that would not bind is said where the button that needed it is.
            linkPeersProblem_ = "cannot list peers: " + problem;
            setStatus("Link peers: " + problem, true);
            publishOutputs();
            return;
        }
        linkPeersShown_ = true;
    }
    linkPeersProblem_.clear();
    window_->set_link_peers_shown(linkPeersShown_);
    publishLinkPeers();
}

void WindowController::toggleFold(int section) {
    if (section != 0 && section != 1) {
        return;
    }
    // What is typed into an output row is applied first, as every action here does (see
    // `applyDrafts`): the click on the arrow took the keyboard from the box, and the box's own
    // commit comes a turn of the event loop later.
    applyDrafts();
    const auto at = static_cast<std::size_t>(section);
    const bool folding =
        section == 0 ? !window_->get_inputs_folded() : !window_->get_outputs_folded();
    slint::Window& handle = window_->window();
    if (handle.is_maximized() || handle.is_fullscreen()) {
        if (section == 0) {
            window_->set_inputs_folded(folding);
        } else {
            window_->set_outputs_folded(folding);
        }
        foldTaken_[at] = 0.0f; // the operator's size, not this class's to change
        openGrew_[at] = -1.0f;
        return;
    }
    const float width = window_->get_shown_width();
    const float height = window_->get_shown_height();
    const float next = refold(at, folding, width, height);
    if (next != height) {
        handle.set_size(slint::LogicalSize({width, next}));
    }
}

float WindowController::refold(std::size_t at, bool folding, float width, float height) {
    // How far the scrolling part is taller than its content needs, before the change: the
    // height the trace has stretched into, which opening a section takes first.
    const float spare = window_->get_body_spare();
    // What the fold takes off the content, or gives back: its least height either side of the
    // change. Read straight after setting the property, since Slint works a layout out when it is
    // read — which is also what makes `fold-keep` below the new layout's and not the old one's.
    const float before = window_->get_content_least();
    if (at == 0) {
        window_->set_inputs_folded(folding);
    } else {
        window_->set_outputs_folded(folding);
    }
    const float after = window_->get_content_least();
    if (folding) {
        // Shorter by what opening the section made the window taller, when that is known — what
        // it took from the trace goes back to the trace — and otherwise by all that was folded.
        // But the lowest folded heading, and the arrow that opens it again, stays in sight above
        // what is pinned, and the window keeps its own minimum.
        const float give = openGrew_[at] >= 0.0f ? openGrew_[at] : before - after;
        const float keep = window_->get_fold_keep() + window_->get_pinned_height();
        const float next = std::min(height, std::max({kMainWindowMinHeight, height - give, keep}));
        foldTaken_[at] = height - next;
        openGrew_[at] = -1.0f;
        return next;
    }
    // The section's height comes out of the trace's spare first: a window made taller than its
    // content lends it, and does not grow. The window grows only by what is left — never by more
    // than the fold took off it, no taller than the screen has room for, and never shorter than
    // it is, for a window already dragged taller than that.
    const float grow = std::min(std::max(0.0f, (after - before) - spare), foldTaken_[at]);
    const float next =
        grow > 0.0f ? std::max(height, fitToScreen({width, height + grow}).height) : height;
    foldTaken_[at] = 0.0f;
    openGrew_[at] = next - height;
    return next;
}

void WindowController::publishLinkPeers() {
    if (!linkPeersShown_) {
        return;
    }
    linkPeers_.poll(nowSeconds());
    std::vector<LinkPeer> rows;
    for (const output::LinkPeer& peer : linkPeers_.peers()) {
        std::string addresses;
        for (const std::string& address : peer.addresses) {
            addresses += (addresses.empty() ? "" : ", ") + address;
        }
        rows.push_back(LinkPeer{shared(addresses),
                                shared(peer.bpm > 0.0 ? fixed(peer.bpm, 2) + " BPM" : "—"),
                                peer.sameSession,
                                shared(!peer.playing   ? ""
                                       : *peer.playing ? "playing"
                                                       : "stopped")});
    }
    // In place, so a list that has not changed is not rebuilt thirty times a second.
    writeRows(*peerModel_, rows);
}

void WindowController::editTarget(int index, const std::string& name, const std::string& address) {
    if (index < 0 || static_cast<std::size_t>(index) >= targetDrafts_.size()) {
        return;
    }
    OutputRow& row = targetDrafts_[static_cast<std::size_t>(index)];
    row.name = shared(name);
    row.address = shared(address);
    // The boxes that edit the two halves of that address, so a whole destination arriving
    // this way — a pasted line, a settings file — is shown in the fields it is made of.
    splitAddress(row, deviceNames_);
    // Deliberately no `applyTargets` and no `publishTargetRows`: this is one keystroke.
    // Applying would rebuild a socket per character, and publishing would re-evaluate the
    // `text:` binding of the box the operator is inside.
}

void WindowController::acceptTarget(int index, const std::string& name,
                                    const std::string& address) {
    editTarget(index, name, address);
    applyTargets();
}

void WindowController::setTargetName(int index, const std::string& name, bool apply) {
    if (index < 0 || static_cast<std::size_t>(index) >= targetDrafts_.size()) {
        return;
    }
    targetDrafts_[static_cast<std::size_t>(index)].name = shared(name);
    if (apply) {
        applyTargets();
    } else {
        draftsPending_ = true;
    }
}

void WindowController::setTargetHost(int index, const std::string& host, bool apply) {
    if (index < 0 || static_cast<std::size_t>(index) >= targetDrafts_.size()) {
        return;
    }
    OutputRow& row = targetDrafts_[static_cast<std::size_t>(index)];
    row.host = shared(host);
    row.address = shared(addressOf(row, deviceNames_));
    if (apply) {
        applyTargets();
    } else {
        draftsPending_ = true;
    }
}

void WindowController::setTargetPort(int index, const std::string& port, bool apply) {
    if (index < 0 || static_cast<std::size_t>(index) >= targetDrafts_.size()) {
        return;
    }
    OutputRow& row = targetDrafts_[static_cast<std::size_t>(index)];
    row.port = shared(port);
    row.address = shared(addressOf(row, deviceNames_));
    if (apply) {
        applyTargets();
    } else {
        draftsPending_ = true;
    }
}

void WindowController::setTargetKind(int index, int kind) {
    if (index < 0 || static_cast<std::size_t>(index) >= targetDrafts_.size()) {
        return;
    }
    OutputRow& row = targetDrafts_[static_cast<std::size_t>(index)];
    // Link is not a kind a row can be switched to or from: there is one, always first.
    constexpr int link = static_cast<int>(output::OutputTarget::Kind::Link);
    if (row.kind_index == link || kind < 0 || kind >= link) {
        return;
    }
    if (row.kind_index == kind) {
        return; // the kind the row already is: nothing changes
    }
    const bool wasArtNet = row.kind_index == static_cast<int>(output::OutputTarget::Kind::ArtNet);
    row.kind_index = kind;
    // Art-Net has one port and everybody uses it. A row switched to it while holding 7000 —
    // an OSC port an operator typed, or the default a new row is born with — would be a node
    // that never answers, and the reason would be a number they had no reason to look at. So
    // the conventional port is put in when the kind is picked, and put back when it is not.
    if (kind == static_cast<int>(output::OutputTarget::Kind::ArtNet)) {
        row.port = shared(std::to_string(dmx::kArtNetPort));
    } else if (wasArtNet) {
        row.port = shared(std::to_string(newTargetPort_));
    }
    // A row switched to MIDI has no device picked yet, and one switched back to OSC keeps
    // whatever host and port it had — so `addressOf` gives an empty destination for the
    // first and the old one back for the second. Empty is how `applyTargets` spells "still
    // being filled in", so switching kind never raises an error about an unfinished row.
    row.address = shared(addressOf(row, deviceNames_));
    // Applied at once, unlike a keystroke: picking from a list is a finished decision, and
    // the row has to redraw as the other kind either way.
    applyTargets();
}

void WindowController::setTargetDevice(int index, int device) {
    if (index < 0 || static_cast<std::size_t>(index) >= targetDrafts_.size()) {
        return;
    }
    OutputRow& row = targetDrafts_[static_cast<std::size_t>(index)];
    row.device_index = device;
    // A device picked on a row that asks for one — MIDI or a MIDI clock — and made MIDI when
    // it did not, which is the only other kind with a device.
    if (row.kind_index != static_cast<int>(output::OutputTarget::Kind::MidiClock)) {
        row.kind_index = static_cast<int>(output::OutputTarget::Kind::Midi);
    }
    row.address = shared(addressOf(row, deviceNames_));
    applyTargets();
}

void WindowController::addTarget() {
    OutputRow row{};
    row.enabled = true;
    // A destination on this machine at the conventional port, rather than the blank row this
    // used to add. A blank row applies nothing, so the target did not exist until the whole
    // address had been typed — and a rule cannot be routed to a target that is not there
    // yet, which is the wrong way round for somebody building a rig. This one is a working
    // target from the moment it appears; both boxes are then edited like any other.
    row.kind_index = 0;
    row.host = shared("127.0.0.1");
    row.port = shared(std::to_string(newTargetPort_));
    row.address = shared(addressOf(row, deviceNames_));
    // Its id from the moment it exists, so a rule can be routed to it before it is renamed and
    // stays routed after. Checked against the outputs running now as well as the rows, since a
    // row being filled in has not reached the runner yet.
    std::vector<output::OutputTarget> known = runner_.snapshot().outputs;
    for (const OutputRow& other : targetDrafts_) {
        output::OutputTarget holder;
        holder.id = std::string(other.id);
        known.push_back(std::move(holder));
    }
    row.id = shared(output::newOutputId(known));
    targetDrafts_.push_back(row);
    // Anything already typed into the rows above survives because `editTarget` kept it here.
    applyTargets();
}

std::string WindowController::applyRig(const RulesController::RigSetup& setup) {
    // **A fixture import half done in the patch editor is dropped by a new patch** — said first,
    // and ADD pressed again goes on. It went without a word.
    if (patch_.importing() && !setup.goAhead) {
        return "Adding drops the fixture import half done in the patch editor. Finish it there "
               "first, or add again to drop it.";
    }
    // The patch, as an import lays one: the runner, the patch editor and the rule editor.
    fixtures_ = setup.patch;
    runner_.post(output::OutputCommand::patch(fixtures_));
    patch_.setFixtures(fixtures_, library_);
    editor_.setPatch(fixtures_);

    // An Art-Net output to Liberation — one already there, switched on, or a new one — and Link,
    // which Liberation's tempo follows. Whatever is being typed into the outputs goes first.
    applyDrafts();
    constexpr int artNet = static_cast<int>(output::OutputTarget::Kind::ArtNet);
    constexpr int link = static_cast<int>(output::OutputTarget::Kind::Link);
    bool found = false;
    for (OutputRow& row : targetDrafts_) {
        if (row.kind_index == artNet && std::string(row.host) == setup.artNetHost &&
            readPort(std::string(row.port)) == static_cast<int>(setup.artNetPort)) {
            row.enabled = true;
            found = true;
        }
        if (row.kind_index == link) {
            row.enabled = true;
        }
    }
    if (!found) {
        OutputRow row{};
        row.enabled = true;
        row.kind_index = artNet;
        row.name = shared("Liberation");
        row.host = shared(setup.artNetHost);
        row.port = shared(std::to_string(setup.artNetPort));
        row.address = shared(addressOf(row, deviceNames_));
        std::vector<output::OutputTarget> known = runner_.snapshot().outputs;
        for (const OutputRow& other : targetDrafts_) {
            output::OutputTarget holder;
            holder.id = std::string(other.id);
            known.push_back(std::move(holder));
        }
        row.id = shared(output::newOutputId(known));
        targetDrafts_.push_back(row);
    }
    applyTargets();
    return {};
}

void WindowController::removeTarget(int index) {
    if (index < 0 || static_cast<std::size_t>(index) >= targetDrafts_.size() ||
        targetDrafts_[static_cast<std::size_t>(index)].kind_index ==
            static_cast<int>(output::OutputTarget::Kind::Link)) {
        return; // the Link row is switched off, never removed
    }
    const auto at = static_cast<std::size_t>(index);
    targetDrafts_.erase(targetDrafts_.begin() + index);
    // **That row's element, and no other.** Left to `writeRows`, the list was rewritten in place
    // and the *last* element went — so every element below this one was handed the output below
    // it. A box being typed into on one of them commits when it loses the keyboard, a turn of the
    // event loop after this click, by its index: into the next output down. Erased here, each
    // element goes on holding its own output, its index moves up with it, and what it was typed
    // for is what it commits to.
    if (at < targetModel_->row_count()) {
        targetModel_->erase(at);
    }
    applyTargets();
}

void WindowController::setTargetEnabled(int index, bool on) {
    if (index < 0 || static_cast<std::size_t>(index) >= targetDrafts_.size()) {
        return;
    }
    targetDrafts_[static_cast<std::size_t>(index)].enabled = on;
    applyTargets();
}

void WindowController::setTargetNamespace(int index, bool on) {
    if (index < 0 || static_cast<std::size_t>(index) >= targetDrafts_.size()) {
        return;
    }
    targetDrafts_[static_cast<std::size_t>(index)].sends_namespace = on;
    applyTargets();
}

void WindowController::setAllNamespace(bool on) {
    for (OutputRow& row : targetDrafts_) {
        if (row.kind_index == static_cast<int>(output::OutputTarget::Kind::Osc)) {
            row.sends_namespace = on;
        }
    }
    applyTargets();
}

void WindowController::applyDrafts() {
    if (draftsPending_) {
        applyTargets();
    }
    // The OSC control port's box, which commits only when finished with — a socket reopened on
    // every digit would be no use — and so was not finished by anything but itself.
    if (oscPortTyped_) {
        const std::string typed = std::move(*oscPortTyped_);
        oscPortTyped_.reset();
        setOscControlPort(readPort(typed));
    }
    // And remote setup's list of senders, for the same reason.
    if (remoteFromTyped_) {
        const std::string typed = std::move(*remoteFromTyped_);
        remoteFromTyped_.reset();
        setRemoteFrom(typed);
    }
}

void WindowController::setTargetDelay(int index, float ms) {
    if (index < 0 || static_cast<std::size_t>(index) >= targetDrafts_.size()) {
        return;
    }
    const float clamped =
        std::clamp(ms, static_cast<float>(output::kMinOutputDelaySeconds * 1000.0),
                   static_cast<float>(output::kMaxOutputDelaySeconds * 1000.0));
    OutputRow& draft = targetDrafts_[static_cast<std::size_t>(index)];
    if (draft.delay_ms == clamped) {
        return; // the slider resending where it already is; see the fold sliders
    }
    draft.delay_ms = clamped;
    // Applied as it moves, so the offset can be found by ear — as the delay alone, by the
    // output's id. A whole target list per pixel of the drag re-applied every output, flushed
    // what was held for the others and, before that, rebuilt every sender.
    // A row that is not an output yet — still being typed — has nothing to move, and goes the
    // long way when it becomes one.
    const std::string id(draft.id);
    // **Only with nothing else waiting.** A name, a host or a port typed and not yet committed
    // went into the rows with the delay (`publishTargetRows`), so the box's own commit, a turn
    // later, found nothing changed — and what was typed was never applied. With such a draft
    // waiting, the whole list goes, this delay with it; the drag after it is the fast path again.
    if (!draftsPending_ && !id.empty() &&
        output::findTarget(runner_.snapshot().outputs, id) != nullptr) {
        runner_.post(output::OutputCommand::outputDelay(id, static_cast<double>(clamped) / 1000.0));
        publishTargetRows();
        publishOutputs();
        return;
    }
    applyTargets();
}

void WindowController::setTargetDelayTyped(int index, const std::string& text) {
    if (index < 0 || static_cast<std::size_t>(index) >= targetDrafts_.size()) {
        return;
    }
    const std::optional<double> ms = readMilliseconds(text);
    if (!ms) {
        setStatus("\"" + text + "\" is not a number of milliseconds, so the delay was left at " +
                      std::to_string(static_cast<int>(
                          std::lround(targetDrafts_[static_cast<std::size_t>(index)].delay_ms))) +
                      " ms.",
                  true);
        return;
    }
    setTargetDelay(index, static_cast<float>(*ms));
    // The same row again even when nothing moved, so a number typed past the end of the range
    // comes back as the end of the range rather than as what was typed.
    publishTargetRows();
}

void WindowController::setOscTargets(const std::string& text) {
    // The whole rig as one piece of text, which is what a settings file's line looks like
    // and what somebody pastes. It arrives as a single draft and `applyTargets` splits it
    // into rows, which is the same path a pasted row takes — after the Link row, which a line
    // of destinations says nothing about.
    std::vector<OutputRow> kept;
    for (const OutputRow& draft : targetDrafts_) {
        if (draft.kind_index == static_cast<int>(output::OutputTarget::Kind::Link)) {
            kept.push_back(draft);
        }
    }
    OutputRow row{};
    row.address = shared(text);
    row.enabled = true;
    targetDrafts_ = std::move(kept);
    targetDrafts_.push_back(row);
    applyTargets();
}

void WindowController::applyTargets() {
    // The named targets. Each row is `host:port` or `midi Device` with the name in the
    // box beside it, and `output::parseOutputTarget` also takes the whole `name = address`
    // form — which is what a row holds when a line has been pasted into it.
    //
    // A row that will not parse is named on the status line and kept exactly as it was
    // typed; the rest are still applied. An operator halfway through an address must not
    // lose the outputs that already worked.
    draftsPending_ = false;
    std::vector<OutputRow> rows;
    std::vector<output::OutputTarget> targets;
    std::string bad;
    std::map<std::string, std::string> typed;
    // **A row that is not an address goes on as it last was.** A port mistyped as "70o0" stopped a
    // working output on the spot, with the row still ticked, and three seconds later the settings
    // were saved without it — its delay and the id every rule is routed by gone with it.
    const auto unfinished = [&](const OutputRow& draft) {
        const std::string id(draft.id);
        const output::OutputTarget* const before = output::findTarget(appliedTargets_, id);
        std::string why = rowTrouble(draft);
        if (before != nullptr) {
            output::OutputTarget kept = *before;
            if (!std::string(draft.name).empty()) {
                kept.name = std::string(draft.name);
            }
            kept.enabled = draft.enabled;
            kept.delaySeconds = static_cast<double>(draft.delay_ms) / 1000.0;
            if (kept.kind == output::OutputTarget::Kind::Osc) {
                kept.sendsNamespace = draft.sends_namespace;
            }
            why +=
                draft.enabled ? ": still sending to " + whereTo(kept) : ": it was " + whereTo(kept);
            targets.push_back(std::move(kept));
        }
        if (before != nullptr || !std::string(draft.address).empty()) {
            // On the status line too when something was typed; a row being filled in says it
            // itself.
            if (bad.empty() && !std::string(draft.address).empty()) {
                bad = (std::string(draft.name).empty() ? std::string{}
                                                       : std::string(draft.name) + ": ") +
                      why;
            }
            typed[id] = std::move(why);
        }
        rows.push_back(draft);
    };
    for (const OutputRow& draft : targetDrafts_) {
        const std::string name(draft.name);
        const std::string address(draft.address);
        const std::vector<std::string_view> parts = splitTargets(address);
        if (parts.empty()) {
            // A row just added, with nothing sent for it — or one whose address has been cleared.
            unfinished(draft);
            continue;
        }

        std::vector<output::OutputTarget> parsed;
        for (const std::string_view part : parts) {
            output::OutputTarget target;
            if (!output::parseOutputTarget(part, target)) {
                parsed.clear();
                break;
            }
            parsed.push_back(std::move(target));
        }
        if (parsed.empty()) {
            unfinished(draft);
            continue;
        }

        for (std::size_t i = 0; i < parsed.size(); ++i) {
            output::OutputTarget& target = parsed[i];
            // The name box wins over a name inside the address, but only for the row it
            // belongs to: the rest of a pasted line brought its own names.
            if (i == 0 && !name.empty()) {
                target.name = name;
            }
            // And the row's id, which is what keeps it the same output whatever is typed into
            // it. A line pasted into a row brings the rest of its targets with their own ids,
            // or none, and those are given one below.
            if (i == 0 && !std::string(draft.id).empty()) {
                target.id = std::string(draft.id);
            }
            // Both have to agree: the switch is the row's, and "off " in front of a pasted
            // address is that line saying the same thing.
            target.enabled = target.enabled && draft.enabled;
            // Takt4's own messages: the row's, or "global" in a pasted line. The box never holds
            // the word — `formatOutputAddress` does not write it — so a row that was typed keeps
            // what the heading's list gave it.
            if (target.kind == output::OutputTarget::Kind::Osc) {
                target.sendsNamespace = target.sendsNamespace || draft.sends_namespace;
            }
            // The slider owns the row's offset, because `formatOutputAddress` never writes one
            // into the address box — so an offset coming back from the parse can only be one a
            // person just typed or pasted, and that is them saying it outright.
            //
            // Exactly zero, not "not positive": an offset can be negative now, and a pasted
            // `-300ms` is as deliberate as a pasted `+300ms`.
            if (i == 0 && target.delaySeconds == 0.0) {
                target.delaySeconds = static_cast<double>(draft.delay_ms) / 1000.0;
            }
            // An id for one that came without, and a fresh one for a line pasted twice — before
            // the row is built from it, so the row holds the id the runner is given.
            if (target.id.empty() || output::findTarget(targets, target.id) != nullptr) {
                target.id = output::newOutputId(targets);
            }
            rows.push_back(rowOf(target, deviceNames_));
            targets.push_back(std::move(target));
        }
    }

    // Two targets with one name route fine — rules hold ids — but are two rows nobody can
    // tell apart in the rule editor's list. Said, so the operator can rename one.
    std::string duplicate;
    for (std::size_t i = 0; i < targets.size() && duplicate.empty(); ++i) {
        for (std::size_t j = i + 1; j < targets.size(); ++j) {
            if (targets[i].name == targets[j].name) {
                duplicate = targets[i].name;
                break;
            }
        }
    }

    // **Exactly one Link output, first**, whatever the rows said — a pasted rig with none, or
    // with a second. One that was missing comes back switched as Link is now.
    const bool linkBefore = runner_.snapshot().link;
    if (output::ensureLinkOutput(targets, linkBefore)) {
        std::vector<OutputRow> ordered;
        for (const output::OutputTarget& target : targets) {
            ordered.push_back(rowOf(target, deviceNames_));
        }
        // The unfinished rows, which are not targets yet, after them as they were.
        for (const OutputRow& row : rows) {
            if (std::string(row.address).empty() ||
                !output::findTarget(targets, std::string(row.id))) {
                if (row.kind_index != static_cast<int>(output::OutputTarget::Kind::Link)) {
                    ordered.push_back(row);
                }
            }
        }
        rows = std::move(ordered);
    }
    // A device a row names that the list does not have yet — typed, pasted — goes on it as not
    // plugged in, and the rows find their places in the new list.
    const bool listed = listDevicesFor(targets);
    if (listed) {
        placeDevices(rows);
    }
    targetDrafts_ = std::move(rows);
    if (listed) {
        publishPortLists();
    }
    appliedTargets_ = targets;
    typedProblems_ = std::move(typed);
    // Waited for, so an output that will not open is said now — the runner runs for the
    // application's whole life, so a plain `post` is always answered a round later. When even
    // the wait runs out, `tick` is what notices the answer; see `outputErrorShown_`.
    const std::optional<std::string> answer =
        runner_.postAndWait(output::OutputCommand::outputs(targets));
    const std::string error = answer.value_or(std::string{});
    if (answer) {
        outputErrorShown_ = error;
    }
    outputComplaint_.clear();
    if (!bad.empty()) {
        outputComplaint_ = "outputs: " + bad + ".";
    } else if (!duplicate.empty()) {
        outputComplaint_ = "outputs: two are called \"" + duplicate +
                           "\". Rename one so the rule editor can tell them apart.";
    }
    // And what could not be opened: a MIDI device that is not on this machine. The rest of the rig
    // is still sending; what failed is one output, and the whole point is that they are separate.
    outputProblemsShown_.clear();
    for (const output::Transports::Problem& problem : runner_.snapshot().outputProblems) {
        outputProblemsShown_.push_back(problem.text);
    }
    const bool hadTrouble = !line_.troubleText(StatusLine::Trouble::Outputs).empty();
    if (!sayOutputTrouble(error) && hadTrouble && !line_.lastWasError()) {
        // **Only the outputs' own complaint is taken down**: anything else the line says is about
        // something else, and stays.
        if (running()) {
            setStatus("Every output is open.", false);
        } else {
            sayHowToStart();
        }
    }
    publishTargetRows();
    publishOutputs();
}

void WindowController::refreshLateNotes() {
    // Only for the tracker's own beats: a prediction is what an early cue rides on. (A followed
    // source's beats are its grid's own, sent as far ahead as it likes.) Judged at the tempo of
    // the last lock, held while the lock is lost for a moment — a note that came and went with
    // the lock moved every row under it — and let go of when nothing is listened to.
    const tracking::TempoState state = tracker_.engine().state();
    const audio::InputStream* stream = tracker_.stream();
    if (!tracker_.running() || following() || stream == nullptr) {
        lateBpm_ = 0.0;
    } else if (state.locked) {
        lateBpm_ = state.bpm;
    }
    const bool judged = lateBpm_ > 0.0;
    double heardAfter = 0.0;
    if (judged) {
        heardAfter = stream->inputLatencySeconds() +
                     static_cast<double>(stream->resamplerDelayFrames()) / stream->sampleRate() +
                     0.040; // the centred framing (`latencyLine`)
    }
    std::map<std::string, std::string> late;
    for (const OutputRow& row : targetDrafts_) {
        const std::string note =
            judged ? lateNote(static_cast<double>(row.delay_ms) / 1000.0, lateBpm_, heardAfter)
                   : std::string{};
        if (!note.empty()) {
            late.emplace(std::string(row.id), note);
        }
    }
    if (late != rowLate_) {
        rowLate_ = std::move(late);
        publishTargetRows();
    }
}

void WindowController::publishTargetRows() {
    // In place. `applyTargets` calls this, and `setTargetDelay` calls `applyTargets` on every
    // step of a drag — so replacing the model here destroyed and rebuilt the very slider the
    // pointer was holding, and the drag ended on the first pixel of movement. See `writeRows`.
    //
    // **And never a row built again for what it shows.** Every control on a row follows its row
    // whatever happens to the rows — none of them sets its own value (weltformat.slint) — so a
    // row rewritten in place is a row that shows its new data, and a row built again would only
    // take away the box the operator is typing in or the list they have open: an element somebody
    // is holding is never destroyed.
    //
    // Each row's reason for reaching nothing goes in with it — `rowProblems_`, by id, since the
    // drafts are rebuilt from the targets by every apply: a line of text under the row.
    int on = 0;
    int failing = 0;
    for (OutputRow& row : targetDrafts_) {
        // What is wrong with what is typed first: nothing else can be put right before it.
        const auto wrong = typedProblems_.find(std::string(row.id));
        const auto found = rowProblems_.find(std::string(row.id));
        row.problem = shared(wrong != typedProblems_.end() ? wrong->second
                             : found == rowProblems_.end() ? std::string{}
                                                           : found->second);
        row.armed = outputArmed_.is(std::string(row.id));
        const auto late = rowLate_.find(std::string(row.id));
        row.late = shared(late == rowLate_.end() ? std::string{} : late->second);
        on += row.enabled ? 1 : 0;
        failing += row.problem.empty() ? 0 : 1;
    }
    writeRows(*targetModel_, targetDrafts_);
    // For the line the Outputs heading reads while the section is folded, which a fold must not
    // leave saying all is well while a row below it is reaching nothing.
    window_->set_outputs_on(on);
    window_->set_outputs_failing(failing);
    // And what its "/takt4 global messages to" box says.
    publishGlobalMessages(*window_, targetDrafts_);
}

void WindowController::pickMidiControlPort(int index) {
    const auto port = static_cast<std::size_t>(index);
    const std::vector<std::string> choices = midiInputChoices();
    setMidiControlPort(index <= 0 || port > choices.size() ? std::string{} : choices[port - 1]);
}

void WindowController::setMidiControlPort(const std::string& name) {
    // The bindings survive this: `setPort` keeps them, because an operator moving from
    // one controller to another is not asking to forget what they learned.
    control_.setPort(name);
    midiControlProblem_.clear();
    midiControlRetryAt_ = -1.0;
    // A port asked for that is not on the machine is one of the picker's choices from here.
    publishMidiInputList();
    if (!name.empty()) {
        try {
            control_.start();
            setStatus("Control input on " + control_.portName() +
                          ". Pick an action, press LEARN, then press the control.",
                      false);
        } catch (const std::exception& e) {
            // The port list is what the machine offered when the window opened; a
            // controller unplugged since then lands here, and saying so is the whole
            // reason `start()` throws rather than quietly listening to nothing. And it goes on
            // being said on the input's own line, and tried again every few seconds, so a
            // controller plugged back in — or let go of by the program that had it — is picked
            // up without anybody having to find this dropdown again.
            midiControlProblem_ = midiControlProblem(name);
            midiControlRetryAt_ = nowSeconds() + controlRetrySeconds_;
            setStatus(e.what(), true);
        }
    }
    publishControl();
}

void WindowController::openEditor() {
    editor_.show();
}

namespace {

std::string_view textOf(std::span<const std::byte> bytes) {
    return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}

#if !defined(_WIN32)
/// Hands a file or an address to the desktop's own opener — `open` on macOS, `xdg-open`
/// elsewhere — as a double click in the file manager would. Not waited for on this thread: an
/// opener can take its time, and the window must go on drawing; a thread of its own reaps it.
/// True when the opener started, which is as much as can be known without waiting.
bool openWithDesktop(const std::string& target) {
#if defined(__APPLE__)
    std::string program = "open";
#else
    std::string program = "xdg-open";
#endif
    std::string argument = target;
    std::vector<char*> argv{program.data(), argument.data(), nullptr};
    pid_t started = -1;
    if (::posix_spawnp(&started, program.c_str(), nullptr, nullptr, argv.data(), environ) != 0) {
        return false;
    }
    std::thread([started] {
        int status = 0;
        (void)::waitpid(started, &status, 0);
    }).detach();
    return true;
}
#endif

/// The machine's own viewer for a text file. **Never in a test process**: on 2026-10-08 a test
/// whose click sweep crossed the About box's two OPEN buttons, with no file opener of its own,
/// opened the licence in the rig's text editor once per click — 140 Notepad++ windows, until the
/// desktop ran out of window resources and froze. A test that wants to see the opening sets its
/// own opener (`setFileOpener`); one that forgets it now opens nothing.
bool openInViewer(const std::filesystem::path& path) {
    if (sandbox::active()) {
        return false;
    }
#if defined(_WIN32)
    const auto result = reinterpret_cast<std::intptr_t>(
        ShellExecuteW(nullptr, L"open", path.c_str(), nullptr, nullptr, SW_SHOWNORMAL));
    return result > 32; // ShellExecute's own convention: anything above 32 is success
#else
    return openWithDesktop(path.string());
#endif
}

/// Where takt4's source is, as the About box links to it.
constexpr const char* kSourceAddress = "https://github.com/Fohdeesha/takt4";

/// The machine's browser at `address`. Never in a test process: a click sweep over the About box
/// would otherwise open one on the rig's desktop (see `sandbox::active`).
bool openInBrowser(const std::string& address) {
    if (sandbox::active()) {
        return false;
    }
#if defined(_WIN32)
    const std::wstring wide(address.begin(), address.end()); // an address is ASCII
    const auto result = reinterpret_cast<std::intptr_t>(
        ShellExecuteW(nullptr, L"open", wide.c_str(), nullptr, nullptr, SW_SHOWNORMAL));
    return result > 32;
#else
    return openWithDesktop(address);
#endif
}

} // namespace

void WindowController::openAbout() {
    if (!about_) {
        about_ = AboutWindow::create();
        AboutWindow& about = **about_;
        about.set_version(slint::SharedString(versionLabel(buildInfo())));
        about.on_source_opened([this] {
            const bool opened =
                openLink_ ? openLink_(kSourceAddress) : openInBrowser(kSourceAddress);
            // Said where the click was, as the licence buttons say where their file went.
            (*about_)->set_opened(slint::SharedString(
                opened ? std::string()
                       : std::string("No browser opened. The source is at ") + kSourceAddress));
        });
        about.on_licence_opened(
            [this] { (void)openEmbeddedText("takt4-LICENSE.txt", textOf(assets::licence())); });
        about.on_notices_opened([this] {
            (void)openEmbeddedText("takt4-THIRD-PARTY-NOTICES.txt", textOf(assets::notices()));
        });
        about.on_closed([this] { (*about_)->hide(); });
        // The size it was drawn for, before the first show — Slint opens a window at its
        // content's minimum otherwise.
        const LogicalExtent opening = fitToScreen({kAboutWindowWidth, kAboutWindowHeight});
        about.window().set_size(slint::LogicalSize({opening.width, opening.height}));
    }
    (*about_)->show();
    // Forward, if it was already open behind this one — see `RulesController::show`.
    (void)bringWindowToFront("About takt4");
}

std::filesystem::path WindowController::openEmbeddedText(const std::string& name,
                                                         std::string_view text) {
    std::error_code code;
    // `%TEMP%\takt4`, or a test process's own folder — see `settings::scratchDirectory`.
    const std::filesystem::path folder = settings::scratchDirectory();
    std::filesystem::create_directories(folder, code);
    const std::filesystem::path path = folder / name;
    {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        out.write(text.data(), static_cast<std::streamsize>(text.size()));
        if (!out) {
            if (about_) {
                (*about_)->set_opened(slint::SharedString("Could not write " + io::pathText(path)));
            }
            return {};
        }
    }
    const bool opened = openFile_ ? openFile_(path) : openInViewer(path);
    if (about_) {
        (*about_)->set_opened(slint::SharedString(
            opened ? "Opened " + io::pathText(path)
                   : "Written to " + io::pathText(path) + " — open it in any text viewer"));
    }
    return path;
}

void WindowController::openEventLog() {
    const std::filesystem::path& file = eventLog_.file();
    if (!(openFile_ ? openFile_(file) : openInViewer(file))) {
        setStatus("Could not open " + io::pathText(file) + ".", true);
    }
}

void WindowController::engagePanic() {
    // Waited for — a round, a millisecond — so the button is drawn lit, and RELEASE is drawn
    // beside it, by the press itself rather than by the next redraw: the runner is always
    // running, so a plain `post` has not been applied when `publishTriggers` reads it.
    (void)runner_.postAndWait(output::OutputCommand::panic(true));
    publishTriggers();
}

void WindowController::releasePanic() {
    (void)runner_.postAndWait(output::OutputCommand::panic(false));
    publishTriggers();
}

void WindowController::countRules() {
    const std::vector<const trigger::Rule::Config*> firing = firingRules(rules_, following());
    rulesNeedAudio_ = following() ? rulesNeedingAudio(rules_) : 0;
    // **And those that fire into nothing, by name**, with why: "active" they are not. It was a
    // count of messages since launch, which said neither which rule nor whether it was still so.
    constexpr std::size_t kNamed = 3;
    std::size_t nowhere = 0;
    std::string names;
    for (const trigger::Rule::Config* rule : firing) {
        const std::string why = rule_text::reachesNothing(*rule, snapshot_.outputs, fixtures_);
        if (why.empty()) {
            continue;
        }
        if (++nowhere <= kNamed) {
            names += (names.empty() ? "" : ", ") +
                     (rule->name.empty() ? std::string("(unnamed)") : rule->name) + " (" + why +
                     ")";
        }
    }
    rulesActive_ = static_cast<int>(firing.size() - nowhere);
    rulesNowhere_ =
        nowhere == 0 ? std::string()
                     : std::to_string(nowhere) + (nowhere == 1 ? " rule reaches" : " rules reach") +
                           " nothing: " + names +
                           (nowhere > kNamed ? " and " + std::to_string(nowhere - kNamed) + " more"
                                             : std::string());
}

void WindowController::setRules(std::vector<trigger::Rule::Config> rules) {
    rules_ = std::move(rules);
    countRules();
    // The editor's copy too, or it would go on showing the set it was built with — and the
    // next edit there would post that stale set back over this one.
    editor_.setRules(rules_);
    // The whole set, every time. A rule is small and the set is short, so there is no
    // reason for a finer command — and replacing wholesale is what a preset load does, so
    // the editor and the loader take one road rather than two. **Fresh**, because this is a
    // load — the launch and IMPORT — and not an edit: nothing of the set running before carries
    // over, however its ids match.
    runner_.post(output::OutputCommand::rules(rules_, /*fresh=*/true));

    // The rules' other policy: an invalid rule is *held* and refuses to fire, rather than being
    // refused on the way in. Nothing else would tell an operator, so this does — and it
    // counts rather than naming one, because a preset arriving with four broken rules
    // should not report only the first.
    std::size_t broken = 0;
    for (const trigger::Rule::Config& config : rules_) {
        if (!trigger::Rule(config).valid()) {
            ++broken;
        }
    }
    if (broken > 0) {
        setStatus(std::to_string(broken) + (broken == 1 ? " rule will not fire until it is fixed."
                                                        : " rules will not fire until fixed."),
                  true);
    }
}

void WindowController::setOscControlEnabled(bool on) {
    // What was asked for, before anything can fail: see `oscControlWanted_`.
    oscControlWanted_ = on;
    if (!on) {
        // Nothing wanted, so nothing is failing and nothing is to be tried again — whether or
        // not a socket was open. Unticking a port that would not bind has to take its red line
        // away with it.
        oscControlProblem_.clear();
        oscControlRetryAt_ = -1.0;
    }
    if (on == oscControl_.running()) {
        publishControl();
        return;
    }
    if (!on) {
        oscControl_.stop();
        setStatus("OSC control off.", false);
        publishControl();
        return;
    }

    // `start()` reads `config().enabled`, so the flag has to be set before it is called —
    // and a port that is taken throws out of `start()` rather than out of the thread, which
    // is the whole reason it throws at all.
    control::OscControl::Config config = oscControl_.config();
    config.enabled = true;
    oscControl_.setConfig(config);
    try {
        oscControl_.start();
        oscControlProblem_.clear();
        oscControlRetryAt_ = -1.0;
        setStatus("OSC control listening on " + std::to_string(oscControl_.port()) +
                      (config.localOnly ? " (this machine only)." : " (any address)."),
                  false);
    } catch (const std::exception& e) {
        // A port another application already has. Saying so is the point: a control
        // surface that silently does nothing is worse than one that will not start. **And
        // going on saying so**, on the line itself: the status line said it once and the next
        // message wrote it away, and the tick box went back to empty as if it had never been
        // asked for — while the saved settings still asked for it. It is tried again every few
        // seconds, so a port the other program lets go of is picked up without a hand on it.
        config.enabled = false;
        oscControl_.setConfig(config);
        oscControlProblem_ = oscControlProblem(e);
        oscControlRetryAt_ = nowSeconds() + controlRetrySeconds_;
        setStatus(e.what(), true);
    }
    publishControl();
}

void WindowController::setOscControlPort(int port) {
    if (port < 0 || port > 65535) {
        setStatus("A port is 0 to 65535; 0 asks for any free one.", true);
        publishControl();
        return;
    }
    control::OscControl::Config config = oscControl_.config();
    if (config.port == static_cast<std::uint16_t>(port)) {
        return;
    }
    const std::uint16_t previousPort = oscControl_.config().port;
    config.port = static_cast<std::uint16_t>(port);

    // A socket is bound at `start()`, so changing the port means going round again — but
    // only if it was listening. Editing the number while it is off is just editing a
    // number, and must not open a socket nobody asked for.
    const bool wasRunning = oscControl_.running();
    oscControl_.stop();
    config.enabled = false;
    oscControl_.setConfig(config);
    // Wanted but not listening — its port was taken at launch — is a new number to try too:
    // that is usually why the operator is changing it.
    if (!wasRunning && !oscControlWanted_) {
        publishControl();
        return;
    }
    setOscControlEnabled(true);
    if (oscControl_.running() || !wasRunning) {
        return;
    }
    // **The new port would not bind, so the old one comes back.** This closed the working socket
    // first and then tried the new number, so a typo — or a port another program has — left a
    // Stream Deck with no one listening, mid-show. What `setOscControlEnabled` said about the new
    // port is kept; this adds where it still is.
    const std::string refusal(window_->get_status());
    config.port = previousPort;
    oscControl_.setConfig(config);
    setOscControlEnabled(true);
    if (oscControl_.running()) {
        setStatus(refusal + " Still listening on " + std::to_string(oscControl_.port()) + ".",
                  true);
    }
    publishControl();
}

void WindowController::setOscControlNetwork(bool allowNetwork) {
    control::OscControl::Config config = oscControl_.config();
    if (config.localOnly == !allowNetwork) {
        return;
    }
    const bool wasLocalOnly = config.localOnly;
    config.localOnly = !allowNetwork;
    const bool wasRunning = oscControl_.running();
    oscControl_.stop();
    config.enabled = false;
    oscControl_.setConfig(config);
    if (!wasRunning) {
        publishControl();
        return;
    }
    setOscControlEnabled(true);
    if (oscControl_.running()) {
        return;
    }
    // **The new address would not bind, so the old one comes back**, as a port that would not
    // does (`setOscControlPort`). This closed the working socket first and then tried every
    // address — which another program holding the port on any one address refuses — and left a
    // Stream Deck with no one listening. What was said about the refusal is kept.
    const std::string refusal(window_->get_status());
    config.localOnly = wasLocalOnly;
    oscControl_.setConfig(config);
    setOscControlEnabled(true);
    if (oscControl_.running()) {
        setStatus(refusal + " Still listening on " + std::to_string(oscControl_.port()) +
                      (wasLocalOnly ? " (this machine only)." : " (any address)."),
                  true);
    }
    publishControl();
}

bool WindowController::learningHere() const {
    // The rule editor arms the same learn for a rule's own controls (its E); that one is the
    // editor's to show and to give up.
    const std::optional<control::ControlTarget> armed = control_.learning();
    return armed && !control::takesRuleId(armed->action);
}

void WindowController::pickLearnAction(int index) {
    if (index < 0 || static_cast<std::size_t>(index) >= learnActions_.size()) {
        return;
    }
    learnAction_ = index;
    // Changing what LEARN would bind while it is armed is a different intention, so the
    // arming does not carry over to it.
    if (learningHere()) {
        control_.cancelLearn();
    }
    publishControl();
}

void WindowController::toggleLearn() {
    if (learningHere()) {
        control_.cancelLearn();
    } else {
        // Over a learn the rule editor armed, if one is: the last LEARN pressed is the one meant.
        control_.learn(learnActions_[static_cast<std::size_t>(learnAction_)]);
    }
    publishControl();
}

void WindowController::forgetLearned() {
    const control::ControlAction action = learnActions_[static_cast<std::size_t>(learnAction_)];
    if (learningHere()) {
        control_.cancelLearn();
    }
    (void)control_.forget(action);
    publishControl();
}

void WindowController::publishControl(bool force) {
    // Two independent surfaces, published independently. **Not one function with two
    // halves**: the MIDI half returns early when no port is open, and an OSC half written
    // below that return was silently never published — caught by
    // `tests/ui/window_test.cpp`'s "opens only when asked", which found the port field
    // empty on a window whose socket was bound.
    publishMidiControl();
    publishOscControl(force);
}

void WindowController::publishMidiControl() {
    window_->set_control_on(control_.running());
    window_->set_learning(learningHere());
    window_->set_learn_action_index(learnAction_);
    // The picker follows the port rather than being the only record of it: it is written
    // from a settings file at startup and by `setMidiControlPort` from anywhere else, and
    // a ComboBox cannot be moved from outside by its value at all (Slint 11970). Found by the
    // rule the port is opened by, among the choices — a port not plugged in is one of them.
    const std::string& wanted = control_.config().port;
    const std::optional<std::size_t> at = output::findMidiPort(midiInputChoices(), wanted);
    window_->set_midi_in_port_index(wanted.empty() || !at ? 0 : static_cast<int>(*at) + 1);

    if (!control_.running()) {
        // A port asked for and not open is a fault, and says which and why for as long as it
        // lasts; the status line said it once.
        const bool failing = !control_.config().port.empty() && !midiControlProblem_.empty();
        window_->set_control_error(failing);
        window_->set_control_reading_words(true);
        window_->set_control_reading(shared(
            failing ? "NOT OPEN \xE2\x80\x94 " + midiControlProblem_ + ". Trying again every " +
                          fixed(controlRetrySeconds_, 0) + " s."
            : midiInputPorts_.empty() ? std::string("no MIDI inputs on this machine")
                                      : std::string("off \xE2\x80\x94 pick a port")));
        return;
    }
    // Open, and its device pulled out: nothing arrives, so the bindings below are not what it is
    // doing.
    if (inputs_.isLost(control_)) {
        window_->set_control_error(true);
        window_->set_control_reading_words(true);
        window_->set_control_reading(
            shared("NOT OPEN \xE2\x80\x94 " + inputs_.portOf(control_) +
                   " is not plugged in. Listening again as soon as it is."));
        return;
    }
    window_->set_control_error(false);
    if (learningHere()) {
        window_->set_control_reading_words(true);
        window_->set_control_reading(shared("waiting for a control..."));
        return;
    }

    // What the selected action is bound to. More than one control can be bound to one
    // action — two pads for one job is a reasonable thing to want — so they are all shown.
    const control::ControlAction action = learnActions_[static_cast<std::size_t>(learnAction_)];
    std::string text;
    for (const control::MidiBinding& binding : control_.bindings()) {
        if (binding.target.action != action) {
            continue;
        }
        if (!text.empty()) {
            text += ", ";
        }
        text += control::describeControl(binding);
    }
    // A binding is a control, in DM Mono; "not bound" is a state, in words.
    window_->set_control_reading_words(text.empty());
    if (text.empty()) {
        // Nothing bound. Say what did arrive instead, if anything has: a controller on a
        // channel nothing is listening to looks exactly like a broken cable otherwise.
        const std::optional<control::MidiEvent> last = control_.lastEvent();
        text = last ? "not bound - last seen " + control::describeControl(*last)
                    : std::string("not bound");
    }
    window_->set_control_reading(shared(text));
}

void WindowController::publishTriggers() {
    // Counted when the rules change, not here: this runs thirty times a second, and building
    // a whole `Rule` per rule to ask whether it is valid was that many times the work for a
    // number that moves only when somebody edits.
    window_->set_rules_active(rulesActive_);
    window_->set_rules_need_audio(rulesNeedAudio_);
    window_->set_rules_total(static_cast<int>(rules_.size()));
    window_->set_fixtures_total(static_cast<int>(fixtures_.size()));
    window_->set_panicked(runner_.panicked());
    // The editor is the only thing that drains what fired — `OutputRunner::takeFired` is a
    // drain and two readers would each get half — so this row is fed from what the editor
    // saw rather than from the runner. It is published *after* `editor_.tick()` in `tick()`
    // for that reason: reading it before would always be one round behind.
    window_->set_rules_last_fired(shared(editor_.lastFiredAnywhere()));
}

void WindowController::publishOscControl(bool force) {
    const control::OscControl::Config& config = oscControl_.config();
    const bool listening = oscControl_.running();
    // **What was asked for**, not what bound: a port another program holds leaves the tick as
    // it was put, beside a line that says in red that it is not listening and why. The tick
    // going back to empty read as "never asked for" — while the file saved it as asked for.
    window_->set_osc_control_on(listening || oscControlWanted_);
    window_->set_osc_control_network(!config.localOnly);
    // The port bound while it is listening, and the one asked for while it is not. With 0
    // meaning "any free one" those differ, and only the bound one is a number an operator
    // can point a Stream Deck at.
    //
    // **Only when the number underneath has moved.** The markup binds this two-way —
    // `text <=> root.osc-control-port` — so the property *is* the box, and this runs on the
    // redraw timer: writing it unconditionally put the current port back into the field
    // thirty times a second, which erased each digit before the next one could be typed. The
    // field commits on Enter, so there was no way to reach a different port at all. Forced
    // from every path that is an operator doing something, including the one that rejects
    // what they typed, so a refused port is still put back.
    const std::string port = std::to_string(listening ? oscControl_.port() : config.port);
    if (force || port != oscControlPortShown_) {
        oscControlPortShown_ = port;
        window_->set_osc_control_port(shared(port));
    }

    if (!listening) {
        const bool failing = oscControlWanted_ && !oscControlProblem_.empty();
        window_->set_osc_control_error(failing);
        window_->set_osc_control_reading_words(true);
        window_->set_osc_control_reading(shared(
            failing ? "NOT LISTENING \xE2\x80\x94 " + oscControlProblem_ + ". Trying again every " +
                          fixed(controlRetrySeconds_, 0) + " s."
                    : std::string("off")));
        window_->set_osc_control_from(shared(""));
        window_->set_osc_control_counts(shared(""));
        return;
    }
    window_->set_osc_control_error(false);
    window_->set_osc_control_reading_words(false);
    // Two different questions, and only one of them is live at a time. Before anything has
    // arrived the operator needs the address to aim at; once packets are landing they need
    // to know what landed, and the address has answered itself.
    const std::uint64_t handled = oscControl_.handled();
    const std::uint64_t ignored = oscControl_.ignored();
    if (handled == 0 && ignored == 0) {
        window_->set_osc_control_reading(shared(config.prefix + "/ctl/...  nothing yet"));
        window_->set_osc_control_from(shared(""));
        window_->set_osc_control_counts(shared(""));
        return;
    }
    // The address on the first line and where it came from beside it, in the secondary colour;
    // the counts under them (the approved render).
    std::string address = oscControl_.lastMessage();
    std::string from;
    if (const std::size_t at = address.rfind("  from "); at != std::string::npos) {
        from = address.substr(at + 2);
        address.erase(at);
    }
    window_->set_osc_control_reading(shared(address));
    window_->set_osc_control_from(shared(from));
    // Counted separately, because "arriving but not understood" is a different fault from
    // "not arriving" and they need different fixes — a wrong prefix against a wrong
    // address. Nothing else on screen tells the two apart.
    window_->set_osc_control_counts(
        shared(std::to_string(handled) + " acted, " + std::to_string(ignored) + " ignored"));
}

double WindowController::nowSeconds() const {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - started_).count();
}

void WindowController::halve() {
    (void)source_.post(engine::Command::halve());
}

void WindowController::redouble() {
    (void)source_.post(engine::Command::redouble());
}

void WindowController::snapDownbeat() {
    if (!source_.post(engine::Command::snapDownbeat())) {
        return; // queue full; nothing is coming, so do not light the button
    }
    // The snap's correction reaches the outputs on the next beat the tracker calls, which
    // at 70 BPM is the best part of a second away — even when the bar dots move at once,
    // which they do whenever the press named the beat just gone. Remember the beat count
    // now so the redraw can tell when it has landed, and light the button until then: a
    // press between beats is otherwise entirely invisible, and a bar phase shifting is hard
    // to see moving even once it does.
    snapAwaitingBeat_ = source_.state().beats;
    window_->set_snap_pending(true);
}

void WindowController::publishSnap() {
    if (!snapAwaitingBeat_) {
        return;
    }
    // A beat arriving is what says the snap landed. One could slip in between the post and
    // the inference thread draining it — about two milliseconds against a beat period of
    // hundreds — and clear this a beat early; that is a light going out slightly too soon,
    // which is not worth a second counter through the engine to prevent.
    if (source_.state().beats != *snapAwaitingBeat_) {
        snapAwaitingBeat_.reset();
        window_->set_snap_pending(false);
    }
}

void WindowController::setPinned(bool pinned) {
    if (!source_.post(engine::Command::setLockPinned(pinned))) {
        // The queue is full, which takes 3200 posts a second. Nothing was sent, so nothing
        // is in flight and the button goes back to telling the truth.
        pinPosted_.reset();
        return;
    }
    pinPosted_ = pinned;
    pinSettling_ = 0;
    // Optimistically, so the next press reads this rather than the state the engine has
    // not been given a frame to update yet.
    window_->set_pinned(pinned);
}

void WindowController::tap() {
    tap(nowSeconds());
}

void WindowController::tap(double seconds) {
    const std::optional<double> tapped = taps_.tap(seconds);
    lastTapSeconds_ = seconds;
    if (tapped) {
        // A seed, not an override: the fold window moves onto the tapped octave and the
        // tracker keeps tracking. It moves `minBpm`/`maxBpm`
        // under this window, which is why nothing here holds a copy of them — and why a
        // settings change in flight is dropped, since the tap has just superseded it.
        (void)source_.post(engine::Command::seedTempo(*tapped));
        posted_.reset();
    }
    publishTaps();
}

void WindowController::setFoldEnabled(bool on) {
    Options options = settings();
    options.octaveFold = on;
    postOptions(options);
}

void WindowController::setFoldMin(double bpm) {
    Options options = settings();
    // Clamped against the other end rather than against the constant alone, so the two
    // cannot cross however the value arrived — a slider is bounded by its own markup, but
    // this is also the way in for a test and, later, for an inbound OSC message.
    options.minBpm =
        std::clamp(bpm, kFoldFloorBpm, std::max(kFoldFloorBpm, options.maxBpm - kFoldLeastSpanBpm));
    postOptions(options);
}

void WindowController::setFoldMax(double bpm) {
    Options options = settings();
    options.maxBpm = std::clamp(bpm, std::min(kFoldCeilingBpm, options.minBpm + kFoldLeastSpanBpm),
                                kFoldCeilingBpm);
    postOptions(options);
}

void WindowController::setLatencyMs(double milliseconds) {
    // Following, the slider is the source's own latency, kept apart from beat detection's.
    if (following()) {
        const double seconds = std::clamp(milliseconds, -kLatencyLimitMs, kLatencyLimitMs) / 1000.0;
        (timing_ == Timing::Link        ? timingLatency_.link
         : timing_ == Timing::MidiClock ? timingLatency_.midiClock
                                        : timingLatency_.proLink) = seconds;
        runner_.setLatencySeconds(seconds);
        publishTempoOptions(*window_, settings(), followedLatency());
        return;
    }
    Options options = settings();
    options.latencyOffsetSeconds =
        std::clamp(milliseconds, -kLatencyLimitMs, kLatencyLimitMs) / 1000.0;
    postOptions(options);
}

void WindowController::setLatencyTyped(const std::string& text) {
    const std::optional<double> ms = readMilliseconds(text);
    if (!ms) {
        setStatus(
            "\"" + text + "\" is not a number of milliseconds, so the latency was left at " +
                std::to_string(static_cast<int>(std::lround(activeLatencySeconds() * 1000.0))) +
                " ms.",
            true);
        return;
    }
    // `postOptions` writes the clamped value back into the window, which moves the slider.
    setLatencyMs(*ms);
}

void WindowController::setKeepShift(bool keep) {
    Options options = settings();
    options.keepOctaveShift = keep;
    postOptions(options);
}

tracking::TempoTracker::Options WindowController::settings() const {
    // Edit from what the engine has and never from a copy kept since startup, because a tap
    // moves the fold window underneath one. `posted_` is not that copy: it is a change made
    // moments ago and not yet applied, it is cleared the moment the engine is seen to have it
    // or a tap supersedes it, and editing from it is what stops two quick drags from undoing
    // each other.
    return posted_ ? *posted_ : tracker_.engine().tempoOptions();
}

void WindowController::postOptions(const Options& options) {
    if (!tracker_.engine().post(engine::Command::setTempoOptions(options))) {
        // The queue is full, which takes 3200 posts a second. Nothing was sent, so
        // nothing is in flight and the window goes back to telling the truth.
        posted_.reset();
        return;
    }
    // **And to the transports**, which is where the latency offset does anything at all: the
    // tracker applies it only to `BeatEvent::time`, which nothing in the application reads.
    // Until 2026-09-23 this was the one place it was sent, so dragging "latency" to pull
    // the rig earlier moved nothing — and the value was saved, and took effect at the *next*
    // launch, offsetting a later show by an amount nobody chose that night. One atomic,
    // safe from this thread; every way a setting changes comes through here, the slider and
    // an import alike.
    // Beat detection's — unless a source is followed, which has its own.
    runner_.setLatencySeconds(following() ? activeLatencySeconds() : options.latencyOffsetSeconds);
    posted_ = options;
    settling_ = 0;
    publishTempoOptions(*window_, options, followedLatency());
}

void WindowController::publishTaps() {
    window_->set_tap_count(static_cast<int>(taps_.taps()));
}

settings::Settings WindowController::currentSettings() const {
    settings::Settings out;
    if (session_.lost() && openedInput() != nullptr) {
        // The input that went quiet is the one wanted, whatever the picker shows while it is
        // being looked for — autosave runs through an outage, and it used to save whatever sat
        // at the old position of a list the outage had read again.
        out.machine.deviceName = openedInput()->device.name;
        out.machine.hostApiName = openedInput()->device.hostApiName;
        out.machine.channel = openedInput()->selection.channels.front();
        out.machine.mono = mono_;
    } else if (deviceFallback_ && !deviceChosen_) {
        // The remembered interface was not here and nobody picked another — so it is still the
        // one wanted. Saving the fallback as if chosen made one launch before the MOTU was
        // powered on move the next show to the wrong device at channel 1.
        out.machine.deviceName = remembered_.deviceName;
        out.machine.hostApiName = remembered_.hostApiName;
        out.machine.channel = remembered_.channel;
        out.machine.mono = remembered_.mono;
    } else if (device_ >= 0 && static_cast<std::size_t>(device_) < devices_.size()) {
        const audio::InputDevice& device = devices_[static_cast<std::size_t>(device_)];
        out.machine.deviceName = device.name;
        out.machine.hostApiName = device.hostApiName;
        out.machine.channel = channel_;
        out.machine.mono = mono_;
    } else {
        out.machine.mono = mono_;
    }
    out.machine.inputGainDb = inputGainDb_;
    // **The snapshot, not the live transports.** SAVE and EXPORT are pressed while a set is
    // running, and `OutputRunner::transports()` hands back references the output thread
    // replaces whole — a vector of targets, an optional port. Copying one while that thread
    // reassigns it is a freed buffer, not a stale reading. `publishOutputs` already reads
    // this way; this was the one place left that did not.
    const output::OutputRunner::Snapshot live = runner_.snapshot();
    // The MIDI clocks are outputs now, each keeping the device it asked for whether or not it
    // opened — what a port unplugged at this launch needs to still be wanted at the next.
    // `settings::toJson` writes the first one where an older build looks too.

    // The MIDI control surface, which is machine-local for the same reason and more so: what
    // was learned describes the box of buttons on this desk.
    out.machine.midiControlPort = control_.config().port;
    for (const control::MidiBinding& binding : control_.bindings()) {
        out.machine.midiBindings.push_back(control::formatMidiBinding(binding));
    }

    // The other surface, OSC: **what was asked for, not whether it bound**.
    // This used to save `running()`, on the reasoning that a port taken at startup should not
    // be claimed in the file — but a port that was only briefly busy (another copy of takt4
    // still closing, say) then switched OSC control off for every launch after, silently,
    // since nothing tried again: the Stream Deck simply stopped working at the next show. A
    // port that stays taken says so at every launch instead, in the status line.
    // The port asked for, not `port()`: with 0 meaning "any free one", saving what the
    // platform happened to hand out would silently pin next launch to it.
    out.machine.oscControlEnabled = oscControlWanted_;
    out.machine.oscControlPort = oscControl_.config().port;
    out.machine.oscControlLocalOnly = oscControl_.config().localOnly;
    out.machine.oscRemoteSetup = remoteSetupOn_;
    out.machine.oscRemoteFrom = remoteFrom_;
    out.machine.inputsFolded = window_->get_inputs_folded();
    out.machine.outputsFolded = window_->get_outputs_folded();
    out.machine.timingSource =
        std::string(timing_ == Timing::Link        ? settings::kTimingLink
                    : timing_ == Timing::MidiClock ? settings::kTimingMidiClock
                    : timing_ == Timing::ProLink   ? settings::kTimingProLink
                                                   : settings::kTimingAudio);
    out.machine.midiClockInPort = clockPort_;
    out.machine.midiClockObeyStartStop = clockObey_;
    out.machine.startListening = startListening_;
    out.machine.eventLog = eventLog_.on();
    out.machine.proLinkFollow = cdjFollow_;
    out.machine.proLinkInterface =
        cdjPick_ ? timing::prolink::addressText(cdjPick_->ip) : std::string();
    out.machine.proLinkInterfaceMac = cdjPick_ && cdjPick_->mac != timing::prolink::Mac{}
                                          ? timing::prolink::macText(cdjPick_->mac)
                                          : std::string();
    out.machine.proLinkInterfaceName = cdjPick_ ? cdjPick_->name : std::string();
    editor_.layoutInto(out.machine);
    patch_.layoutInto(out.machine);

    // `settings()`: the engine's own, or a change posted moments ago that it has not taken
    // yet. **Not the engine's alone**, which is what this read until 2026-09-23: a stopped
    // engine applies a posted change only at the next Start, so a slider moved and then
    // saved — or autosaved — while stopped wrote the value from *before* the move. A tap still
    // wins, because a tap clears what was in flight.
    out.preset.tempo = settings();
    // What the next launch should use: an imported preset's, where it named one this run
    // cannot switch to — see `importFrom`.
    out.preset.decoder = pendingDecoder_.value_or(tracker_.engine().decoderKind());
    out.preset.meters = meters_;
    out.preset.link = live.link;
    out.preset.outputs = live.outputs;
    out.preset.oscPrefix = pendingPrefix_.value_or(live.oscPrefix);
    // This window's copy, not the runner's: the runner's belong to the output thread and
    // reading them while it runs is what `rules()` explains is unsafe. The patch is the same
    // — the editor's copy, kept in step by its changed callback.
    out.preset.rules = rules_;
    out.preset.fixtures = fixtures_;
    out.preset.library = library_;
    out.preset.externalBeatsPerBar = externalBeatsPerBar_;
    out.preset.timingLatency = timingLatency_;
    out.preset.phraseBars = phraseBars_;
    return out;
}

bool WindowController::saveNow() {
    // An output row still being typed in is what the operator means to save: SAVE reads the
    // runner's list, and the row's own commit comes a turn of the event loop after this click.
    applyDrafts();
    const std::filesystem::path path = settings::settingsFile();
    if (path.empty()) {
        setStatus("There is nowhere to save settings on this machine.", true);
        return false;
    }
    // Every path shown through `io::pathText`, never `path.string()` — which converts through
    // the ANSI code page and either throws or produces bytes Slint aborts on for a folder
    // called "Shows – 2026".
    const std::string text = settings::toJson(currentSettings());
    if (path != autosaveFile_ && path != heldAutosave_) {
        if (!settings::saveText(text, path)) {
            setStatus("Could not write " + io::pathText(path), true);
            return false;
        }
        setStatus("Saved to " + io::pathText(path), false);
        return true;
    }
    // By the one that writes it (`settings::Keeper`), and waited for only so long: a folder on a
    // share that has gone away would hold the window, PANIC and all.
    const std::uint64_t ticket = keeper_.save(text);
    if (!keeper_.wait(ticket, kSaveByHand)) {
        savingSince_ = nowSeconds();
        savingTicket_ = ticket;
        setStatus("Saving to " + io::pathText(path) + ": its folder is not answering yet.", true);
        return false;
    }
    const std::optional<settings::Keeper::Result> out = takeSaved(nowSeconds());
    if (!out || !out->ok) {
        setStatus("Could not write " + io::pathText(path) + ": " +
                      (out ? out->problem : std::string("nothing came of it")) + ".",
                  true);
        return false;
    }
    if (out->aside.empty()) {
        setStatus("Saved to " + io::pathText(path), false);
    }
    return true;
}

bool WindowController::exportTo(const std::filesystem::path& path) {
    applyDrafts(); // see `saveNow`
    if (path.empty()) {
        return false; // cancelled
    }
    if (!settings::save(currentSettings(), path)) {
        setStatus("Could not write " + io::pathText(path), true);
        return false;
    }
    setStatus("Exported to " + io::pathText(path), false);
    keptShow_ = currentSettings().preset;
    return true;
}

void WindowController::enableAutosave(std::filesystem::path file, double quietSeconds,
                                      std::optional<std::string> known) {
    window_->set_autosave_held(false);
    autosaveFile_ = std::move(file);
    autosaveQuietSeconds_ = std::max(0.0, quietSeconds);
    // **Nothing known is nothing known.** The file was read again here, and one that had not been
    // there for the settings to be read from — its share a moment late — was taken for this
    // window's own and saved over. Now the first save puts it aside.
    nothingSavedYet_ = !known.has_value();
    savingSince_ = -1.0;
    keeper_.keep(autosaveFile_, std::move(known));
    // What the file holds now, as far as this window can know: the settings it was built
    // from, as it would write them. A difference from this is a change worth saving.
    savedText_ = autosaveFile_.empty() ? std::string{} : settings::toJson(currentSettings());
    pendingText_.clear();
    autosaveFailedAt_ = -1.0;
}

void WindowController::holdAutosave(std::filesystem::path file, double quietSeconds) {
    window_->set_autosave_held(true);
    heldAutosave_ = std::move(file);
    // Nothing known of what is in it: a SAVE puts it aside rather than over it.
    keeper_.keep(heldAutosave_, std::nullopt);
    autosaveQuietSeconds_ = std::max(0.0, quietSeconds);
}

void WindowController::showNotice(const std::string& text) {
    // In front of what the window met on the way up rather than over it: the rig file's own
    // state is the first thing to read, and the rest still has to be read.
    line_.start(text, kStartupHoldSeconds, nowSeconds());
    refreshStatus();
}

void WindowController::report(const std::string& text, bool error) {
    // **What the window finds out on its own, in its first seconds, joins what it met starting
    // rather than replacing it** (`StatusLine::report`). Anything the operator does says what it
    // did as usual (`setStatus`).
    line_.report(text, error, nowSeconds());
    logStatus(text, error);
}

std::optional<settings::Keeper::Result> WindowController::takeSaved(double now) {
    std::optional<settings::Keeper::Result> out = keeper_.result();
    if (!out) {
        // Handed over and not back: a share that has gone away, most often. Said while it lasts.
        constexpr double kNotAnswering = 5.0;
        if (savingSince_ >= 0.0 && now - savingSince_ >= kNotAnswering && keeper_.busy()) {
            raiseTrouble(StatusLine::Trouble::Autosave,
                         "Changes are not being kept: the folder of " +
                             io::pathText(keeper_.file()) + " is not answering.");
            window_->set_not_saved(true);
        }
        return out;
    }
    savingSince_ = -1.0;
    if (!out->ok) {
        // Said for as long as it is so, and in words that tell an operator the rig is not being
        // kept, which is the thing they have to act on.
        raiseTrouble(StatusLine::Trouble::Autosave,
                     "Changes are not being kept: could not write " + io::pathText(keeper_.file()) +
                         " (" + out->problem + "). Trying again every few seconds.");
        window_->set_not_saved(true);
        autosaveFailedAt_ = now;
        return out;
    }
    autosaveFailedAt_ = -1.0;
    nothingSavedYet_ = false;
    savedText_ = out->text;
    if (pendingText_ == savedText_) {
        pendingText_.clear();
    }
    window_->set_not_saved(false);
    // **A file held from the autosave is this takt4's own once it has been saved over on purpose**:
    // kept saved from here, and on the way out — which otherwise went on skipping it, and lost
    // what was changed after the SAVE.
    if (!heldAutosave_.empty()) {
        autosaveFile_ = std::exchange(heldAutosave_, {});
        window_->set_autosave_held(false);
    }
    if (clearTrouble(StatusLine::Trouble::Autosave)) {
        setStatus(out->left ? "Changes are being kept again."
                            : "Settings saved to " + io::pathText(keeper_.file()) + " again.",
                  false);
    }
    if (!out->aside.empty()) {
        setStatus("Saved. " + io::pathText(keeper_.file().filename()) +
                      " held something this takt4 did not write: kept beside it as " +
                      io::pathText(out->aside.filename()) + ".",
                  true);
    }
    return out;
}

bool WindowController::saveOnExit(std::chrono::milliseconds limit) {
    if (autosaveFile_.empty()) {
        if (heldAutosave_.empty() || savingSince_ < 0.0) {
            return true; // held, or nowhere to: nothing is written unasked
        }
        // But a SAVE pressed, whose folder had not answered yet, was asked for.
        if (!keeper_.wait(savingTicket_, limit)) {
            return false;
        }
        const std::optional<settings::Keeper::Result> asked = takeSaved(nowSeconds());
        if (!asked || !asked->ok || autosaveFile_.empty()) {
            return asked && asked->ok;
        }
    }
    (void)takeSaved(nowSeconds());
    const std::string text = settings::toJson(currentSettings());
    if (text == savedText_ && !nothingSavedYet_ && !keeper_.busy() && autosaveFailedAt_ < 0.0) {
        return true;
    }
    // Nothing changed, and only there was no file: one that has turned up since is the show, and
    // this an empty one. Nor after a save that failed, once the change is taken back: see
    // `autosave`.
    const bool nothingNew = text == savedText_ && !keeper_.busy();
    if (!keeper_.wait(nothingNew ? keeper_.saveIfMissing(text) : keeper_.save(text), limit)) {
        return false;
    }
    const std::optional<settings::Keeper::Result> out = takeSaved(nowSeconds());
    return out && out->ok;
}

bool WindowController::showUnsaved() {
    const settings::Preset show = currentSettings().preset;
    if (keptShow_ && show == *keptShow_) {
        return false;
    }
    // Nothing built yet: no rule, no fixture, and no output but Link, which every show has.
    const bool empty =
        show.rules.empty() && show.fixtures.empty() &&
        std::all_of(show.outputs.begin(), show.outputs.end(), [](const output::OutputTarget& out) {
            return out.kind == output::OutputTarget::Kind::Link;
        });
    if (empty) {
        return false;
    }
    // Or it is one of the presets, as it was saved in another session: this window is not told
    // which preset the settings it started from came from.
    const std::string text = settings::presetJson(show);
    for (const std::string& name : presetNames()) {
        std::string ignored;
        const std::optional<std::string> file =
            io::readFile(settings::presetFile(presetsFolder_, name), ignored);
        // Or as an older takt4 wrote it, whose file spells the same show another way: as this one
        // would write it.
        if (file &&
            (*file == text ||
             settings::presetJson(settings::loadChecked(settings::presetFile(presetsFolder_, name))
                                      .settings.preset) == text)) {
            keptShow_ = show;
            return false;
        }
    }
    return true;
}

void WindowController::disarmOutput() {
    if (outputArmed_.any()) {
        outputArmed_.clear();
        publishTargetRows();
    }
}

void WindowController::disarmReplacing() {
    if (!replacing_.any()) {
        return;
    }
    replacing_.clear();
    window_->set_import_armed(false);
    publishPresets(presetList_);
}

void WindowController::autosave(double now) {
    (void)takeSaved(now);
    if (savingSince_ >= 0.0) {
        return; // one at a time: what has changed since goes with the next
    }
    // A full disk or a folder gone read-only is retried every ten seconds, not twice a second:
    // each attempt is a file created and thrown away.
    constexpr double kRetrySeconds = 10.0;
    settings::Settings current = currentSettings();
    if (!lookedAt_ || !(current == *lookedAt_)) {
        lookedText_ = settings::toJson(current);
        lookedAt_ = std::move(current);
        ++autosaveTexts_;
    }
    std::string text = lookedText_;
    // As it is in the file — unless the last save did not come out, which is said for as long as it
    // is so: a change taken back is written like any other, and "not being kept" is over with it.
    if (text == savedText_ && autosaveFailedAt_ < 0.0) {
        pendingText_.clear();
        return;
    }
    if (text != pendingText_) {
        // Still moving — a drag, a word being typed. Wait for it to settle.
        pendingText_ = std::move(text);
        pendingSince_ = now;
        return;
    }
    if (now - pendingSince_ < autosaveQuietSeconds_) {
        return;
    }
    if (autosaveFailedAt_ >= 0.0 && now - autosaveFailedAt_ < kRetrySeconds) {
        return;
    }
    // A change taken back leaves nothing of this window's to write, and only the failure to be over
    // with: by now the file may be another computer's newer show, which is left where it is.
    savingTicket_ = pendingText_ == savedText_ ? keeper_.saveIfMissing(pendingText_)
                                               : keeper_.save(pendingText_);
    savingSince_ = now;
}

bool WindowController::importFrom(const std::filesystem::path& path) {
    return importFile(path, {}, nullptr);
}

bool WindowController::importFile(const std::filesystem::path& path, const std::string& preset,
                                  std::string* said) {
    // Finished before anything is read or replaced, as a click anywhere else would finish it —
    // see `saveNow`.
    applyDrafts();
    if (path.empty()) {
        return false; // cancelled
    }
    // A preset is the show half and nothing else, whatever its file holds: see `loadPreset`.
    const bool asPreset = !preset.empty();
    const std::string what = asPreset ? "preset \"" + preset + "\"" : io::pathText(path.filename());
    const auto refuse = [&](const std::string& text) {
        setStatus(text, true);
        if (said != nullptr) {
            *said = text;
        }
        return false;
    };
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
        return refuse("No such file: " + io::pathText(path));
    }
    // `settings::load` is documented never to fail: anything it cannot read gives defaults.
    // That is right for startup and wrong here — importing a JPEG would silently wipe the
    // rules — so the file is checked for being *settings* before any of it is applied. And
    // **said why, when it is not**: through `load`, a file damaged by a hand edit or held by
    // another program was "no preset in it", which sends the operator looking for the wrong
    // thing.
    const settings::Loaded checked = settings::loadChecked(path);
    if (checked.status == settings::LoadStatus::Corrupt ||
        checked.status == settings::LoadStatus::Unreadable) {
        return refuse(std::string(asPreset ? "Cannot load " : "Cannot import ") + what + ": " +
                      (checked.status == settings::LoadStatus::Corrupt
                           ? "it is not a settings file takt4 can read ("
                           : "it could not be opened (") +
                      checked.problem + "). Nothing was changed.");
    }
    const settings::Settings& loaded = checked.settings;
    // **The whole preset half against a fresh install's**, not four fields of it: this used to
    // look at the rules, the outputs, the prefix and the meters, so a file holding nothing but
    // a lighting patch — or a tempo window, or a decoder — was "no preset".
    // A machine section is something too, since IMPORT restores it (2026-10-03) — but not to a
    // preset, which never takes it.
    const bool machine = loaded.machine.inFile && !asPreset;
    if (!machine) {
        settings::Settings imported;
        imported.preset = loaded.preset;
        // Less the Link output every loaded set is given, when it is only that — switched off,
        // no delay — which a file says nothing about, and whose id is new at every load.
        std::vector<output::OutputTarget>& outputs = imported.preset.outputs;
        if (!outputs.empty() && outputs.front().kind == output::OutputTarget::Kind::Link &&
            !outputs.front().enabled && outputs.front().delaySeconds == 0.0) {
            outputs.erase(outputs.begin());
        }
        if (settings::toJson(imported) == settings::toJson(settings::Settings{})) {
            return refuse((asPreset ? "Preset \"" + preset + "\" has no show"
                                    : io::pathText(path.filename()) + " has no settings") +
                          " in it, so nothing was changed.");
        }
    }

    // The preset half first. The outputs are the preset's, and Link and the MIDI clocks are
    // outputs since 2026-09-25, so they come with them. The machine half last — see the end.
    setRules(loaded.preset.rules);
    meters_ = loaded.preset.meters;
    // Each followed source's latency, and its bar, travel with the show as beat detection's do —
    // before the tracker's options, which hand the outputs whichever latency is in force.
    timingLatency_ = loaded.preset.timingLatency;
    externalBeatsPerBar_ = loaded.preset.externalBeatsPerBar;
    setPhraseBars(static_cast<int>(loaded.preset.phraseBars));
    publishTiming();
    postOptions(loaded.preset.tempo);
    // **The lighting patch too**: an import used to leave the patch alone, so every
    // imported lighting rule aimed at fixtures this rig did not have, and reached nothing.
    fixtures_ = loaded.preset.fixtures;
    // And the definitions its fixtures were imported from, which travel with them.
    library_ = loaded.preset.library;
    runner_.post(output::OutputCommand::patch(fixtures_));
    patch_.setFixtures(fixtures_, library_);
    editor_.setPatch(fixtures_);
    // The decoder and the OSC prefix are fixed for as long as the application runs — the
    // engine is built with one, and a receiver is configured for the other — so a preset that
    // carries different ones is kept for the next launch rather than dropped, and says so.
    //
    // **This import's, not the one before's**: a second import with the running decoder and
    // prefix left the first import's still pending, so the next launch came up with a decoder
    // and a prefix from a file the operator had since replaced.
    std::string restart;
    pendingDecoder_.reset();
    pendingPrefix_.reset();
    if (loaded.preset.decoder != tracker_.engine().decoderKind()) {
        pendingDecoder_ = loaded.preset.decoder;
        restart += "the decoder";
    }
    if (output::isValidOscPrefix(loaded.preset.oscPrefix) &&
        loaded.preset.oscPrefix != runner_.snapshot().oscPrefix) {
        pendingPrefix_ = loaded.preset.oscPrefix;
        restart += restart.empty() ? "the OSC prefix " + loaded.preset.oscPrefix
                                   : " and the OSC prefix " + loaded.preset.oscPrefix;
    }
    // **And the meters**: in place at once while stopped, and at the next START under a run —
    // said then, or the bars would go on being counted in the old ones with nothing to say why.
    const bool metersChanged = meters_ != tracker_.engine().meters();
    const bool metersAtStart =
        tracker_.setMeters(meters_) && metersChanged && tracker_.engine().running();
    publishMeters();

    // The rows the operator edits, not just the transports: these are the window's copy from
    // construction onwards (see the constructor), so an import that changed only the
    // transports would leave the boxes showing the old rig.
    targetDrafts_.clear();
    appliedTargets_ = loaded.preset.outputs;
    ++outputsGeneration_; // another rig under the boxes: see `outputsGeneration_`
    const bool listed = listDevicesFor(loaded.preset.outputs);
    for (const output::OutputTarget& target : loaded.preset.outputs) {
        targetDrafts_.push_back(rowOf(target, deviceNames_));
    }
    publishTargetRows();
    if (listed) {
        publishPortLists();
    }
    applyTargets();

    // **And this machine's half, when the file has one.**
    // It used to be left alone by design — the input and the
    // learned controls were kept out of anything that travels — so a rig restored from its own
    // export came back without its input, its pads, its OSC control or its layout.
    const std::string input = machine ? applyMachine(loaded.machine) : std::string{};

    // **What it did to the input first**, when it did anything, and then what is wrong with it:
    // the status shows two lines and keeps the first. How many of its rules will not fire was at
    // the end of it, off the screen, and a show with a rule an address had broken loaded as if
    // whole — remotely too, where nothing else on screen could say it.
    const auto broken =
        std::count_if(rules_.begin(), rules_.end(), [](const trigger::Rule::Config& rule) {
            return !trigger::Rule(rule).valid();
        });
    const std::string wrong =
        broken == 0
            ? std::string{}
            : std::to_string(broken) + (broken == 1 ? " rule will not fire until it is fixed. "
                                                    : " rules will not fire until fixed. ");
    const std::string contents =
        std::to_string(loaded.preset.rules.size()) + " rules, " +
        std::to_string(loaded.preset.outputs.size()) + " outputs, " +
        std::to_string(loaded.preset.fixtures.size()) + " fixtures" +
        (machine ? ", the input, MIDI and OSC control and the layout." : ".") +
        (restart.empty() ? std::string{} : " Restart takt4 for " + restart + " to take effect.") +
        (metersAtStart ? " Beats per bar change at the next START." : "") + [&loaded] {
            const std::string rules = settings::newerRulesNotice(loaded.preset);
            return rules.empty() ? rules : " " + rules;
        }() + [&checked] {
            // **A file a newer takt4 wrote**: what only it knows was left out as it was read, and
            // a SAVE of this show will not have it. The start says so (`openAtStartup`); LOAD
            // and IMPORT read as a whole show, and SAVE then wrote it back without them.
            return checked.version > settings::kFormatVersion
                       ? " It was written by a newer takt4 (settings format " +
                             std::to_string(checked.version) +
                             "): what only that one knows was left out, and SAVE will not keep it."
                       : std::string{};
        }();
    const std::string summary = (input.empty() ? std::string{} : input + " ") + wrong +
                                (asPreset ? "Loaded " : "Imported ") + what + ": " + contents;
    // The START it asked for says this again once the input is open, in place of its own line
    // (`toggleRun`); an import that stopped listening says it as the trouble it is.
    const bool restarting = !input.empty() && runPending_;
    setStatus(summary, (!input.empty() && !restarting) || broken != 0);
    importSaid_ = restarting ? summary : std::string{};
    if (said != nullptr) {
        *said = wrong + "loaded " + what + ": " + contents; // a preset's: there is no input in it
    }
    showIsPreset(preset); // a whole file imported is no preset: ""
    keptShow_ = currentSettings().preset; // it is in the file it came from
    return true;
}

void WindowController::showIsPreset(const std::string& name) {
    loadedPreset_ = name;
    showModified_ = false;
    modifiedCheckedAt_ = nowSeconds();
    if (name.empty()) {
        loadedShow_.reset();
    } else {
        loadedShow_ = currentSettings().preset;
        keptShow_ = loadedShow_;
    }
    // **And the presets window says so, however it came about** — a remote LOAD or an IMPORT
    // included: its line went on saying what its own last button did, over a show that was by
    // then another preset's.
    publishPresets();
    presetsSay();
}

void WindowController::usePresetsFolder(std::filesystem::path folder) {
    presetsFolder_ = std::move(folder);
    oscControl_.setPresetsFolder(presetsFolder_);
}

std::vector<std::string> WindowController::presetNames() const {
    return settings::listPresets(presetsFolder_);
}

bool WindowController::savePreset(std::string_view typed) {
    applyDrafts(); // what is being typed is part of the show: see `saveNow`
    std::string name = settings::trimmedPresetName(typed);
    // One there under this name in another case is the one replaced, on every system: two
    // presets told apart only by a capital letter would be one file on Windows and two elsewhere.
    if (const std::optional<std::string> there = settings::findPreset(presetNames(), name)) {
        name = *there;
    }
    std::string problem;
    if (!settings::savePreset(currentSettings().preset, presetsFolder_, name, problem)) {
        setStatus("Could not save the preset: " + problem + ".", true);
        return false;
    }
    setStatus("Saved the show as preset \"" + name + "\".", false);
    showIsPreset(name);
    return true;
}

bool WindowController::loadPreset(std::string_view name) {
    std::string note;
    return loadPreset(name, note);
}

bool WindowController::loadPreset(std::string_view asked, std::string& note) {
    // By the names the folder holds, so nothing typed or sent reaches outside it.
    const std::vector<std::string> names = presetNames();
    const std::optional<std::string> found = settings::findPreset(names, asked);
    if (!found) {
        std::string list;
        for (const std::string& name : names) {
            list += (list.empty() ? "" : ", ") + name;
        }
        note = names.empty()
                   ? "no presets are saved on this takt4"
                   : "no preset \"" + settings::trimmedPresetName(asked) + "\"; there are " + list;
        setStatus(names.empty() ? std::string("No presets are saved yet.")
                                : "No preset \"" + settings::trimmedPresetName(asked) +
                                      "\": there are " + list + ".",
                  true);
        return false;
    }
    return importFile(settings::presetFile(presetsFolder_, *found), *found, &note);
}

bool WindowController::deletePreset(std::string_view name) {
    std::string problem;
    if (!settings::deletePreset(presetsFolder_, name, problem)) {
        setStatus("Could not delete the preset: " + problem + ".", true);
        return false;
    }
    setStatus("Deleted preset \"" + std::string(name) + "\".", false);
    if (name == loadedPreset_) {
        showIsPreset({});
    }
    // Kept nowhere now, if that is where it was: LOAD replaced it without asking.
    keptShow_.reset();
    return true;
}

void WindowController::openPresets() {
    if (!presetsWindow_) {
        presetsWindow_ = PresetsWindow::create();
        PresetsWindow& presets = **presetsWindow_;
        presets.global<Hands>().on_touched([this] { disarmReplacing(); });
        presets.set_presets(presetRows_.model());
        presets.set_address(slint::SharedString(oscControl_.config().prefix + "/ctl/preset"));
        // The box shows what this holds, written back as it is typed — weltformat's `Entry` never
        // sets its own value.
        presets.on_name_typed([this](const slint::SharedString& text) {
            disarmReplacing();
            presetName_ = std::string(text);
            publishPresets(presetList_);
        });
        presets.on_save_clicked([this] {
            presetArmed_.clear();
            (void)savePreset(presetName_);
            presetsSay();
            publishPresets();
        });
        presets.on_load_clicked([this](int row) {
            presetArmed_.clear();
            if (row >= 0 && static_cast<std::size_t>(row) < presetList_.size()) {
                const std::string name = presetList_[static_cast<std::size_t>(row)];
                // A LOAD from across the room goes straight through (`carryOut`): nobody there can
                // be asked.
                applyDrafts();
                if (showUnsaved() && !replacing_.press("load " + name, nowSeconds())) {
                    (*presetsWindow_)
                        ->set_said("This show is not saved as a preset. Press REPLACE to load " +
                                   shared(name) + " over it, or save it first.");
                    (*presetsWindow_)->set_said_is_error(true);
                    publishPresets();
                    return;
                }
                disarmReplacing();
                (void)loadPreset(name);
                presetsSay();
            }
            publishPresets();
        });
        // **Two presses delete a file**: the first arms the row ("delete"), the second deletes —
        // and the second click of a double-click is not a second press (`DeleteGuard`), so a
        // preset is never lost to one gesture.
        presets.on_delete_clicked([this](int row) {
            if (!presetMarks_.press(row) || row < 0 ||
                static_cast<std::size_t>(row) >= presetList_.size()) {
                return;
            }
            disarmReplacing();
            const std::string name = presetList_[static_cast<std::size_t>(row)];
            if (presetArmed_ != name) {
                presetArmed_ = name;
            } else {
                presetArmed_.clear();
                (void)deletePreset(name);
                presetsSay();
            }
            publishPresets();
        });
        presets.on_closed([this] {
            presetArmed_.clear();
            disarmReplacing();
            (*presetsWindow_)->hide();
        });
        presets.window().on_close_requested([this] {
            presetArmed_.clear();
            disarmReplacing();
            return slint::CloseRequestResponse::HideWindow;
        });
        // The size it was drawn for, before the first show — Slint opens a window at its
        // content's minimum otherwise.
        const LogicalExtent opening = fitToScreen({kPresetsWindowWidth, kPresetsWindowHeight});
        presets.window().set_size(slint::LogicalSize({opening.width, opening.height}));
    }
    presetArmed_.clear();
    publishPresets();
    (*presetsWindow_)->show();
    (void)bringWindowToFront("takt4 presets");
}

void WindowController::publishPresets(std::optional<std::vector<std::string>> names) {
    if (!presetsWindow_) {
        return;
    }
    if (names) {
        presetList_ = *std::move(names);
    } else {
        presetList_ = presetNames();
        presetLook_.forget(); // asked before whatever has just been saved or deleted
    }
    std::vector<PresetRow> rows;
    rows.reserve(presetList_.size());
    for (const std::string& name : presetList_) {
        PresetRow row{};
        row.name = slint::SharedString(io::validUtf8(name));
        row.armed = name == presetArmed_;
        row.load_armed = replacing_.is("load " + name);
        // Which of them the show is, and whether it has changed since: the window never said,
        // though a show controller is told both (`remote::Status::loadedPreset`).
        if (!loadedPreset_.empty() && name == loadedPreset_) {
            row.note = showModified_ ? "the show, changed since" : "the show";
            row.changed = showModified_;
        }
        rows.push_back(row);
    }
    if (std::find(presetList_.begin(), presetList_.end(), presetArmed_) == presetList_.end()) {
        presetArmed_.clear(); // gone from the folder meanwhile
    }
    presetRows_.write(rows);
    PresetsWindow& presets = **presetsWindow_;
    presets.set_name(slint::SharedString(io::validUtf8(presetName_)));
    presets.set_replacing(
        settings::findPreset(presetList_, settings::trimmedPresetName(presetName_)).has_value());
    presets.set_folder(slint::SharedString(io::pathText(presetsFolder_)));
}

void WindowController::presetsSay() {
    if (presetsWindow_) {
        (*presetsWindow_)->set_said(window_->get_status());
        (*presetsWindow_)->set_said_is_error(window_->get_status_is_error());
    }
}

void WindowController::publishOutputs() {
    // **A snapshot, not the live transports.** This runs on the redraw timer and the output
    // thread owns what it is reading: `outputs()` is a vector of strings that thread replaces
    // whole whenever a target changes, and `applyTargets` posts one of those and then calls
    // this — so on a running rig the two overlap by design, sixty times through a delay-slider
    // drag. Copying a vector while another thread reassigns it is a freed buffer, not a stale
    // number. `OutputRunner::snapshot` is taken under a lock and is at worst a millisecond old.
    //
    // And copied only when a new one has been taken: this runs thirty times a second, the copy
    // is every target and every fixture, and between edits it is the same one every time.
    const std::uint64_t version = runner_.snapshotVersion();
    const bool fresh = version != snapshotShown_;
    if (fresh) {
        snapshot_ = runner_.snapshot();
        snapshotShown_ = version;
    }
    const output::OutputRunner::Snapshot& live = snapshot_;
    // Link's own, and safe to ask from any thread — as is the beat count, which is atomic.
    window_->set_link_peers(static_cast<int>(runner_.transports().link().numPeers()));
    // The list of them closes with Link: switched off, there is no session to list. **Unless Link
    // is followed**, which is a session of its own whatever the output row's tick says: SHOW PEERS
    // there opened the list for one redraw and shut it again.
    if (linkPeersShown_ && !live.link && timing_ != Timing::Link) {
        toggleLinkPeers();
    }
    publishLinkPeers();

    // The rows themselves are **not** written here. They are what is being typed into, this
    // runs on the redraw timer, and a row replaced under the cursor is a row that cannot be
    // edited while the tracker runs. `applyTargets` owns them; see `targetDrafts_`.
    // The editor names these when it routes a rule, so it has to know what there is. Told
    // here rather than read from the runner, because this is the one place already holding a
    // safe copy — and only when that copy is new.
    if (fresh) {
        editor_.setTargets(live.outputs);
        countRules();
    }

    publishLostMidi(live.lostMidi, live.outputs);
    publishOutputProblems(live.outputProblems);
    publishRowProblems(live);
    publishOutputTrouble(live.trouble);
}

void WindowController::publishOutputTrouble(const output::OutputRunner::Snapshot::Trouble& trouble) {
    if (trouble == outputTroubleShown_ && rulesNowhere_ == rulesNowhereShown_) {
        return;
    }
    rulesNowhereShown_ = rulesNowhere_;
    // A stage that threw with something new to say is said on the status line too. Not on every
    // count: a stage throwing every round would otherwise write the line a thousand times a
    // second and nothing else could ever be read there.
    if (trouble.roundErrors > outputTroubleShown_.roundErrors &&
        trouble.lastRoundError != outputTroubleShown_.lastRoundError) {
        setStatus("The output thread met an error in " + trouble.lastRoundError +
                      ". The rest of it carried on.",
                  true);
    }
    outputTroubleShown_ = trouble;
    std::vector<std::string> parts;
    if (!rulesNowhere_.empty()) {
        parts.push_back(rulesNowhere_);
    }
    if (trouble.roundErrors != 0) {
        parts.push_back(counted(trouble.roundErrors, "output error", "output errors",
                                "the last in " + trouble.lastRoundError));
    }
    if (trouble.heldDropped != 0) {
        parts.push_back(counted(trouble.heldDropped, "delayed message", "delayed messages",
                                "dropped, too many were waiting"));
    }
    if (trouble.clockTicksSkipped != 0) {
        parts.push_back(counted(trouble.clockTicksSkipped, "MIDI clock tick", "MIDI clock ticks",
                                "skipped after a stall"));
    }
    window_->set_output_trouble(shared(joined(parts)));
}

void WindowController::retryControls(double now) {
    if (oscControlWanted_ && !oscControl_.running() && oscControlRetryAt_ >= 0.0 &&
        now >= oscControlRetryAt_) {
        oscControlRetryAt_ = now + controlRetrySeconds_;
        control::OscControl::Config config = oscControl_.config();
        config.enabled = true;
        oscControl_.setConfig(config);
        try {
            oscControl_.start();
            oscControlProblem_.clear();
            oscControlRetryAt_ = -1.0;
            report("OSC control listening on " + std::to_string(oscControl_.port()) +
                       " \xE2\x80\x94 the port is free again.",
                   false);
        } catch (const std::exception& e) {
            // Still taken. Said on its own line already; the status line is not written again
            // every few seconds with the same thing.
            config.enabled = false;
            oscControl_.setConfig(config);
            oscControlProblem_ = oscControlProblem(e);
        }
        publishOscControl(false);
    }
    const std::string& port = control_.config().port;
    if (!port.empty() && !control_.running() && midiControlRetryAt_ >= 0.0 &&
        now >= midiControlRetryAt_) {
        midiControlRetryAt_ = now + controlRetrySeconds_;
        try {
            control_.start();
            midiControlProblem_.clear();
            midiControlRetryAt_ = -1.0;
            report("Control input on " + control_.portName() + " \xE2\x80\x94 it is back.", false);
        } catch (const std::exception&) {
            midiControlProblem_ = midiControlProblem(port);
        }
        publishMidiControl();
    }
    // The MIDI inputs listened to, looked for on the machine: one pulled out is said to be, and
    // opened again under everything listening to it when it is back (`recheckMidiInputs`). And both
    // lists, for the pickers. A few milliseconds of this thread, every few seconds.
    if (now >= inputsCheckAt_) {
        inputsCheckAt_ = now + controlRetrySeconds_;
        const MidiPorts listed = midiPortLister_ ? midiPortLister_()
                                                 : MidiPorts{output::listMidiInputPorts(),
                                                             output::listMidiOutputPorts()};
        if (inputs_.openPorts() > 0 || !inputs_.lostPorts().empty()) {
            recheckMidiInputs(listed.inputs);
        }
        relistMidi(listed);
        // **And a START of its own that a source was not there for** (`startAtLaunch`), as an
        // input's is waited for: a MIDI clock once its device is on the list, and the others as
        // often. Not under a picker the operator has open, nor while START is being carried out.
        // **Without a word until it works or fails another way**: as a press of the button it said
        // how to start over whatever was on the line, every few seconds, and in the event log.
        if (startWhenFound_ && following() && !running() && !runPending_ &&
            !window_->get_hand_on() && window_->get_timing_ready() &&
            (timing_ != Timing::MidiClock || output::findMidiPort(listed.inputs, clockPort_)) &&
            startFollowing(false)) {
            followingBegan({});
        }
    }
    // The card the CDJs were joined on, looked for on the machine: gone — a cable plugged back
    // in, a new link-local address — and the network leaves and joins again on the card they are
    // heard on now. From here, because listing the cards takes milliseconds, and the network's
    // own thread stamps each beat as it reads it. Nothing is listed while it is not joined.
    if (timing_ == Timing::ProLink && followed_.running() && now >= cdjCheckAt_) {
        cdjCheckAt_ = now + controlRetrySeconds_;
        cdjs_->recheckCard();
    }
    // And while stopped, the cards themselves, for the card list: one plugged in, taken out or
    // given a new address is on it within as long. Not while running: the list is locked, and
    // the card joined on is the one looked for.
    if (timing_ == Timing::ProLink && !followed_.running() && now >= cdjCardsAt_) {
        listCdjCards(now);
    }
}

void WindowController::relistMidi(const MidiPorts& listed) {
    // **A MIDI device plugged in is one of the pickers' choices within a few seconds, running or
    // not.** The lists were read at the start and by RESCAN alone, which is refused while an input
    // is open: picking a pad plugged in mid-show took a STOP, and the rig dark with it. Not under
    // a list the operator has open, which is given new choices once it is closed.
    if ((listed.inputs == midiInputPorts_ && listed.outputs == midiPorts_) ||
        window_->get_hand_on()) {
        return;
    }
    midiInputPorts_ = listed.inputs;
    midiPorts_ = listed.outputs;
    if (listDevicesFor(runner_.snapshot().outputs)) {
        placeDevices(targetDrafts_); // each row on its own device, wherever that now is in the list
        publishPortLists();
        publishTargetRows();
    } else {
        publishPortLists();
    }
}

void WindowController::placeDevices(std::vector<OutputRow>& rows) const {
    for (OutputRow& row : rows) {
        if (row.kind_index == static_cast<int>(output::OutputTarget::Kind::Midi) ||
            row.kind_index == static_cast<int>(output::OutputTarget::Kind::MidiClock)) {
            splitAddress(row, deviceNames_);
        }
    }
}

void WindowController::recheckMidiInputs(const std::vector<std::string>& listed) {
    const midi::MidiInputHub::Recheck changed = inputs_.recheck(listed);
    for (const std::string& name : changed.lost) {
        report("MIDI input " + name +
                   " is not plugged in any more \xE2\x80\x94 listening again as soon as it is.",
               true);
    }
    for (const std::string& name : changed.back) {
        report("MIDI input " + name + " is back, and listened to again.", false);
    }
    for (const std::string& why : changed.refused) {
        report("MIDI input back but would not open \xE2\x80\x94 another program may have it: " +
                   why,
               true);
    }
    if (!changed.lost.empty() || !changed.back.empty() || !changed.refused.empty()) {
        publishMidiControl();
        publishTiming();
    }
}

void WindowController::publishRowProblems(const output::OutputRunner::Snapshot& live) {
    std::map<std::string, std::string> problems;
    for (const output::Transports::Problem& problem : live.outputProblems) {
        problems[problem.id] = problem.why;
    }
    for (const output::OutputTarget& target : live.outputs) {
        const bool device = target.kind == output::OutputTarget::Kind::Midi ||
                            target.kind == output::OutputTarget::Kind::MidiClock;
        if (device && target.enabled && problems.count(target.id) == 0 &&
            std::find(live.lostMidi.begin(), live.lostMidi.end(), target.device) !=
                live.lostMidi.end()) {
            problems[target.id] = "\"" + target.device +
                                  "\" has stopped responding \xE2\x80\x94 unplugged? takt4 keeps "
                                  "trying to reopen it";
        }
        if (target.kind == output::OutputTarget::Kind::Link && !linkPeersProblem_.empty()) {
            problems[target.id] = linkPeersProblem_;
        }
    }
    if (problems == rowProblems_) {
        return;
    }
    rowProblems_ = std::move(problems);
    publishTargetRows();
}

bool WindowController::sayOutputTrouble(const std::string& error) {
    // **Every output that cannot be reached, not only the one just found out.** One status line,
    // and a MIDI device left at home and a host that will not resolve are both things the operator
    // has to hear about — the second used to write the first away.
    std::string found;
    for (const std::string& problem : outputProblemsShown_) {
        found += (found.empty() ? "outputs: " : "; ") + problem;
    }
    if (!found.empty()) {
        found += ".";
    } else if (!error.empty()) {
        found = "outputs: " + error;
    }
    std::string text = outputComplaint_;
    text += (text.empty() || found.empty() ? "" : " ") + found;
    if (text.empty()) {
        (void)clearTrouble(StatusLine::Trouble::Outputs);
        return false;
    }
    raiseTrouble(StatusLine::Trouble::Outputs, text);
    return true;
}

void WindowController::publishOutputProblems(
    const std::vector<output::Transports::Problem>& found) {
    std::vector<std::string> problems;
    for (const output::Transports::Problem& problem : found) {
        problems.push_back(problem.text);
    }
    if (problems == outputProblemsShown_) {
        return;
    }
    // **For as long as it is so.** Said as news it was gone after eight seconds, and one found out
    // while the window was still being made — a name with no network to look it up on fails at
    // once — was behind what the window said of its start, and never seen at all.
    outputProblemsShown_ = problems;
    if (!sayOutputTrouble({})) {
        report("outputs: every output can be reached again.", false);
    }
}

void WindowController::publishLostMidi(const std::vector<std::string>& lost,
                                       const std::vector<output::OutputTarget>& outputs) {
    if (lost == lostMidiShown_) {
        return;
    }
    // Said when it changes, in words: a lighting desk or a sequencer that has stopped hearing
    // takt4 is otherwise invisible from here, and the output thread is already trying to bring
    // it back once a second.
    for (const std::string& name : lost) {
        if (std::find(lostMidiShown_.begin(), lostMidiShown_.end(), name) == lostMidiShown_.end()) {
            report("MIDI device \"" + name +
                       "\" has stopped responding — unplugged? takt4 keeps trying to reopen it.",
                   true);
        }
    }
    for (const std::string& name : lostMidiShown_) {
        // Back only if something still sends to it: a device leaves this list as well when its
        // row is removed or switched off, and "is back" would be untrue of one still unplugged.
        const bool used = std::any_of(outputs.begin(), outputs.end(), [&](const auto& target) {
            return target.enabled &&
                   (target.kind == output::OutputTarget::Kind::Midi ||
                    target.kind == output::OutputTarget::Kind::MidiClock) &&
                   target.device == name;
        });
        if (used && std::find(lost.begin(), lost.end(), name) == lost.end()) {
            report("MIDI device \"" + name + "\" is back.", false);
        }
    }
    lostMidiShown_ = lost;
}

void WindowController::publishStopped() {
    window_->set_running(false);
    // A set of taps does not span a stop, and the button must not go on counting. Nor
    // does a pin: `BeatEngine::start` reseeds the tracker, which lets go of it, so a pin
    // still in flight here would be showing an intention the next run will not honour.
    taps_.reset();
    pinPosted_.reset();
    // A snap that never landed does not survive a stop either; the next run reseeds the
    // tracker, so there is no beat coming that it was waiting for.
    snapAwaitingBeat_.reset();
    window_->set_snap_pending(false);
    publishTaps();
    publishIdleReadouts(*window_);
    publishOptions();
    if (!line_.lastWasError()) {
        sayHowToStart();
    }
}

std::string WindowController::latencyLine() const {
    const audio::InputStream* stream = tracker_.stream();
    if (stream == nullptr) {
        return {};
    }
    const double resamplerMs =
        1000.0 * static_cast<double>(stream->resamplerDelayFrames()) / stream->sampleRate();
    // **Taken out of every beat's time**: each beat is stamped with when its audio was at the
    // input, whatever the buffer size, so none of these moves an output — and a buffer size
    // changed in the driver's panel reopens the input and is said again here. The figures alone:
    // "latency taken out of the beat times: " before them made the line so long the window had
    // to be widened a long way to stop it wrapping.
    // The total, and the input's share of it — the part a buffer size changed in the driver's
    // panel moves; the conversion and the analysis are takt4's own and do not. Short enough for
    // the bar's second line beside "autosave off" at the window's opening width.
    const double inputMs = stream->inputLatencySeconds() * 1000.0;
    return "latency " + fixed(inputMs + resamplerMs + 40.0, 1) + " ms, " + fixed(inputMs, 1) +
           " of it the input's";
}

void WindowController::publishOpenStream(const std::string& said) {
    const audio::InputStream* stream = tracker_.stream();
    if (stream == nullptr || !tracker_.current()) {
        return;
    }
    // An import that moved the show to this input said so, and that is what stays said: see
    // `importFrom`. It fills the two lines itself, so the latency figures wait for the next START.
    if (!said.empty()) {
        setStatus(said, false);
        return;
    }
    const engine::LiveTracker::Running& running = *tracker_.current();
    const std::string inputs =
        running.selection.count == 2
            ? "In " + std::to_string(running.selection.channels[0] + 1) + " + " +
                  std::to_string(running.selection.channels[1] + 1) + " (stereo)"
            : inputName(running.selection.channels[0]);
    // Two lines: what is being listened to, and the latency figures on a line of their own,
    // so neither is broken across the other.
    // What is listened to, at what rate: the rate it is converted to, and whether the driver
    // or takt4 picks the channel out ("native pick"), said nothing an operator could act on.
    setStatus(inputs + " of " + running.device.name + " \xC2\xB7 " +
                  fixed(stream->sampleRate(), 0) + " Hz\n" + latencyLine(),
              false);
}

void WindowController::publishOptions() {
    const Options live = tracker_.engine().tempoOptions();
    if (posted_) {
        if (!sameSettings(live, *posted_)) {
            // A change is in flight. Leave the controls showing it: the inference thread
            // applies a posted command within about two milliseconds, but a redraw landing
            // inside that window would read the old value back and snap the slider out
            // from under the operator's finger.
            //
            // The deadline only runs while the engine does, because only then is anything
            // draining the queue. A change made to a stopped tracker waits there until the
            // next start — `BeatEngine::start` applies it before its first frame — so
            // showing it rather than counting it out is the window telling the truth.
            if (!tracker_.running() || ++settling_ <= kSettleRedraws) {
                return;
            }
        }
        // Either the engine has it, or it never took it — a `SetTempoOptions` superseded
        // by a tap, say. Both end the same way: the window stops showing what it sent and
        // goes back to showing what the tracker has.
        posted_.reset();
    }
    publishTempoOptions(*window_, live, followedLatency());
}

void WindowController::publishPin() {
    const bool live = source_.state().pinned;
    if (pinPosted_) {
        if (live != *pinPosted_) {
            // The race `publishOptions` guards, for the same reason and on the same
            // deadline: a redraw landing between the post and the inference thread
            // draining it would read the old value back and un-light the button under the
            // operator's finger.
            if (!tracker_.running() || ++pinSettling_ <= kSettleRedraws) {
                window_->set_pinned(*pinPosted_);
                return;
            }
        }
        pinPosted_.reset();
    }
    window_->set_pinned(live);
}

void WindowController::setStatus(const std::string& text, bool error) {
    if (constructing_ && error) {
        startupErrors_.push_back(text); // shown together once the window is up; see there
    }
    disarmReplacing(); // something else has been done
    disarmOutput();
    line_.say(text, error, nowSeconds());
    logStatus(text, error);
}

void WindowController::logStatus(const std::string& text, bool error) {
    refreshStatus();
    // And to a show controller listening, as `/status/log` (`remote`), and the file, when it is
    // kept.
    remoteLog_.push(remote::LogLine{error ? "warning" : "info", text});
    eventLog_.write(error, text);
}

void WindowController::raiseTrouble(StatusLine::Trouble which, const std::string& text) {
    if (line_.troubleText(which) == text) {
        return;
    }
    line_.raise(which, text, nowSeconds());
    logStatus(text, true);
}

bool WindowController::clearTrouble(StatusLine::Trouble which) {
    const std::string said = line_.troubleText(which);
    const bool was = line_.clear(which);
    if (was) {
        eventLog_.write(false, "Over: " + said);
    }
    refreshStatus();
    return was;
}

void WindowController::refreshStatus() {
    refreshStatus(nowSeconds());
}

void WindowController::refreshStatus(double now) {
    const StatusLine::Line line = line_.shown(now);
    if (line == statusShown_) {
        return;
    }
    statusShown_ = line;
    // Through `shared`, and so through `io::validUtf8`: this is where exception messages land,
    // and those carry driver and device names in whatever encoding their library used.
    window_->set_status(shared(line.text));
    window_->set_status_is_error(line.error);
}

void WindowController::writeTickProbe() {
    if (std::ofstream probe(tickProbe_, std::ios::trunc); probe) {
        probe << static_cast<unsigned long long>(ticks_) << '\n';
    }
    // And a big, moving mark on screen, because the count in the file only says the round
    // happened — it says nothing about whether anything reached the screen, which is a
    // different claim and the one that was wrong. The input meter, swept, because it is wide
    // and unmistakable in a screenshot.
    window_->set_input_level(static_cast<float>(ticks_ % 60) / 60.0f);
    setStatus("tick " + std::to_string(ticks_), false);
}

void WindowController::superviseNow(double now) {
    // Once at a time: a dialog opened from inside a round would otherwise run the supervision a
    // second time, inside the first.
    if (!session_.wanted() || supervising_) {
        return;
    }
    supervising_ = true;
    struct Done {
        bool& flag;
        ~Done() { flag = false; }
    } const done{supervising_};
    audio::InputWatchdog::Reading reading;
    audio::AsioDriverEvents events;
    if (!session_.lost() && tracker_.stream() != nullptr) {
        if (openedInput() != nullptr && openedInput()->selection.count == 2) {
            superviseStereo(tracker_.stream()->stereo(), now);
        }
        reading = session_.watch(now);
        if (openedInput() != nullptr && openedInput()->device.hostApi == audio::HostApiKind::Asio) {
            events = audio::takeAsioDriverEvents();
        }
    }
    superviseInput(reading, events, now);
}

void WindowController::superviseThroughModalLoops() {
    if (modalPump_ == 0) {
        modalPump_ = pumpThroughModalLoops(&WindowController::superviseWhileBlocked, this,
                                           kModalPumpMilliseconds);
    }
}

void WindowController::superviseWhileBlocked(void* self) {
    // From Windows' own timer, which every message loop on this thread serves — a file dialog's,
    // the system menu's, a message box's — where Slint's timers, and so `tick`, do not run. Only
    // when `tick` has not: it supervises the input itself.
    auto* const controller = static_cast<WindowController*>(self);
    const double now = controller->nowSeconds();
    if (now - controller->lastTickAt_ < kTickMissedSeconds) {
        return;
    }
    controller->superviseNow(now);
}

void WindowController::pumpWhileDragged(void* self) {
    // Called from inside Windows' drag loop, on this same thread — see `native_window.hpp`.
    // One ordinary round plus the redraw the event loop would otherwise have asked for.
    auto* const controller = static_cast<WindowController*>(self);
    controller->tick();
    controller->window_->window().request_redraw();
    if (controller->editor_.visible()) {
        controller->editor_.window().window().request_redraw();
    }
}

void WindowController::tick() {
    redraw();
    sayEventLogTrouble();
    lookForMissingInput(nowSeconds());
    if (nowSeconds() - lateCheckedAt_ >= 0.5) {
        lateCheckedAt_ = nowSeconds();
        refreshLateNotes();
    }
    // Whether the show is still the preset last loaded or saved: twice a second rather than every
    // round, as it compares the whole show, and only until it first differs ("changed since").
    if (loadedShow_ && !showModified_ && nowSeconds() - modifiedCheckedAt_ >= 0.5) {
        modifiedCheckedAt_ = nowSeconds();
        showModified_ = !(currentSettings().preset == *loadedShow_);
        if (showModified_) {
            publishPresets(presetList_); // "changed since", on its row
        }
    }
    // What takt4 says about itself, for the heartbeat and the control socket's answers: after the
    // redraw, whichever way it ended, so it says what the window has just shown — a lock with the
    // word the window put beside it, not the word of the redraw before.
    remoteBoard_.publish(remoteStatus());
}

void WindowController::redraw() {
    ++ticks_;
    refreshStatus(); // news gives way to a trouble there still is
    lastTickAt_ = nowSeconds();
    // START or STOP carried out a moment ago: the button takes presses again. See
    // `requestToggleRun`.
    if (!runPending_ && window_->get_run_busy() &&
        nowSeconds() - runSettledAt_ >= kRunGraceSeconds) {
        window_->set_run_busy(false);
        if (!rescanKeep_) {
            startAfterLook(std::exchange(startAfterLook_, false)); // the look ended meanwhile
        }
    }
    if (!tickProbe_.empty()) {
        writeTickProbe();
    }
    // The presets window's list, for a file put in the folder by hand while it is open: asked for
    // and picked up when it comes (`PresetLook`).
    if (presetsWindow_ && (*presetsWindow_)->window().is_visible()) {
        if (nowSeconds() - presetsListedAt_ >= 2.0) {
            presetsListedAt_ = nowSeconds();
            presetLook_.ask(presetsFolder_);
        }
        if (std::optional<std::vector<std::string>> names = presetLook_.take();
            names && *names != presetList_) {
            publishPresets(std::move(names));
        }
    }
    // Half a second apart rather than every round: this walks the thread's top-level windows
    // and subclasses any it has not already, which is how the editor gets covered when it is
    // opened later. Doing it at all is what stops the whole window freezing while it is
    // dragged; doing it thirty times a second would be a list walk for nothing.
    if (ticks_ % 15 == 1) {
        keepPaintingWhileDragged(&WindowController::pumpWhileDragged, this);
    }
    // Before the early return: a MIDI message arrives on RtMidi's thread, so what it
    // changed — a learn that took, a control that was seen — only reaches the window on a
    // redraw, and binding buttons is something an operator does *before* pressing Start.
    // Unforced, so the port field is left alone unless the port itself has moved.
    publishControl(false);
    // A control input that was asked for and would not open, tried again when it is due — so a
    // port another program lets go of, or a controller plugged back in, is picked up by itself.
    retryControls(nowSeconds());
    // What a show controller asked for over the network, through this window's own functions.
    carryOutRemote();
    // And what the output thread made of the last change posted to it. **Here rather than at
    // the post**, because `post` is asynchronous while the tracker runs: the thread applies a
    // command about a millisecond later, so `lastError()` read straight after posting one
    // gives what the *previous* command left, which is empty. A MIDI device that is not on
    // this machine was therefore reported while the tracker was stopped and silently ignored
    // while it ran — the wrong way round, since a set is when it matters.
    if (const std::string error = runner_.lastError(); error != outputErrorShown_) {
        outputErrorShown_ = error;
        if (!error.empty()) {
            raiseTrouble(StatusLine::Trouble::Outputs, "outputs: " + error);
        }
    }
    // Above the early return with it, and for a related reason: what these two watch is
    // the engine's own state, which moves whether or not a device is open. A test drives
    // the engine directly without one, and holding the button lit forever there would be
    // the window lying about a snap that had in fact landed.
    publishSnap();
    // And the rules, for the same reason twice over: they fire on the output thread, and
    // the editor is where an operator watches them. Both above the early return — a rule
    // can be built and tested with no device open, which is exactly how one gets built.
    //
    // The editor first: it is what drains the fired log, and `publishTriggers` shows the
    // last message out of what the drain found. The other way round the TRIGGERS row was
    // always one redraw stale, which at 30 Hz nobody would see but which would be a lie.
    editor_.tick();
    // And the patch editor, whose live level bars are the one thing in that window that moves
    // on its own — and the only way to watch a fade happen with no fixture plugged in. It
    // costs nothing while the window is closed.
    patch_.tick();
    publishTriggers();
    // Above the early return too: a rig is mostly built with the tracker stopped, and that is
    // exactly the work a crash would otherwise take with it. See `enableAutosave`.
    // A second press nobody made.
    if (outputArmed_.lapse(nowSeconds())) {
        publishTargetRows();
    }
    if (replacing_.lapse(nowSeconds())) {
        window_->set_import_armed(false);
        publishPresets(presetList_);
    }
    if (!heldAutosave_.empty() && savingSince_ >= 0.0) {
        (void)takeSaved(nowSeconds()); // a SAVE its folder had not answered
    }
    if (!autosaveFile_.empty() && ticks_ % kAutosaveCheckTicks == 0) {
        autosave(nowSeconds());
    }
    // A RESCAN the drivers have answered, and a table nobody listed, before anything below can
    // open a device from the list.
    pollRescanAsked();
    followDeviceTable();
    // The input's health, above the early return because an outage is exactly when no stream
    // is open: the tracker is stopped between attempts to bring it back. See `superviseInput`.
    superviseNow(nowSeconds());
    publishDriverState();
    // The timing input's readings — what a source picked is saying, running or not.
    publishTiming();
    if (followed_.running()) {
        publishFollowedTrace();
        publishState();
        publishOutputs();
        return;
    }
    if (!tracker_.running()) {
        if (session_.phase() == InputSession::Phase::Restarting) {
            // Begun afresh with the input still to open: "locked" stood here, and went out as
            // `/status/state`, for the seconds a driver can take.
            publishState();
        }
        // The outputs keep going through an outage, so what they are doing is still shown.
        if (runner_.running()) {
            publishOutputs();
        }
        return;
    }

    // Every frame since the last tick joins the trace, newest at the right — every frame of
    // the network's, that is, with a beat called on one the engine interpolated carried to
    // the next (`appendToTrace`).
    bool moved = false;
    engine::EngineFrame frame;
    while (tracker_.engine().popFrame(frame)) {
        moved = appendToTrace(trace_, traceBeatPending_, frame) || moved;
    }
    if (moved) {
        publishTrace();
    }

    // The beats are not drained here: `runner_` is the single consumer of that ring, and
    // two of them would each take half of them. The frame ring above is a different ring
    // with a different consumer, which is this.

    // A set of taps that has gone quiet is over: `TapTempo` starts a fresh set on the next
    // tap anyway, and until then the button should not claim to be counting one.
    if (taps_.taps() > 0 && nowSeconds() - lastTapSeconds_ > taps_.options().timeoutSeconds) {
        taps_.reset();
        publishTaps();
    }

    publishState();
    publishLevels();
    publishLoad(nowSeconds());
    // Peers come and go, and the beat counter is the only thing on screen that says a
    // transport is really doing something.
    publishOutputs();
}

void WindowController::publishTrace() {
    for (std::size_t i = 0; i < trace_.size(); ++i) {
        traceModel_->set_row_data(i, trace_[i]);
    }
}

void WindowController::publishState() {
    const tracking::TempoState state = source_.state();
    publishTempoState(*window_, state);
    publishBeatDots(state);
    // After it: publishTempoState shows what the engine has, and this is the one property
    // the window may legitimately be showing ahead of it.
    publishPin();
    publishOptions();
}

void WindowController::publishBeatDots(const tracking::TempoState& state) {
    if (state.beatInBar == 0 || state.waitingForPulse) {
        // Stopped, reset, or no beat yet: nothing fired before this holds — after a silence
        // either, when it waits for a beat again and the last one fired would be lit over "no beat".
        dotBeatInBar_ = 0;
        dotsDue_.clear();
        dotTimer_.stop();
        return;
    }
    const output::OutputRunner::ShownBeat shown =
        shownBeatSource_ ? shownBeatSource_() : runner_.shownBeat();
    if (shown.serial != dotSerial_) {
        dotSerial_ = shown.serial;
        // Ahead of its time, as a locked beat is whenever the latency leaves room: lit when it is
        // played, by the timer rather than on whichever redraw comes after. **Queued behind the
        // beats still waiting, never in their place**: an output's negative delay fires each beat
        // that much early, and a row at -520 ms fires it more than a beat early at 128 BPM. With
        // one timer restarted by every beat, the timer never fired, and from the lock on the dots
        // stayed on the last beat heard. One played no later than a beat still waiting takes that
        // one's place — the latency was turned down between them.
        while (!dotsDue_.empty() && dotsDue_.back().due >= shown.due) {
            dotsDue_.pop_back();
        }
        dotsDue_.push_back(DotBeat{shown.due, shown.beatInBar, shown.bars});
        if (dotsDue_.size() > kMaxDotsDue) {
            dotsDue_.pop_front();
        }
        showDueDots();
    } else if (!dotsDue_.empty() && !dotTimer_.running()) {
        showDueDots();
    }
    if (dotBeatInBar_ != 0) {
        window_->set_beat_in_bar(static_cast<int>(dotBeatInBar_));
        window_->set_bars(static_cast<int>(dotBars_));
    }
}

void WindowController::showDueDots() {
    const double now = runner_.elapsed();
    bool played = false;
    while (!dotsDue_.empty() && dotsDue_.front().due - now <= 0.001) {
        dotBeatInBar_ = dotsDue_.front().beatInBar;
        dotBars_ = dotsDue_.front().bars;
        dotsDue_.pop_front();
        played = true;
    }
    if (played) {
        window_->set_beat_in_bar(static_cast<int>(dotBeatInBar_));
        window_->set_bars(static_cast<int>(dotBars_));
    }
    if (dotsDue_.empty()) {
        dotTimer_.stop();
        return;
    }
    // The earliest waiting beat's own time, which no beat fired after it moves.
    const double wait = dotsDue_.front().due - now;
    dotTimer_.start(slint::TimerMode::SingleShot,
                    std::chrono::milliseconds(std::max<long long>(1, std::llround(wait * 1000.0))),
                    [this] { showDueDots(); });
}

void WindowController::publishLevels() {
    float loudest = -1.0f; // negative: no hop arrived this tick
    float peak = 0.0f;
    audio::HopLevel level;
    while (tracker_.popLevel(level)) {
        loudest = std::max(loudest, level.rms);
        peak = std::max(peak, level.peak);
        musicLevel_.hop(level.rms);
        ++hopsSinceOpened_;
        soundSinceOpened_ = soundSinceOpened_ || level.peak > 0.0f;
    }
    peak_ = std::max(peak, peak_ * kPeakDecay);
    if (loudest < 0.0f) {
        // Nothing arrived this tick: let the peak fall, leave the reading where it was
        // rather than flashing to silence.
        window_->set_input_peak(peak_);
        return;
    }
    lastLevelDb_ = audio::toDbfs(loudest);
    publishInput(*window_, loudest, peak_);
}

void WindowController::publishLoad(double now) {
    audio::InputStream* stream = tracker_.stream();
    if (stream != loadStream_) {
        // Another stream, or none: a second of its own, from nothing.
        loadStream_ = stream;
        lastLoad_ = 0.0;
        loadWorst_ = 0.0;
        loadSince_ = now;
    }
    if (stream == nullptr) {
        return;
    }
    // The worst callback of each whole second, for the status: taken from the stream every
    // redraw, and handed on once a second.
    loadWorst_ = std::max(loadWorst_, stream->takeLoad());
    if (now - loadSince_ >= 1.0) {
        lastLoad_ = loadWorst_;
        loadWorst_ = 0.0;
        loadSince_ = now;
    }
}

// --- the timing input ----------------------------------------------------------------------

WindowController::Timing WindowController::timingOf(std::string_view source) noexcept {
    if (source == settings::kTimingLink) {
        return Timing::Link;
    }
    if (source == settings::kTimingMidiClock) {
        return Timing::MidiClock;
    }
    if (source == settings::kTimingProLink) {
        return Timing::ProLink;
    }
    return Timing::Audio;
}

std::string WindowController::timingName() const {
    switch (timing_) {
    case Timing::Link:
        return "Ableton Link";
    case Timing::MidiClock:
        return "MIDI clock";
    case Timing::ProLink:
        return "CDJs";
    case Timing::Audio:
        break;
    }
    return "beat detection";
}

std::optional<double> WindowController::followedLatency() const {
    return following() ? std::optional<double>(activeLatencySeconds()) : std::nullopt;
}

double WindowController::activeLatencySeconds() const {
    switch (timing_) {
    case Timing::Link:
        return timingLatency_.link;
    case Timing::MidiClock:
        return timingLatency_.midiClock;
    case Timing::ProLink:
        return timingLatency_.proLink;
    case Timing::Audio:
        break;
    }
    return settings().latencyOffsetSeconds;
}

void WindowController::pickTiming(int index) {
    if (index < 0 || index > static_cast<int>(Timing::ProLink)) {
        return;
    }
    // Only while stopped, as the audio pickers: the box is locked while running, and this is
    // the way in for a test and an import too.
    if (running()) {
        publishTiming();
        setStatus("Stop first: where the beats come from can only be changed while stopped.", true);
        return;
    }
    timing_ = static_cast<Timing>(index);
    startWhenFound_ = false; // it was for the source before this one
    startAfterLook_ = false;
    applyTiming();
    // **What START needs is said over an error too**, which was about the source left: the audio's
    // "No input device" stayed up over the MIDI clock's "pick its input", and the clock's over the
    // audio picked back. Over anything else `publishStopped` says it.
    const bool overAnError = statusShown_.error;
    publishStopped();
    if (overAnError) {
        sayHowToStart();
    }
}

void WindowController::applyTiming() {
    // The output thread, the control surfaces and this window's buttons all read the switch.
    if (following()) {
        source_.select(followed_);
    } else {
        source_.select(tracker_.engine());
    }
    // **Link is the follower's from the moment it is picked**, not from START: a session of
    // takt4's own, switched on and alone while the operator sets up, would be the older one when
    // the DJ's app arrives and win the merge — the DJ's app would take takt4's tempo.
    runner_.post(output::OutputCommand::linkFollowing(timing_ == Timing::Link));
    // And no MIDI clock out to the device the clock comes in from, which could come straight
    // back round.
    runner_.post(output::OutputCommand::clockInput(timing_ == Timing::MidiClock ? clockPort_
                                                                                : std::string()));
    runner_.setLatencySeconds(activeLatencySeconds());
    // The rules that fire only on what the audio says: said in the editor, and not counted active.
    editor_.setTimingSource(following() ? timingName() : std::string());
    countRules();
    // Listened to while Link is picked and stopped, for the row's "3 peers seen"; the follower
    // takes it over at START. Nothing is joined or sent.
    if (timing_ == Timing::Link) {
        if (!linkWatch_.isOpen()) {
            std::string problem;
            (void)linkWatch_.open(problem);
        }
    } else {
        linkWatch_.close();
    }
    // The CDJs' network, listened to while they are picked — which players there are, for the
    // follow list — and nothing sent until START. A port that cannot be had is said on the row.
    if (timing_ == Timing::ProLink) {
        std::string problem;
        (void)cdjs_->open(problem);
        publishCdjFollowList(cdjs_->snapshot(), true);
        listCdjCards(nowSeconds());
        publishCdjCardList(cdjs_->snapshot(), false);
    } else {
        cdjs_->close();
    }
    publishTempoOptions(*window_, settings(), followedLatency());
    publishClockPortList();
    publishTiming();
}

void WindowController::pickClockPort(int index) {
    if (index <= 0) {
        setClockPort("");
        return;
    }
    std::vector<std::string> choices = midiInputPorts_;
    if (!clockPort_.empty() && !output::findMidiPort(midiInputPorts_, clockPort_)) {
        choices.push_back(clockPort_);
    }
    const auto at = static_cast<std::size_t>(index - 1);
    if (at < choices.size()) {
        setClockPort(choices[at]);
    }
}

void WindowController::setClockPort(const std::string& name) {
    if (followed_.running()) {
        publishClockPortList();
        setStatus("Stop first: the MIDI clock's input can only be changed while stopped.", true);
        return;
    }
    clockPort_ = name;
    if (timing_ == Timing::MidiClock) {
        startWhenFound_ = false; // it was for the port before this one, as an input's is
        runner_.post(output::OutputCommand::clockInput(clockPort_));
    }
    publishClockPortList();
    publishTiming();
    // What START needs has changed: said again, over what was said about the input before.
    if (timing_ == Timing::MidiClock && !constructing_) {
        sayHowToStart();
    }
}

void WindowController::publishLearnActions() {
    for (std::size_t i = 0; i < learnActions_.size() && i < learnActionLabels_->row_count(); ++i) {
        const control::ControlAction action = learnActions_[i];
        const bool off = following() && (action == control::ControlAction::Tap ||
                                         action == control::ControlAction::Lock);
        const slint::SharedString words(std::string(control::labelOf(action)) +
                                        (off ? " (off while following)" : ""));
        if (learnActionLabels_->row_data(i) != std::optional<slint::SharedString>(words)) {
            learnActionLabels_->set_row_data(i, words);
        }
    }
}

void WindowController::sayHowToStart() {
    if (!following()) {
        if (devices_.empty() && !inputMissing()) {
            const std::string asioProblem = audio::asioScanProblem();
            setStatus(asioProblem.empty() ? noInputWords() : asioProblem, true);
        } else if (inputMissing()) {
            sayInputMissing();
        } else {
            // The version is not repeated here: it is in the title bar and the status bar's
            // corner now, and unlike this line neither of them is spent by the next status.
            // An input is always shown picked when there is one: "pick an input" contradicted
            // the box above it.
            setStatus(device_ >= 0 && static_cast<std::size_t>(device_) < devices_.size()
                          ? "press Start to listen to " +
                                devices_[static_cast<std::size_t>(device_)].name + "."
                          : "pick an input and press Start.",
                      false);
        }
    } else if (timing_ == Timing::MidiClock && clockPort_.empty()) {
        setStatus("Pick the MIDI input the clock comes in on, then press Start.", true);
    } else {
        setStatus("press Start to follow " + timingName() + ".", false);
    }
}

void WindowController::setClockObey(bool obey) {
    clockObey_ = obey;
    clockFollower_.setObeyStartStop(obey);
    publishTiming();
}

void WindowController::setPhraseBars(int bars) {
    phraseBars_ = static_cast<std::uint32_t>(
        std::clamp(bars, 1, static_cast<int>(output::OscPublisher::kMaxPhraseBars)));
    // Written back, as the box is the owner's: one that is not would not move.
    window_->set_phrase_bars(static_cast<int>(phraseBars_));
    runner_.post(output::OutputCommand::phraseBars(phraseBars_));
}

void WindowController::pickMeters(int index) {
    // Not under a run: the picker is locked while one goes on, and a pick that reaches here
    // anyway — or a pick of the settings file's own list, which is what is already in force —
    // is put back as it was.
    if (!running() && index >= 0 && static_cast<std::size_t>(index) < kMeterChoices.size()) {
        meters_ = kMeterChoices[static_cast<std::size_t>(index)];
        (void)tracker_.setMeters(meters_);
    }
    publishMeters();
}

void WindowController::publishMeters() {
    std::vector<std::string> labels;
    int index = -1;
    for (std::size_t i = 0; i < kMeterChoices.size(); ++i) {
        labels.push_back(meterLabel(kMeterChoices[i]));
        if (kMeterChoices[i] == meters_) {
            index = static_cast<int>(i);
        }
    }
    if (index < 0) {
        // A list a settings file named that is none of the three, offered as itself: the box says
        // what is in force rather than one of the three it is not.
        index = static_cast<int>(labels.size());
        labels.push_back(meterLabel(meters_));
    }
    if (labels != meterLabels_) {
        auto model = std::make_shared<slint::VectorModel<slint::SharedString>>();
        for (const std::string& label : labels) {
            model->push_back(shared(label));
        }
        window_->set_meter_choices(model);
        meterLabels_ = std::move(labels);
    }
    window_->set_meter_index(index);
    window_->set_meter_offered(tracker_.engine().decoderKind() == tracking::Decoder::Forward);
}

void WindowController::setExternalBeatsPerBar(int beats) {
    if (!followed_.running()) {
        externalBeatsPerBar_ = static_cast<std::uint32_t>(std::clamp(beats, 1, 16));
    }
    publishTiming();
}

void WindowController::publishClockPortList() {
    publishClockPorts(*window_, midiInputPorts_, clockPort_);
}

bool WindowController::startFollowing(bool pressed) {
    timing::GridSource* source = testSource_;
    if (source == nullptr && timing_ == Timing::Link) {
        // Built the first time it is wanted, on the outputs' own session: two Link instances in
        // one process would be two peers.
        if (!linkFollower_) {
            linkFollower_.emplace(runner_.transports().link(), linkWatch_);
        }
        source = &*linkFollower_;
    } else if (source == nullptr && timing_ == Timing::ProLink) {
        std::string problem;
        if (!cdjs_->open(problem)) {
            sayCannotFollow("Cannot follow the CDJs: " + problem, pressed);
            return false;
        }
        source = cdjFollower_.get();
    } else if (source == nullptr) {
        if (clockPort_.empty()) {
            setStatus("Pick the MIDI input the clock comes in on, then press Start.", true);
            return false;
        }
        try {
            (void)clockFollower_.listen(clockPort_);
        } catch (const std::exception& e) {
            sayCannotFollow(std::string("Cannot follow the MIDI clock: ") + e.what(), pressed);
            return false;
        }
        clockFollower_.setObeyStartStop(clockObey_);
        source = &clockFollower_;
    }
    shownBeats_.clear();
    timing::BeatGrid::Options options;
    // The CDJs count four to the bar themselves.
    options.beatsPerBar = timing_ == Timing::ProLink ? 4 : externalBeatsPerBar_;
    followed_.start(*source, options);
    runningSource_ = source;
    return true;
}

void WindowController::sayCannotFollow(const std::string& why, bool pressed) {
    if (!pressed && startRefusal_ == why) {
        return;
    }
    startRefusal_ = why;
    setStatus(why + (startWhenFound_ ? " \xE2\x80\x94 takt4 goes on trying." : ""), true);
}

void WindowController::stopFollowing() noexcept {
    followed_.stop();
    clockFollower_.stopListening();
    runningSource_ = nullptr;
    shownBeats_.clear();
    // The Link follower closed its listener as the run ended, and the stopped row lists who can
    // be heard: opened again here, as picking Link opens it. The row said "cannot listen for Link
    // sessions" after every STOP.
    if (timing_ == Timing::Link && !linkWatch_.isOpen()) {
        try {
            std::string problem;
            (void)linkWatch_.open(problem);
        } catch (...) {
            // No memory for a socket: the row says it cannot listen, which is then true.
        }
    }
}

void WindowController::publishTiming() {
    publishLearnActions();
    TimingFacts facts;
    facts.index = timingIndex();
    facts.running = followed_.running();
    facts.state = followed_.state();
    facts.coasting = facts.running && followed_.coasting();
    facts.beatsPerBar = externalBeatsPerBar_;
    // The bar the run counts in, fixed at START — which an import while running can leave
    // different from the setting.
    facts.runBeatsPerBar = facts.running ? facts.state.beatsPerBar : 0;
    facts.obey = clockObey_;
    facts.ready = timing_ != Timing::MidiClock || !clockPort_.empty();
    if (timing_ == Timing::Link) {
        if (!facts.running) {
            // Listened to here while stopped: who can be heard, and nothing joined.
            linkWatch_.poll(nowSeconds());
            const std::vector<output::LinkPeer> peers = linkWatch_.peers();
            facts.canListen = linkWatch_.isOpen();
            facts.peersHeard = peers.size();
            facts.heardBpm = peers.empty() ? 0.0 : peers.front().bpm;
        } else if (linkFollower_ && runningSource_ == &*linkFollower_) {
            const timing::LinkFollower::Status status = linkFollower_->status();
            facts.peers = status.peers;
            facts.linkPhase = status.phase;
            facts.linkFailedJoins = status.failedJoins;
            facts.linkRetryIn = status.retryIn;
            facts.canListen = status.canListen;
            facts.linkProblem = linkFollower_->problem();
        }
    } else if (timing_ == Timing::MidiClock) {
        facts.port = clockPort_;
        if (facts.running) {
            const timing::MidiClockFollower::Status clock = clockFollower_.status();
            facts.ticking = clock.ticking;
            facts.placed = clock.placed;
            facts.stopObeyed = clock.stopped && clockObey_;
            facts.tickInBeat = clock.tickInBeat;
            facts.portLost = inputs_.isLost(clockFollower_);
        }
    } else if (timing_ == Timing::ProLink) {
        const timing::prolink::Network::Snapshot cdjs = cdjs_->snapshot();
        readCdjFacts(cdjs, facts);
        facts.cdjFollow = cdjFollow_;
        if (cdjPick_) {
            facts.cdjPicked = timing::prolink::pickText(*cdjPick_);
            facts.cdjPickMissing = !timing::prolink::pickedCard(cdjCards_, *cdjPick_).has_value();
        }
        const std::uint32_t heardOn = cdjHeardOn(cdjs);
        for (const timing::prolink::Interface& card : cdjCards_) {
            if (heardOn != 0 && card.ip == heardOn) {
                facts.cdjHeardOn = timing::prolink::cardText(card);
                break;
            }
        }
        publishCdjFollowList(cdjs, false);
        publishCdjCardList(cdjs, false);
    }
    publishTimingView(*window_, describeTiming(facts));
}

timing::prolink::Network::Config WindowController::cdjConfig() const {
    // Built in the member initialisers, before the settings are read: the card asked for is set
    // once they are (`setInterface`).
    timing::prolink::Network::Config config;
    config.clock = [this] { return runner_.transports().link().now().count(); };
    return config;
}

void WindowController::useCdjNetworkForTests(timing::prolink::Network::Config config) {
    if (followed_.running()) {
        return;
    }
    cdjFollower_.reset();
    cdjs_ = std::make_unique<timing::prolink::Network>(std::move(config));
    cdjs_->setFollow(cdjFollow_);
    cdjs_->setInterface(cdjPick_);
    cdjFollower_ = std::make_unique<timing::ProLinkFollower>(*cdjs_);
    cdjFollowNumbers_.clear();
    cdjFollowWords_.clear();
    // The test's own cards, from now on.
    cdjCards_.clear();
    cdjCardsAt_ = 0.0;
    if (timing_ == Timing::ProLink) {
        std::string problem;
        (void)cdjs_->open(problem);
        publishCdjFollowList(cdjs_->snapshot(), true);
        listCdjCards(nowSeconds());
        publishCdjCardList(cdjs_->snapshot(), false);
    }
}

void WindowController::publishCdjFollowList(const timing::prolink::Network::Snapshot& snapshot,
                                            bool force) {
    std::vector<CdjPlayer> players;
    for (const timing::prolink::Network::DeviceView& device : snapshot.devices) {
        if (device.kind == timing::prolink::DeviceKind::Player) {
            players.push_back({device.number, device.name});
        }
    }
    // What the list would say, compared with what it says: a picker is rebuilt only when its
    // entries change, never while it stands still under an open popup.
    std::vector<std::uint8_t> numbers{0};
    std::vector<std::string> words{"tempo master"};
    for (const CdjPlayer& player : players) {
        numbers.push_back(player.number);
        words.push_back(player.name);
    }
    if (cdjFollow_ != 0 && std::find(numbers.begin(), numbers.end(), cdjFollow_) == numbers.end()) {
        numbers.push_back(cdjFollow_);
        words.emplace_back(); // the one asked for, not heard
    }
    if (!force && numbers == cdjFollowNumbers_ && words == cdjFollowWords_) {
        return;
    }
    // Never under an open list: a player joining moved the rows under the pointer, and the click
    // meant for one deck picked another. Written the next redraw after it closes.
    if (!force && window_->get_cdj_follow_open()) {
        return;
    }
    cdjFollowNumbers_ = publishCdjFollow(*window_, players, cdjFollow_);
    cdjFollowWords_ = std::move(words);
}

void WindowController::pickCdjFollow(int index) {
    if (index < 0 || static_cast<std::size_t>(index) >= cdjFollowNumbers_.size()) {
        return;
    }
    setCdjFollow(cdjFollowNumbers_[static_cast<std::size_t>(index)]);
}

void WindowController::setCdjFollow(std::uint8_t player) {
    cdjFollow_ = player <= 15 ? player : std::uint8_t{0};
    cdjs_->setFollow(cdjFollow_);
    publishCdjFollowList(cdjs_->snapshot(), true);
    publishTiming();
}

void WindowController::listCdjCards(double now) {
    cdjCards_ = cdjs_->cards();
    cdjCardsAt_ = now + controlRetrySeconds_;
}

std::uint32_t
WindowController::cdjHeardOn(const timing::prolink::Network::Snapshot& snapshot) const {
    if (snapshot.heardIp == 0) {
        return 0;
    }
    const std::optional<timing::prolink::Interface> card =
        timing::prolink::cardFor(cdjCards_, snapshot.heardIp, snapshot.heardVia);
    return card ? card->ip : 0;
}

void WindowController::publishCdjCardList(const timing::prolink::Network::Snapshot& snapshot,
                                          bool force) {
    CdjCardList list = cdjCardList(cdjCards_, cdjPick_, cdjHeardOn(snapshot));
    if (!force && list == cdjCardList_) {
        return;
    }
    // Never under an open list: a card plugged in, or the CDJs heard on another, would move the
    // rows under the pointer. Written the first redraw after it closes.
    if (!force && window_->get_cdj_card_open()) {
        return;
    }
    const bool entriesToo =
        force || list.entries != cdjCardList_.entries || list.asides != cdjCardList_.asides;
    publishCdjCards(*window_, list, entriesToo);
    cdjCardList_ = std::move(list);
}

void WindowController::pickCdjCard(int index) {
    if (index < 0 || static_cast<std::size_t>(index) >= cdjCardList_.picks.size()) {
        return;
    }
    setCdjCard(cdjCardList_.picks[static_cast<std::size_t>(index)]);
}

void WindowController::setCdjCard(std::optional<timing::prolink::CardPick> pick) {
    if (followed_.running()) {
        // The box is locked while running; this is the way round it — a test, a race with START.
        // What it shows is put back.
        publishCdjCards(*window_, cdjCardList_, false);
        setStatus("Stop first: the CDJs' network card can only be changed while stopped.", true);
        return;
    }
    cdjPick_ = std::move(pick);
    cdjs_->setInterface(cdjPick_);
    // Not forced: the list is open while its entry's click is handled, and is written the first
    // redraw after it closes — a card from another computer drops off it once another is picked.
    publishCdjCardList(cdjs_->snapshot(), false);
    publishTiming();
}

void WindowController::publishFollowedTrace() {
    // What came in since the last round, this run's alone.
    timing::ExternalBeats::DisplayBeat beat;
    while (followed_.popDisplayBeat(beat)) {
        if (beat.run == followed_.runNumber()) {
            shownBeats_.push_back(beat);
        }
    }
    // Fifty columns to the second, the newest at the right, as the activation trace is drawn;
    // each beat a column lit full height at its own moment, and the one before it so it reads
    // at the plot's width.
    constexpr std::int64_t kColumnMicros = 20'000;
    const std::int64_t now = runner_.transports().link().now().count();
    const auto span = static_cast<std::int64_t>(trace_.size()) * kColumnMicros;
    while (!shownBeats_.empty() && now - shownBeats_.front().hostMicros > span) {
        shownBeats_.pop_front();
    }
    std::fill(trace_.begin(), trace_.end(), TracePoint{});
    for (const timing::ExternalBeats::DisplayBeat& shown : shownBeats_) {
        const std::int64_t back = std::max<std::int64_t>(now - shown.hostMicros, 0) / kColumnMicros;
        const auto last = static_cast<std::int64_t>(trace_.size()) - 1;
        for (const std::int64_t column : {last - back, last - back - 1}) {
            if (column >= 0 && column <= last) {
                // Run on at the last tempo, the source having gone: drawn dimmed, so a beat that
                // came is not taken for one that was guessed.
                trace_[static_cast<std::size_t>(column)] =
                    TracePoint{1.0f, shown.downbeat ? 1.0f : 0.0f, true, shown.coasted};
            }
        }
    }
    publishTrace();
}

// --- remote status and control ----------------------------------------------------------------

namespace {

/// The senders in `text` as the window keeps them — "192.168.1.50, 192.168.1.60" — with what was
/// not an address put in `rejected`.
std::string keptSenders(std::string_view text, std::vector<std::string>* rejected) {
    std::string kept;
    for (const std::uint32_t ip : remote::senderList(text, rejected)) {
        const std::string one = remote::Endpoint{ip, 0}.text();
        kept += (kept.empty() ? "" : ", ") + one.substr(0, one.rfind(':'));
    }
    return kept;
}

std::string quotedWords(const std::vector<std::string>& words) {
    std::string out;
    for (const std::string& word : words) {
        out += (out.empty() ? "\"" : ", \"") + word + "\"";
    }
    return out;
}

} // namespace

void WindowController::setRemoteSetup(bool on) {
    if (on == remoteSetupOn_) {
        publishRemoteSetup(false);
        return;
    }
    remoteSetupOn_ = on;
    applyRemoteSetup();
    setStatus(on ? "Remote setup on: a show controller may start and stop takt4 and change its "
                   "input, source and outputs over OSC, " +
                       remoteSendersText()
                 : std::string("Remote setup off."),
              false);
}

void WindowController::setRemoteFrom(const std::string& text) {
    std::vector<std::string> rejected;
    const std::string kept = keptSenders(text, &rejected);
    if (!rejected.empty()) {
        // **Nothing of a list with a mistake in it is taken**: what is left could be empty, and an
        // empty list lets any sender in — one typo would open remote setup to the whole network.
        publishRemoteSetup(true);
        if (text != remoteFromRefused_) {
            remoteFromRefused_ = text;
            setStatus("Remote setup: " + quotedWords(rejected) +
                          (rejected.size() == 1 ? " is not an address" : " are not addresses") +
                          " (four numbers, like 192.168.1.60), so the list is as it was.",
                      true);
        }
        return;
    }
    remoteFromRefused_.clear();
    const bool changed = kept != remoteFrom_;
    remoteFrom_ = kept;
    applyRemoteSetup();
    publishRemoteSetup(true);
    if (changed) {
        setStatus("Remote setup " + remoteSendersText(), false);
    }
}

void WindowController::loadRemoteSetup(const settings::MachineSettings& machine) {
    std::vector<std::string> rejected;
    remoteFrom_ = keptSenders(machine.oscRemoteFrom, &rejected);
    remoteFromRefused_.clear();
    // A list with something in it that is not an address was not written by this window, which
    // keeps only addresses: remote setup is left off rather than opened wider than it meant.
    remoteSetupOn_ = machine.oscRemoteSetup && rejected.empty();
    applyRemoteSetup();
    publishRemoteSetup(true);
    if (machine.oscRemoteSetup && !rejected.empty()) {
        setStatus("Remote setup is off: the settings file's list of senders has " +
                      quotedWords(rejected) + ", which " +
                      (rejected.size() == 1 ? "is not an address" : "are not addresses") +
                      ". Tick it again once the list is right.",
                  true);
    }
}

void WindowController::applyRemoteSetup() {
    control::OscControl::RemoteSetup setup;
    setup.allowed = remoteSetupOn_;
    setup.from = remote::senderList(remoteFrom_, nullptr);
    oscControl_.setRemoteSetup(std::move(setup));
    publishRemoteSetup(false);
}

void WindowController::publishRemoteSetup(bool force) {
    window_->set_osc_remote_setup(remoteSetupOn_);
    // Only when it has moved, or when a commit has to put the box back: the box shows this, and
    // writing it every redraw would put it back under a hand typing in it (see
    // `publishOscControl`).
    if (force || remoteFrom_ != remoteFromShown_) {
        remoteFromShown_ = remoteFrom_;
        window_->set_osc_remote_from(shared(remoteFrom_));
    }
}

std::string WindowController::remoteSendersText() const {
    if (oscControl_.config().localOnly) {
        return "from this machine only, as other machines are not allowed.";
    }
    if (remoteFrom_.empty()) {
        return "from any machine that reaches takt4's OSC port.";
    }
    return "from " + remoteFrom_ + " and this machine only.";
}

int WindowController::rowWithId(std::string_view id) const {
    for (std::size_t i = 0; i < targetDrafts_.size(); ++i) {
        if (std::string_view(targetDrafts_[i].id) == id) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

remote::Status WindowController::remoteStatus() const {
    remote::Status s;
    const bool followingNow = followed_.running();
    const tracking::TempoState state = followingNow ? followed_.state() : tracker_.engine().state();
    // Heard now: the source followed, or an input open and not lost — so a lock the engine still
    // holds from before an outage is not said as one.
    const bool hearing = followingNow || (tracker_.running() && !session_.lost());
    s.running = running();
    s.locked = hearing && state.locked;
    s.hunting = s.running && !s.locked;
    s.state = std::string(window_->get_lock_word());
    s.confidence = hearing ? state.confidence : 0.0;
    s.contrast = hearing ? state.contrast : 0.0;
    s.bpm = hearing ? state.bpm : 0.0;
    s.levelDb = !followingNow && tracker_.running() ? static_cast<double>(lastLevelDb_)
                                                    : remote::Status::kSilentDb;
    const std::optional<double> music = musicLevel_.dbfs();
    s.musicLevelDb =
        !followingNow && tracker_.running() && music ? *music : remote::Status::kSilentDb;
    s.load = !followingNow && tracker_.running() ? lastLoad_ : 0.0;
    s.dropouts = inputTroubleShown_.overflows + inputTroubleShown_.resyncs +
                 inputTroubleShown_.hopsDropped + inputTroubleShown_.framesDropped +
                 inputTroubleShown_.beatsDropped;
    s.source = std::string(remote::sourceName(timingIndex()));
    s.sourceOk = following() ? followingNow && state.locked
                             : tracker_.running() && !session_.lost() && state.locked;
    s.sourceDetail = following() ? std::string(window_->get_timing_detail())
                                 : ui::audioSourceDetail(std::string(window_->get_input_reading()),
                                                         s.state, s.sourceOk) +
                                       // Left as it is after too many reopens, however well it
                                       // is tracked: what comes of it is not to be relied on.
                                       (session_.held() ? " \xC2\xB7 " + inputReason_ : "");
    s.panic = runner_.panicked();
    s.loadedPreset = loadedPreset_;
    s.presetModified = showModified_;
    // What is open while it runs; what START would open while it does not.
    const audio::InputDevice* device = nullptr;
    if (openedInput() != nullptr) {
        device = &openedInput()->device;
    } else if (device_ >= 0 && static_cast<std::size_t>(device_) < devices_.size()) {
        device = &devices_[static_cast<std::size_t>(device_)];
    }
    if (device != nullptr) {
        s.audioHost = device->hostApiName;
        s.audioDevice = device->name;
        const audio::ChannelSelection channels =
            openedInput() ? openedInput()->selection : selection();
        s.audioChannel = channels.channels[0] + 1;
        s.audioMono = channels.count == 1;
    }
    if (const audio::InputStream* stream = tracker_.stream(); stream != nullptr) {
        s.audioRate = static_cast<int>(stream->sampleRate());
    }
    s.latencyMs = runner_.transports().latencySeconds() * 1000.0;
    s.version = std::string(window_->get_version());
    s.uptimeSeconds = std::chrono::duration_cast<std::chrono::seconds>(
                          std::chrono::steady_clock::now() - startedAt_)
                          .count();
    // The settings file's spellings, in `output::OutputTarget::Kind`'s order.
    constexpr std::array<std::string_view, 5> kKinds{"osc", "midi", "artnet", "midiclock", "link"};
    for (const OutputRow& row : targetDrafts_) {
        remote::OutputRow out;
        out.id = std::string(row.id);
        out.name = std::string(row.name);
        const auto kind = static_cast<std::size_t>(std::max(row.kind_index, 0));
        out.kind = std::string(kind < kKinds.size() ? kKinds[kind] : kKinds[0]);
        if (row.kind_index == static_cast<int>(output::OutputTarget::Kind::Midi) ||
            row.kind_index == static_cast<int>(output::OutputTarget::Kind::MidiClock)) {
            const auto picked = static_cast<std::size_t>(std::max(row.device_index, 0));
            out.host = picked > 0 && picked <= deviceNames_.size() ? deviceNames_[picked - 1]
                                                                   : std::string();
        } else if (row.kind_index != static_cast<int>(output::OutputTarget::Kind::Link)) {
            out.host = std::string(row.host);
            out.port = std::atoi(std::string(row.port).c_str());
        }
        out.enabled = row.enabled;
        out.delayMs = static_cast<double>(row.delay_ms);
        out.global = row.sends_namespace;
        out.problem = std::string(row.problem);
        s.outputs.push_back(std::move(out));
    }
    for (const audio::InputDevice& input : devices_) {
        s.devices.push_back({input.hostApiName, input.name, input.maxInputChannels});
    }
    return s;
}

void WindowController::carryOutRemote() {
    // A START or STOP under way, answered once it has settled: running, or not, as it was asked —
    // or refused with what the window said when it was not.
    if (remoteRun_ && !runPending_) {
        const bool running = this->running();
        const bool done = running == remoteRunWanted_;
        oscControl_.answer(*remoteRun_, done,
                           done ? std::string(running ? "running" : "stopped")
                                : std::string(window_->get_status()));
        remoteRun_.reset();
    }
    const auto now = std::chrono::steady_clock::now();
    for (const remote::Command& command : remoteCommands_.drain()) {
        std::string note;
        Verdict verdict = Verdict::Refused;
        if (std::chrono::duration<double>(now - command.queuedAt).count() >
            remote::CommandQueue::kStaleSeconds) {
            note = "busy: takt4's window was not taking changes when this came, and it is too old "
                   "to carry out now";
        } else {
            try {
                verdict = carryOut(command, note);
            } catch (const std::exception& e) {
                note = std::string("it failed: ") + e.what();
                verdict = Verdict::Refused;
            }
        }
        // Who asked, and what came of it, where the operator looks: a change made from somewhere
        // else is the one that must not go unsaid.
        setStatus("Remote, from " + command.from.text() + ": " + command.address +
                      " \xE2\x80\x94 " +
                      (verdict == Verdict::Refused ? "refused: " + note
                       : verdict == Verdict::Later ? std::string("under way")
                       : note.empty()              ? std::string("done")
                                                   : note),
                  verdict == Verdict::Refused);
        if (verdict != Verdict::Later) {
            oscControl_.answer(command, verdict == Verdict::Done, note);
        }
    }
}

WindowController::Verdict WindowController::carryOut(const remote::Command& command,
                                                     std::string& note) {
    using Kind = remote::Command::Kind;
    const bool running = this->running();
    const auto stopFirst = [&note] {
        note = "stop first: takt4 changes its input and its source only while stopped";
        return Verdict::Refused;
    };
    // **Not under the operator's hand.** A list open or a slider held on what a change rewrites
    // (`MainWindow.hand-on`): a preset load rewrites every output row in place and erases the
    // rows it has no more of, a source switch takes Link's delay away, and a pick then lands on
    // the row that took the place of the one it was opened on. Or typing in an output row not
    // yet applied, which an output change would apply half typed. Refused as busy; asked again
    // once the hand is off, it is carried out.
    const bool rewritesRows = command.kind == Kind::Preset || command.kind == Kind::Source ||
                              command.kind == Kind::Device || command.kind == Kind::Channel ||
                              command.kind == Kind::OutputAdd ||
                              command.kind == Kind::OutputEnable ||
                              command.kind == Kind::OutputDelay ||
                              command.kind == Kind::OutputGlobal;
    if (rewritesRows && (window_->get_hand_on() || draftsPending_)) {
        note = "busy: the operator has a list open or a slider held in takt4's window, or is "
               "typing in an output row; ask again in a moment";
        return Verdict::Refused;
    }
    switch (command.kind) {
    case Kind::Preset:
        // The show half only, as the window's own LOAD — never the input, the MIDI controls or
        // the OSC control this very command came in on (`loadPreset`). Running or not, as IMPORT.
        return loadPreset(command.text, note) ? Verdict::Done : Verdict::Refused;
    case Kind::Start:
    case Kind::Stop: {
        // Switches, never toggles: one already in the state asked for is answered, and done.
        const bool wanted = command.kind == Kind::Start;
        if (!wanted && !running && (quietStart_ || (!runPending_ && !remoteRun_))) {
            // **Nor started later**: a START waiting for its input, or for a look to end, was left
            // to come minutes after the controller had been told it was stopped. One of the
            // controller's own that is waiting with it is over, and told so.
            if (remoteRun_) {
                oscControl_.answer(*remoteRun_, false, "stopped before the input was open");
                remoteRun_.reset();
            }
            note = startWhenFound_ || startAfterLook_
                       ? "stopped already, and not waiting to start any more"
                       : "stopped already";
            stopWaiting();
            return Verdict::Done;
        }
        if (wanted && quietStart_ && startWhenFound_ && !remoteRun_) {
            remoteRun_ = command; // takt4's own is under way on this very input: answered with it
            remoteRunWanted_ = true;
            return Verdict::Later;
        }
        if (runPending_ || remoteRun_) {
            note = "busy: START or STOP is being carried out";
            return Verdict::Refused;
        }
        if (running == wanted) {
            note = wanted ? "running already" : "stopped already";
            return Verdict::Done;
        }
        if (wanted && !window_->get_timing_ready()) {
            note = "it cannot start: " + std::string(window_->get_status());
            return Verdict::Refused;
        }
        // **On the input saved, or one somebody picked**: with the interface not up yet a START
        // from a show controller opened whatever else there was, a webcam's microphone, and the
        // controller was told it was running.
        if (wanted && !following() && inputMissing()) {
            const bool other = device_ >= 0 && static_cast<std::size_t>(device_) < devices_.size();
            note =
                remembered_.deviceName + " is not here" +
                (other ? ", and nobody picked " + devices_[static_cast<std::size_t>(device_)].name
                       : std::string{}) +
                ": send audio/rescan once it is on, or audio/device to use another";
            return Verdict::Refused;
        }
        // The button's own moment after a press, when it takes none (`requestToggleRun`).
        if (window_->get_run_busy()) {
            note = "busy: START or STOP was carried out a moment ago";
            return Verdict::Refused;
        }
        requestToggleRun();
        remoteRun_ = command;
        remoteRunWanted_ = wanted;
        return Verdict::Later;
    }
    case Kind::Rescan:
        if (running) {
            note = "stop first: devices can only be looked for while nothing is open";
            return Verdict::Refused;
        }
        if (remoteRescan_) {
            note = "busy: looking for devices already";
            return Verdict::Refused;
        }
        rescanDevices();
        if (!rescanKeep_) {
            note = std::string(window_->get_status()); // why it could not
            return Verdict::Refused;
        }
        remoteRescan_ = command;
        return Verdict::Later;
    case Kind::Restart: {
        const std::string held =
            "it has been reopened " + std::to_string(InputSession::kMostRestarts) +
            " times in a minute, so takt4 leaves it as it is until it settles, "
            "or START";
        if (following()) {
            note = "takt4 is following " + timingName() + ": there is no audio input to restart";
            return Verdict::Refused;
        }
        if (session_.lost()) {
            note = "the input is being brought back already";
            return Verdict::Refused;
        }
        if (session_.phase() == InputSession::Phase::Restarting) {
            note = "busy: it is being reopened already";
            return Verdict::Refused;
        }
        if (!tracker_.running()) {
            note = "the input is not running: START it";
            return Verdict::Refused;
        }
        if (session_.held()) {
            note = held;
            return Verdict::Refused;
        }
        // The path a driver's own reset takes, limit and all — and answered when the driver has
        // opened it, or not (`answerRemoteRestart`): the window is not held while it does.
        if (!session_.restart("Restarted from " + command.from.text(), nowSeconds())) {
            note = held;
            return Verdict::Refused;
        }
        if (session_.phase() == InputSession::Phase::Restarting) {
            remoteRestart_ = command;
            return Verdict::Later;
        }
        note = "it would not open again, and takt4 is trying to bring it back";
        return Verdict::Refused;
    }
    case Kind::Device: {
        if (running) {
            return stopFirst();
        }
        const std::optional<std::size_t> found =
            audio::findInput(devices_, command.text2, command.text);
        if (!found) {
            note = "no input \"" + command.text2 + "\" on " + command.text +
                   " on this machine: ask " + oscControl_.config().prefix + "/ctl/audio/devices";
            return Verdict::Refused;
        }
        note = devices_[*found].hostApiName + " / " + devices_[*found].name;
        if (quietStart_ && startWhenFound_ && device_ == static_cast<int>(*found)) {
            return Verdict::Done; // being opened now, and not to be given up for being asked for
        }
        // The operator's choice as a pick from the list is, and saved as one.
        inputChosen();
        pickDevice(static_cast<int>(*found));
        window_->set_device_index(static_cast<int>(*found));
        return Verdict::Done;
    }
    case Kind::Channel: {
        if (running) {
            return stopFirst();
        }
        if (device_ < 0 || static_cast<std::size_t>(device_) >= devices_.size()) {
            note = "no input device is picked";
            return Verdict::Refused;
        }
        const audio::InputDevice& device = devices_[static_cast<std::size_t>(device_)];
        if (command.number < 1 || command.number > device.maxInputChannels) {
            note = "input " + std::to_string(command.number) + " is not on " + device.name +
                   ", which has " + std::to_string(device.maxInputChannels);
            return Verdict::Refused;
        }
        const bool wantMono = command.flag.value_or(mono_);
        const int first = command.number - 1;
        // The window's own choices and no others: in stereo, the pairs an interface numbers its
        // inputs in.
        if (!wantMono && first % 2 == 1) {
            note = "in stereo, inputs go in pairs from an odd one: ask for " +
                   std::to_string(command.number - 1) + " for inputs " +
                   std::to_string(command.number - 1) + " and " + std::to_string(command.number) +
                   ", or for mono";
            return Verdict::Refused;
        }
        // The pair an even input is in, for one that was picked alone before stereo was.
        const int opening = mono_ ? channel_ : channel_ - channel_ % 2;
        if (quietStart_ && startWhenFound_ && wantMono == mono_ && first == opening) {
            // Being opened now: see `Kind::Device`.
            note = "input " + std::to_string(first + 1) + (mono_ ? ", mono" : " and the next");
            return Verdict::Done;
        }
        inputChosen();
        setMono(wantMono);
        pickChannel(wantMono ? first : first / 2);
        publishChannels();
        const audio::ChannelSelection picked = selection();
        note = picked.count == 2
                   ? "inputs " + std::to_string(picked.channels[0] + 1) + " and " +
                         std::to_string(picked.channels[1] + 1)
                   : "input " + std::to_string(picked.channels[0] + 1) + (mono_ ? ", mono" : "");
        return Verdict::Done;
    }
    case Kind::Source: {
        if (running) {
            return stopFirst();
        }
        const std::optional<int> index = remote::sourceIndex(command.text);
        if (!index) {
            note = "no source \"" + command.text + "\": audio, link, midi-clock or prolink";
            return Verdict::Refused;
        }
        pickTiming(*index);
        note = "timing from " + timingName();
        return Verdict::Done;
    }
    case Kind::OutputAdd: {
        using TK = output::OutputTarget::Kind;
        const std::string& word = command.text2;
        int kind = -1;
        if (word == "osc") {
            kind = static_cast<int>(TK::Osc);
        } else if (word == "midi") {
            kind = static_cast<int>(TK::Midi);
        } else if (word == "artnet") {
            kind = static_cast<int>(TK::ArtNet);
        } else if (word == "midiclock" || word == "midi-clock") {
            kind = static_cast<int>(TK::MidiClock);
        } else if (word == "link") {
            note = "Link is always there, as the first output";
            return Verdict::Refused;
        }
        if (kind < 0) {
            note = "no kind \"" + word + "\": osc, midi, artnet or midiclock";
            return Verdict::Refused;
        }
        if (command.text.empty()) {
            note = "an output needs a name";
            return Verdict::Refused;
        }
        const bool midi =
            kind == static_cast<int>(TK::Midi) || kind == static_cast<int>(TK::MidiClock);
        int device = 0;
        if (midi) {
            const auto found = std::find(deviceNames_.begin(), deviceNames_.end(), command.text3);
            if (found == deviceNames_.end()) {
                note = "no MIDI output \"" + command.text3 + "\" on this machine";
                return Verdict::Refused;
            }
            device = static_cast<int>(found - deviceNames_.begin()) + 1;
        } else if (command.text3.empty() || command.number < 1 || command.number > 65535) {
            note = "an OSC or Art-Net output needs a host and a port from 1 to 65535";
            return Verdict::Refused;
        }
        // As ADD and the row's own boxes make one: added, its kind picked, then filled in.
        addTarget();
        const int row = static_cast<int>(targetDrafts_.size()) - 1;
        if (kind != static_cast<int>(TK::Osc)) {
            setTargetKind(row, kind);
        }
        setTargetName(row, command.text, false);
        if (midi) {
            setTargetDevice(row, device);
        } else {
            setTargetHost(row, command.text3, false);
            setTargetPort(row, std::to_string(command.number), true);
        }
        note = std::string(targetDrafts_[static_cast<std::size_t>(row)].id);
        return Verdict::Done;
    }
    case Kind::OutputEnable:
    case Kind::OutputDelay:
    case Kind::OutputGlobal: {
        const int row = rowWithId(command.text);
        if (row < 0) {
            note = "no output with the id \"" + command.text + "\": ask " +
                   oscControl_.config().prefix + "/ctl/outputs";
            return Verdict::Refused;
        }
        const auto at = static_cast<std::size_t>(row);
        // **Not the Link row while Link is followed**: the window locks its tick and hides its
        // delay then, and a change made from elsewhere went in unseen — Link led with it once the
        // source was switched back, a setting nobody at the desk chose.
        if (timing_ == Timing::Link &&
            targetDrafts_[at].kind_index == static_cast<int>(output::OutputTarget::Kind::Link) &&
            (command.kind == Kind::OutputEnable || command.kind == Kind::OutputDelay)) {
            note = "the Link output is the window's own while takt4 follows Link: switch the "
                   "source first";
            return Verdict::Refused;
        }
        if (command.kind == Kind::OutputEnable) {
            setTargetEnabled(row, command.flag.value_or(true));
            note = targetDrafts_[at].enabled ? "on" : "off";
        } else if (command.kind == Kind::OutputDelay) {
            setTargetDelay(row, static_cast<float>(command.value));
            note = fixed(static_cast<double>(targetDrafts_[at].delay_ms), 0) + " ms";
        } else {
            if (targetDrafts_[at].kind_index != static_cast<int>(output::OutputTarget::Kind::Osc)) {
                note = "only an OSC output can be sent takt4's own messages";
                return Verdict::Refused;
            }
            setTargetNamespace(row, command.flag.value_or(true));
            note = targetDrafts_[at].sends_namespace ? "sent takt4's own messages"
                                                     : "not sent takt4's own messages";
        }
        return Verdict::Done;
    }
    }
    note = "not understood";
    return Verdict::Refused;
}

} // namespace takt4::ui
