#pragma once

// Shared plumbing for the classes that open PortAudio input streams (InputStream,
// ChannelMeter). Internal to core/audio.

#include "core/audio/devices.hpp"

#include <portaudio.h>

#if defined(_WIN32)
#include <pa_asio.h>
#include <pa_win_wasapi.h>
#elif defined(__APPLE__)
#include "core/audio/output_tap.hpp"

#include <pa_mac_core.h>
#elif defined(__linux__)
#include <pa_linux_alsa.h>
#endif

#include <array>
#include <memory>
#include <optional>
#include <span>
#include <string>

namespace takt4::audio::detail {

/// Storage for the host-specific stream info that PaStreamParameters points into.
/// Must outlive the Pa_OpenStream call it is used for (CoreAudio reads the map array
/// from here while opening).
struct HostStreamInfo {
#if defined(_WIN32)
    PaAsioStreamInfo asio{};
    std::array<int, 2> selectors{};
    PaWasapiStreamInfo wasapi{};
#elif defined(__APPLE__)
    PaMacCoreStreamInfo mac{};
    std::array<SInt32, 2> map{};
#elif defined(__linux__)
    PaAlsaStreamInfo alsa{};
#endif
    void* pointer = nullptr; // what PaStreamParameters::hostApiSpecificStreamInfo gets
};

/// Fills `params` to open `channelCount` float32 input channels of `device`.
/// With a non-empty `nativeSelectors` (size == channelCount) the host API is asked for
/// exactly those device channels; that is only valid where
/// hasNativeChannelSelection(device.hostApi) holds, and throws std::logic_error
/// otherwise. `suggestedLatency` < 0 means the device's default low input latency.
/// `convertRate` asks a WASAPI device to take a rate it is not mixing at and convert
/// (`paWinWasapiAutoConvert`); nothing on any other host API.
void setupInputParameters(PaStreamParameters& params, HostStreamInfo& info,
                          const InputDevice& device, int channelCount,
                          std::span<const int> nativeSelectors, double suggestedLatency,
                          bool convertRate = false);

/// The open stream of an `InputStream` or a `ChannelMeter`: PortAudio's, and each call here is the
/// PortAudio call of that name — but for an output of a Mac heard as an input, which PortAudio
/// cannot open (`OutputTap`).
class DeviceStream {
public:
    DeviceStream() = default;
    ~DeviceStream() { close(); }
    DeviceStream(const DeviceStream&) = delete;
    DeviceStream& operator=(const DeviceStream&) = delete;

    /// Opens `device` with what `setupInputParameters` made of it. `paInvalidSampleRate` from an
    /// output of a Mac that runs at another rate than `rate` by now, which `openedRate` then says.
    /// An error of macOS's own is thrown, a PortAudioError with its words.
    PaError open(const InputDevice& device, const PaStreamParameters& params, double rate,
                 PaStreamCallback* callback, void* user);
    double openedRate() const noexcept { return openedRate_; }
    bool isOpen() const noexcept;
    PaError start();
    PaError abort();
    PaError stop();
    /// `Pa_IsStreamActive`: 1 running, 0 not, negative an error. 0 when nothing is open.
    PaError active() const noexcept;
    /// Aborts what is running, and closes. Errors here have nowhere useful to go.
    void close() noexcept;
    /// What the open stream says of itself; nothing where it says nothing.
    struct Info {
        double inputLatency = 0.0;
        double sampleRate = 0.0;
    };
    std::optional<Info> info() const noexcept;

private:
    PaStream* stream_ = nullptr;
    double openedRate_ = 0.0;
#if defined(__APPLE__)
    std::unique_ptr<OutputTap> tap_;
#endif
};

/// The rate to open with: `requested` if > 0, else the device's default.
double resolveSampleRate(const InputDevice& device, double requested) noexcept;

/// Throws PortAudioError for `err`, with the host's own message appended when
/// PortAudio has one.
[[noreturn]] void throwPortAudioError(const char* what, PaError err);

/// Throws, naming `device`, when the test binaries' sandbox is on: an audio device on this
/// machine is the rig's (see `core/sandbox.hpp`). Called before every stream is opened.
void refuseInSandbox(const std::string& device);

/// Throws `PortAudioError` unless PortAudio's table still has `device` where the list it came
/// from said: the same name, on the same host API, at its index. Called before every stream is
/// opened, and before the sandbox is asked — it opens nothing.
void checkStillListed(const InputDevice& device);

} // namespace takt4::audio::detail
