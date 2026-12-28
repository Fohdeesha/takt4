#include "core/audio/channel_picker.hpp"
#include "core/audio/devices.hpp"
#include "core/audio/hop_meter.hpp"
#include "core/audio/input_stream.hpp"
#include "core/audio/playback_stream.hpp"
#include "core/audio/portaudio_session.hpp"
#include "core/audio/rates.hpp"
#include "core/audio/stereo_check.hpp"
#include "core/sandbox.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <portaudio.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

using Catch::Matchers::ContainsSubstring;
using takt4::audio::ChannelSelection;
using takt4::audio::HopLevel;
using takt4::audio::HopMeter;
using takt4::audio::InputDevice;
using takt4::audio::InputStream;
using takt4::audio::InputStreamOptions;
using takt4::audio::kHopSize;
using takt4::audio::kInternalSampleRate;
using takt4::audio::PickMode;

namespace {

// The most interesting input this machine has: a host API with native channel selection
// first (ASIO, CoreAudio), then the most inputs, then the platform's default input. On
// the macOS CI runner that is the "Apple Virtual Sound Device"; here it is the MOTU over
// ASIO. Loopback captures do not count as inputs.
std::optional<InputDevice> bestInputDevice(const takt4::audio::PortAudioSession& session) {
    std::optional<InputDevice> best;
    const auto rank = [](const InputDevice& d) {
        return std::make_tuple(takt4::audio::hasNativeChannelSelection(d.hostApi), d.maxInputChannels,
                               d.isDefaultInput, -d.index);
    };
    for (const InputDevice& device : takt4::audio::listInputDevices(session)) {
        if (!device.isLoopback && (!best || rank(device) > rank(*best))) {
            best = device;
        }
    }
    return best;
}

/// Whether a test may play a sound: `TAKT4_TEST_HEAR_OUTPUT` is set.
bool askedToPlayOutLoud() {
#if defined(_WIN32)
    std::size_t length = 0;
    return getenv_s(&length, nullptr, 0, "TAKT4_TEST_HEAR_OUTPUT") == 0 && length > 1;
#else
    return std::getenv("TAKT4_TEST_HEAR_OUTPUT") != nullptr;
#endif
}

} // namespace

TEST_CASE("a device is opened only where the list it was picked from still has it", "[audio]") {
    // PortAudio's table of devices is replaced by every rescan — and one that ran past its limit
    // puts its table in place whenever the driver at last answers — so an index from the list
    // before then named whatever sat there now: another driver's device opened, and called
    // healthy. Refused before any device is asked anything, the sandbox included.
    const takt4::audio::PortAudioSession session;
    HopMeter meter;
    const auto refused = [&](const InputDevice& device) {
        INFO(device.hostApiName << " / " << device.name << " at " << device.index);
        const std::uint64_t asked = takt4::sandbox::refusals(takt4::sandbox::Refused::Audio);
        try {
            InputStream stream(session, device, ChannelSelection::single(0), meter, {});
            FAIL("opened");
        } catch (const takt4::audio::PortAudioError& e) {
            CHECK_THAT(std::string(e.what()), ContainsSubstring("Press RESCAN"));
        }
        CHECK(takt4::sandbox::refusals(takt4::sandbox::Refused::Audio) == asked);
    };
    InputDevice gone;
    gone.index = 4096;
    gone.name = "an interface the list had";
    gone.hostApiName = "ASIO";
    gone.maxInputChannels = 2;
    gone.defaultSampleRate = 48000.0;
    refused(gone);

    const std::vector<InputDevice> devices = takt4::audio::listInputDevices(session);
    if (devices.empty()) {
        SKIP("no input device on this machine");
    }
    InputDevice renamed = devices.front();
    renamed.name = "another interface";
    refused(renamed);
    InputDevice elsewhere = devices.front();
    elsewhere.hostApiName = "not " + elsewhere.hostApiName;
    refused(elsewhere);
    // Where the list has it, it goes on to be opened — which the tests' sandbox refuses.
    if (takt4::sandbox::active()) {
        try {
            InputStream stream(session, devices.front(), ChannelSelection::single(0), meter, {});
            FAIL("opened in the sandbox");
        } catch (const takt4::audio::PortAudioError& e) {
            CHECK_THAT(std::string(e.what()), ContainsSubstring("sandbox"));
        }
    }
}

