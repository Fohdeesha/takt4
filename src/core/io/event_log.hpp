#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <thread>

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

/// **The log, written from a thread of its own.** It is beside the settings, which may be on a
/// share: written by the window's thread, a line said while its server was away held that thread —
/// PANIC, Escape, the input's supervision — for as long as Windows waits for one. A line is handed
/// over with the time it was said, and `write` never waits for a disk.
///
/// The lines wait while a share does not answer, up to `kMostWaiting` of them; past that the newest
/// are dropped, and how many is said in the log once it is written again.
class EventLogWriter {
public:
    static constexpr std::size_t kMostWaiting = 1000;

    explicit EventLogWriter(std::uintmax_t most = EventLog::kMostBytes);
    /// Waits a moment for what is still to be written. A thread a dead share is holding is left to
    /// it.
    ~EventLogWriter();
    EventLogWriter(const EventLogWriter&) = delete;
    EventLogWriter& operator=(const EventLogWriter&) = delete;

    void keepIn(std::filesystem::path file) { file_ = std::move(file); }
    const std::filesystem::path& file() const noexcept { return file_; }
    void setOn(bool on) noexcept { on_ = on; }
    bool on() const noexcept { return on_; }

    /// Hands a line over, as `EventLog::write` writes it. Nothing while off, or with no file.
    void write(bool warning, std::string_view text,
               std::chrono::system_clock::time_point at = std::chrono::system_clock::now());
    /// Whether everything handed over has been written, or failed to be, within `limit`.
    bool wait(std::chrono::milliseconds limit);
    /// Whether a line could not be written since this was last asked.
    bool failed();

    /// For the tests: what writes a line, in place of the file — a share that does not answer.
    void setWriter(std::function<bool(bool, std::string_view)> writer);

private:
    struct State;
    static void loop(const std::shared_ptr<State>& state);

    std::filesystem::path file_;
    bool on_ = false;
    std::shared_ptr<State> state_;
    std::thread thread_;
};

} // namespace takt4::io
