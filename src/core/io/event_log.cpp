#include "core/io/event_log.hpp"

#include <condition_variable>
#include <cstddef>
#include <ctime>
#include <deque>
#include <exception>
#include <fstream>
#include <ios>
#include <mutex>
#include <system_error>
#include <utility>

namespace takt4::io {

std::string localTime(std::chrono::system_clock::time_point at, LocalTime as) {
    const std::time_t when = std::chrono::system_clock::to_time_t(at);
    std::tm local{};
#if defined(_WIN32)
    if (localtime_s(&local, &when) != 0) {
        return {};
    }
#else
    if (localtime_r(&when, &local) == nullptr) {
        return {};
    }
#endif
    char text[64] = {};
    std::size_t length = 0;
    switch (as) {
    case LocalTime::DateAndTime:
        length = std::strftime(text, sizeof(text), "%Y-%m-%d %H:%M:%S", &local);
        break;
    case LocalTime::Time:
        length = std::strftime(text, sizeof(text), "%H:%M:%S", &local);
        break;
    case LocalTime::Day:
        length = std::strftime(text, sizeof(text), "%d %b", &local);
        break;
    }
    return std::string(text, length);
}

std::filesystem::path EventLog::before() const {
    std::filesystem::path path = file_;
    path.replace_filename(file_.stem());
    path += "-before";
    path += file_.extension();
    return path;
}

bool EventLog::write(bool warning, std::string_view text,
                     std::chrono::system_clock::time_point at) {
    if (!on_ || file_.empty() || text.empty()) {
        return true;
    }
    std::string line = localTime(at, LocalTime::DateAndTime) + (warning ? "  warning  " : "  ");
    for (const char c : text) {
        if (c == '\n') {
            line += " / ";
        } else if (c != '\r') {
            line += c;
        }
    }
    line += '\n';
    std::error_code code;
    const std::uintmax_t size = std::filesystem::file_size(file_, code);
    if (!code && size + line.size() > most_) {
        // Over the one put aside before. A rename that fails leaves the file growing, which is
        // better than losing what it holds.
        std::filesystem::rename(file_, before(), code);
    }
    std::ofstream out(file_, std::ios::binary | std::ios::app);
    out.write(line.data(), static_cast<std::streamsize>(line.size()));
    out.flush();
    return out.good();
}

struct EventLogWriter::State {
    explicit State(std::uintmax_t most) : log(most) {}

    struct Line {
        std::filesystem::path file;
        bool warning = false;
        std::string text;
        std::chrono::system_clock::time_point at;
    };

    std::mutex mutex;
    std::condition_variable wake;
    std::condition_variable done;
    std::deque<Line> waiting;
    std::size_t dropped = 0;
    bool writing = false;
    bool failed = false;
    bool quit = false;
    bool exited = false;
    std::function<bool(bool, std::string_view)> writer;
    /// The thread's alone.
    EventLog log;
};

namespace {

std::string notKept(std::size_t lines) {
    return std::to_string(lines) +
           " lines were not kept: the log could not be written fast enough.";
}

} // namespace

void EventLogWriter::loop(const std::shared_ptr<State>& state) {
    std::unique_lock<std::mutex> lock(state->mutex);
    while (true) {
        state->wake.wait(lock, [&] { return !state->waiting.empty() || state->quit; });
        if (state->waiting.empty()) {
            break; // quitting, with nothing left to write
        }
        const State::Line line = std::move(state->waiting.front());
        state->waiting.pop_front();
        // Those there was no room for came after the last there was, and are said after it.
        const std::size_t dropped =
            state->waiting.empty() ? std::exchange(state->dropped, 0) : std::size_t{0};
        const auto writer = state->writer;
        state->writing = true;
        lock.unlock();

        // This can block for as long as the file system likes.
        bool ok = false;
        try {
            state->log.keepIn(line.file);
            state->log.setOn(true);
            ok = writer ? writer(line.warning, line.text)
                        : state->log.write(line.warning, line.text, line.at);
            if (ok && dropped > 0 && !writer) {
                (void)state->log.write(true, notKept(dropped));
            }
        } catch (const std::exception&) {
            ok = false;
        }

        lock.lock();
        state->writing = false;
        state->failed = state->failed || !ok;
        state->dropped += ok ? 0 : dropped;
        state->done.notify_all();
    }
    state->exited = true;
    lock.unlock();
    state->done.notify_all();
}

EventLogWriter::EventLogWriter(std::uintmax_t most) : state_(std::make_shared<State>(most)) {}

EventLogWriter::~EventLogWriter() {
    if (!thread_.joinable()) {
        return;
    }
    constexpr std::chrono::milliseconds kFinishOnExit{1000};
    bool finished = false;
    {
        std::unique_lock<std::mutex> lock(state_->mutex);
        state_->quit = true;
        state_->wake.notify_all();
        finished = state_->done.wait_for(lock, kFinishOnExit, [this] { return state_->exited; });
    }
    if (finished) {
        thread_.join();
    } else {
        thread_.detach(); // it keeps its own share of the state
    }
}

void EventLogWriter::write(bool warning, std::string_view text,
                           std::chrono::system_clock::time_point at) {
    if (!on_ || file_.empty() || text.empty()) {
        return;
    }
    {
        const std::lock_guard<std::mutex> lock(state_->mutex);
        if (state_->waiting.size() >= kMostWaiting) {
            ++state_->dropped;
            return;
        }
        if (state_->dropped > 0) {
            state_->waiting.push_back(
                State::Line{file_, true, notKept(std::exchange(state_->dropped, 0)), at});
        }
        state_->waiting.push_back(State::Line{file_, warning, std::string(text), at});
    }
    state_->wake.notify_all();
    if (!thread_.joinable()) {
        thread_ = std::thread([state = state_] { loop(state); });
    }
}

bool EventLogWriter::wait(std::chrono::milliseconds limit) {
    std::unique_lock<std::mutex> lock(state_->mutex);
    return state_->done.wait_for(lock, limit,
                                 [this] { return state_->waiting.empty() && !state_->writing; });
}

bool EventLogWriter::failed() {
    const std::lock_guard<std::mutex> lock(state_->mutex);
    return std::exchange(state_->failed, false);
}

void EventLogWriter::setWriter(std::function<bool(bool, std::string_view)> writer) {
    const std::lock_guard<std::mutex> lock(state_->mutex);
    state_->writer = std::move(writer);
}

} // namespace takt4::io