TEST_CASE("the callback runs on a thread of its own while the window reads the stream", "[audio]") {
    // No CI runner has an input device, so no sanitizer job ever ran an audio callback on a
    // thread of its own while the window read what the callback keeps — the counters, a pair's
    // sums, the load — which is all the audio thread and the window share. Here the test is the
    // driver: the callback's own body on one thread, read from another as a redraw reads it, and
    // shut off from the processor by `detach` while it is still being called.
    InputDevice device;
    device.index = 0;
    device.hostApi = takt4::audio::HostApiKind::Wasapi;
    device.hostApiName = "Windows WASAPI";
    device.name = "takt4 test driver";
    device.maxInputChannels = 2;
    device.defaultSampleRate = 48000.0;
    HopMeter meter;
    InputStream stream =
        InputStream::withoutDriver(device, ChannelSelection::pair(0, 1), meter, 48000.0);
    CHECK_FALSE(stream.running());
    stream.stop(); // no driver to ask

    constexpr unsigned long kFrames = 256;
    std::vector<float> buffer(2 * kFrames);
    for (std::size_t i = 0; i < kFrames; ++i) {
        const double phase = 2.0 * 3.141592653589793 * 440.0 * static_cast<double>(i) / 48000.0;
        buffer[2 * i] = 0.5f * static_cast<float>(std::sin(phase));
        buffer[2 * i + 1] = buffer[2 * i];
    }
    // The driver: one buffer after another until told to stop, one in fifty flagged as having
    // dropped input.
    std::atomic<bool> stop{false};
    std::atomic<std::uint64_t> delivered{0};
    std::thread driver([&] {
        for (std::uint64_t i = 0; !stop.load(); ++i) {
            stream.deliver(buffer.data(), kFrames, i % 50 == 49);
            delivered.store(i + 1);
            std::this_thread::yield();
        }
    });
    // The window: what a redraw reads, as often as it can, while the driver runs.
    std::uint64_t hops = 0;
    bool forward = true;
    takt4::audio::InputStreamCounters last;
    HopLevel level;
    while (delivered.load() < 4000) {
        const takt4::audio::InputStreamCounters now = stream.counters();
        forward = forward && now.callbacks >= last.callbacks && now.framesIn >= last.framesIn &&
                  now.hopsOut >= last.hopsOut && now.normalFrames >= last.normalFrames;
        last = now;
        (void)stream.stereo();
        (void)stream.takeLoad();
        while (meter.pop(level)) {
            ++hops;
        }
    }
    // Shut off while it is still being called: nothing more reaches the counters or the meter.
    stream.detach();
    const takt4::audio::InputStreamCounters detached = stream.counters();
    const std::uint64_t at = delivered.load();
    while (delivered.load() < at + 200) {
        std::this_thread::yield();
    }
    stop = true;
    driver.join();
    while (meter.pop(level)) {
        ++hops;
    }
    const takt4::audio::InputStreamCounters after = stream.counters();
    CHECK(forward);
    CHECK(after.callbacks == detached.callbacks);
    CHECK(after.framesIn == detached.framesIn);
    CHECK(after.hopsOut == detached.hopsOut);
    CHECK(after.callbacks >= 4000);
    CHECK(after.framesIn == after.callbacks * kFrames);
    CHECK(after.inputOverflows == after.callbacks / 50);
    CHECK(after.hopsOut > 0);
    CHECK(hops + meter.dropped() == after.hopsOut);
    const takt4::audio::StereoSums sums = stream.stereo();
    CHECK(sums.frames == after.framesIn);
    CHECK(sums.left > 0.0);
    CHECK(sums.left == sums.right);
}

