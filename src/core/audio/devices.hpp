#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace takt4::audio {

class PortAudioSession;

/// The host APIs takt4 knows how to pick channels on. PortAudio is built
/// with these and nothing else (cmake/deps.cmake); Other exists so an unexpected one
/// still gets the software slice rather than being dropped.
enum class HostApiKind {
    Other,
    Asio,      // Windows; native channel selectors
    Wasapi,    // Windows; software slice, also offers loopback capture of outputs
    CoreAudio, // macOS; native channel map
    Alsa,      // Linux; software slice
    Jack,      // Linux; software slice, ports are wired outside the app
};

const char* toString(HostApiKind kind) noexcept;

/// Whether streams on this host API can be opened on a chosen subset of the device's
/// channels, or have to open every channel and slice in software.
bool hasNativeChannelSelection(HostApiKind kind) noexcept;

struct InputDevice;
/// The same of one device: a Mac's outputs heard as inputs come whole.
bool hasNativeChannelSelection(const InputDevice& device) noexcept;

/// One input-capable device as PortAudio reports it.
struct InputDevice {
    int index = -1;         // PaDeviceIndex; valid only while the session that listed it lives
    int hostApiIndex = -1;  // PaHostApiIndex
    HostApiKind hostApi = HostApiKind::Other;
    std::string hostApiName; // PortAudio's name for the host API, e.g. "Windows WASAPI"
    std::string name;        // UTF-8, as PortAudio reports it
    int maxInputChannels = 0;
    double defaultSampleRate = 0.0;
    double defaultLowInputLatency = 0.0;  // seconds
    double defaultHighInputLatency = 0.0; // seconds
    bool isDefaultInput = false;          // the host API's default input device
    /// What one of this computer's outputs is playing, heard as an input: WASAPI's own loopback
    /// of it, or an entry takt4 adds (`capture`).
    bool isLoopback = false;
    /// What such an entry is opened by where PortAudio does not list it itself, and empty for
    /// every device it does: on a Mac the output's Core Audio UID (`detail::OutputTap`), on Linux
    /// an ALSA name that reaches the sound server's monitor of its default output. `index` is past
    /// PortAudio's own then, and names nothing to it.
    std::string capture;
    /// Driver-reported channel names where the host API has them (ASIO, CoreAudio);
    /// otherwise empty. When present there is one per input channel.
    std::vector<std::string> channelNames;
};

/// What `listInputDevices` puts after an output's name, as PortAudio does for WASAPI's.
inline constexpr std::string_view kLoopbackSuffix = " [Loopback]";

/// Every device with at least one input channel, across all initialised host APIs, in
/// PortAudio's device order, and after them the outputs that can be heard as inputs where
/// PortAudio does not list those (`InputDevice::capture`). Throws PortAudioError.
///
/// PortAudio loads every ASIO driver once at initialisation to read its channel layout
/// and names. A single-client driver that another application holds open may refuse
/// that, and then the interface is missing from this list rather than failing later at
/// open. Whether it refuses at load or at open is up to the driver.
std::vector<InputDevice> listInputDevices(const PortAudioSession& session);

/// A device's name less the "2- " Windows puts in front of the description of a second device of
/// a kind, or of one plugged back in to another port: "Microphone (2- USB Audio CODEC)" is
/// "Microphone (USB Audio CODEC)". Any other name as it is.
std::string baseInputName(std::string_view name);

/// Where in `devices` the input named `name` on the host API called `hostApi` is: by its name, or
/// else — an input Windows renamed when it came back on another port — by the name it has
/// without its "2- " (`baseInputName`), when exactly one has it. Two of a kind left without their
/// own names cannot be told apart, and nothing is the answer then, as it is for one not there.
std::optional<std::size_t> findInput(const std::vector<InputDevice>& devices, std::string_view name,
                                     std::string_view hostApi);

} // namespace takt4::audio
