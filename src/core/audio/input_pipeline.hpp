#pragma once

#include "core/audio/channel_picker.hpp"
#include "core/audio/hop_accumulator.hpp"
#include "core/audio/hop_processor.hpp"
#include "core/audio/lost_time.hpp"
#include "core/audio/resampler.hpp"
#include "core/audio/stereo_check.hpp"
#include "core/rt/published.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace takt4::audio {

/// Software input gain bounds, in decibels: −24 dB to attenuate a hot feed, +36 dB to bring a
/// quiet virtual bus or line input up into the −17 to −9 dB RMS range the beat model learned on.
inline constexpr double kMinInputGainDb = -24.0;
inline constexpr double kMaxInputGainDb = 36.0;

inline double clampInputGainDb(double db) noexcept {
    if (!std::isfinite(db)) {
        return 0.0;
    }
    return std::clamp(db, kMinInputGainDb, kMaxInputGainDb);
}

inline float gainDbToLinear(double db) noexcept {
    const double clamped = clampInputGainDb(db);
    return clamped == 0.0 ? 1.0f : static_cast<float>(std::pow(10.0, clamped / 20.0));
}

/// When a buffer arrived, for stamping what it carries with when it was heard
/// (`HopProcessor::beginBuffer`): the moment, in nanoseconds on `std::chrono::steady_clock`, and
/// how long before it the buffer's first sample was at the input — the input latency the driver
/// reports. A zero moment is not known — a test feeding audio faster than it plays, or a file —
/// and nothing is said about the buffer. `InputPipeline::Arrival`.
///
/// Out here rather than inside `InputPipeline`, because it is a default argument there: GCC will
/// not use a nested class's member initialisers before the class around it is complete.
struct BufferArrival {
    std::int64_t steadyNanos = 0;
    double inputLatencySeconds = 0.0;
};

/// The audio-thread half of the input stage, with no PortAudio in it so it
/// can be driven from a test: interleaved device block → ChannelPicker → mono →
/// Resampler → 22050 Hz → HopAccumulator → HopProcessor, one hop at a time.
///
/// Everything is sized at construction; process() allocates nothing and takes no
/// locks, whatever the block size.
class InputPipeline {
public:
    /// `inputRate` is the stream's rate; the picker fixes the stream's channel count.
    /// Blocks are worked in slices of `chunkFrames` frames, which also bounds the
    /// scratch buffers.
    InputPipeline(const ChannelPicker& picker, double inputRate, HopProcessor& processor,
                  std::size_t chunkFrames = Resampler::kDefaultChunkFrames);

    InputPipeline(const InputPipeline&) = delete;
    InputPipeline& operator=(const InputPipeline&) = delete;

    /// See `BufferArrival`.
    using Arrival = BufferArrival;

    /// Real-time. `interleaved` holds `frames` frames of picker().streamChannelCount()
    /// channels at the input rate, which arrived as `arrival` says.
    void process(const float* interleaved, std::size_t frames, Arrival arrival = {}) noexcept;

    const ChannelPicker& picker() const noexcept { return picker_; }
    double inputRate() const noexcept { return resampler_.inputRate(); }

    /// Software input gain applied to the picked mono signal before resampling, in decibels
    /// (`kMinInputGainDb` to `kMaxInputGainDb`). Safe to call from any thread while `process` runs.
    void setGainDb(double db) noexcept {
        const double clamped = clampInputGainDb(db);
        gainDb_.store(clamped, std::memory_order_relaxed);
        gainLinear_.store(gainDbToLinear(clamped), std::memory_order_relaxed);
    }
    double gainDb() const noexcept { return gainDb_.load(std::memory_order_relaxed); }

    /// Delay from a device sample arriving to it being part of a hop, in input frames,
    /// not counting the hop being filled: the resampler's hold-back.
    std::size_t inputDelayFrames() const noexcept { return resampler_.inputDelayFrames(); }

    // Progress counters, readable from any thread. framesIn is the monotonic sample
    // clock: device frames consumed since construction.
    std::uint64_t framesIn() const noexcept { return framesIn_.load(std::memory_order_relaxed); }
    std::uint64_t samplesOut() const noexcept { return samplesOut_.load(std::memory_order_relaxed); }
    std::uint64_t hopsOut() const noexcept { return hopsOut_.load(std::memory_order_relaxed); }
    /// Device samples on the picked input that were NaN or an infinity, and went on as
    /// silence. Before the resampler, whose filter would otherwise carry one into every
    /// output sample it touches.
    std::uint64_t samplesRepaired() const noexcept {
        return samplesRepaired_.load(std::memory_order_relaxed);
    }
    /// Seconds of audio the device never delivered since the stream started, as the buffers'
    /// arrivals measure it (`LostTime`). Any thread.
    double lostSeconds() const noexcept { return lostSeconds_.load(std::memory_order_relaxed); }
    /// A pair's sums since construction — `ChannelPicker::addPairSums`, whole as of one block.
    /// Always zero for a single channel. Any thread.
    StereoSums stereoSums() const noexcept { return publishedSums_.load(); }

private:
    ChannelPicker picker_;
    HopProcessor& processor_;
    Resampler resampler_;
    HopAccumulator hops_;
    std::vector<float> mono_; // one chunk of picked mono at the input rate

    std::atomic<double> gainDb_{0.0};
    std::atomic<float> gainLinear_{1.0f};
    std::atomic<std::uint64_t> framesIn_{0};
    std::atomic<std::uint64_t> samplesOut_{0};
    std::atomic<std::uint64_t> hopsOut_{0};
    std::atomic<std::uint64_t> samplesRepaired_{0};
    /// The audio thread's account of what the device lost, and the copy other threads read.
    LostTime lost_;
    std::atomic<double> lostSeconds_{0.0};
    /// The audio thread's own running sums, and the copy other threads read.
    StereoSums pairSums_;
    rt::Published<StereoSums> publishedSums_;
};

} // namespace takt4::audio
