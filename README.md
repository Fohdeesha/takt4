# takt4

![takt4's main window, tracking a track at 128 BPM and sending it to Link, two MIDI clocks and OSC, beside the rule editor with a Resolume clip rule open](docs/screenshot.png)

takt4 listens to incoming audio (WASAPI, ASIO, Core Audio, ALSA, JACK) or to whatever the computer itself is playing, finds the beat, downbeat and tempo (or takes them from an Ableton Link session, a MIDI clock or the DJ's CDJs), and sends them to the rest of
your rig: **Ableton Link, OSC, MIDI clock, MIDI notes and Art-Net (DMX)**. Plus optional built in triggers to fire clips,
cues, notes, lights, lasers etc exactly on time with whatever audio you feed it. No manual tapping, locks on to new songs automatically

## Get it

From the **[latest release](https://github.com/Fohdeesha/takt4/releases/latest)**:

- **Windows 10 or 11**: `takt4.exe`, plus the latest [Visual C++ Redistributable (x64)](https://aka.ms/vc14/vc_redist.x64.exe). Not code-signed: if Windows "protected your PC", click **More info**, then **Run anyway**
- **macOS 12 or later**, Intel or Apple Silicon: `takt4-macos.zip`. Unzip and open **takt4**. Not notarized: the first time, macOS won't open it. Go to **System Settings > Privacy & Security** and click **Open Anyway**. Allow the microphone (your audio input) and the local network (Link, OSC, Art-Net) when asked
- **Linux x86_64**, Ubuntu 22.04, Debian 12 or newer: `takt4-linux-x86_64.tar.gz`. Unpack and run `takt4` (`takt4-cli` is for [running it without a window](#without-a-window-linux)). Needs `sudo apt install libasound2 libasound2-plugins libjack-jackd2-0 libfontconfig1 libfreetype6` (or your distro's equivalent; PipeWire's JACK works). **import** and **export** need `zenity`, or `kdialog` on KDE
- The Mac and Linux builds are new and haven't been tried on real hardware yet

## Quick start

1. Pick your device and input channels at the top (a stereo pair; tick **mono** if you have one input). Click **start**. The computer and its screen stay awake until **stop** (Windows and macOS)
2. Give it a few bars. It says **locked** when it's sure, and nothing goes out to the rig until then. Until it hears a beat it says **no beat**, so an intro, a pad, a crowd or someone talking doesn't set anything off. A busy track can keep it there a few seconds longer: **tap** or **downbeat** tells it there is a beat
3. Under **outputs**, tick **Link**, or click **add output** and pick its **protocol**: OSC, MIDI, MIDI clock or Art-Net (DMX)
4. (optional) In the **triggers** row, click **add a rule**. Pick a ready-made set from **select a preset**, or build your own.

## Hearing the computer's own sound

Music and takt4 on the same computer? No virtual cable needed. In the input list, pick the one that says **what ... is playing**:

- **Windows**: there's one for every output. A program playing over ASIO goes past Windows and can't be heard this way: switch it to WASAPI, or use your interface's own loopback inputs if it has them
- **macOS 14.2 or later**: one for every output too. The first time, macOS asks if takt4 may record the computer's audio: allow it
- **Linux** (PipeWire or PulseAudio): **what the default output is playing**. On PulseAudio, press **stop** and **start** after switching or unplugging outputs
- DJ controller with the headphones on 3 + 4? Pick **In 1 + 2**, the master

## If the audio stops

- takt4 keeps trying the input until it's back, then carries on by itself. The reason is under the input meter
- Interface switched on after takt4? It gets found within half a minute, or press **rescan**
- Click the message at the bottom left for the whole of it and the last few before it
- In there too: **keep these in a file** (a log, `takt4-events.txt` next to `settings.json`), and **press start by itself when takt4 opens**, for a computer that restarts with nobody at it. It only ever starts on your saved input, or the source you follow

## If the beat is wrong (rare)

- BPM correct, but start of the count/downbeat isn't: press **downbeat** (or **D**) on the one
- Half or double speed: **÷2** or **×2**. The button stays lit and the tempo says **÷2 applied** while it's in effect
- If the number and the beat dots disagree, the line under the tempo says what the beats are going out at and which of **÷2** / **×2** matches them
- Keep it in a range: tick **keep BPM in** and set a rough range
- Waltzes or other bars of three: under **inputs**, set **beats per bar** to **3 or 4**. Only while stopped. A change between the two takes it about 8 to 20 seconds to follow
- **tap** (or **T**) to tap it in
- **latency** moves everything earlier or later to compensate for input, output, and overall rig latency

## Taking the beat from Link, a MIDI clock or the CDJs

If the DJ already has the tempo, takt4 can just follow it instead of listening.

- Under **inputs**, in the **timing** row, set **from** to **Ableton Link**, **MIDI clock** (then its **port**) or **CDJs (Pro DJ Link)**, and click **start**. Only while stopped
- **Link**: joins as one more peer, never changes the session's tempo
- **MIDI clock**: the bar starts on the clock's Start. On a DJ mixer, press **downbeat** (**D**) on the one
- **obey start/stop**: on for a DAW, off for a mixer
- **CDJs** (experimental, not tried on real CDJs yet): plug into the DJ's Pro DJ Link network. Follows the tempo master, or the deck you pick under **follow**. If that's the mixer and no deck has played yet, press **downbeat** on the one. rekordbox can't run on the same computer
- **network card** (CDJs): leave it on **automatic** unless more than one card reaches the DJ's network
- The first time, Windows asks about network access: allow **Public** networks too
- If the source drops out, the beats carry on for 4 seconds, then stop
- **÷2**, **×2** and **downbeat** still work, **tap** and **lock** don't, and **latency** is kept per source
- Rules on onsets or intensity need the audio
- Your DAW gives up its play button to an incoming MIDI clock (Bitwig does)? Follow the clock here and tick **Link** under **outputs**: the DAW stays in time and keeps its transport

## Triggering stuff from the tracked audio (Rules)

If you just need a solid BPM feed for an Ableton Link session, DJ equipment, or similar, you're done. However takt4 has a powerful built in triggering system if you want to drive gear from your music feed (lighting, lasers, video, samplers, etc).
Enter the rule editor (the **triggers** window). **+** adds a rule. Each rule has four sections:

- **A when**: every N beats or bars, the downbeat, the first beat 1 after a lock or a press of **downbeat**, an onset, a tempo change, an intensity change, etc
  - Bars fire **on beat** 1 to 16 of the bar
  - Tick **then wait** to send it so many ms, beats or bars after the trigger
- **B only if**: confidence, probability, intensity, BPM range, other filters 
- **C send**: an OSC address, a MIDI note, note off, CC, program change or pitch bend, or DMX values. **send to** picks the outputs; DMX picks fixtures under **lights** instead
- **D then send**: follow-ups (a clip release, a note off, etc) after so many ms, beats or bars
- **E remote control**: MIDI pads or switches learned for this rule, and the rule's OSC addresses

Each `{slot}` in an OSC address gets a value: shuffle (no repeats until all have played), random, cycle, weighted, fixed, a live value (BPM, bar, confidence...) or a ramp. The **preset** box fills in Resolume, TouchDesigner and QLC+ addresses

- Click a rule's dot to mute it
- **test** fires it once
- The **event log** along the bottom shows everything that goes out over the wire
- **panic** (or **Esc**, in the main window, the rule editor or **patch lights**) stops every rule until **release** is pressed

## Delays

- One **latency** slider for the rig, plus a delay per output. They add together
- Positive is later, negative is earlier. Once locked, a −300 ms output really gets its cue 300 ms early
- Your settings here will almost always be negative: audio input, detection, and your destination apps all add latency that needs to be removed
- Click any underlined number to type a value instead of using the slider
- Right-clicking any slider puts it back to default

## MIDI control

- Under **inputs**, on the MIDI row: pick your controller and an action, click **learn**, hit the button
- Actions: tap, downbeat, halve, double, lock, panic, release, fire the manual rules. A pad on lock pins it only while held
- Each rule learns its own in **E remote control**: on or muted while held, ÷2, ×2, back to its rate, and:
  - **turn on or off**: one press on, the next press off
  - **switch to this one**: turns it on, and turns off every other rule that has a pad for this. Good for picking one pattern out of several
  - These are for buttons that spring back. One that stays on by itself goes on **enabled while held**

## Lights / DMX

1. **add output**, set its **protocol** to Art-Net and type the node's IP
2. Click **patch lights** in the triggers row, then **+** to add a fixture: name, group (optional), universe, **start address** (the one on the fixture), and the nearest **mode** (dimmer, RGB, RGBW, dimmer + RGB, LED par, 8- or 16-bit moving head, Liberation zone). Or click **import** and pick a GDTF (`.gdtf`) or Open Fixture Library (`.json`) file: choose its mode, how many and where, and they arrive with every channel named and set up
3. **identify** flashes the fixture; a channel's **test** holds it at the **test sends** level for 3 s
4. In a rule, set **send as** to DMX / Art-Net and pick an effect: level / fade, color, flash, pulse, strobe, hue sweep, position, path, home, blackout, Liberation clip

- Every effect ends with its duration, so nothing is left strobing etc
- Colors come from a palette (the picker lights the real lamps as you drag)
- A moving head's **how far it moves** keeps every effect inside the range you set. Only a channel's **test** goes past it
- A fixture with several heads moves them all. In a rule, tick which **heads** move, and slide **spread** to stagger them; a second rule can move the others
- **panic** freezes the lights where they are, and so does a crash; **stop** and quitting black them out
- A fixture with a shutter and no dimmer is imported with the shutter closed. **stop**, a blackout, **panic** and a crash all close it
- Muting, switching off or deleting a rule puts the channels it drove back to their parked levels: levels, colors and positions fade back over half a second, the rest switch at once. Channels another rule has driven since stay where it put them
- Every universe goes to every node 44 times a second, whether anything changed or not

## Lasers ([Liberation](https://liberationlaser.com/))

1. Open the rules (**add a rule** or **edit rules** in the triggers row), then **select a preset** > **Liberation: lasers…**
2. Fill in the prompt: how many **lasers** (1 to 4), **Liberation's IP** (127.0.0.1 on this computer) and **port** (6454 unless you changed it in Liberation), where the **first zone** is in Liberation's universe numbering, and each laser's **clips from** and **to** as Liberation names them (`21-1`). Every clip between the two, in Liberation's deck order
3. **add** patches a Liberation zone per laser, adds an Art-Net output to Liberation, switches Link on and adds a trigger per laser: every beat, 2 beats, bar and 2 bars to start. Tick **also move each laser** for a circle, figure 8, sweep or random spots, as far as you set from the center
4. In Liberation, do what the prompt lists: DMX Input on with Art-Net, one Extended 32ch profile per laser at the addresses it shows, tempo source set to Ableton Link

- A clip arms its zone and sets its intensity. **stop**, quitting, **panic**, a crash and **no signal** (the input silent for 4 s) disarm every laser. So does muting or switching off its rule. Muting a laser's movement brings it back to the center. Unticking or deleting an Art-Net output sends it zeros for 3 s, so its lights go dark and its lasers disarm
- Nothing fires until takt4 has a lock

## Light Rider (iPad)

**select a preset** > **Light Rider: beat pulses** pulses its first sub dimmer (every fixture of the first type) on the beat, while Light Rider keeps doing the colors, gobos and movement. myDMX GO is the same app. Not tried on a real iPad yet

1. Get MIDI from the computer to the iPad. On a Mac: open **Audio MIDI Setup**, plug the iPad in and click **Enable** next to it, or connect it under **MIDI Studio** > **Network** over Wi-Fi
2. **add output**, set its **protocol** to MIDI and pick the iPad. In each rule, pick that output under **send to**
3. It comes with three patterns: every beat (on), twice a beat, and beat 1 of the bar. Learn a pad for each on **switch to this one** to pick between them. Light Rider doesn't use the right-hand column of an APC Mini, so those are free

- After a stop the dimmer stays down: push it up again in Light Rider

## OSC

takt4 sends the below global data to all OSC outputs you tick under **/takt4 global messages to**, at the right of the **outputs** heading. None get it until you do. These are separate from triggers/rules.

```
/takt4/bpm         float   the tempo
/takt4/bar         int     which bar, on each downbeat: 1 on the first after start or a silence
/takt4/phrase      int     which bar of its phrase, on each downbeat: 1 on bars 1, 9, 17 in phrases of 8
/takt4/beat        int     1, on every beat
/takt4/beat/bar    int     which beat of the bar, 1..N
/takt4/downbeat    int     1, on downbeats
/takt4/confidence  float   0 to 1
/takt4/contrast    float   0 to 1: how far the last 8 beats stand out from the music between them
/takt4/locked      int     0 or 1
/takt4/meter       int     beats per bar
/takt4/phrase_len  int     the bars in a phrase, set by "in phrases of" in the outputs heading
/takt4/intensity   int     0 calm, 1 normal, 2 intense
/takt4/resync      int     1, when the tracker has just found itself again
```

`/takt4/bar` and `/takt4/phrase` go just before their downbeat's `/takt4/beat`. The rules count bars the same way, so "every 4 bars" fires on bars 1, 5, 9… Press **downbeat** on a beat that has gone out already and that bar's `/bar`, `/phrase` and `/downbeat` follow at once, with no second `/beat`

They go out only while takt4 is running and locked: nothing while it hunts or is stopped. When the lock is lost, and at **stop**, `/takt4/locked 0` goes out once.

Each beat also sends `/takt4/beat/timing`: a float, the ms since the beat was meant to land (its moment plus the latency, so an output's own delay shows in it); a float, the ms until the next beat; and an int, the run's beats so far. A show controller can schedule from these, so a late or lost datagram costs it nothing.

You can *control* takt4 over OSC as well, tick **listen** on the OSC row under **inputs**:

```
address                       send           does
/takt4/ctl/tap                nothing or 1   tap the tempo
/takt4/ctl/downbeat           nothing or 1   the one is now
/takt4/ctl/tempo/halve        nothing or 1   ÷2 (two steps at most)
/takt4/ctl/tempo/double       nothing or 1   ×2 (two steps at most)
/takt4/ctl/lock               1 or 0         pin the lock (1), or let it go (0)
/takt4/ctl/panic              anything       panic
/takt4/ctl/panic/release      nothing or 1   release
/takt4/ctl/manual             nothing or 1   fire the manual rules
/takt4/ctl/bar                a number       this bar is bar n, so the next downbeat is n + 1
/takt4/ctl/rule/<id>/enable   1 or 0         switch a rule on (1) or off (0)
/takt4/ctl/rule/<id>/mute     1 or 0         mute (1) or unmute (0) a rule
/takt4/ctl/rule/<id>/double   nothing or 1   fire half as often
/takt4/ctl/rule/<id>/halve    nothing or 1   fire twice as often (every time at most)
/takt4/ctl/rule/<id>/rate     a number       multiply its count, 0.0625 to 64 (2 = half as often), for a fader
/takt4/ctl/rule/<id>/reset    nothing or 1   back to the count it was written with
```

- Send the value as the first argument: int, float or boolean (`T` = 1, `F` = 0). A string counts as nothing
- **nothing or 1** is a button: 0 does nothing, so a pad that sends 1 then 0 presses once (**panic** fires on anything)
- **1 or 0** is a switch, never a toggle
- `<id>` is the rule's id, shown beside its name in the rule editor, or `all`
- **tap** and **lock** are refused while following Link, a MIDI clock or the CDJs
- Anything sent to `/takt4/ctl/` that can't be carried out gets `/takt4/status/refused` back, with the address and why: a missing value, a rule that isn't there, a tap while stopped. It goes to the address and port the message came from. The 0 a button sends when you let go is fine, and a press past the last step just does nothing
- From this computer, send to `127.0.0.1`, not `localhost` (IPv4 only)
- With **allow other machines** ticked, allow **Public** networks when Windows asks

### Status, for a show controller

Every output ticked for the global messages also gets takt4's status:

- Once a second: `/takt4/status/alive` (counts up), bundled with the whole status below
- Anything that changes goes out again within 0.1 s (the levels, load and timers just once a second)
- No `/takt4/status/alive` for 3 seconds means takt4 is gone
- `/takt4/status/log`: whatever the status line says, as a level (`info` or `warning`) and the text

```
/takt4/status/...
running, locked, hunting     0 or 1
state                        one word, all of them below
bpm, confidence, contrast
level                        input level, dBFS
music_level                  music level over the last ~20 s, dBFS (-120 until 10 s heard). Locks slower below about -17
load                         slowest audio callback of the last second, as a share of its buffer (1 = no time to spare)
dropouts
source                       audio, link, midi-clock or prolink
source_ok                    1 while the source is giving beats
source_detail                what the window says about the source, e.g. -7.7 dB · hunting. Sent just before source_ok changes
panic                        0 or 1
loaded_preset                the last preset loaded or saved
preset_modified              1 once a show setting has changed since
audio/host, audio/device, audio/channel, audio/mono, audio/rate
latency_ms, version, uptime_s
osc_api                      the number of this OSC interface, 1. Goes up if something here changes, not if something is added
ui_age_ms                    how long since the window last updated the status
```

What `state` can say:

```
stopped         takt4 is stopped (if running is 1: the MIDI clock it follows is)
hunting         finding the tempo
locked          on the beat
holding         not sure right now, keeping the last tempo
no beat         nothing with a beat in it yet
no signal       the input is silent
no audio        the input is gone
following       on the beat of Link, the MIDI clock or the CDJs
coasting        they dropped out, the beats carry on for 4 seconds
waiting         nothing from them yet
joining         joining the Link session, or the CDJs
no peers        Link: nobody there
not reached     Link: somebody there, but takt4 can't get through
cannot listen   Link: takt4 can't hear the network
no clock        MIDI clock: none coming in
measuring       MIDI clock: ticking, working out the tempo
unplugged       MIDI clock: its device is gone
no CDJs         CDJs: none there
no network      CDJs: takt4 can't listen for them
no number       CDJs: every player number is taken
no deck         CDJs: none to follow (none is playing, or none is on air)
not playing     CDJs: no beats from the deck you picked
no beats        CDJs: a deck is playing, but no beats from it yet
pick a deck     CDJs: more than one is playing and none is the master
no beat grid    CDJs: the master's track hasn't got one
```

Every rule's state goes out too, once a second and when it changes. Same address as the order, with `status` instead of `ctl`, so a button can light up from it (not for `all`):

```
/takt4/status/rule/<id>/name      its name
/takt4/status/rule/<id>/enable    1 or 0
/takt4/status/rule/<id>/mute      1 or 0
/takt4/status/rule/<id>/rate      2 = half as often, 1 = as written
```

### Asking takt4 things

With **listen** on, send these. The answer goes back to the address and port they came from:

```
ask                        get back
/takt4/ctl/status          the whole status, one bundle
/takt4/ctl/audio/devices   /takt4/status/audio/device (host, device, inputs) for each input, then /takt4/status/audio/devices (count)
/takt4/ctl/outputs         /takt4/status/output (id, name, kind, host, port, on, delay ms, global, problem) for each, then /takt4/status/outputs (count)
/takt4/ctl/rules           /takt4/status/rule (id, name, on, muted, rate) for each, then /takt4/status/rules (count)
/takt4/ctl/presets         /takt4/status/preset (name) for each, then /takt4/status/presets (count)
```

After loading a preset, wait for its `/takt4/reply` (below) before you ask, or you get the old show.

### Remote setup

- Tick **allow remote setup** under the OSC row (off by default). From another computer, tick **allow other machines** too
- **only from** limits it to a list of IPv4 addresses. Empty means anyone
- Changes are saved like ones made in the window, and the status line says who sent them

```
address                         send                                 does
/takt4/ctl/audio/start          nothing                              start
/takt4/ctl/audio/stop           nothing                              stop
/takt4/ctl/audio/restart        nothing                              reopen the audio input
/takt4/ctl/audio/rescan         nothing                              look for audio and MIDI devices again *
/takt4/ctl/audio/device         host, device                         pick the input, named as audio/devices lists it *
/takt4/ctl/audio/channel        input (from 1), mono (1 or 0)        pick the channel. Stereo pairs start on an odd input *
/takt4/ctl/source               audio, link, midi-clock or prolink   where the beats come from *
/takt4/ctl/output/add           name, kind, host, port               kind: osc, artnet, midi or midiclock (MIDI: device name as host, port 0)
/takt4/ctl/output/<id>/enable   1 or 0                               switch an output on or off
/takt4/ctl/output/<id>/delay    ms                                   set its delay
/takt4/ctl/output/<id>/global   1 or 0                               send it the global messages (OSC only)
/takt4/ctl/preset               name                                 load a preset, running or not (any case)

* only while stopped
```

- Add a request number (one more int) to any of these, questions included, and you get `/takt4/reply` back: the number, `ok` or `refused`, and a note. For **output/add** the note is the new output's id. On **audio/channel**, send mono before the number
- Without a request number you only hear back on a refusal: `/takt4/status/refused`, with the address and why
- Refused while a dialog is open in takt4, during a start or stop, or when it just can't be done
- **audio/start** is refused while your saved input is missing: send **audio/rescan** once it's on, or pick another with **audio/device**
- Restarting takt4 from a script: close the running one first, since a second launch only brings it to the front. Set `TAKT4_NO_CRASH_DIALOG=1` so a crash exits instead of waiting on a dialog

## Without a window (Linux)

`takt4-cli`, in the Linux download, follows a MIDI clock, a Link session or the CDJs and sends the beat on, with no screen needed. A MIDI clock into Ableton Link:

```sh
./takt4-cli midi-in                                    # lists the MIDI inputs
./takt4-cli follow --midi-clock "Octatrack" --link-out
```

- Part of the input's name is enough
- Link stays off until the clock runs, so takt4 never sets the session to a tempo of its own
- `--osc HOST:PORT` and `--midi-clock-out PORT` send it there too. `./takt4-cli --help` has the rest

To start it with your session, as `~/.config/systemd/user/takt4.service`:

```ini
[Unit]
Description=MIDI clock to Ableton Link

[Service]
Type=notify
ExecStart=%h/takt4/takt4-cli follow --midi-clock "Octatrack" --link-out
StandardOutput=null
Restart=on-failure
RestartSec=5

[Install]
WantedBy=default.target
```

Then `systemctl --user enable --now takt4`. It counts as started once the MIDI input is open, playing or not, so anything with `After=takt4.service` waits for that. If the device isn't there yet, it tries again every 5 seconds

## Saving

- Everything saves by itself to `settings.json`, next to `takt4.exe` (or `takt4.app`)
- If another computer or program changed that file in the meantime, its version is kept next to it as `settings.json.other-` and the date
- **export** / **import** carry everything, input and controls included. Import replaces it all
- **presets** saves just the show (rules, outputs, lights, tempo) under a name, and loads it running or stopped
- Loading or importing over a show you haven't saved anywhere takes a second press. From a show controller it goes straight through
- A rule's mute and ÷2 / ×2 aren't saved

## How well it tracks

Multiple training sets, bolstered on off-kilter electronic music that trackers usually die on. Beat and downbeat F-measure (`mir_eval`, 70 ms) with the weights that ship:

| tested on | beat | downbeat |
|---|---|---|
| 23 handpicked difficult electronic tracks vs Beat This! | 0.86 (0.93 where two references agree) | 0.68 |
| GiantSteps, 664 Beatport previews | tempo within 4% on 88%, 96% counting half and double | |
| Ballroom, 698 clips, counted in 3 and 4 | 0.96 | 0.94 |

## Building it from source

You don't need to, but if you want to:

- CMake 3.28+, `git clone --recurse-submodules`, and Visual Studio 2022 (C++20) on Windows, Xcode's command line tools and Ninja on macOS, GCC 12+ and Ninja on Linux (with `libasound2-dev libjack-jackd2-dev libfontconfig-dev libfreetype-dev`)
- For the UI: rustup (version pinned in `rust-toolchain.toml`), `curl` on `PATH`, Python 3. The `*-core` presets build the engine, `takt4-cli` and the tests without them
- Network access on the first build, for the pinned, hash-checked dependencies

```sh
cmake --preset windows-msvc        # or macos, or linux
cmake --build --preset windows-msvc
ctest --preset windows-msvc
```

- The default tests stay off your audio, MIDI and network. `windows-msvc-all` runs everything: close anything using your interface first
- `windows-asan` runs the suite under AddressSanitizer; `linux-tsan` (Linux only) under ThreadSanitizer

## License

- GPLv3: [LICENSE](LICENSE). Third-party licences: [THIRD-PARTY-NOTICES.txt](THIRD-PARTY-NOTICES.txt), also inside the app under **about**
- BeatNet+'s weights, which the shipped model is fine-tuned from, come with no licence stated upstream
- The tests use seventeen ten-second excerpts of commercial recordings, never built into takt4: [tests/data/features/](tests/data/features/README.md) lists them and how to have one removed

*Art-Net™ Designed by and Copyright Artistic Licence. ASIO is a trademark and software of Steinberg Media Technologies GmbH.*
