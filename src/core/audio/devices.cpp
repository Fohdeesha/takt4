#include "core/audio/devices.hpp"

#include "core/audio/portaudio_session.hpp"

#include <portaudio.h>
#if defined(_WIN32)
#include <pa_asio.h>
#include <pa_win_wasapi.h>
#elif defined(__APPLE__)
#include "core/audio/output_tap.hpp"

#include <pa_mac_core.h>
#endif

#include <algorithm>
#include <cstddef>
#include <string>

namespace takt4::audio {

namespace {

HostApiKind kindOf(PaHostApiTypeId type) noexcept {
    switch (type) {
    case paASIO:
        return HostApiKind::Asio;
    case paWASAPI:
        return HostApiKind::Wasapi;
    case paCoreAudio:
        return HostApiKind::CoreAudio;
    case paALSA:
        return HostApiKind::Alsa;
    case paJACK:
        return HostApiKind::Jack;
    default:
        return HostApiKind::Other;
    }
}

#if defined(_WIN32)
std::vector<std::string> asioInputChannelNames(PaDeviceIndex device, int channelCount) {
    std::vector<std::string> names;
    names.reserve(static_cast<std::size_t>(channelCount));
    for (int ch = 0; ch < channelCount; ++ch) {
        const char* name = nullptr;
        // Read from the layout PortAudio cached when it initialised; nothing is loaded here.
        if (PaAsio_GetInputChannelName(device, ch, &name) != paNoError || name == nullptr) {
            names.clear();
            break;
        }
        names.emplace_back(name);
    }
    return names;
}
#elif defined(__APPLE__)
// PaMacCore_GetChannelName wants the index of the device within the Core Audio host
// API, not the global PaDeviceIndex it is documented with (it indexes the host API's
// own device table directly).
int coreAudioDeviceIndex(PaHostApiIndex hostApi, int deviceCount, PaDeviceIndex device) {
    for (int i = 0; i < deviceCount; ++i) {
        if (Pa_HostApiDeviceIndexToDeviceIndex(hostApi, i) == device) {
            return i;
        }
    }
    return -1;
}

std::vector<std::string> coreAudioInputChannelNames(int hostApiDevice, int channelCount) {
    std::vector<std::string> names;
    if (hostApiDevice < 0) {
        return names;
    }
    names.reserve(static_cast<std::size_t>(channelCount));
    for (int ch = 0; ch < channelCount; ++ch) {
        // Returns a pointer into one static buffer that the next call overwrites.
        const char* name = PaMacCore_GetChannelName(hostApiDevice, ch, true);
        if (name == nullptr) {
            names.clear();
            break;
        }
        names.emplace_back(name);
    }
    return names;
}

/// Each output of this Mac as an input of what it plays, numbered on from `next`.
void addOutputs(std::vector<InputDevice>& devices, int next) {
    const PaHostApiIndex index = Pa_HostApiTypeIdToHostApiIndex(paCoreAudio);
    const PaHostApiInfo* const api = index >= 0 ? Pa_GetHostApiInfo(index) : nullptr;
    if (api == nullptr) {
        return;
    }
    for (detail::TappableOutput& output : detail::tappableOutputs()) {
        InputDevice device;
        device.index = next++;
        device.hostApiIndex = index;
        device.hostApi = HostApiKind::CoreAudio;
        device.hostApiName = api->name;
        device.name = output.name + std::string(kLoopbackSuffix);
        device.maxInputChannels = output.channels;
        device.defaultSampleRate = output.sampleRate;
        device.isLoopback = true;
        device.capture = std::move(output.uid);
        devices.push_back(std::move(device));
    }
}
#elif defined(__linux__)
/// The default output as an input of what it plays, numbered `next`, where ALSA reaches a
/// PulseAudio server or PipeWire standing in for one: its "pulse" device takes the name of a
/// source, and `@DEFAULT_MONITOR@` is the server's own name for what its default output is playing.
/// Opened as that device is, by another name.
///
/// PipeWire keeps it on whatever the default output is. PulseAudio settles it at the open: with
/// another output made the default it hears silence, and with its output unplugged the server moves
/// it to the default input, a microphone. ALSA's plugin has no way to ask it not to, so the README
/// says to stop and start.
void addOutputs(std::vector<InputDevice>& devices, int next) {
    const auto pulse = std::find_if(devices.begin(), devices.end(), [](const InputDevice& device) {
        return device.hostApi == HostApiKind::Alsa && device.name == "pulse";
    });
    if (pulse == devices.end()) {
        return;
    }
    InputDevice device = *pulse;
    device.index = next;
    device.name = "the default output" + std::string(kLoopbackSuffix);
    device.maxInputChannels = 2;
    device.isDefaultInput = false;
    device.isLoopback = true;
    device.capture = "pulse:DEVICE=@DEFAULT_MONITOR@";
    devices.push_back(std::move(device));
}
#endif

} // namespace

const char* toString(HostApiKind kind) noexcept {
    switch (kind) {
    case HostApiKind::Asio:
        return "ASIO";
    case HostApiKind::Wasapi:
        return "WASAPI";
    case HostApiKind::CoreAudio:
        return "Core Audio";
    case HostApiKind::Alsa:
        return "ALSA";
    case HostApiKind::Jack:
        return "JACK";
    case HostApiKind::Other:
        break;
    }
    return "other";
}

bool hasNativeChannelSelection(HostApiKind kind) noexcept {
    return kind == HostApiKind::Asio || kind == HostApiKind::CoreAudio;
}

bool hasNativeChannelSelection(const InputDevice& device) noexcept {
    return device.capture.empty() && hasNativeChannelSelection(device.hostApi);
}

std::vector<InputDevice> listInputDevices(const PortAudioSession&) {
    const PaDeviceIndex count = Pa_GetDeviceCount();
    if (count < 0) {
        throw PortAudioError(count, std::string("Pa_GetDeviceCount failed: ") + Pa_GetErrorText(count));
    }

    std::vector<InputDevice> devices;
    for (PaDeviceIndex i = 0; i < count; ++i) {
        const PaDeviceInfo* info = Pa_GetDeviceInfo(i);
        if (info == nullptr || info->maxInputChannels <= 0) {
            continue;
        }
        const PaHostApiInfo* api = Pa_GetHostApiInfo(info->hostApi);
        if (api == nullptr) {
            continue;
        }

        InputDevice device;
        device.index = i;
        device.hostApiIndex = info->hostApi;
        device.hostApi = kindOf(api->type);
        device.hostApiName = api->name;
        device.name = info->name;
        device.maxInputChannels = info->maxInputChannels;
        device.defaultSampleRate = info->defaultSampleRate;
        device.defaultLowInputLatency = info->defaultLowInputLatency;
        device.defaultHighInputLatency = info->defaultHighInputLatency;
        device.isDefaultInput = api->defaultInputDevice == i;

#if defined(_WIN32)
        if (device.hostApi == HostApiKind::Wasapi) {
            device.isLoopback = PaWasapi_IsLoopback(i) == 1;
        } else if (device.hostApi == HostApiKind::Asio) {
            device.channelNames = asioInputChannelNames(i, info->maxInputChannels);
        }
#elif defined(__APPLE__)
        if (device.hostApi == HostApiKind::CoreAudio) {
            device.channelNames = coreAudioInputChannelNames(
                coreAudioDeviceIndex(info->hostApi, api->deviceCount, i), info->maxInputChannels);
        }
#endif

        devices.push_back(std::move(device));
    }
#if defined(__APPLE__) || defined(__linux__)
    addOutputs(devices, count);
#endif
    return devices;
}

std::string baseInputName(std::string_view name) {
    std::string out;
    out.reserve(name.size());
    std::size_t at = 0;
    while (at < name.size()) {
        // Where a description starts: the name's beginning, or inside its brackets.
        if (at == 0 || name[at - 1] == '(') {
            std::size_t digits = at;
            while (digits < name.size() && name[digits] >= '0' && name[digits] <= '9') {
                ++digits;
            }
            if (digits > at && digits + 1 < name.size() && name[digits] == '-' &&
                name[digits + 1] == ' ') {
                at = digits + 2;
                continue;
            }
        }
        out += name[at];
        ++at;
    }
    return out;
}

std::optional<std::size_t> findInput(const std::vector<InputDevice>& devices, std::string_view name,
                                     std::string_view hostApi) {
    for (std::size_t i = 0; i < devices.size(); ++i) {
        if (devices[i].name == name && devices[i].hostApiName == hostApi) {
            return i;
        }
    }
    const std::string base = baseInputName(name);
    std::optional<std::size_t> found;
    for (std::size_t i = 0; i < devices.size(); ++i) {
        if (devices[i].hostApiName == hostApi && baseInputName(devices[i].name) == base) {
            if (found) {
                return std::nullopt;
            }
            found = i;
        }
    }
    return found;
}

} // namespace takt4::audio
