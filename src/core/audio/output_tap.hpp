#pragma once

// macOS only: what an output of this Mac is playing, heard as an input. Internal to core/audio —
// `listInputDevices` lists the outputs and `detail::DeviceStream` opens one, so nothing else knows
// that such an input is not PortAudio's.

#include <portaudio.h>

#include <memory>
#include <string>
#include <vector>

namespace takt4::audio::detail {

/// An output that can be heard.
struct TappableOutput {
    std::string uid;  // Core Audio's own id for the device, the same after a restart
    std::string name; // as PortAudio names it, and numbered where two have the same
    int channels = 0;
    double sampleRate = 0.0;
};

/// Every output of this Mac. None before macOS 14.2, which has no way to hear one.
std::vector<TappableOutput> tappableOutputs();

/// A Core Audio process tap of everything one output plays, read through a private aggregate
/// device: PortAudio has no way to open one, and Windows' loopback, which it does open, is the
/// same thing there. What plays is heard as before; nothing is muted or routed elsewhere.
///
/// **The first one ever makes macOS ask whether takt4 may record the computer's sound, and holds
/// the constructor, or `start` on macOS 26, until it is answered** or three minutes have gone — so
/// it is only ever built and started on the audio thread, whose callers wait as long as they choose
/// (`AudioThread`). Refused, every call still succeeds and what comes is silence: macOS does not
/// say which.
///
/// **On macOS 26 a capture goes deaf for good when whatever plays is once late with a buffer.** It
/// is noticed and another put in its place (`TapHealth`), with nothing of it to be seen from
/// outside.
class OutputTap {
public:
    /// Throws PortAudioError. `callback` is called as PortAudio calls one, with every channel of
    /// the output interleaved, no output, no time info and no flags.
    OutputTap(const std::string& uid, PaStreamCallback* callback, void* user);
    ~OutputTap(); // stops

    OutputTap(const OutputTap&) = delete;
    OutputTap& operator=(const OutputTap&) = delete;

    int channels() const noexcept;
    /// The rate the output runs at now, which may not be the one it was listed with.
    double sampleRate() const noexcept;
    double inputLatency() const noexcept; // seconds: one buffer

    void start(); // throws PortAudioError
    void stop() noexcept;
    /// Started, the output still there, and buffers coming, as they do whether or not anything
    /// plays. No longer, and it has to be opened again.
    bool active() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace takt4::audio::detail
