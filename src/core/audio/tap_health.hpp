#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace takt4::audio::detail {

/// Whether what an output's capture brings (`OutputTap`) is still what the output plays.
///
/// **On macOS 26 it can stop being that, for good, while the music goes on.** One buffer that comes
/// late from whatever plays, and every capture already open brings silence from then on, or sound
/// with its end missing from every buffer. Measured beside a driver that hands back what it was
/// given, which had all of it. Nothing says that it happened, starting the capture again does not
/// mend it, and a new one hears everything. macOS 15 does not do it.
///
/// Silence is also what a paused deck sounds like, so this only says when another capture is worth
/// opening to compare with (`onBuffer`), and what each of the two hears (`sound`).
///
/// One writer, the audio callback. Nothing here allocates or locks.
class TapHealth {
public:
    enum class Sound : std::uint8_t {
        Quiet, // the last buffer was zeros from end to end
        Cut,   // buffer after buffer ends in zeros, and the next begins with sound
        Whole,
    };

    /// How long nothing but zeros is before it is worth a look: long enough for a gap in a track to
    /// be over, and short enough that the beat is carried through it.
    static constexpr std::int64_t kQuietNanos = 150'000'000;
    /// Zeros at a buffer's end that are a piece missing, in frames. The fewest measured was 24.
    static constexpr std::size_t kMissingFrames = 8;
    /// Such buffers that make it `Cut`, and that make it worth a look. One whole buffer takes one
    /// away: now and then one comes whole.
    static constexpr int kCut = 4;
    static constexpr int kCutLook = 16;
    /// A look that found silence to be silence is not taken again at once: after this long, and
    /// twice as long each time, up to the most. A deck may stand paused all evening.
    static constexpr std::int64_t kAgainNanos = 1'000'000'000;
    static constexpr std::int64_t kMostNanos = 5'000'000'000;
    /// Whole sound for this long, and the next silence is looked at without a wait again.
    static constexpr std::int64_t kSettledNanos = 1'000'000'000;

    /// How far into a buffer there is sound: over every stream the output plays, of which each
    /// comes as samples of its own (`add`), since any of them may be the one with the music.
    struct Extent {
        std::size_t frames = 0; // up to the last that is not zero
        bool fromTheStart = false;

        void add(const float* interleaved, std::size_t count, std::size_t channels) noexcept {
            std::size_t end = count * channels;
            while (end > frames * channels && interleaved[end - 1] == 0.0f) {
                --end;
            }
            frames = std::max(frames, (end + channels - 1) / channels);
            fromTheStart = fromTheStart ||
                           std::any_of(interleaved,
                                       interleaved + std::min(count, kMissingFrames / 2) * channels,
                                       [](float x) { return x != 0.0f; });
        }
    };

    /// The callback's side: a buffer of `frames` that came at `nowNanos`, with sound as far as
    /// `extent`. True where it is time to compare with another capture.
    bool onBuffer(const Extent& extent, std::size_t frames, std::int64_t nowNanos) noexcept {
        Sound now = Sound::Quiet;
        if (extent.frames > 0) {
            const bool cut = endedShort_ && extent.fromTheStart;
            cuts_ = cut ? std::min(cuts_ + 1, kCutLook) : std::max(cuts_ - 1, 0);
            now = cuts_ >= kCut ? Sound::Cut : Sound::Whole;
        }
        endedShort_ = extent.frames > 0 && frames - extent.frames >= kMissingFrames;

        if (now != Sound::Quiet) {
            quietSince_ = 0;
        } else if (quietSince_ == 0) {
            quietSince_ = nowNanos;
        }
        const bool quiet = quietSince_ != 0 && nowNanos - quietSince_ >= kQuietNanos;
        const bool amiss = quiet || cuts_ >= kCutLook;
        if (amiss) {
            wholeSince_ = 0;
        } else if (wholeSince_ == 0) {
            wholeSince_ = nowNanos;
        } else if (nowNanos - wholeSince_ >= kSettledNanos) {
            wait_ = 0;
        }
        sound_.store(now, std::memory_order_relaxed);
        buffers_.fetch_add(1, std::memory_order_release);

        if (!amiss || (wait_ != 0 && nowNanos - looked_ < wait_)) {
            return false;
        }
        looked_ = nowNanos;
        wait_ = wait_ == 0 ? kAgainNanos : std::min(2 * wait_, kMostNanos);
        return true;
    }

    /// What it hears, and how many buffers that is judged from. Any thread.
    Sound sound() const noexcept { return sound_.load(std::memory_order_relaxed); }
    std::uint32_t buffers() const noexcept { return buffers_.load(std::memory_order_acquire); }

private:
    std::int64_t quietSince_ = 0; // 0: it is not
    std::int64_t wholeSince_ = 0; // 0: it is not
    std::int64_t looked_ = 0;
    std::int64_t wait_ = 0;
    int cuts_ = 0;
    bool endedShort_ = false;
    std::atomic<Sound> sound_{Sound::Quiet};
    std::atomic<std::uint32_t> buffers_{0};
};

} // namespace takt4::audio::detail
