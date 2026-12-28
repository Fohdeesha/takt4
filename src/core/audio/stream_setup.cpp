#include "core/audio/stream_setup.hpp"

#include "core/audio/portaudio_session.hpp"
#include "core/sandbox.hpp"

#include <stdexcept>
#include <string>

namespace takt4::audio::detail {

void setupInputParameters(PaStreamParameters& params, HostStreamInfo& info,
                          const InputDevice& device, int channelCount,
                          std::span<const int> nativeSelectors, double suggestedLatency,
                          bool convertRate) {
    params = PaStreamParameters{};
    params.device = device.index;
    params.channelCount = channelCount;
    params.sampleFormat = paFloat32;
    // **None named, to an ASIO interface**: it opens with the buffer it is set to now, which the
    // patched host reads from the driver (cmake/pa_asio_patch.cmake). The device's own default is
    // a listing old, in seconds — the size before the operator changed it, or twice that at
    // another rate.
    params.suggestedLatency = suggestedLatency >= 0.0               ? suggestedLatency
                              : device.hostApi == HostApiKind::Asio ? 0.0
                                                                    : device.defaultLowInputLatency;
    params.hostApiSpecificStreamInfo = nullptr;
    info.pointer = nullptr;

#if defined(_WIN32)
    if (convertRate && device.hostApi == HostApiKind::Wasapi) {
        info.wasapi = PaWasapiStreamInfo{};
        info.wasapi.size = sizeof(PaWasapiStreamInfo);
        info.wasapi.hostApiType = paWASAPI;
        info.wasapi.version = 1;
        info.wasapi.flags = paWinWasapiAutoConvert;
        info.pointer = &info.wasapi;
        params.hostApiSpecificStreamInfo = info.pointer;
    }
#else
    (void)convertRate;
#endif
#if defined(__linux__)
    if (!device.capture.empty()) {
        // One PortAudio has no index for: by ALSA's own name. `device` outlives the open.
        PaAlsa_InitializeStreamInfo(&info.alsa);
        info.alsa.deviceString = device.capture.c_str();
        info.pointer = &info.alsa;
        params.device = paUseHostApiSpecificDeviceSpecification;
        params.hostApiSpecificStreamInfo = info.pointer;
    }
#endif

    if (nativeSelectors.empty()) {
        return;
    }
    if (!hasNativeChannelSelection(device)) {
        throw std::logic_error(std::string("native channel selection requested on ") +
                               toString(device.hostApi));
    }
    if (nativeSelectors.size() != static_cast<std::size_t>(channelCount) ||
        nativeSelectors.size() > 2) {
        throw std::logic_error("native channel selectors must match the stream's channel count");
    }

#if defined(_WIN32)
    // ASIO: open only these device channels, in this order (pa_asio.h).
    for (std::size_t i = 0; i < nativeSelectors.size(); ++i) {
        info.selectors[i] = nativeSelectors[i];
    }
    info.asio = PaAsioStreamInfo{};
    info.asio.size = sizeof(PaAsioStreamInfo);
    info.asio.hostApiType = paASIO;
    info.asio.version = 1;
    info.asio.flags = paAsioUseChannelSelectors;
    info.asio.channelSelectors = info.selectors.data();
    info.pointer = &info.asio;
#elif defined(__APPLE__)
    // CoreAudio: for input, map[appChannel] = deviceChannel (coreaudio/notes.txt).
    // paMacCorePlayNice leaves the device's own rate and buffer settings alone; the
    // engine resamples whatever it gets.
    for (std::size_t i = 0; i < nativeSelectors.size(); ++i) {
        info.map[i] = static_cast<SInt32>(nativeSelectors[i]);
    }
    PaMacCore_SetupStreamInfo(&info.mac, paMacCorePlayNice);
    PaMacCore_SetupChannelMap(&info.mac, info.map.data(),
                              static_cast<unsigned long>(nativeSelectors.size()));
    info.pointer = &info.mac;
#else
    throw std::logic_error("no native channel selection on this platform");
#endif
    params.hostApiSpecificStreamInfo = info.pointer;
}

PaError DeviceStream::open(const InputDevice& device, const PaStreamParameters& params, double rate,
                           PaStreamCallback* callback, void* user) {
#if defined(__APPLE__)
    if (!device.capture.empty()) {
        tap_ = std::make_unique<OutputTap>(device.capture, callback, user);
        openedRate_ = tap_->sampleRate();
        PaError wrong = paNoError;
        if (tap_->channels() != params.channelCount) {
            wrong = paInvalidChannelCount; // another layout since it was listed: RESCAN reads it
        } else if (openedRate_ != rate) {
            wrong = paInvalidSampleRate;
        }
        if (wrong != paNoError) {
            tap_.reset();
        }
        return wrong;
    }
#else
    (void)device;
#endif
    const PaError opened = Pa_OpenStream(&stream_, &params, nullptr, rate,
                                         paFramesPerBufferUnspecified, paNoFlag, callback, user);
    if (opened != paNoError) {
        stream_ = nullptr;
    }
    return opened;
}

bool DeviceStream::isOpen() const noexcept {
#if defined(__APPLE__)
    if (tap_) {
        return true;
    }
#endif
    return stream_ != nullptr;
}

PaError DeviceStream::start() {
#if defined(__APPLE__)
    if (tap_) {
        tap_->start();
        return paNoError;
    }
#endif
    return Pa_StartStream(stream_);
}

PaError DeviceStream::abort() {
#if defined(__APPLE__)
    if (tap_) {
        tap_->stop();
        return paNoError;
    }
#endif
    return Pa_AbortStream(stream_);
}

PaError DeviceStream::stop() {
#if defined(__APPLE__)
    if (tap_) {
        return abort();
    }
#endif
    return Pa_StopStream(stream_);
}

PaError DeviceStream::active() const noexcept {
#if defined(__APPLE__)
    if (tap_) {
        return tap_->active() ? 1 : 0;
    }
#endif
    return stream_ != nullptr ? Pa_IsStreamActive(stream_) : 0;
}

void DeviceStream::close() noexcept {
#if defined(__APPLE__)
    tap_.reset();
#endif
    if (stream_ != nullptr) {
        if (Pa_IsStreamActive(stream_) == 1) {
            Pa_AbortStream(stream_);
        }
        Pa_CloseStream(stream_);
        stream_ = nullptr;
    }
}

std::optional<DeviceStream::Info> DeviceStream::info() const noexcept {
#if defined(__APPLE__)
    if (tap_) {
        return Info{tap_->inputLatency(), tap_->sampleRate()};
    }
#endif
    const PaStreamInfo* const info = stream_ != nullptr ? Pa_GetStreamInfo(stream_) : nullptr;
    return info != nullptr ? std::optional<Info>(Info{info->inputLatency, info->sampleRate})
                           : std::nullopt;
}

double resolveSampleRate(const InputDevice& device, double requested) noexcept {
    return requested > 0.0 ? requested : device.defaultSampleRate;
}

void throwPortAudioError(const char* what, PaError err) {
    std::string message = std::string(what) + ": " + Pa_GetErrorText(err);
    if (err == paUnanticipatedHostError) {
        if (const PaHostErrorInfo* host = Pa_GetLastHostErrorInfo();
            host != nullptr && host->errorText != nullptr && host->errorText[0] != '\0') {
            message += " (";
            message += host->errorText;
            message += ')';
        }
    }
    throw PortAudioError(err, message);
}

void checkStillListed(const InputDevice& device) {
    if (!device.capture.empty()) {
        return; // not by an index, so not by a stale one: opening it says whether it is there
    }
    // **A list's indices belong to the table it was read from.** Every rescan replaces
    // PortAudio's table, and one that ran past its limit puts its table in place whenever the
    // driver at last answers: an index from the list before then named whatever sat there now,
    // and another driver's device was opened, and called healthy.
    const PaDeviceInfo* info = Pa_GetDeviceInfo(device.index);
    const PaHostApiInfo* api = info != nullptr ? Pa_GetHostApiInfo(info->hostApi) : nullptr;
    if (info == nullptr || api == nullptr || info->name == nullptr || api->name == nullptr ||
        device.name != info->name || device.hostApiName != api->name) {
        throw PortAudioError(paInvalidDevice,
                             device.name + " is not where the list of devices it was picked "
                                           "from has it: the devices have been looked for again "
                                           "since. Press RESCAN to read the list again.");
    }
}

void refuseInSandbox(const std::string& device) {
    if (sandbox::active()) {
        sandbox::refuse(sandbox::Refused::Audio);
        throw PortAudioError(paDeviceUnavailable,
                             "\"" + device + "\" is not opened in the test sandbox");
    }
}

} // namespace takt4::audio::detail
