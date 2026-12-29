#pragma once

#include "core/audio/asio_driver.hpp"
#include "core/audio/devices.hpp"
#include "core/audio/input_watchdog.hpp"
#include "core/audio/stereo_check.hpp"
#include "core/control/midi_control.hpp"
#include "core/control/osc_control.hpp"
#include "core/engine/beat_source.hpp"
#include "core/engine/live_tracker.hpp"
#include "core/io/event_log.hpp"
#include "core/midi/midi_input_hub.hpp"
#include "core/output/link_peers.hpp"
#include "core/output/output_runner.hpp"
#include "core/remote/remote.hpp"
#include "core/settings/keeper.hpp"
#include "core/settings/presets.hpp"
#include "core/settings/settings.hpp"
#include "core/timing/external_beats.hpp"
#include "core/timing/grid_source.hpp"
#include "core/timing/link_follower.hpp"
#include "core/timing/midi_clock_follower.hpp"
#include "core/timing/prolink/network.hpp"
#include "core/timing/prolink_follower.hpp"
#include "core/tracking/tap_tempo.hpp"
#include "core/tracking/tempo_tracker.hpp"
#include "ui/armed.hpp"
#include "ui/delete_guard.hpp"
#include "ui/file_dialog.hpp"
#include "ui/fixtures_controller.hpp"
#include "ui/input_session.hpp"
#include "ui/model_rows.hpp"
#include "ui/rules_controller.hpp"
#include "ui/status_line.hpp"
#include "ui/window_state.hpp"