TEST_CASE("what this computer plays is heard through its output's own entry", "[audio][hardware]") {
    // The whole path: a tone played to the default output, and every output that can be heard
    // opened as an input. **Only where asked for** (CI's machines): a tone out of a rig's speakers
    // is no test's to play.
    if (!askedToPlayOutLoud()) {
        SKIP("plays a tone out loud: set TAKT4_TEST_HEAR_OUTPUT=1 to run it");
    }
    const takt4::audio::PortAudioSession session;
    auto output = takt4::audio::defaultOutputDevice(session);
    REQUIRE(output.has_value());
    // In stereo: the player opens every channel there is, and ALSA's default takes 32, which the
    // sound server mixes down to the output's two, and quieter.
    output->maxOutputChannels = std::min(output->maxOutputChannels, 2);
    // And not by the smallest buffers there are, 1.5 ms on a Mac: CI's cannot keep up with that,
    // and what they never played cannot be heard.
    output->defaultLowOutputLatency = 0.05;
    std::vector<float> tone(48000 * 6);
    for (std::size_t i = 0; i < tone.size(); ++i) {
        tone[i] = 0.25f * std::sin(static_cast<float>(i % 48000) * 440.0f * 6.2831853f / 48000.0f);
    }

    int entries = 0;
    bool heard = false;
    for (const InputDevice& device : takt4::audio::listInputDevices(session)) {
        if (!device.isLoopback || device.maxInputChannels < 2) {
            continue;
        }
        ++entries;
        HopMeter meter;
        InputStream stream(session, device, ChannelSelection::pair(0, 1), meter);
        CHECK(stream.picker().mode() == PickMode::Software);
        CHECK(stream.picker().streamChannelCount() == device.maxInputChannels);
        const auto listenFor = [&](double seconds) {
            float loudest = 0.0f;
            const auto until =
                std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
            while (std::chrono::steady_clock::now() < until) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
                HopLevel level;
                while (meter.pop(level)) {
                    loudest = std::max(loudest, level.rms);
                }
            }
            return loudest;
        };
        stream.start();
        const float before = listenFor(1.5);
        const auto idle = stream.counters();
        takt4::audio::PlaybackStream player(session, *output, tone, 48000.0);
        player.start();
        (void)listenFor(1.0);
        const auto from = stream.counters();
        const float during = listenFor(2.0);
        const auto to = stream.counters();
        player.stop();
        WARN(device.name << " (" << device.maxInputChannels << " ch, " << stream.sampleRate()
                         << " Hz): before " << before << " with " << idle.callbacks
                         << " callbacks, during " << during << ", " << to.framesIn - from.framesIn
                         << " frames in 2 s, overflows " << to.inputOverflows << ", latency "
                         << stream.inputLatencySeconds() * 1000.0 << " ms");
        if (during > 0.05f) {
            heard = true;
            CHECK(before < 0.001f);                                      // silence is silence
            CHECK(during == Catch::Approx(0.25 / 1.41421).margin(0.02)); // and the tone, as played
            CHECK(static_cast<double>(to.framesIn - from.framesIn) ==
                  Catch::Approx(2.0 * stream.sampleRate()).epsilon(0.1));
            CHECK_FALSE(to.ended);
        }
        stream.stop();
        CHECK_FALSE(stream.running());
        const std::uint64_t stopped = stream.counters().framesIn;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        CHECK(stream.counters().framesIn == stopped);
    }
    CHECK(entries > 0);
    CHECK(heard);
}

namespace {

/// A tone to the default output whose player is late with a buffer, by 60 ms, at 2, 3 and 4
/// seconds: what a program that plays does on a busy machine.
struct Stumbling {
    double rate = 0.0;
    std::uint64_t at = 0;
    int stumbles = 0;

    static int callback(const void*, void* output, unsigned long frames,
                        const PaStreamCallbackTimeInfo*, PaStreamCallbackFlags,
                        void* self) noexcept {
        auto& tone = *static_cast<Stumbling*>(self);
        if (tone.stumbles < 3 && static_cast<double>(tone.at) >= (2 + tone.stumbles) * tone.rate) {
            ++tone.stumbles;
            std::this_thread::sleep_for(std::chrono::milliseconds(60));
        }
        auto* out = static_cast<float*>(output);
        for (unsigned long i = 0; i < frames; ++i, ++tone.at) {
            const double phase = 440.0 * 2.0 * 3.141592653589793 * static_cast<double>(tone.at);
            out[2 * i] = 0.25f * static_cast<float>(std::sin(phase / tone.rate));
            out[2 * i + 1] = out[2 * i];
        }
        return paContinue;
    }
};

} // namespace

