#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>

namespace takt4::settings {

/// **Who writes the settings file**, on a thread of its own, and what it knew was in it.
///
/// The window wrote it, and a folder on a share that had gone away held the window's thread —
/// PANIC, Escape, the input's supervision — for as long as Windows waits for a server, at every
/// try. Now a save is handed over and asked after; only the newest text waits, so a share that
/// comes back after an hour is written to once.
///
/// **And it never writes over what it has not seen.** The folder may be another computer's too: a
/// takt4 left idle there all evening wrote its old show over the one edited on the other when it
/// was closed, without a word. So the bytes last read or written are remembered, and a file
/// holding anything else is put aside under another name first (`setAside`), and said.
class Keeper {
public:
    /// How a save came out.
    struct Result {
        std::uint64_t ticket = 0;
        bool ok = false;
        /// Why not, in a few words.
        std::string problem;
        /// Where a file somebody else had written was put, when one was in the way.
        std::filesystem::path aside;
        /// What was saved, or was to be.
        std::string text;
        /// Nothing was written: a file there by now was left as it is (`saveIfMissing`).
        bool left = false;
    };

    Keeper();
    /// Waits a moment for a save under way. One a dead share is holding is left to finish, or not,
    /// on its own thread.
    ~Keeper();
    Keeper(const Keeper&) = delete;
    Keeper& operator=(const Keeper&) = delete;

    /// The file from here on, and the bytes it holds as far as takt4 knows: what it read, or
    /// nothing for a file it could not read or must not replace. Forgets a save not yet begun.
    void keep(std::filesystem::path file, std::optional<std::string> known);
    const std::filesystem::path& file() const noexcept { return file_; }

    /// Has `text` written, in place of any still waiting. A ticket for `wait`.
    std::uint64_t save(std::string text);
    /// The same, **unless there is a file there by now**, which is then left as it is: what the way
    /// out writes when nothing has been changed since a start that found none. One that was only
    /// late — a share that came up after takt4 — holds the show, and this an empty one.
    std::uint64_t saveIfMissing(std::string text);
    /// A save handed over has not come out yet.
    bool busy() const;
    /// Whether the save of `ticket`, or a later one, has come out within `limit`.
    bool wait(std::uint64_t ticket, std::chrono::milliseconds limit);
    /// How the last save came out, once; nothing when none has since the last ask.
    std::optional<Result> result();

    /// For the tests: what writes the bytes, in place of `saveText` — a share that does not answer,
    /// a disk that is full. Empty for `saveText`.
    void setWriter(std::function<bool(std::string_view, const std::filesystem::path&)> writer);

private:
    struct State;
    static void loop(const std::shared_ptr<State>& state);
    std::uint64_t hand(std::string text, bool onlyIfMissing);

    std::filesystem::path file_;
    std::shared_ptr<State> state_;
    std::thread thread_;
};

/// `file` renamed beside itself to `settings.json.<why>-20260923-101500`, or empty when it could
/// not be moved. Never replaces anything: a second within the same second gets `-1` on the end.
std::filesystem::path setAside(const std::filesystem::path& file, std::string_view why);

} // namespace takt4::settings