#include "main_window.h" // generated from main_window.slint

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace takt4::ui {

/// Everything the window needs that is not the window: the tracker behind it, the model
/// behind its trace, and the one timer that drains the engine's rings.
///
/// Nothing here is ever reached from the audio thread, which is the whole of the threading rule
/// for Slint. The engine writes into lock-free rings from its own threads; this reads them on
/// the UI thread, on a timer, and touches a Slint property nowhere else.
///
/// It is a header of its own rather than a class hidden in `app.cpp` so that
/// `takt4_ui_tests` can drive it under Slint's testing backend: press the real button,
/// step the real redraw, and read the real properties back. Without that, the wiring
/// between a click and the tracker could only be checked by a person at the machine.
class WindowController {
public:
    /// How often the window drains the engine's rings and redraws. Audio-side results come
    /// through a lock-free ring drained on a UI timer, never as one closure queued per audio
    /// callback. 30 Hz is slower than the 50 Hz the frames arrive at, so every tick finds one
    /// or two waiting and none is ever missed; the ring holds ten seconds of them, so even a
    /// stalled event loop loses nothing.
    static constexpr std::chrono::milliseconds kRedrawInterval{33};

    /// How far the peak indicator falls back each tick — slow enough that a moment of
    /// clipping is still on screen when the operator looks up.
    static constexpr float kPeakDecay = 0.88f;

    /// Redraws a posted settings change is given to appear on the engine before the
    /// window goes back to showing what the engine actually has. See `postOptions`.
    /// Three redraws is about a tenth of a second, where the engine needs about two
    /// milliseconds — so this is a backstop, not a timing assumption.
    static constexpr int kSettleRedraws = 3;

    /// How often the autosave looks, in redraws — about twice a second. See `enableAutosave`.
    static constexpr std::uint64_t kAutosaveCheckTicks = 15;

    /// How often a control input that was asked for and would not open — an OSC port another
    /// program holds, a MIDI controller not plugged in or held elsewhere — is tried again, in
    /// seconds. Its line says so in the error colour meanwhile, and it starts listening by
    /// itself once the port is free, without anybody having to find the tick box again.
    static constexpr double kControlRetrySeconds = 5.0;

    /// The tracker must outlive this. Builds the window, fills the pickers from the
    /// tracker's device list, and starts the redraw timer.
    ///
    /// It also builds the output thread and hands the tracker Link's clock, which is why
    /// nothing outside has to know the ordering the clock needs: `LiveTracker::start`
    /// installs the clock before it opens the stream.
    ///
    /// `settings` is what the last run left behind: the interface and channel to
    /// select if they are still there, and the outputs to switch back on. The tracker's
    /// own tuning is not applied here — it belongs to the engine, and whoever built the
    /// `LiveTracker` passes it in `Options::engine::tempo`.
    ///
    /// Two constructors rather than a default argument: `const Settings& = {}` in a
    /// declaration compiles on MSVC and on nothing else.
    WindowController(engine::LiveTracker& tracker, const settings::Settings& settings);
    explicit WindowController(engine::LiveTracker& tracker);
    /// Stops the tracker and takes Link's clock back off it — the clock is the runner's, and
    /// goes with this. A tracker left running past its window would stamp every hop through a
    /// pointer into a runner that had been destroyed.
    ~WindowController();

    WindowController(const WindowController&) = delete;
    WindowController& operator=(const WindowController&) = delete;

    /// Shows the window — folded as the settings file left it, and as much shorter for that as a
    /// click on each arrow would have made it. The height waits for this: until a window is first
    /// shown Slint has not built its repeated rows, so its content measures short (711 px for 941
    /// on a rig of five outputs, measured 2026-09-29), and a fold worked out in the constructor
    /// took the wrong height off.
    void show();
    /// Shows the window (`show`) and runs Slint's event loop until it is closed.
    void run();

    /// The window itself, for reading properties back.
    MainWindow& window() { return *window_; }
    const slint::ComponentHandle<MainWindow>& handle() const { return window_; }

    /// One round of draining and redrawing — what the timer calls. Public so a test can
    /// step it without waiting on a wall clock, and so that the timer path and the work
    /// it does can be checked separately.
    void tick();

    /// What the window's callbacks do, reachable directly as well as through a click.
    void pickDevice(int index);
    /// The channel picker's entry `index`: an input, or — in stereo, which is the default — the
    /// pair `index` is (0 is inputs 1 and 2).
    void pickChannel(int index);
    /// The "mono" tick: single inputs rather than pairs, the input kept — a pair's first input
    /// alone, or the pair a single input is in (2026-09-28).
    void setMono(bool mono);
    bool mono() const noexcept { return mono_; }
    /// Software input gain in dB (`audio::kMinInputGainDb` to `audio::kMaxInputGainDb`). Live
    /// while listening to audio; saved in `MachineSettings`.
    void setInputGainDb(double db);
    void setInputGainTyped(const std::string& text);
    double inputGainDb() const noexcept { return inputGainDb_; }
    /// What START opens on the device picked: the pair the channel is in, unless mono is ticked
    /// or the device has no second input to pair it with.
    audio::ChannelSelection selection() const;
    /// One look at a stereo input's two sides — out of phase, one silent, unrelated — said under
    /// the meter while it lasts and on the status line when it starts (`audio::StereoCheck`).
    /// What the redraw timer does with the running stream's sums; public so a test can hand it
    /// any pair of sides.
    void superviseStereo(const audio::StereoSums& sums, double now);
    /// The beat dots and the bar count, moved when the rig plays each beat rather than when the
    /// tracker's state shows it — see `output::OutputRunner::shownBeat`. Before the output thread
    /// has fired a beat, and whenever the state has none, they are the state's. What the redraw
    /// does after drawing `state`; public so a test can hand it a state of its own.
    void publishBeatDots(const tracking::TempoState& state);
    void toggleRun();
    /// START or STOP as the button presses it: says so on the button, lets the window draw
    /// that, and then `toggleRun` — refusing another press until a moment after it is done.
    /// `toggleRun` is the same thing at once, for a caller that is not a hand on a button.
    void requestToggleRun();

    /// Looks for input devices and MIDI ports again — the RESCAN button. Only while stopped:
    /// PortAudio renumbers every device when it looks. Keeps the choice that was made (or the
    /// remembered one, if the last launch fell back from it) by name, and tries again anything
    /// remembered that was missing: the MIDI control input, and every MIDI output and MIDI clock
    /// an output row names.
    ///
    /// **Begun here and finished by the redraw** (`tick`) once the drivers have answered — which
    /// takes ASIO up to half a minute, and held the whole window, PANIC included, for all of it.
    /// RESCAN is greyed and START refused until then (`rescanning`).
    void rescanDevices();
    /// A RESCAN is going on.
    bool rescanning() const noexcept { return rescanKeep_.has_value(); }
    /// **The input wanted is not on this machine**, and nobody has picked another: the interface
    /// was off when takt4 started, or went away. It is what is saved, and what is looked for.
    bool inputMissing() const noexcept { return deviceFallback_ && !deviceChosen_; }
    /// While stopped with the input missing, the machine looked at again every `kLookSeconds`,
    /// without a word until it is found — an interface switched on after takt4 was never listed
    /// until somebody pressed RESCAN. Asked at every redraw; public so a test can bring its clock.
    void lookForMissingInput(double now);

    /// What takt4 does by itself once it is up, when it was asked to (`setStartListening`):
    /// START, on the input saved and no other — waited for, and started when it is found — or on
    /// the source followed. Called once, by the application.
    void startAtLaunch();
    void setStartListening(bool on);
    bool startListening() const noexcept { return startListening_; }
    /// START is waiting for the input saved to be there (`startAtLaunch`).
    bool startWaiting() const noexcept { return startWhenFound_; }

    /// Where what the window says is kept while it is ticked (`setEventLog`).
    void keepEventLogIn(const std::filesystem::path& file);
    void setEventLog(bool on);
    io::EventLogWriter& eventLog() noexcept { return eventLog_; }
    /// A restart's reopen is with the driver.
    bool restarting() const noexcept { return session_.phase() == InputSession::Phase::Restarting; }

    /// Whether the operator has asked for the tracker to run: true from Start to Stop, and
    /// **through an outage the window is recovering from**, when the tracker itself may be
    /// stopped between attempts. It is what the START/STOP button shows.
    bool wantsRunning() const noexcept { return session_.wanted(); }

    /// The supervision of a running input, one look — what the redraw timer does each round.
    /// `reading` is the watchdog's and `events` the ASIO driver's, both handed in rather than
    /// read here so a test can deliver a dead input or a driver reset that nothing on this
    /// machine can produce. `now` is on `nowSeconds()`'s clock.
    ///
    /// Silence begins an outage: the readout says NO AUDIO, the status line says which device,
    /// and the input is reopened until it is back (`InputSession`). A moved clock or a driver
    /// asking to be reset reopens at once — a driver's "new rate" naming the rate already in
    /// use does not. The outputs are not stopped for any of it: Link and the MIDI clock carry
    /// the last tempo on while the input comes back.
    ///
    /// **A loopback input's silence is not an outage**: Windows sends a loopback nothing at all
    /// while nothing plays on the output it captures (measured 2026-09-26). The window says so
    /// and waits, with the stream open, for something to play.
    void superviseInput(const audio::InputWatchdog::Reading& reading,
                        const audio::AsioDriverEvents& events, double now);

    /// For the tests: running on `input` as far as the window knows, with nothing opened — the
    /// tests' sandbox opens no device — so `superviseInput` can be handed what such an input
    /// would do.
    void assumeRunningOn(const engine::LiveTracker::Running& input, double now);
    /// The machine's MIDI ports by name, as the pickers list them; and, for the tests, where they
    /// come from in place of the machine.
    struct MidiPorts {
        std::vector<std::string> inputs;
        std::vector<std::string> outputs;
    };
    void setMidiPortLister(std::function<MidiPorts()> lister) {
        midiPortLister_ = std::move(lister);
        inputsCheckAt_ = 0.0;
    }
    /// The input from START to STOP, for the tests.
    InputSession& session() noexcept { return session_; }
    /// How many times the outage in progress has tried to reopen the input, or nothing when
    /// there is none.
    std::optional<int> outageTries() const noexcept {
        return session_.lost() ? std::optional<int>(session_.tries()) : std::nullopt;
    }
    /// For the tests: an open or a look at the devices the outage began and has not had an
    /// answer to yet — asked after on every look (`superviseInput`).
    bool outageAsking() const noexcept { return session_.asking(); }

    /// For the tests: the state `input` opening and then going silent at `now` leaves — running
    /// as far as the operator is concerned, the tracker stopped, an outage begun. Nothing on a
    /// test machine can be unplugged, and the tests' sandbox opens no device to go silent, so
    /// this is the only way the outage's own path can be driven there. Every reopen it then
    /// tries fails the way a dead interface's does.
    void beginOutageOn(const engine::LiveTracker::Running& input, double now);

    /// Keeps the input supervised while a dialog, a menu or a message box holds this thread in
    /// a message loop of its own — see `superviseWhileBlocked`. `run` does it; public so a test
    /// can, and then run such a loop.
    void superviseThroughModalLoops();
    /// The clock every `now` here is on: seconds since the window was made.
    double secondsNow() const { return nowSeconds(); }
    /// The status line as it reads at `now`, for the tests: what is news goes, what is wrong stays.
    void showStatusAt(double now) { refreshStatus(now); }

    /// The manual controls. Each one posts on the engine's control queue and returns;
    /// the inference thread applies it before the next frame it tracks, so none of them
    /// blocks a redraw and none of them touches the tracker from this thread.
    void halve();
    void redouble();
    void snapDownbeat();

    /// The lock, pinned rather than set. Takes the state being asked for rather than
    /// toggling: the button already shows the current one, so sending the intention is
    /// what makes two quick presses land as two changes instead of reading the same
    /// not-yet-updated value twice.
    void setPinned(bool pinned);

    /// One tap. The no-argument form reads this object's steady clock; the other takes
    /// the time, which is how `tracking::TapTempo` is built to be driven and what lets a
    /// test tap out a tempo without spending it in real time.
    void tap();
    void tap(double seconds);

    /// The tempo settings. Clamped to what the sliders offer, then posted whole — a slider
    /// sends an absolute value, so two arriving in one round cannot lose a step the way
    /// a relative nudge can.
    void setFoldEnabled(bool on);
    void setFoldMin(double bpm);
    void setFoldMax(double bpm);
    void setLatencyMs(double milliseconds);
    /// A number typed into the latency reading, as typed. Read, clamped and posted, and the
    /// slider moved to it; anything that is not a number is said on the status line.
    void setLatencyTyped(const std::string& text);
    /// Whether ÷2 and ×2 carry on into the next track; see `Options::keepOctaveShift`.
    void setKeepShift(bool keep);

    /// The settings as the engine has them — or as it is about to, when a change posted
    /// moments ago has not been applied yet. This is what the window is showing, and it
    /// is what an edit starts from, so that two quick drags do not undo each other.
    tracking::TempoTracker::Options settings() const;

    /// Taps counted so far in the set being tapped in, for the button's own label.
    std::size_t taps() const noexcept { return taps_.taps(); }

    /// **Where the beats come from** — the timing input. 0 is the audio, heard by the tracker;
    /// 1 an Ableton Link session followed (`timing::LinkFollower`); 2 a MIDI clock followed
    /// (`timing::MidiClockFollower`); 3 the CDJs (`timing::ProLinkFollower`), whose network is
    /// listened to — nothing sent — from the moment they are picked, so the "follow" list can name
    /// the players, and joined at START. Picked only while stopped, as the audio pickers are: two
    /// sources racing for the output thread's ring is not a state worth having. Following, the
    /// audio is not opened at all, START starts the follower instead, and Link is handed to the
    /// follower the moment it is picked — so a session of takt4's own, alone and ageing, can
    /// never be the older one when the DJ's app arrives. A MIDI clock output to the clock's own
    /// device is not sent from the moment that is picked (`output::Transports::setClockInput`).
    void pickTiming(int index);
    int timingIndex() const noexcept { return static_cast<int>(timing_); }
    /// Following a source rather than the audio, picked — whether or not it has been started.
    bool following() const noexcept { return timing_ != Timing::Audio; }
    /// The MIDI clock's input, as an index into `clock-in-ports` — 0 being its "select input"
    /// entry — and by name. Opened at START, never before.
    void pickClockPort(int index);
    void setClockPort(const std::string& name);
    /// Whether a followed MIDI clock's Stop halts the beats. Any time: it takes effect at once.
    void setClockObey(bool obey);
    /// Beats to the bar while following, 1 to 16. Only while stopped: it is fixed for a run.
    void setExternalBeatsPerBar(int beats);
    /// The outputs heading's "in phrases of N bars": what `/takt4/phrase` counts in.
    void setPhraseBars(int bars);
    /// Beat detection's "beats per bar", as an index into `meter-choices`: four, three or four,
    /// three — and the list in force, when a settings file named another, which picking leaves
    /// as it is. Only while stopped; one picked while a run goes on is put back.
    void pickMeters(int index);
    /// Whose beats the CDJs' are, as an index into `cdj-follow-choices` — 0 the tempo master —
    /// and by player number (0 the master). Any time, running or not: at once.
    void pickCdjFollow(int index);
    void setCdjFollow(std::uint8_t player);
    /// The network card the CDJs are joined on, as an index into `cdj-card-choices` — 0
    /// automatic, the card they are heard on — and as a card (nothing for automatic). **Only
    /// while stopped**: the card is joined at START, and a run keeps it.
    void pickCdjCard(int index);
    void setCdjCard(std::optional<timing::prolink::CardPick> pick);
    const std::optional<timing::prolink::CardPick>& cdjCard() const noexcept { return cdjPick_; }
    /// The CDJs' network, for a test to watch; and one of a test's own in its place — ports the
    /// sandbox lets it have, a card of its choosing — taken the next time the CDJs are picked or
    /// started. Only while stopped.
    timing::prolink::Network& cdjNetwork() noexcept { return *cdjs_; }
    void useCdjNetworkForTests(timing::prolink::Network::Config config);
    /// For the tests: what the next START follows in place of Link or the MIDI clock, whichever
    /// is picked — the tests' sandbox joins no Link session and opens no MIDI port. Null puts the
    /// real ones back. It has to outlive the run it is started for.
    void followForTests(timing::GridSource* source) noexcept { testSource_ = source; }
    /// The beats a followed source is sending, as the timing input's own engine has them —
    /// for a test to read what the window was given.
    const timing::ExternalBeats& followed() const noexcept { return followed_; }

    /// SHOW PEERS / HIDE PEERS: the list of Link peers under the Link row, and the listener
    /// behind it (`output::LinkPeerWatch`), which is open only while the list is.
    void toggleLinkPeers();
    bool linkPeersShown() const noexcept { return linkPeersShown_; }

    /// Folds a section of the window down to its heading, or opens it again — 0 is Inputs, 1 is
    /// Outputs. **Opening a section takes the height the trace has to spare first**: the trace is
    /// the one part that stretches and the one worth least, so a window the operator made taller
    /// lends the section that height and does not grow. Only what the spare cannot cover makes the
    /// window taller — never by more than the section's fold took off it, nor past the screen.
    /// **Folding gives back what opening took**: the trace what it lent, the window what it grew.
    /// A section open since the window opened takes its whole height off the window, the trace
    /// keeping its height — but never so much that a folded heading, with the arrow that opens it
    /// again, is scrolled out of sight, nor below the window's 420 px minimum. A maximised or
    /// full-screen window is left the size it is. Folds are remembered in the settings file, and
    /// a window opens folded as it was left, shorter by the same rule.
    void toggleFold(int section);

    /// The output targets, one row each — see `OutputRow`.
    ///
    /// A row is two boxes and a switch, and the two boxes are edited a character at a time,
    /// so the two halves are separate: `editTarget` remembers what has been typed and
    /// `acceptTarget` applies it. Applying rebuilds the sockets behind the list, which is
    /// not something to do once per keystroke — but neither is losing a half-typed address
    /// the moment [+] republishes the list, which is what remembering it prevents.
    void editTarget(int index, const std::string& name, const std::string& address);
    void acceptTarget(int index, const std::string& name, const std::string& address);

    /// One field of row `index`, the rest of the row left as it was.
    ///
    /// A row is four fields now rather than two boxes — a name, a kind, and then either a
    /// host and a port or a device — and two of them live inside an `if` in the markup, where
    /// one branch cannot read the other's boxes. So each control reports only itself and the
    /// merge happens here, against the draft this class already owned.
    ///
    /// `apply` is the Enter half: false remembers the keystroke, true rebuilds the sockets.
    /// The two picked-from-a-list ones have no half-typed state, so they always apply.
    void setTargetName(int index, const std::string& name, bool apply);
    void setTargetHost(int index, const std::string& host, bool apply);
    void setTargetPort(int index, const std::string& port, bool apply);
    /// OSC, MIDI, Art-Net or MIDI clock, as an index into `output::OutputTarget::Kind`'s own
    /// order. Never Link, and never the Link row: there is one, and it is always there.
    void setTargetKind(int index, int kind);
    /// Row `index`'s device — a MIDI output's or a MIDI clock's — as an index into the window's
    /// `output-devices`, 0 being that list's "not chosen yet" label, which leaves the row
    /// sending nowhere.
    void setTargetDevice(int index, int device);

    /// A row to fill in, starting from OSC on this machine at the default port. Applied, so
    /// the target exists at once and a rule can be routed to it before it has been aimed.
    void addTarget();
    /// The port a new row starts at: 9000 unless told otherwise, which only a test does — so
    /// that its [+ ADD OUTPUT] sends to a receiver it holds rather than to whatever listens on
    /// this machine's 9000, which on the rig is the operator's own.
    void setNewOutputPort(std::uint16_t port) noexcept { newTargetPort_ = port; }
    /// Any row but the Link row, which is switched off rather than removed.
    void removeTarget(int index);
    /// What the Liberation preset needs before its rules are added — see
    /// `RulesController::RigSetup`.
    /// Empty when done; otherwise what adding would cost, for the prompt, and nothing done — see
    /// `RulesController::RigNeeded`.
    std::string applyRig(const RulesController::RigSetup& setup);
    void setTargetEnabled(int index, bool on);
    /// Whether OSC row `index` is sent takt4's own messages — `output::OutputTarget::
    /// sendsNamespace`, off until asked for. Off, only the rules aimed at it are.
    void setTargetNamespace(int index, bool on);
    /// The same for every OSC row: the "every OSC output" row of the heading's list.
    void setAllNamespace(bool on);
    /// Row `index`'s per-output delay, in milliseconds — the answer to a rig whose
    /// destinations do not all have the same lag. See `output::OutputTarget::delaySeconds`.
    void setTargetDelay(int index, float ms);
    /// A number typed into row `index`'s delay reading, as typed — `setTargetDelay` once read;
    /// anything that is not a number is said on the status line and changes nothing.
    void setTargetDelayTyped(int index, const std::string& text);

    /// Every target from one piece of text — `name = host:port` or `name = midi Device`,
    /// separated by commas or newlines — replacing the whole list.
    ///
    /// What the outputs row was before it was a list, kept because it is still the shape a
    /// settings file's line has and the shape a rig gets pasted in. A part that will not
    /// parse is reported on the status line and the rest are still applied. The Link row
    /// stays, first, as it was.
    void setOscTargets(const std::string& text);

    /// The MIDI control input. The port is opened at once rather than at Start: an operator
    /// binding buttons is doing it *before* the set, and a learn mode that needs the
    /// tracker running would be a worse tool than a pen and paper.
    void setMidiControlPort(const std::string& name);
    /// The same, as an index into `midi-in-ports` — 0 being its "select input" entry.
    void pickMidiControlPort(int index);

    /// The *other* control input: the OSC listening socket, so a Stream Deck or Bitfocus
    /// Companion can drive this without touching the laptop.
    ///
    /// Off until asked, like the MIDI port and for a stronger reason — a listening socket is
    /// something to open on somebody's say-so, never on their behalf. `port` 0 asks the
    /// platform for a free one; `oscControlPort()` reports which it got, which is what an
    /// operator has to point their surface at.
    void setOscControlEnabled(bool on);
    void setOscControlPort(int port);
    /// Whether anything but 127.0.0.1 is accepted. False is the default; true is what a
    /// control surface on another machine needs, and is the operator's call because OSC
    /// carries no authentication and takt4 invents none.
    void setOscControlNetwork(bool allowNetwork);

    /// **Remote setup**: whether a show controller on the network may START and STOP takt4 and
    /// change its input, its source and its outputs over the OSC control socket
    /// (`control::OscControl::RemoteSetup`). Off until ticked, and a decision apart from
    /// listening at all. Every change is carried out by this window's own functions, said on the
    /// status line with who asked, and saved as one made here is.
    void setRemoteSetup(bool on);
    /// The senders it is allowed from, as typed: IPv4 addresses separated by commas or spaces,
    /// empty for any that reaches the socket. **A list with anything else in it is not taken at
    /// all** — what is left could be empty, and empty lets every sender in.
    void setRemoteFrom(const std::string& text);
    bool remoteSetup() const noexcept { return remoteSetupOn_; }
    const std::string& remoteFrom() const noexcept { return remoteFrom_; }
    /// What takt4 says about itself now (`remote::Status`): published on the board every
    /// redraw, for the output thread's heartbeat and the control socket's answers.
    remote::Status remoteStatus() const;
    /// For the tests: the board the status is published on, and the queue the control socket
    /// pushes remote commands to.
    const remote::StatusBoard& remoteBoard() const noexcept { return remoteBoard_; }
    remote::CommandQueue& remoteCommands() noexcept { return remoteCommands_; }
    /// The remote commands waiting, carried out — the redraw does this — and a START or STOP
    /// asked for remotely answered once it has settled.
    void carryOutRemote();
    /// For the tests: how long before a control input that would not open is tried again —
    /// `kControlRetrySeconds` everywhere else. A test that frees a port and watches it taken
    /// should not have to wait five seconds of wall clock for it.
    /// A retry already waiting is brought forward to it too: the constructor schedules one for a
    /// port that would not open at launch, before a test can say anything.
    void setControlRetrySeconds(double seconds) {
        controlRetrySeconds_ = seconds;
        const double soonest = nowSeconds() + seconds;
        oscControlRetryAt_ = oscControlRetryAt_ > soonest ? soonest : oscControlRetryAt_;
        midiControlRetryAt_ = midiControlRetryAt_ > soonest ? soonest : midiControlRetryAt_;
    }

    /// **MIDI inputs unplugged and plugged back in**: the hub told
    /// what is on the machine now (`midi::MidiInputHub::recheck`), what changed said on the status
    /// line, and the control input's and the clock's rows told. What the control retry does every
    /// `kControlRetrySeconds` with the machine's own list; public so a test can hand it one.
    /// The machine's MIDI ports in the pickers, when they have changed.
    void relistMidi(const MidiPorts& listed);
    /// Each MIDI row's place in `deviceNames_`, found again by the device it names.
    void placeDevices(std::vector<OutputRow>& rows) const;
    void recheckMidiInputs(const std::vector<std::string>& listed);
    /// The machine's MIDI inputs as this window listens to them, for a test to attach an input
    /// with no device behind it — the sandbox opens none.
    midi::MidiInputHub& midiInputs() noexcept { return inputs_; }

    /// The OSC control surface, for reading and for a test to `dispatch` into.
    control::OscControl& oscControl() noexcept { return oscControl_; }
    const control::OscControl& oscControl() const noexcept { return oscControl_; }
    /// The port actually listening, or 0 when nothing is. Not the port that was *asked*
    /// for: with port 0 those differ, and the operator needs the real one.
    std::uint16_t oscControlPort() const noexcept { return oscControl_.port(); }
    /// Which action LEARN will bind, as an index into `control::kControlActions`.
    void pickLearnAction(int index);
    /// Arms learn mode for that action, or disarms when it is already armed. One button
    /// for both, so an operator who pressed it by mistake is not stranded in a mode.
    void toggleLearn();
    /// Unbinds every control bound to the selected action.
    void forgetLearned();

    /// The trigger rules, as this window has them.
    ///
    /// **The window's copy is the editable one and the runner's is the live one.** They are
    /// separate on purpose: the rules belong to the output thread, so reading them back
    /// through `outputs().triggers()` is only safe while it is stopped — and an editor has
    /// to work during a set. Everything here edits this copy and posts the set whole, which
    /// is the same shape `postOptions` uses for a slider and what `OutputCommand::Rules`
    /// was written for.
    const std::vector<trigger::Rule::Config>& rules() const noexcept { return rules_; }
    /// Replaces the set, hands it to the output thread, and reports what will not fire.
    void setRules(std::vector<trigger::Rule::Config> rules);

    /// The rule editor, in its own window. Built with this one and shown on demand: an
    /// operator who never writes a rule never sees it, and one who does keeps their place
    /// in it across opening and closing.
    RulesController& editor() noexcept { return editor_; }
    /// The lighting patch editor, for `takt4_ui_tests` to drive the way it drives the rule
    /// editor — Slint's element-finding API being behind SLINT_FEATURE_EXPERIMENTAL.
    FixturesController& patchEditor() noexcept { return patch_; }
    /// Opens the editor, or brings it forward.
    void openEditor();
    /// Opens the About box, or brings it forward.
    void openAbout();
    /// The About box once it has been opened, for the tests; null before.
    AboutWindow* about() noexcept { return about_ ? &**about_ : nullptr; }
    /// What opening a written-out licence does. The default hands it to the machine's viewer;
    /// takt4_ui_tests replaces it, since a test must not launch one. False when it could not.
    void setFileOpener(std::function<bool(const std::filesystem::path&)> opener) {
        openFile_ = std::move(opener);
    }
    /// What the About box's source link does with its address. The default hands it to the
    /// machine's browser — never while the test sandbox is on — and takt4_ui_tests replaces it.
    void setLinkOpener(std::function<bool(const std::string&)> opener) {
        openLink_ = std::move(opener);
    }
    /// Writes `text` to `name` under the temp directory and opens it: what the About box's two
    /// buttons do, the licence and the notices being built in. The file written, or empty.
    std::filesystem::path openEmbeddedText(const std::string& name, std::string_view text);
    /// PANIC from the main window's own row, so a halt never waits on a window.
    ///
    /// **Engage only, and release is separate.** This was `togglePanic`, so a double-click on
    /// PANIC, which is how a button gets hit in a hurry, halted the rig and let it go again
    /// before anybody saw it light. Pressing PANIC while panicked does nothing now; RELEASE,
    /// which appears beside it, is the only way back.
    void engagePanic();
    void releasePanic();

    /// The MIDI surface itself. Non-const for the same reason `window()` is: a test drives
    /// `dispatch` to deliver an event no hardware here can send, which is the only way the
    /// path from a controller to a binding is checkable without somebody pressing a pad.
    control::MidiControl& control() noexcept { return control_; }
    const control::MidiControl& control() const noexcept { return control_; }
    /// Every MIDI *input* port on the machine, as offered in the picker.
    const std::vector<std::string>& midiInputPorts() const noexcept { return midiInputPorts_; }

    /// Everything worth remembering for next time, as it stands now. The caller
    /// saves it; this class does not know where settings live and does not want to.
    settings::Settings currentSettings() const;

    /// Write `currentSettings()` to the usual place, now, rather than on the way out.
    ///
    /// **Why this exists.** `app.cpp` saves when the window closes and nowhere else, on the
    /// reasoning that a slider drag would otherwise write the file sixty times a second —
    /// which is right, and leaves an operator who has spent an hour building rules with no
    /// way to commit them and nothing to do but trust a clean exit. A button is the answer; the
    /// automatic save on exit stays exactly as it was.
    bool saveNow();

    /// The same bytes to a file of the operator's choosing, for a backup or a second rig.
    bool exportTo(const std::filesystem::path& path);

    /// Writes the settings to `file` on its own, `quietSeconds` after the last change.
    ///
    /// **Because a crash, a power cut or Windows shutting down used to lose the whole
    /// session.** The file was written on a clean exit and on SAVE and at no other time, so a
    /// rig built that afternoon lived only in memory until somebody remembered the button. This
    /// checks about twice a second whether what would be written has changed, and writes once
    /// it has stopped changing — so a slider drag is one save when it ends, not sixty while it
    /// moves, and the file is never more than a few seconds behind the window.
    ///
    /// Off until called. `ui::run` switches it on for the real settings file, and nothing else
    /// does, so a test never writes beside its own executable.
    void enableAutosave(std::filesystem::path file, double quietSeconds = 3.0,
                        std::optional<std::string> known = std::nullopt);
    /// The settings on the way out, when they are kept by themselves and have changed since they
    /// were last read or saved: false when they could not be written within `limit`. **Not when
    /// nothing has changed**: a takt4 left idle wrote its old show over the one edited since on
    /// another computer.
    bool saveOnExit(std::chrono::milliseconds limit);
    /// Who writes the file, for the tests.
    settings::Keeper& keeper() noexcept { return keeper_; }
    /// The settings file this window would autosave to, and must not write unasked — one a newer
    /// takt4 wrote, or one another program held at the start (`settings::Startup::writable`).
    /// Autosaved from the moment SAVE has written it: it is this takt4's own file from then on.
    void holdAutosave(std::filesystem::path file, double quietSeconds = 3.0);
    /// Whether the settings are being autosaved — what the way out saves, too.
    bool autosaving() const noexcept { return !autosaveFile_.empty(); }
    /// For the tests: how many times the autosave has built the settings' text to look at.
    std::uint64_t autosaveTexts() const noexcept { return autosaveTexts_; }

    /// A sentence the operator must see — `settings::Startup::notice`, most often: the file was
    /// damaged and what was done about it. On the status line, as an error.
    void showNotice(const std::string& text);

    /// Load a file and apply **all of it** — over the earlier
    /// rule that the machine half does not travel: the preset (the rules, the outputs with Link
    /// and the MIDI clocks among them, the lighting patch, the fold window and the rest of
    /// `TempoTracker::Options`, the meters and the OSC prefix) and the machine half
    /// (`applyMachine`: the input, the MIDI and OSC control, the folds). The machine half only
    /// from a file that has one (`MachineSettings::inFile`). An input that is not on this machine
    /// is still the one wanted, as at a launch that cannot find it.
    ///
    /// False only when the file could not be read as settings at all. Note that
    /// `settings::load` never fails, so this reports on the file existing and parsing rather
    /// than on the contents being sensible.
    bool importFrom(const std::filesystem::path& path);

    // --- show presets (`settings/presets.hpp`) ---------------------------------------------------

    /// The folder they are kept in: `settings::presetsDirectory()`, unless `usePresetsFolder` gave
    /// another.
    const std::filesystem::path& presetsFolder() const noexcept { return presetsFolder_; }
    /// Keeps them in `folder` from now on, and has `/ctl/presets` list that one — for a test, which
    /// must not touch a real one.
    void usePresetsFolder(std::filesystem::path folder);
    /// The presets there are, by name, as the folder holds them now.
    std::vector<std::string> presetNames() const;
    /// Saves the show as it stands, whatever is being typed included, as preset `name` (trimmed;
    /// one already there in another case is the one replaced). Said on the status line, and why
    /// not when it is false.
    bool savePreset(std::string_view name);
    /// IMPORT of preset `name` (`settings::findPreset`) **without the machine half**, even when its
    /// file has one: the input, the MIDI and OSC control and the layout stay as they are, so a show
    /// controller can switch shows over the very socket this leaves alone. Running or stopped, as
    /// IMPORT. False, said on the status line, when there is no such preset or it cannot be read.
    bool loadPreset(std::string_view name);
    /// Deletes preset `name`'s file. Said on the status line.
    bool deletePreset(std::string_view name);
    /// PRESETS: the presets window (presets_window.slint), opened, or brought forward if it is.
    void openPresets();
    /// The presets window once opened, null before — for a test, which drives its own buttons.
    PresetsWindow* presetsWindow() noexcept { return presetsWindow_ ? &**presetsWindow_ : nullptr; }

    /// What is being sent, for the row that draws it. The runner is running for as long as
    /// this window exists, so its rules and transports are read through `inspect` — see there.
    const output::OutputRunner& outputs() const noexcept { return runner_; }
    /// Windows is ending the session and the process with it (`whenSessionEnds`): what quitting
    /// does for the rig, done now — the timing input let go, and the outputs stopped as quitting
    /// stops them, every release still owed sent and the lights out (`OutputRunner::stop`).
    /// Nothing is sent after it; the window is not used again.
    void endSession();
    /// **The PC going to sleep, and waking** (`whenSystemSleeps`). Going, the rig is let go of as
    /// STOP lets go of it — dark, nothing held on — and that is sent before this returns; START
    /// stays pressed. Woken, the outputs start again with whatever is being listened to or
    /// followed, and an input the sleep took is reopened as any lost one is. Nothing for a takt4
    /// that is stopped.
    void systemSleeps(bool asleep);
    /// Something was plugged in or pulled out (`whenDevicesChange`): the MIDI ports are looked at
    /// half a second from now, when it has had time to be listed, rather than whenever the next
    /// look was due — a controller pulled out and pushed back between two looks was never missed,
    /// and stayed deaf.
    void devicesChanged();
    /// takt4 is crashing (`CrashReport::letGoFirst`): tells the output thread, and whether it has
    /// let go of the rig yet. Neither allocates nor waits.
    bool letGoForCrash() noexcept {
        runner_.crashing();
        return runner_.crashHandled();
    }
    /// Where the beat dots read the newest fired beat. The output thread by default; a test
    /// replaces it to hand the window a beat at a time of its choosing.
    void setShownBeatSource(std::function<output::OutputRunner::ShownBeat()> source) {
        shownBeatSource_ = std::move(source);
    }
    /// Waits until the output thread has taken every change posted to it so far. What a test
    /// calls between a gesture and reading what it did.
    bool settleOutputs() { return runner_.sync(); }
    /// Every MIDI output port on the machine, as offered in the picker.
    const std::vector<std::string>& midiPorts() const noexcept { return midiPorts_; }

    const std::vector<audio::InputDevice>& devices() const noexcept { return devices_; }
    /// Index into `devices()`, or -1 when the machine has none.
    int deviceIndex() const noexcept { return device_; }
    /// 0-based channel of the selected device.
    int channelIndex() const noexcept { return channel_; }
    bool statusIsError() const noexcept { return statusShown_.error; }

    /// Times `tick()` has been entered, however it was reached. What a test watches to
    /// tell "the redraw timer is running" from "the redraw does the right thing" — two
    /// separate claims that a window either meets or silently does not.
    std::uint64_t ticks() const noexcept { return ticks_; }

private:
    /// Fills the device picker and selects one: the remembered device if it is still
    /// there, otherwise the most useful one on the machine.
    void refreshDevices(const settings::MachineSettings& remembered);
    /// IMPORT's machine half: the input (by name, its channel, mono), the MIDI control port and
    /// what was learned on it, OSC control, and how the three windows were folded — through the
    /// same calls the window's own controls make. An input other than the one listening to stops
    /// it, switches and starts it again on the new one.
    /// Returns what it did to the input, said as a sentence for the import's line — another one
    /// listened to now, or one not on this machine and so nothing listened to — or nothing when
    /// the input was left alone.
    std::string applyMachine(const settings::MachineSettings& machine);
    /// Reads the tracker's device list into `devices_` and the picker's model, selecting
    /// nothing.
    void listDevices();
    /// The channel picker's model for the device picked — pairs or single inputs, as `mono_`
    /// says — with `channel_` selected in it.
    void publishChannels();
    /// `channel_` set to an input, and the picker moved to the entry that holds it.
    void selectChannel(int channel);
    /// After an outage's rescan: the list again, and the input the outage is about found in it
    /// by name — or, when it is not there, nothing selected in its place and it remembered as
    /// the one wanted.
    void relistDuringOutage();
    /// The input wanted and not there, in the pickers, named as missing — rather than two empty
    /// boxes, which said neither what takt4 wants nor what to do. Picked, and not startable.
    void showMissingInput();
    /// Why the input wanted is not in the list, when the drivers have said: under the meter.
    void publishMissingReason();
    /// "MOTU Pro Audio is not here..." and what to do about it, on the status line.
    void sayInputMissing();
    /// Why there is no input to pick: the audio did not start (`LiveTracker::audioProblem`), and is
    /// tried again, or there simply is none.
    std::string noInputWords() const;
    /// What a look of `lookForMissingInput`'s found.
    void finishQuietLook(const settings::MachineSettings& keep);
    /// The input picked by hand: it is the one wanted, and nothing is waited for.
    void inputChosen();
    /// The last lines said, for the list over the status line.
    void publishMessages();
    void openEventLog();
    /// RESCAN, asked after on every redraw until the drivers have answered, and finished.
    void pollRescanAsked();
    /// What RESCAN does once PortAudio has looked: the list read again and `keep` found in it,
    /// and the MIDI ports, outputs and control input with it.
    void finishRescan(const settings::MachineSettings& keep);
    /// A device table the window has not listed — a rescan that answered after its limit —
    /// listed before anything is opened from the old one.
    void followDeviceTable();
    /// The MIDI pickers' models, from `deviceNames_` and `midiInputPorts_` — and every MIDI row
    /// built again with them, since a dropdown given a new list stops following its row.
    void publishPortLists();
    /// The control input's picker alone: this machine's MIDI inputs, and after them the port the
    /// control input asks for when it is not among them, said to be not plugged in — so the
    /// picker names what is wanted rather than falling back to "select input" beside a red line
    /// about it.
    void publishMidiInputList();
    std::vector<std::string> midiInputChoices() const;
    /// `deviceNames_` for `targets`: this machine's MIDI outputs and the devices those targets
    /// name that it has not. True when that changed the list.
    bool listDevicesFor(const std::vector<output::OutputTarget>& targets);
    /// The outputs told takt4 is listening — to the audio or to a source it follows — or has
    /// stopped, and the PC kept awake for as long as it is. The one way either is said.
    void setListening(bool on);
    /// A remote `/ctl/audio/restart` waiting on the reopen, answered with how it went.
    void answerRemoteRestart(bool done, const std::string& note);
    void answerRemoteRescan(bool done, const std::string& note);
    /// An audio driver that has stopped answering, said when it happens and when it comes back —
    /// `engine::LiveTracker::stuck`, looked at every redraw.
    void publishDriverState();
    /// What is wrong with the input, on the line under the meter: why there is none, what a stereo
    /// pair is doing, and what went missing on the way (`InputTrouble`).
    void publishInputTrouble();
    /// START has been pressed and STOP has not: an input wanted, whatever has become of it, or a
    /// source followed. The one answer to "is it running?".
    bool running() const noexcept;
    /// What START opened, until STOP; or nothing.
    const engine::LiveTracker::Running* openedInput() const noexcept {
        return session_.input() ? &*session_.input() : nullptr;
    }
    /// Which MIDI devices have gone quiet, from the runner's snapshot, said on the status line
    /// when the set changes. "Back" only of a device one of `outputs` still sends to.
    void publishLostMidi(const std::vector<std::string>& lost,
                         const std::vector<output::OutputTarget>& outputs);
    /// The same for outputs that cannot be sent to — a host name that will not resolve, found
    /// out on a thread of its own long after the edit that typed it was applied.
    void publishOutputProblems(const std::vector<output::Transports::Problem>& problems);
    /// The outputs' trouble on the status line, made of what is wrong with the rows as typed and
    /// every output that cannot be reached — or `error`, before the output thread has listed any.
    /// False when nothing is wrong, and none is said.
    bool sayOutputTrouble(const std::string& error);
    /// Each row's own reason, under the row, for as long as it holds — see `rowProblems_`.
    void publishRowProblems(const output::OutputRunner::Snapshot& live);
    /// A control input that was asked for and would not open, tried again when it is due — see
    /// `kControlRetrySeconds`. `now` is `nowSeconds()`.
    void retryControls(double now);
    /// The output thread's counters, from the runner's snapshot, on the line under the outputs
    /// heading — and a stage that threw on the status line, when what it said is new.
    void publishOutputTrouble(const output::OutputRunner::Snapshot::Trouble& trouble);
    void publishStopped();
    /// The MIDI learn list's words: tap and lock "(off while following)" while a source is
    /// followed, since they do nothing then. Only the rows whose words change are written, so an
    /// open list is not disturbed.
    void publishLearnActions();
    /// While stopped: what START needs of the source picked, on the status line — for the audio,
    /// an input when the machine has none (or the ASIO scan's problem), otherwise "pick an input";
    /// for the MIDI clock, its input when none is picked (amber: START is greyed out until there
    /// is one); otherwise "press Start".
    void sayHowToStart();
    /// What is being listened to, on the status line — or `said` in its place, when it is not
    /// empty: what the import that asked for this START said (`importFrom`).
    void publishOpenStream(const std::string& said);
    /// The latency figures of the input that is open — what the status line's second line says
    /// after START, a restart and an outage's end alike — or empty with none open.
    std::string latencyLine() const;
    void publishOptions();
    void publishPin();
    void publishTrace();
    void publishState();
    void publishLevels();
    /// The worst audio callback of each second, for the status (`remote::Status::load`). `now`
    /// is `nowSeconds()`.
    void publishLoad(double now);
    void publishTaps();
    void publishOutputs();
    /// The Link peers list, while it is shown: what the listener has heard since the last
    /// round, into the rows under the Link row.
    void publishLinkPeers();
    /// Folds or opens section `at` (see `toggleFold`) and returns the window height that goes
    /// with it, from a window `height` tall — what `toggleFold` asks the window for, and what
    /// the constructor opens it at when the settings say a section was left folded.
    float refold(std::size_t at, bool folding, float width, float height);
    /// The drafts, parsed into targets and handed to the output thread. Rows that will not
    /// parse are kept as they were typed and named on the status line; a row whose address
    /// holds several targets — a pasted line — becomes several rows.
    void applyTargets();
    /// The drafts into the window's model. Never called from `editTarget`: replacing a row
    /// re-evaluates the `text:` binding of the box being typed into.
    void publishTargetRows();
    /// Both control surfaces. Each half publishes independently, because the MIDI half
    /// returns early when no port is open and anything written after that return would
    /// never run on a window that has only the OSC socket.
    void publishTriggers();
    /// `force` writes the OSC control port back into its field whatever it currently holds.
    /// True for every caller that is an operator doing something, and **false from the
    /// redraw timer**, whose job is to show what changed rather than to overwrite the box
    /// somebody is typing a port into. See `publishOscControl`.
    void publishControl(bool force = true);
    /// Whether the MIDI learn armed is this window's — one of its own actions rather than a rule's,
    /// which the rule editor arms (its E, remote control).
    bool learningHere() const;
    void publishMidiControl();
    void publishOscControl(bool force);
    void publishSnap();
    /// One redraw round from inside the platform's own window-drag loop, where Slint's timer
    /// does not run — `ui::keepPaintingWhileDragged`, which this is registered with. Static
    /// because it is reached through a C callback; `self` is the controller.
    static void pumpWhileDragged(void* self);
    /// The input's supervision, one look: the watchdog's reading and the ASIO driver's events
    /// handed to `superviseInput`. What `tick` does each round, and what a modal loop does in
    /// its place (`superviseWhileBlocked`).
    void superviseNow(double now);
    /// `superviseNow` from Windows' timer, when `tick` has missed `kTickMissedSeconds` — a file
    /// dialog, the system menu or a message box running its own message loop, where Slint's
    /// timers do not run. A rate change met while IMPORT's dialog was open left every tempo
    /// 8.8 % off until it closed. Static because it is reached through a C callback.
    static void superviseWhileBlocked(void* self);
    /// Writes this round's number to `tickProbe_` and sweeps the input meter — see that
    /// member. Called only when the environment asked for it.
    void writeTickProbe();
    /// Sends a whole `Options` and remembers it until the engine is seen to have it.
    void postOptions(const tracking::TempoTracker::Options& options);

    /// See `pickTiming`. What the source picked asks of everything else, applied: the switch the
    /// output thread and the control surfaces read pointed at it, Link handed to the follower or
    /// back to the Link output, the MIDI clock output to the clock's own device stopped or let
    /// go, the latency that source keeps, and the window told.
    void applyTiming();
    /// START, following the source picked rather than the audio: the follower begun on its
    /// own thread. False, with the status line saying why, when it could not be — no MIDI port
    /// picked, or one that would not open.
    bool startFollowing(bool pressed = true);
    /// Everything after it, once it could.
    void followingBegan(const std::string& importSaid);
    /// Why it could not, on the status line: whenever START was `pressed`, and otherwise — takt4
    /// trying by itself (`startWhenFound_`) — once, until there is another reason.
    void sayCannotFollow(const std::string& why, bool pressed);
    /// STOP of the same.
    void stopFollowing() noexcept;
    /// The source's readings, its strip and its note: each round, running or not.
    void publishTiming();
    /// The meter picker's choices, from `meters_`, and whether it is offered at all.
    void publishMeters();
    /// The beats a followed source sent since the last round, into the timing plot: a column
    /// lit full height for each, at its own moment, 50 columns to the second.
    void publishFollowedTrace();
    /// The MIDI clock's input list, built as the control input's is.
    void publishClockPortList();
    /// The CDJs' "follow" list from the players heard — republished only when it changes, so a
    /// picker held open is never rebuilt under the operator's hand.
    void publishCdjFollowList(const timing::prolink::Network::Snapshot& snapshot, bool force);
    /// The CDJs' "network card" list from the cards last listed, the card picked and the card the
    /// CDJs are heard on — published only when it changes, and never while it is open, unless
    /// `force`d by something that cannot happen with it open.
    void publishCdjCardList(const timing::prolink::Network::Snapshot& snapshot, bool force);
    /// This machine's cards listed again (`Network::cards`), and when next to.
    void listCdjCards(double now);
    /// The card the CDJs are heard on, as a join with none picked would choose it, among the cards
    /// last listed; 0 with nothing heard.
    std::uint32_t cdjHeardOn(const timing::prolink::Network::Snapshot& snapshot) const;
    /// The CDJs' network, as the settings and the clock need it.
    timing::prolink::Network::Config cdjConfig() const;
    /// The latency the outputs are given: beat detection's own, or the source followed's.
    double activeLatencySeconds() const;
    /// The source's name, for the status line.
    std::string timingName() const;
    /// The latency the slider shows while a source is followed — that source's own — or nothing,
    /// for beat detection's (`publishTempoOptions`).
    std::optional<double> followedLatency() const;
    /// One look at whether the settings need writing — see `enableAutosave`. `now` is
    /// `nowSeconds()`.
    void autosave(double now);
    /// How the save last handed over came out, once it has: what the file holds, what is said of it
    /// and the mark beside SAVE. The keeper's answer, or nothing while there is none.
    std::optional<settings::Keeper::Result> takeSaved(double now);
    /// The current show is nowhere but in this window and the settings it would go on being saved
    /// over: not a preset, not a file it was exported to or imported from, and not empty.
    bool showUnsaved();
    /// An output's × pressed once no longer waits for its second press.
    void disarmOutput();
    /// A second press on LOAD or IMPORT no longer waited for.
    void disarmReplacing();
    /// What the status line says now, replacing what it said — and ending the hold on what the
    /// window met starting (see `report`).
    void setStatus(const std::string& text, bool error);
    /// The status line drawn again if it now says something else, and `text` to a show controller
    /// listening.
    void logStatus(const std::string& text, bool error);
    void refreshStatus();
    void refreshStatus(double now);
    /// Something wrong for as long as it lasts: see `StatusLine`. `clearTrouble` says whether there
    /// was any.
    void raiseTrouble(StatusLine::Trouble which, const std::string& text);
    bool clearTrouble(StatusLine::Trouble which);
    /// What the window finds out on its own — an output that cannot be reached, a MIDI device
    /// gone. Joins the startup message while that is held, rather than replacing it.
    void report(const std::string& text, bool error);
    /// Seconds since this controller was built, on a steady clock. Only differences are
    /// used, which is all `tracking::TapTempo` asks of it.
    double nowSeconds() const;

    /// The constructor proper, handed settings that have been through `settings::assignIds` —
    /// the public one does that first, so that the runner, both editors and the output rows
    /// are all built from one set of ids rather than each generating its own.
    struct IdsAssigned {};
    WindowController(engine::LiveTracker& tracker, const settings::Settings& settings, IdsAssigned);

    engine::LiveTracker& tracker_;
    /// The MIDI outputs this machine has.
    std::vector<std::string> midiPorts_;
    /// What a row's device dropdown lists after its "select" entry: `midiPorts_`, then every
    /// device a row names that this machine has not, shown as not plugged in. What a row's
    /// `device_index` indexes, less one.
    std::vector<std::string> deviceNames_;
    /// An output row's ×: a double-click on it is one deletion (`DeleteGuard`).
    DeleteGuard outputMarks_;
    Armed outputArmed_;
    std::vector<std::string> midiInputPorts_;
    slint::ComponentHandle<MainWindow> window_;
    slint::Timer timer_;

    std::vector<audio::InputDevice> devices_;
    /// The PortAudio table `devices_` was read from (`LiveTracker::deviceTable`).
    std::uint64_t listedTable_ = 0;
    /// What a RESCAN going on is to land on, kept from when it was pressed — and moved by any
    /// input picked while it goes on (`keepPickForRescan`).
    std::optional<settings::MachineSettings> rescanKeep_;
    /// The RESCAN going on is one of `lookForMissingInput`'s, which nobody pressed: the button is
    /// not greyed for it, and a START pressed meanwhile waits for it (`startAfterLook_`).
    bool quietLook_ = false;
    /// And it looks because the audio did not start: what comes of it is said when it does.
    bool lookForAudio_ = false;
    bool startAfterLook_ = false;
    /// START, for whatever waited for the look now over: the press, when there was one, and never
    /// anything that is running already or follows a source. A START and STOP are one button, and
    /// this one pressed STOP on a show that had been started on the CDJs meanwhile. In the button's
    /// own moment after a press, when it takes none, it is the redraw's to carry out.
    void startAfterLook(bool wanted);
    /// Nothing is waited for any more, a press or a START of takt4's own: a STOP from a show
    /// controller while nothing runs yet.
    void stopWaiting();
    /// START as takt4 presses it for itself, on the audio input it has: `beginQuietStart`, or, with
    /// none to open, the button's own way of saying so.
    void startUnasked();
    /// **A START nobody pressed, waiting for its driver**: opened without holding this thread,
    /// which a driver can do for ten seconds, every half a minute.
    bool quietStart_ = false;
    void beginQuietStart();
    void pollQuietStart(double now);
    /// Why the last START by itself came to nothing, so that the next that does for the same reason
    /// says nothing: a night of them was a night of the same line in the log.
    std::string startRefusal_;
    /// The run has its input: everything after the open, whoever asked for it.
    void runBegan(const std::string& importSaid);
    double nextLookAt_ = -1.0; ///< negative before the first is due
    bool startListening_ = false;
    bool startWhenFound_ = false;
    /// The pickers show the missing input (`showMissingInput`).
    bool missingShown_ = false;
    std::string missingReason_;
    /// A remote `/ctl/audio/rescan`, answered when the look is over.
    std::optional<remote::Command> remoteRescan_;
    /// **An input picked while a RESCAN looks is what it lands on.** An ASIO scan takes up to half
    /// a minute, and the pickers, IMPORT and `/ctl/audio/device` all work meanwhile: what was
    /// picked was undone when the drivers answered, and that is what was saved and what START
    /// opened. The input as it now stands, into `rescanKeep_`.
    void keepPickForRescan();
    int device_ = -1;
    /// An input, from 0; in stereo, either of the pair it is in (see `selection`).
    int channel_ = 0;
    /// See `setMono`.
    bool mono_ = false;
    /// See `setInputGainDb`.
    double inputGainDb_ = 0.0;
    /// See `superviseStereo`: its check, and what it last said — empty while the pair is fine.
    audio::StereoCheck stereoCheck_;
    std::string stereoProblem_;

    /// The machine half as the last run left it, kept for the whole session — see
    /// `deviceFallback_` for why a fallback must not overwrite it.
    settings::MachineSettings remembered_;
    /// The remembered interface was not on the machine when the list was read, so another was
    /// selected. **Saving that one as if it had been chosen** meant a launch before the MOTU
    /// was powered on made the next show open on the wrong device at channel 1. While this
    /// holds and the operator has not picked anything, the remembered one is what gets saved.
    bool deviceFallback_ = false;
    /// The operator picked a device or a channel from the pickers this session.
    bool deviceChosen_ = false;

    /// See `pickTiming`, in `timing-sources` order.
    enum class Timing : int { Audio = 0, Link = 1, MidiClock = 2, ProLink = 3 };
    /// A settings file's `timingSource`, as the picker's entry.
    static Timing timingOf(std::string_view source) noexcept;
    Timing timing_ = Timing::Audio;
    /// The MIDI clock's input, by name — saved as it was asked for, plugged in or not.
    std::string clockPort_;
    bool clockObey_ = false;
    std::uint32_t externalBeatsPerBar_ = 4;
    /// See `settings::Preset::phraseBars`.
    std::uint32_t phraseBars_ = 8;
    /// Each followed source's own latency, which `activeLatencySeconds` hands the outputs while
    /// it is picked; beat detection's is the tracker's (`settings().latencyOffsetSeconds`).
    settings::Preset::TimingLatency timingLatency_;
    /// See `followForTests`.
    timing::GridSource* testSource_ = nullptr;
    /// The source started, for the strip and the readings: null while stopped.
    timing::GridSource* runningSource_ = nullptr;
    /// The followed beats of the last four seconds, newest last — what the timing plot draws.
    std::deque<timing::ExternalBeats::DisplayBeat> shownBeats_;
    /// OSC control asked for — by the settings or by its switch — whether or not its port bound.
    /// Saved as it is, so a port that was taken at one launch is still wanted at the next.
    bool oscControlWanted_ = false;
    /// Why OSC control, asked for, is not listening — the port's own reason, in words — or
    /// empty. Shown on its line for as long as it is true, and tried again every
    /// `kControlRetrySeconds` from `oscControlRetryAt_` (on `nowSeconds()`'s clock; negative is
    /// never).
    std::string oscControlProblem_;
    double oscControlRetryAt_ = -1.0;
    /// `kControlRetrySeconds`, unless a test says otherwise (`setControlRetrySeconds`).
    double controlRetrySeconds_ = kControlRetrySeconds;
    /// The same for the MIDI control input: a controller that is not plugged in, or that another
    /// program holds (a WinMM input is one program's at a time).
    std::string midiControlProblem_;
    double midiControlRetryAt_ = -1.0;
    /// When the MIDI inputs listened to are next looked for on the machine (`recheckMidiInputs`),
    /// on `nowSeconds()`'s clock.
    double inputsCheckAt_ = 0.0;
    std::function<MidiPorts()> midiPortLister_;
    /// When the card the CDJs were joined on is next looked for (`Network::recheckCard`).
    double cdjCheckAt_ = 0.0;
    /// Why each output reaches nothing, by `OutputTarget::id` — what each row says under itself.
    /// From the runner's snapshot, the lost MIDI devices, and a Link peer list that could not
    /// listen (`linkPeersProblem_`). See `publishRowProblems`.
    std::map<std::string, std::string> rowProblems_;
    /// Each row's `lateNote` as last published, by id, and when it was last worked out.
    std::map<std::string, std::string> rowLate_;
    double lateCheckedAt_ = -1.0;
    /// The tempo they are judged at: the last lock's, while the input is listened to; 0 for none.
    double lateBpm_ = 0.0;
    /// The rows' `lateNote`s against the tempo playing, twice a second; the rows written again
    /// only when one has changed.
    void refreshLateNotes();
    std::string linkPeersProblem_;
    /// True until the constructor has finished, and the errors it met meanwhile — shown
    /// together at the end of it rather than each writing the last away.
    bool constructing_ = true;
    std::vector<std::string> startupErrors_;
    /// The lost MIDI devices the status line last reported.
    std::vector<std::string> lostMidiShown_;
    /// See `setNewOutputPort`.
    std::uint16_t newTargetPort_ = 9000;
    /// The output problems the status line last reported. See `publishOutputProblems`.
    std::vector<std::string> outputProblemsShown_;
    /// What is wrong with the rows as they were last applied: an address that is none, two names
    /// the same. Empty when they are fine.
    std::string outputComplaint_;
    /// The output thread's counters as the window last showed them. See `publishOutputTrouble`.
    output::OutputRunner::Snapshot::Trouble outputTroubleShown_;
    /// The runner's snapshot as `publishOutputs` last copied it, and which one that was.
    output::OutputRunner::Snapshot snapshot_;
    std::uint64_t snapshotShown_ = 0;

    /// The input from START to STOP, and what it needs of this window.
    class SessionHost final : public InputSession::Host {
    public:
        explicit SessionHost(WindowController& owner) noexcept : window(&owner) {}
        const std::vector<audio::InputDevice>& inputs() const override;
        void inputsLookedFor() override;
        void inputOpened() override;
        void letGoOfTheRig() override;
        void meterSays(const std::string& word) override;
        void inputSays(const std::string& text) override;
        void inputTrouble(const std::string& now, const std::string& reason) override;
        void restarted(bool done, const std::string& note) override;
        std::string latencyFigures() const override;
        std::string whyMissing(const std::string& device) const override;

    private:
        WindowController* window;
    };
    SessionHost sessionHost_{*this};
    InputSession session_{tracker_, sessionHost_};
    /// Why there is no audio, and why the driver cannot be asked: under the meter, with the status
    /// line saying the short of it.
    std::string inputReason_;
    std::string driverReason_;
    /// A remote `/ctl/audio/restart` waiting on it.
    std::optional<remote::Command> remoteRestart_;
    /// See `requestToggleRun`. A member, so a press still waiting to be carried out goes with
    /// the window rather than calling into it after it has gone.
    slint::Timer runTimer_;
    bool runPending_ = false;
    /// When the last press finished being carried out; negative before any.
    double runSettledAt_ = -1.0;
    /// What went missing between the input and the beats, as the window last showed it: the
    /// interface's overflows and resyncs and the engine's drops, all of which start again with
    /// every run.
    struct InputTrouble {
        std::uint64_t overflows = 0;
        std::uint64_t resyncs = 0;
        std::uint64_t hopsDropped = 0;
        std::uint64_t framesDropped = 0;
        std::uint64_t beatsDropped = 0;
        std::uint64_t samplesRepaired = 0;
        /// A stereo pair's own trouble, from `superviseStereo`, or empty.
        std::string stereo;
        /// The music under the level the beat model learned on (`quietNote`), or empty.
        std::string quiet;
        /// A Mac's output heard as an input that has brought nothing but silence (`unheardNote`).
        std::string unheard;
        bool operator==(const InputTrouble&) const = default;
    };
    /// The music's level over the last 20 s or so, from every hop the meter is given.
    MusicLevel musicLevel_;
    /// Hops metered since the input was opened, and whether any of them was more than silence.
    std::size_t hopsSinceOpened_ = 0;
    bool soundSinceOpened_ = false;
    InputTrouble inputTroubleShown_;
    /// The driver not answering is macOS waiting to be told whether takt4 may hear the computer.
    bool askingMac_ = false;

    tracking::TapTempo taps_;
    /// When the last tap landed, so a set that has gone quiet stops claiming to be
    /// counting. `TapTempo` only notices its own timeout on the *next* tap.
    double lastTapSeconds_ = 0.0;
    const std::chrono::steady_clock::time_point started_ = std::chrono::steady_clock::now();

    /// The settings last posted, until the engine is seen to have them or `kSettleRedraws`
    /// have passed. While one is in flight the window shows it rather than what the engine
    /// still has: a redraw landing in the couple of milliseconds before the inference
    /// thread applies a change would otherwise snap the slider back out from under the
    /// operator's finger.
    std::optional<tracking::TempoTracker::Options> posted_;
    int settling_ = 0;

    /// The same thing for the pin, which travels as its own command rather than inside
    /// the settings — a pin followed by a release is not a pin, so it must not be
    /// superseded the way `SetTempoOptions` is.
    std::optional<bool> pinPosted_;
    int pinSettling_ = 0;

    /// The trace as a plain buffer, oldest first, mirrored into the model each tick.
    std::vector<TracePoint> trace_;
    std::shared_ptr<slint::VectorModel<TracePoint>> traceModel_;
    /// A beat that landed on a frame the engine interpolated, waiting for the next of the
    /// network's frames to be drawn on. See `EngineFrame::interpolated`.
    bool traceBeatPending_ = false;

    /// The output targets **as they are being typed**, which is not the same list as the one
    /// behind `Transports`: a row half-way through an address is not a target yet, and an
    /// empty row is a place to type rather than an output that sends nowhere. This is the
    /// window's copy and the one the rows are drawn from; `applyTargets` is what turns it
    /// into the transports' list.
    std::vector<OutputRow> targetDrafts_;
    // **No row is ever built again to catch up with its own data.** Until the Weltformat-dark
    // redesign (2026-09-29) the rows were std widgets, and a std LineEdit typed into, a ComboBox
    // picked from and a CheckBox clicked each set their own value, dropping their binding to the
    // row — so this class kept what each row showed and rebuilt any row that had drifted from its
    // data. The rows are weltformat.slint's own widgets now, none of which ever sets its own
    // value: each shows its row whatever happens to the rows, and a rebuild would only take away
    // the element somebody is holding.
    /// A row's boxes have keystrokes in them that `applyTargets` has not applied yet — kept in
    /// `targetDrafts_` as they are typed, and applied on Enter, on a click away, or at the start
    /// of anything that reads or reshapes the list (`applyDrafts`).
    bool draftsPending_ = false;
    /// Which list of outputs a box was typed into: an IMPORT replaces the rows under the boxes, and
    /// a box that had the keyboard commits a turn of the event loop later — onto row i of the
    /// imported rig, when that row held what the box was shown (found reviewing, 2026-10-01). A
    /// box's own commit counts only if it was typed into this list (`typedOutputs_`).
    std::uint64_t outputsGeneration_ = 0;
    std::uint64_t typedOutputs_ = 0;
    /// Applies them, when there are any: before SAVE, EXPORT and IMPORT, which read the
    /// runner's list, and before a row is removed.
    void applyDrafts();
    /// The last thing the output thread said went wrong, as this window has already shown it.
    /// Watched in `tick` because `post` is asynchronous while the tracker runs — see the note
    /// there, which is a bug report about MIDI ports that failed to open in silence.
    std::string outputErrorShown_;
    /// The outputs as they were last applied, which a row whose text is not an address goes on as;
    /// and what is wrong with each such row, by its id.
    std::vector<output::OutputTarget> appliedTargets_;
    std::map<std::string, std::string> typedProblems_;
    std::shared_ptr<slint::VectorModel<OutputRow>> targetModel_;

    /// How much height each section's fold took off the window, in logical pixels — the most
    /// that opening it again may give back. Inputs, then Outputs.
    std::array<float, 2> foldTaken_{};
    /// How much opening each section by its arrow made the window taller, in logical pixels —
    /// what folding it takes off again, the rest of the section's height going back to the trace
    /// that lent it. Negative while that is not known (open since the window opened, or opened in
    /// a maximised window): folding then takes the section's whole height off. Inputs, then
    /// Outputs.
    std::array<float, 2> openGrew_{-1.0f, -1.0f};
    /// The size the window was asked to open at, in logical pixels, before any fold the settings
    /// remembered — what `show` takes those folds' height off.
    std::array<float, 2> opening_{};

    /// SHOW PEERS: whether the list is open, the listener behind it, and its rows. The
    /// listener joins Link's multicast group only while the list is shown.
    bool linkPeersShown_ = false;
    output::LinkPeerWatch linkPeers_;
    std::shared_ptr<slint::VectorModel<LinkPeer>> peerModel_;

    /// `enableAutosave`'s state. Empty `autosaveFile_` is autosave off.
    std::filesystem::path autosaveFile_;
    /// `holdAutosave`'s file, until SAVE writes it.
    std::filesystem::path heldAutosave_;
    double autosaveQuietSeconds_ = 3.0;
    /// What the file holds, as far as this window knows — the text of the last save it made,
    /// or of the settings it started from. A change is this differing from what would be
    /// written now.
    std::string savedText_;
    /// A change seen but not yet written, and when it was first seen in this exact form. The
    /// text moving again restarts the wait, which is what makes a drag one save.
    std::string pendingText_;
    double pendingSince_ = 0.0;
    /// The settings at the autosave's last look, and their text. Built again only when they
    /// have changed: the text costs a large rig a dozen milliseconds of this thread, twice a
    /// second (measured 2026-10-22: 200 rules and 300 fixtures, 15 ms), and the comparison a
    /// fraction of one.
    std::optional<settings::Settings> lookedAt_;
    std::string lookedText_;
    /// How many times the autosave has built the text, for the tests.
    std::uint64_t autosaveTexts_ = 0;
    /// When a save last failed, or negative. A full disk is retried now and then rather than
    /// twice a second, and said once rather than on every attempt.
    double autosaveFailedAt_ = -1.0;
    settings::Keeper keeper_;
    /// When the save under way was handed over; negative with none. And which it is.
    double savingSince_ = -1.0;
    std::uint64_t savingTicket_ = 0;
    /// There was no settings file when the autosave began, so the way out writes one.
    bool nothingSavedYet_ = false;
    /// The show as it was last saved as a preset, exported, loaded or imported.
    std::optional<settings::Preset> keptShow_;
    /// LOAD on a preset, or IMPORT, pressed once over a show that is saved nowhere else.
    Armed replacing_;
    float peak_ = 0.0f;
    /// What the status line has to say, and what it shows now.
    StatusLine line_;
    io::EventLogWriter eventLog_;
    /// It could not be written, said once.
    bool eventLogFailed_ = false;
    void sayEventLogTrouble();
    StatusLine::Line statusShown_;
    std::uint64_t ticks_ = 0;
    /// When `tick` last ran, on `nowSeconds()`'s clock; negative before it has.
    double lastTickAt_ = -1.0;
    /// `superviseNow` is under way — see there.
    bool supervising_ = false;
    /// `superviseThroughModalLoops`'s timer, or 0.
    std::uintptr_t modalPump_ = 0;
    static constexpr unsigned kModalPumpMilliseconds = 200;
    /// How long without a `tick` says the window's own loop is being held. Ten of its rounds.
    static constexpr double kTickMissedSeconds = 0.33;

    /// Where to write this window's redraw count each round, from the `TAKT4_TICK_PROBE`
    /// environment variable, or empty — which is every ordinary run.
    ///
    /// **A bench switch that ships**, and that is the point of it being read at run time
    /// rather than compiled in: the thing it measures is whether the window is still being
    /// driven and still painting from inside a platform modal loop — a drag, a resize — and
    /// nothing that can be watched from outside the process survives that loop. Slint's timer
    /// stops; a Slint property is only pushed to the platform on the update pass that stops
    /// with it. A file written from `tick()` and a swept input meter do not, so together they
    /// say whether the round happened *and* whether anything reached the screen.
    ///
    /// With it compiled in behind a build flag the test would have measured a binary nobody
    /// runs. `scripts` for it are not vendored; the shape is: start takt4 with the variable
    /// set, put the window into the move loop with `WM_SYSCOMMAND`/`SC_MOVE`, and compare
    /// screenshots a second apart. See the drag pump in `ui::keepPaintingWhileDragged`.
    std::string tickProbe_;

    /// The OSC control port as this controller last wrote it into the field. The field is
    /// bound two-way, so it is also whatever an operator has typed since — which is why the
    /// redraw compares against *this* and not against the widget: the two differing is what
    /// being typed into looks like. See `publishOscControl`.
    std::string oscControlPortShown_;

    /// `settings::Preset::meters`: what beats per bar, or an import, last asked for, which the
    /// engine has from the next run on (`engine::LiveTracker::setMeters`) and `currentSettings`
    /// writes back. Kept here rather than read from the engine, which keeps a list its decoder
    /// cannot use (the particle filter's) only as far as a settings file goes.
    std::array<std::uint8_t, 4> meters_{4, 0, 0, 0};
    /// The meter picker's labels as last handed to it: the model is replaced only when they
    /// change, so a pick does not tear the list out from under the box it came from.
    std::vector<std::string> meterLabels_;
    /// What an import said, for the START it asked for to say again in place of its own line —
    /// see `toggleRun`.
    std::string importSaid_;
    /// The OSC control port's box, as typed and not yet committed — see `applyDrafts`.
    std::optional<std::string> oscPortTyped_;

    // --- remote status and control
    // ----------------------------------------------------------------
    /// What a command came to: carried out, refused, or a START or STOP under way, answered once
    /// it has settled (`remoteRun_`).
    enum class Verdict : std::uint8_t { Done, Refused, Later };
    Verdict carryOut(const remote::Command& command, std::string& note);
    /// IMPORT's own path: a whole file when `preset` is empty, or else that preset's file as the
    /// show half only (`loadPreset`). `said`, given, gets a remote reply's words for what was done
    /// or why it was not.
    bool importFile(const std::filesystem::path& path, const std::string& preset,
                    std::string* said);
    /// `loadPreset`, saying what it did or why not in `note`, for a remote reply.
    bool loadPreset(std::string_view name, std::string& note);
    std::filesystem::path presetsFolder_;
    /// The presets window and what it shows (`publishPresets`): its rows, written in place, the
    /// names they show in order, the name box's text, and the preset whose × was pressed once —
    /// by name, as a preset copied in meanwhile moves the rows. Listed again every couple of
    /// seconds while it is open, for files the operator puts in the folder themselves.
    /// With the folder as `names` has it, or listed here and now: only for what somebody has just
    /// pressed, never for what the window does by itself.
    void publishPresets(std::optional<std::vector<std::string>> names = std::nullopt);
    settings::PresetLook presetLook_;
    /// What the last button in it did, as the status line says it, in the window itself.
    void presetsSay();
    /// The preset the show was last loaded from or saved as, the show as it was then, and whether
    /// it has changed since (`remote::Status::loadedPreset`, `presetModified`): cleared by an
    /// IMPORT of a whole file and by deleting that preset.
    void showIsPreset(const std::string& name);
    std::string loadedPreset_;
    std::optional<settings::Preset> loadedShow_;
    bool showModified_ = false;
    double modifiedCheckedAt_ = -1.0;
    std::optional<slint::ComponentHandle<PresetsWindow>> presetsWindow_;
    Repeater<PresetRow> presetRows_;
    std::vector<std::string> presetList_;
    std::string presetName_;
    std::string presetArmed_;
    DeleteGuard presetMarks_;
    double presetsListedAt_ = -1.0;
    /// The output row whose id is `id`, or -1.
    int rowWithId(std::string_view id) const;
    /// The settings' remote setup, at launch and from a file loaded.
    void loadRemoteSetup(const settings::MachineSettings& machine);
    /// The switch and the list, to the control socket; and what the window shows of them.
    void applyRemoteSetup();
    void publishRemoteSetup(bool force);
    /// "from 192.168.1.50 and this machine only." — who remote setup is open to.
    std::string remoteSendersText() const;
    /// `tick`'s round, before the status is published.
    void redraw();
    std::optional<remote::Command> remoteRun_;
    bool remoteRunWanted_ = false;
    bool remoteSetupOn_ = false;
    std::string remoteFrom_;
    std::string remoteFromShown_;
    /// The "only from" box, as typed and not yet committed — see `applyDrafts`.
    std::optional<std::string> remoteFromTyped_;
    /// A list refused, so the box's own late commit of it is not said twice.
    std::string remoteFromRefused_;
    /// The input's level as last measured, in dBFS, for the status.
    float lastLevelDb_ = static_cast<float>(remote::Status::kSilentDb);
    /// See `publishLoad`: the worst callback of the last whole second and of this one, when this
    /// one began, and the stream they are of.
    double lastLoad_ = 0.0;
    double loadWorst_ = 0.0;
    double loadSince_ = 0.0;
    const audio::InputStream* loadStream_ = nullptr;
    std::chrono::steady_clock::time_point startedAt_ = std::chrono::steady_clock::now();

    /// The tracker's beat count when a downbeat snap was posted, while one is still in
    /// flight. The snap lands on the *next* beat called, so the count moving is what
    /// says it has arrived — and until then the DOWNBEAT button stays lit, because a
    /// control that does nothing visible for the best part of a second reads as broken.
    std::optional<std::uint64_t> snapAwaitingBeat_;

    /// The rules as this window has them; see `rules()`.
    std::vector<trigger::Rule::Config> rules_;
    /// How many of them are active, counted whenever they or where the beats come from change; and
    /// how many, switched on, need the audio and will not fire while a source is followed. See
    /// `publishTriggers`.
    int rulesActive_ = 0;
    /// "2 rules reach nothing: Laser notes (no MIDI output is on), ...", or empty; and as the
    /// outputs' trouble line last showed it (`publishOutputTrouble`).
    std::string rulesNowhere_;
    std::string rulesNowhereShown_;
    int rulesNeedAudio_ = 0;
    /// Counts the two above.
    void countRules();
    /// The lighting patch, as this class has it for saving. `patch_` owns the editing; this is
    /// the copy that goes into a settings file, kept in step by its changed callback.
    std::vector<dmx::Fixture> fixtures_;
    /// And the preset's library of imported fixture definitions, the same way. **Kept here, not
    /// only in the file it was read from**: a save writes what this class holds, and before it
    /// held one a library read at startup was gone at the next save — and every fixture's link to
    /// it with it at the launch after (found wiring the import, 2026-10-05).
    std::vector<fixtures::FixtureProfile> library_;
    /// A decoder and an OSC prefix an imported preset asked for that this run cannot switch to
    /// — both are fixed while the application runs — saved so the next launch uses them.
    std::optional<tracking::Decoder> pendingDecoder_;
    std::optional<std::string> pendingPrefix_;

    /// The MIDI control input. Which action LEARN would bind, as an index into
    /// `learnActions_`; the binding table itself lives in `control_`.
    int learnAction_ = 0;
    /// The actions this window offers for binding: `control::kControlActions` minus the
    /// ones that need a rule named too, which a gesture cannot supply. See the constructor.
    std::vector<control::ControlAction> learnActions_;
    /// Their words, as the learn list shows them (`publishLearnActions`).
    std::shared_ptr<slint::VectorModel<slint::SharedString>> learnActionLabels_;

    /// A source followed instead of the audio, as beats (`timing::ExternalBeats`): what `source_`
    /// is pointed at while one is picked. **Before `source_` and `runner_`**, so the output thread
    /// is gone before it is; its own thread is stopped in the destructor's body, before the
    /// followers it reads go.
    timing::ExternalBeats followed_;

    /// Where the beats come from — the tracker's engine — as the output thread, the two control
    /// surfaces and this window's own buttons hold it (`engine::BeatSourceSwitch`). **Before
    /// `runner_`**, so it outlives everything that holds it.
    engine::BeatSourceSwitch source_;

    /// **Remote status and control** (`remote`): the status this window publishes as it redraws,
    /// the commands the control socket queues for it, and the lines it says. **Before `runner_`
    /// and `oscControl_`**, whose threads read them, so they go after both have stopped.
    remote::StatusBoard remoteBoard_;
    remote::CommandQueue remoteCommands_;
    remote::LogQueue remoteLog_;

    /// The output thread, and the single consumer of the source's beat ring — which is
    /// why `tick()` no longer drains it.
    ///
    /// Its destructor joins the thread, and that has to happen before anything the thread
    /// could still be touching goes away. Nothing it holds today reaches back into this
    /// class, but a beat observer is the obvious next thing to give it.
    output::OutputRunner runner_;
    /// The beat dots on the rig's clock (`publishBeatDots`): the newest fired beat taken, the
    /// beat the dots show while it is the latest the rig has played, the beats fired and not yet
    /// played, earliest first, and the timer that moves the dots on at the earliest one's time.
    std::function<output::OutputRunner::ShownBeat()> shownBeatSource_;
    std::uint64_t dotSerial_ = 0;
    std::uint32_t dotBeatInBar_ = 0;
    std::uint64_t dotBars_ = 0;
    struct DotBeat {
        double due = 0.0;
        std::uint32_t beatInBar = 0;
        std::uint64_t bars = 0;
    };
    std::deque<DotBeat> dotsDue_;
    /// Room for every beat that can be waiting: an output's delay fires a beat at most a second
    /// early, which is five beats at 300 BPM.
    static constexpr std::size_t kMaxDotsDue = 16;
    slint::Timer dotTimer_;
    /// Lights the newest of the waiting beats whose time has come, and sets the timer for the
    /// next one's.
    void showDueDots();

    /// The machine's MIDI inputs, each opened once however many things listen to it — the control
    /// input below, and a MIDI clock being followed. **After `runner_`**, whose Link clock stamps
    /// every message it hands over, and **before the control input**, which lets go of it as it is
    /// destroyed.
    midi::MidiInputHub inputs_;

    /// The followers. Link's listens to the discovery traffic (`linkWatch_`) — while it is picked
    /// and stopped, for the timing row's "3 peers seen", and during a run for a session to join —
    /// and reads the outputs' own session, built when Link is first picked: two Link instances
    /// in one process would be two peers. The MIDI clock's listens through `inputs_`, opened at
    /// START. After `inputs_` and `runner_`, which both outlive them.
    output::LinkPeerWatch linkWatch_;
    std::optional<timing::LinkFollower> linkFollower_;
    timing::MidiClockFollower clockFollower_;
    /// The CDJs: the network, listened to while they are picked and joined at START, and the
    /// follower that reads it. After `runner_`, whose Link clock stamps every datagram, so the
    /// network's thread is gone before that clock is. Held by pointer so a test can put its own
    /// in place (`useCdjNetworkForTests`).
    std::unique_ptr<timing::prolink::Network> cdjs_;
    std::unique_ptr<timing::ProLinkFollower> cdjFollower_;
    /// Whose beats: 0 the tempo master, or a player — as asked for, heard or not.
    std::uint8_t cdjFollow_ = 0;
    /// The card picked, by the window or the settings file; nothing for the first device's.
    std::optional<timing::prolink::CardPick> cdjPick_;
    /// This machine's cards as last listed, while the CDJs are picked and stopped — every
    /// `controlRetrySeconds_`, as the card joined on is looked for while running — and the card
    /// list as last published.
    std::vector<timing::prolink::Interface> cdjCards_;
    double cdjCardsAt_ = 0.0;
    CdjCardList cdjCardList_;
    /// The follow list as last published: each entry's player (0 the master), and its words.
    std::vector<std::uint8_t> cdjFollowNumbers_;
    std::vector<std::string> cdjFollowWords_;

    /// Whether a press on a control surface has something to act on
    /// (`control::ControlSurface::setHearing`): takt4 is listening, to an input that is there or to
    /// the source it follows. Any thread.
    bool hearing() const noexcept;
    /// For it: the input has gone, or is being closed and opened again. The engine runs through
    /// much of both, on a run that is over or has nothing to hear yet.
    std::atomic<bool> inputGone_{false};

    /// The two control surfaces. **Both after `runner_`, so both are destroyed first**,
    /// and that ordering is load-bearing rather than a preference: since their `panic` and
    /// `rule/<id>/enable` landed, each of these posts to the *runner* as well as to the
    /// engine — MIDI on RtMidi's callback thread, OSC on its own receive loop. Destroying
    /// the runner first would leave either thread with a queue that has gone. The engine
    /// outlives all three either way, which is what made the opposite order safe before and
    /// is no longer the whole question.
    ///
    /// Two surfaces rather than one because each owns its own tap set: a Stream Deck's tap
    /// button and a MIDI pad are two surfaces, and interleaving their taps would give an
    /// operator using both a tempo neither meant (`control::ControlSurface`).
    control::MidiControl control_;
    control::OscControl oscControl_;

    /// The rule editor. **After the two surfaces**, so it is destroyed before them and long
    /// before `runner_` — it posts to the runner like they do, though only from this thread.
    RulesController editor_;
    /// The lighting patch editor, built with the window and shown on demand — the same shape
    /// as `editor_`, and for the same reason: a patch is set up once and then not touched,
    /// while the rules are edited during the set.
    FixturesController patch_;
    /// The About box, built the first time ABOUT is pressed.
    std::optional<slint::ComponentHandle<AboutWindow>> about_;
    std::function<bool(const std::filesystem::path&)> openFile_;
    std::function<bool(const std::string&)> openLink_;
    /// EXPORT's and IMPORT's dialogs. Last, so it goes first: a dialog program still up when the
    /// window goes is closed before anything its answer would have reached (`FileDialogs`).
    FileDialogs fileDialogs_;
};

} // namespace takt4::ui