TEST_CASE("what this computer plays is still heard after its player has stumbled",
          "[audio][hardware]") {
    // On macOS 26 one late buffer leaves every capture already open with silence, or with a piece
    // missing from every buffer, while the output plays on: `TapHealth`.
    if (!askedToPlayOutLoud()) {
        SKIP("plays a tone out loud: set TAKT4_TEST_HEAR_OUTPUT=1 to run it");
    }
    const takt4::audio::PortAudioSession session;
    const auto output = takt4::audio::defaultOutputDevice(session);
    REQUIRE(output.has_value());
    int entries = 0;
    bool whole = false;
    for (const InputDevice& device : takt4::audio::listInputDevices(session)) {
        if (!device.isLoopback || device.maxInputChannels < 2) {
            continue;
        }
        ++entries;
        HopMeter meter;
        InputStream stream(session, device, ChannelSelection::pair(0, 1), meter);
        stream.start();

        Stumbling tone;
        tone.rate = output->defaultSampleRate;
        PaStreamParameters params{};
        params.device = output->index;
        params.channelCount = 2;
        params.sampleFormat = paFloat32;
        params.suggestedLatency = 0.0116;
        PaStream* player = nullptr;
        REQUIRE(Pa_OpenStream(&player, nullptr, &params, tone.rate, 512, paNoFlag,
                              &Stumbling::callback, &tone) == paNoError);
        REQUIRE(Pa_StartStream(player) == paNoError);
        // Of each half second, how much was heard as it was played; and after the last stumble, the
        // longest run of hops that were.
        std::string story;
        int hops = 0;
        int good = 0;
        int run = 0;
        int longest = 0;
        const auto from = std::chrono::steady_clock::now();
        for (int half = 1; half <= 24; ++half) {
            while (std::chrono::steady_clock::now() - from <
                   half * std::chrono::milliseconds(500)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                HopLevel level;
                while (meter.pop(level)) {
                    const bool asPlayed = std::abs(level.rms - 0.25f / 1.41421f) < 0.005f;
                    ++hops;
                    good += asPlayed ? 1 : 0;
                    run = asPlayed ? run + 1 : 0;
                    longest = half > 9 ? std::max(longest, run) : 0;
                }
            }
            story += ' ' + std::to_string(hops > 0 ? 100 * good / hops : -1);
            hops = good = 0;
        }
        Pa_AbortStream(player);
        Pa_CloseStream(player);
        WARN(device.name << ": % heard as played, by half seconds:" << story << "; "
                         << tone.stumbles << " stumbles, " << longest
                         << " hops in a row after them");
        whole = whole || longest >= 50; // a second
        CHECK(stream.running());
    }
    CHECK(entries > 0);
    CHECK(whole);
}

TEST_CASE("the input device streams hops end to end", "[audio][hardware]") {
    // The live audio path on whatever this machine has: open a real device, pick its
    // last input, and check that a second of audio reaches the meter as hops, in order,
    // with nothing dropped. Native selection is used where the host API has it, so on
    // macOS this is the CoreAudio channel map at work; the second run forces the
    // software slice on the same device. The allocation guard is on, so any heap use in
    // the callback aborts the run. Machines without an input device (the Windows and
    // Linux CI runners) skip.
    const takt4::audio::PortAudioSession session;
    const std::optional<InputDevice> device = bestInputDevice(session);
    if (!device) {
        SKIP("no input device on this machine");
    }
    const bool forceSoftware = GENERATE(false, true);
    const int channel = device->maxInputChannels - 1;
    INFO(device->hostApiName << " / " << device->name << ", input " << channel + 1 << " of "
                             << device->maxInputChannels << (forceSoftware ? ", software slice" : ""));

    HopMeter meter;
    InputStreamOptions options;
    options.forceSoftwareSlice = forceSoftware;
    InputStream stream(session, *device, ChannelSelection::single(channel), meter, options);
    const bool nativeExpected = !forceSoftware && takt4::audio::hasNativeChannelSelection(*device);
    CHECK(stream.picker().mode() == (nativeExpected ? PickMode::Native : PickMode::Software));
    INFO("opened at " << stream.reportedSampleRate() << " Hz, input latency "
                      << stream.inputLatencySeconds() * 1000.0 << " ms");

    // Run until a second of audio has arrived, reading the meter as its consumer would.
    // The deadline only bounds a device that never delivers.
    const auto targetFrames = static_cast<std::uint64_t>(stream.sampleRate());
    std::vector<HopLevel> levels;
    const auto drain = [&] {
        HopLevel level;
        while (meter.pop(level)) {
            levels.push_back(level);
        }
    };
    stream.start();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (stream.counters().framesIn < targetFrames && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        drain();
    }
    stream.stop();
    REQUIRE_FALSE(stream.running());
    drain();

    const auto counters = stream.counters();
    INFO(counters.callbacks << " callbacks, " << counters.framesIn << " frames, " << counters.hopsOut
                            << " hops, " << counters.inputOverflows << " overflows");
    CHECK(counters.callbacks > 0);
    CHECK(counters.framesIn >= targetFrames);
    if (counters.inputOverflows > 0) {
        WARN("the device reported " << counters.inputOverflows << " input overflows");
    }

    // The same arithmetic as the synthetic pipeline test: every device frame past the
    // resampler's delay becomes internal-rate samples, kHopSize to a hop.
    const std::uint64_t delay = stream.resamplerDelayFrames();
    REQUIRE(counters.framesIn > delay);
    const std::uint64_t expectedHops =
        static_cast<std::uint64_t>(static_cast<double>(counters.framesIn - delay) * kInternalSampleRate /
                                   stream.sampleRate()) /
        kHopSize;
    CHECK(counters.hopsOut + 1 >= expectedHops);
    CHECK(counters.hopsOut <= expectedHops + 1);

    // Every hop reached the reader, in order.
    CHECK(meter.dropped() == 0);
    REQUIRE(levels.size() == counters.hopsOut);
    std::size_t outOfOrder = 0;
    for (std::size_t i = 0; i < levels.size(); ++i) {
        if (levels[i].hopIndex != i) {
            ++outOfOrder;
        }
    }
    CHECK(outOfOrder == 0);
}

