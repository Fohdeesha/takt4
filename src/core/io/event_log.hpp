#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

namespace takt4::io {

/// `at` in this machine's own time: "2026-12-23 04:51:22", "04:51:22" or "23 Dec". Empty when it
/// cannot be told.
enum class LocalTime : std::uint8_t { DateAndTime, Time, Day };
std::string localTime(std::chrono::system_clock::time_point at, LocalTime as);

/// **What takt4 said and when, in a text file**, for the operator who comes back to a rig that went
/// quiet at night: the status line shows one thing at a time and keeps nothing once the window is
/// closed.
///
/// A line each, "2026-12-23 04:51:22  warning  No audio from ...". Written and closed line by line,
/// so a crash or a power cut costs none of it. **Kept to a size**: past `most` bytes the file is
/// put aside under one other name, over the one put aside before, and a new one begun — so there
/// is always at least `most` bytes of the latest, and never more than twice that on the disk.
///
/// Off, or given no file, it writes nothing. One thread.
class EventLog {
public:
    static constexpr std::uintmax_t kMostBytes = 1'000'000;

    explicit EventLog(std::uintmax_t most = kMostBytes) noexcept : most_(most) {}

    /// Where it is written when it is on. Nothing is written by this.
    void keepIn(std::filesystem::path file) { file_ = std::move(file); }
    const std::filesystem::path& file() const noexcept { return file_; }
    /// Where the lines before the ones in `file` are, once there are any.
    std::filesystem::path before() const;

    void setOn(bool on) noexcept { on_ = on; }
    bool on() const noexcept { return on_; }

    /// Adds a line, `text`'s own line breaks as " / ". False when it is on and the line could not
    /// be written.
    bool write(bool warning, std::string_view text,
               std::chrono::system_clock::time_point at = std::chrono::system_clock::now());

private:
    std::uintmax_t most_;
    std::filesystem::path file_;
    bool on_ = false;
};

} // namespace takt4::io
