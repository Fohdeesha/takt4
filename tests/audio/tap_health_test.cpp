#include "core/audio/tap_health.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

using takt4::audio::detail::TapHealth;
using Sound = TapHealth::Sound;

namespace {

/// Buffers of 512 stereo frames at 44.1 kHz, as a Mac sends them, one after another.
class Feed {
public:
    static constexpr std::size_t kFrames = 512;
    static constexpr std::int64_t kNanos = 11'609'977;

    /// `count` buffers of a tone with nothing in the last `missing` frames of each. How often a
    /// look was asked for.
    int tone(int count, std::size_t missing = 0) {
        int asked = 0;
        for (int b = 0; b < count; ++b) {
            for (std::size_t i = 0; i < kFrames; ++i) {
                const float x =
                    0.25f * std::sin(static_cast<float>(at_++ % 44100) * 0.0627f + 0.1f);
                buffer_[2 * i] = i + missing < kFrames ? x : 0.0f;
                buffer_[2 * i + 1] = buffer_[2 * i];
            }
            asked += send();
        }
        return asked;
    }
    int silence(int count) {
        buffer_.assign(2 * kFrames, 0.0f);
        int asked = 0;
        for (int b = 0; b < count; ++b) {
            asked += send();
        }
        return asked;
    }
    /// How many buffers `seconds` is.
    static int buffers(double seconds) {
        return static_cast<int>(seconds * 1e9 / static_cast<double>(kNanos));
    }

    TapHealth health;

private:
    int send() {
        now_ += kNanos;
        TapHealth::Extent sounds;
        sounds.add(buffer_.data(), kFrames, 2);
        return health.onBuffer(sounds, kFrames, now_) ? 1 : 0;
    }

    std::vector<float> buffer_ = std::vector<float>(2 * kFrames);
    std::size_t at_ = 0;
    std::int64_t now_ = 1'000'000'000;
};

} // namespace

TEST_CASE(
    "an output's capture that goes silent under the music is looked at within a fifth of a second",
    "[audio]") {
    Feed feed;
    CHECK(feed.tone(Feed::buffers(30)) == 0);
    CHECK(feed.health.sound() == Sound::Whole);
    CHECK(feed.silence(Feed::buffers(0.12)) == 0); // a gap in the track
    CHECK(feed.silence(Feed::buffers(0.08)) == 1);
    CHECK(feed.health.sound() == Sound::Quiet);
}

TEST_CASE("a capture that loses the end of every buffer is looked at, by as little as was measured",
          "[audio]") {
    // 24 and 44 frames of 512 are what a Mac's captures lost, buffer after buffer; 368 is most.
    for (const std::size_t missing : {std::size_t{24}, std::size_t{44}, std::size_t{368}}) {
        CAPTURE(missing);
        Feed feed;
        CHECK(feed.tone(Feed::buffers(5)) == 0);
        CHECK(feed.tone(Feed::buffers(0.3), missing) == 1);
        CHECK(feed.health.sound() == Sound::Cut);
        // One whole now and then does not hide the rest.
        CHECK(feed.tone(1) == 0);
        CHECK(feed.health.sound() == Sound::Cut);
    }
}

TEST_CASE("a pause is looked at less and less, up to every five seconds", "[audio]") {
    Feed feed;
    (void)feed.tone(Feed::buffers(10));
    // At 0.15 s, then after 1, 2, 4 and from there on 5 more.
    CHECK(feed.silence(Feed::buffers(1.0)) == 1);
    CHECK(feed.silence(Feed::buffers(0.3)) == 1);
    CHECK(feed.silence(Feed::buffers(2.0)) == 1);
    CHECK(feed.silence(Feed::buffers(4.0)) == 1);
    CHECK(feed.silence(Feed::buffers(60.0)) == 12);
    // The music back for a while: the next silence is looked at at once.
    CHECK(feed.tone(Feed::buffers(3.0)) == 0);
    CHECK(feed.silence(Feed::buffers(0.2)) == 1);
}

TEST_CASE("a beat with nothing between its kicks is not looked at in every gap", "[audio]") {
    // Two kicks a second, digital silence between: 20 seconds of it, forty gaps long enough.
    Feed feed;
    (void)feed.tone(Feed::buffers(5));
    int asked = 0;
    for (int kick = 0; kick < 40; ++kick) {
        asked += feed.tone(Feed::buffers(0.15));
        asked += feed.silence(Feed::buffers(0.35));
    }
    CHECK(asked >= 1);
    CHECK(asked <= 7);
}

TEST_CASE("music that starts, stops and fades is not taken for a capture with pieces missing",
          "[audio]") {
    Feed feed;
    for (int bar = 0; bar < 50; ++bar) {
        (void)feed.tone(3);
        (void)feed.tone(1, 200); // it stops within a buffer
        (void)feed.silence(2);
        CHECK(feed.health.sound() == Sound::Quiet);
        (void)feed.tone(1);
        CHECK(feed.health.sound() == Sound::Whole);
    }
}

TEST_CASE("any stream of an output that has the music is enough", "[audio]") {
    // An output of two streams comes as two buffers: the music may be on either.
    const std::vector<float> nothing(2 * Feed::kFrames, 0.0f);
    std::vector<float> music(2 * Feed::kFrames, 0.25f);
    TapHealth::Extent first;
    first.add(music.data(), Feed::kFrames, 2);
    first.add(nothing.data(), Feed::kFrames, 2);
    CHECK(first.frames == Feed::kFrames);
    CHECK(first.fromTheStart);
    TapHealth::Extent second;
    second.add(nothing.data(), Feed::kFrames, 2);
    second.add(music.data(), Feed::kFrames, 2);
    CHECK(second.frames == Feed::kFrames);
    CHECK(second.fromTheStart);
    // One channel of it is enough, and it ends where that channel does.
    for (std::size_t i = 0; i < Feed::kFrames; ++i) {
        music[2 * i] = 0.0f;
        music[2 * i + 1] = i < 100 ? 0.25f : 0.0f;
    }
    TapHealth::Extent one;
    one.add(music.data(), Feed::kFrames, 2);
    CHECK(one.frames == 100);
    TapHealth::Extent none;
    none.add(nothing.data(), Feed::kFrames, 2);
    CHECK(none.frames == 0);
    CHECK_FALSE(none.fromTheStart);
}