#if defined(_WIN32)
TEST_CASE("a WASAPI input asked for a rate Windows is not mixing it at is opened, converted",
          "[audio][hardware]") {
    // PortAudio reads each device's rate once, when it starts. An input whose rate is changed in
    // Windows' sound settings after that is asked for the rate it had, and shared mode takes only
    // the one Windows mixes at: refused, every time, so it never opened again until RESCAN. The
    // same stale rate here, on a WASAPI input of this machine's.
    const takt4::audio::PortAudioSession session;
    std::optional<InputDevice> found;
    for (const InputDevice& device : takt4::audio::listInputDevices(session)) {
        if (device.hostApi == takt4::audio::HostApiKind::Wasapi && !device.isLoopback &&
            device.maxInputChannels > 0 && device.defaultSampleRate > 0.0) {
            found = device;
            break;
        }
    }
    if (!found) {
        SKIP("no WASAPI input on this machine");
    }
    InputDevice stale = *found;
    stale.defaultSampleRate = found->defaultSampleRate == 48000.0 ? 44100.0 : 48000.0;
    INFO(stale.name << ", mixed at " << found->defaultSampleRate << " Hz, asked for "
                    << stale.defaultSampleRate);
    HopMeter meter;
    InputStream stream(session, stale, ChannelSelection::single(0), meter, {});
    CHECK(stream.sampleRate() == stale.defaultSampleRate);
    stream.start();
    const auto quarter = static_cast<std::uint64_t>(stale.defaultSampleRate / 4.0);
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (stream.counters().framesIn < quarter && std::chrono::steady_clock::now() < until) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    stream.stop();
    CHECK(stream.counters().framesIn >= quarter);
}
#endif

TEST_CASE("an ASIO interface is opened at the rate it is running at, and never moved",
          "[audio][hardware]") {
    // The reopen at the interface's own rate had no test on an interface. The device list is read
    // by a scan at startup; another program re-clocking the interface afterwards leaves the list's
    // rate stale, and opening at that rate used to re-clock the interface under Live and the
    // front-of-house mix. The patched ASIO host refuses instead, and the stream opens again at the
    // rate the interface is running at. A rate asked for outright is refused, naming the rate it
    // runs at, and never forced.
    const takt4::audio::PortAudioSession session;
    const std::optional<InputDevice> device = bestInputDevice(session);
    if (!device || device->hostApi != takt4::audio::HostApiKind::Asio) {
        SKIP("no ASIO interface on this machine");
    }
    INFO(device->name);
    HopMeter meter;
    double clocked = 0.0;
    {
        InputStream first(session, *device, ChannelSelection::single(0), meter);
        clocked = first.reportedSampleRate();
    }
    REQUIRE(clocked > 0.0);
    const double other = clocked == 48000.0 ? 44100.0 : 48000.0;
    INFO("running at " << clocked << " Hz; the list says " << other);

    InputDevice stale = *device;
    stale.defaultSampleRate = other;
    {
        InputStream second(session, stale, ChannelSelection::single(0), meter);
        CHECK(second.reportedSampleRate() == clocked);
        second.start();
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (second.counters().framesIn < 4800 && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        second.stop();
        CHECK(second.counters().framesIn >= 4800);
    }

    InputStreamOptions asked;
    asked.sampleRate = other;
    CHECK_THROWS_WITH(InputStream(session, *device, ChannelSelection::single(0), meter, asked),
                      ContainsSubstring("is running at"));

    // And the interface is where it was.
    InputStream after(session, *device, ChannelSelection::single(0), meter);
    CHECK(after.reportedSampleRate() == clocked);
}
