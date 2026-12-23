#include "core/settings/keeper.hpp"

#include "core/io/atomic_file.hpp"
#include "core/settings/settings.hpp"

#include <condition_variable>
#include <ctime>
#include <exception>
#include <mutex>
#include <system_error>
#include <utility>

namespace takt4::settings {

namespace {

/// How long the way out waits for a save under way.
constexpr std::chrono::milliseconds kFinishOnExit{2000};

} // namespace

struct Keeper::State {
    struct Job {
        std::uint64_t ticket = 0;
        std::filesystem::path file;
        std::string text;
        bool onlyIfMissing = false;
    };

    std::mutex mutex;
    std::condition_variable wake;
    std::condition_variable done;
    std::optional<Job> next;
    /// What the file holds as far as takt4 knows, and which `keep` that was: a save begun for a
    /// file before is not to speak for the one after it.
    std::optional<std::string> known;
    std::uint64_t generation = 0;
    std::uint64_t asked = 0;
    std::uint64_t finished = 0;
    bool writing = false;
    bool quit = false;
    bool exited = false;
    std::optional<Result> result;
    std::function<bool(std::string_view, const std::filesystem::path&)> writer;
};

std::filesystem::path setAside(const std::filesystem::path& file, std::string_view why) {
    const std::time_t now = std::time(nullptr);
    std::tm local{};
#if defined(_WIN32)
    if (localtime_s(&local, &now) != 0) {
        return {};
    }
#else
    if (localtime_r(&now, &local) == nullptr) {
        return {};
    }
#endif
    char stamp[32] = {};
    if (std::strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", &local) == 0) {
        return {};
    }
    for (int attempt = 0; attempt < 100; ++attempt) {
        std::filesystem::path target = file;
        target += "." + std::string(why) + "-" + stamp +
                  (attempt == 0 ? std::string{} : "-" + std::to_string(attempt));
        std::error_code code;
        if (std::filesystem::exists(target, code) || code) {
            continue;
        }
        std::filesystem::rename(file, target, code);
        // A rename that failed for any reason but the name will fail again under another one.
        return code ? std::filesystem::path{} : target;
    }
    return {};
}

void Keeper::loop(const std::shared_ptr<State>& state) {
    std::unique_lock<std::mutex> lock(state->mutex);
    while (true) {
        state->wake.wait(lock, [&] { return state->next.has_value() || state->quit; });
        if (!state->next) {
            break; // quitting, with nothing left to write
        }
        const State::Job job = *std::exchange(state->next, std::nullopt);
        const std::optional<std::string> known = state->known;
        const std::uint64_t generation = state->generation;
        const auto writer = state->writer;
        state->writing = true;
        lock.unlock();

        // Everything here can block for as long as the file system likes.
        Result out;
        out.ticket = job.ticket;
        out.text = job.text;
        bool left = false;
        try {
            std::string problem;
            const std::optional<std::string> there = io::readFile(job.file, problem);
            if (!there && !problem.empty()) {
                out.problem = problem;
            } else if (there && job.onlyIfMissing) {
                out.ok = true; // left as it is
                left = true;
            } else if (there && *there == job.text) {
                out.ok = true; // as it is to be already
            } else {
                if (there && (!known || *there != *known)) {
                    out.aside = setAside(job.file, "other");
                    if (out.aside.empty()) {
                        out.problem = "another program has changed it, and it could not be moved";
                    }
                }
                if (out.problem.empty()) {
                    out.ok = writer ? writer(job.text, job.file) : saveText(job.text, job.file);
                    if (!out.ok) {
                        out.problem = "it could not be written";
                    }
                }
            }
        } catch (const std::exception& e) {
            out.ok = false;
            out.problem = e.what();
        }
        if (!out.ok && !out.aside.empty()) {
            // **Put back, when nothing took its place**: moved aside for a file that was then not
            // written — a disk full — it left no settings at all under their own name, and the next
            // start was an empty show without a word.
            std::error_code code;
            if (!std::filesystem::exists(job.file, code) && !code) {
                std::filesystem::rename(out.aside, job.file, code);
                if (!code) {
                    out.aside.clear();
                }
            }
        }

        lock.lock();
        state->writing = false;
        if (generation == state->generation) {
            if (left) {
                // Still nothing known of it.
            } else if (out.ok) {
                state->known = job.text;
            } else if (!out.aside.empty()) {
                state->known.reset(); // nothing there now, and nothing to be careful of
            }
            // One put aside before is still to be said, when this one came out before it was.
            if (state->result && out.aside.empty()) {
                out.aside = state->result->aside;
            }
            state->result = std::move(out);
        }
        state->finished = job.ticket;
        state->done.notify_all();
    }
    state->exited = true;
    lock.unlock();
    state->done.notify_all();
}

Keeper::Keeper() : state_(std::make_shared<State>()) {}

Keeper::~Keeper() {
    if (!thread_.joinable()) {
        return;
    }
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

void Keeper::keep(std::filesystem::path file, std::optional<std::string> known) {
    file_ = std::move(file);
    const std::lock_guard<std::mutex> lock(state_->mutex);
    ++state_->generation;
    state_->known = std::move(known);
    state_->result.reset();
    if (state_->next) {
        state_->finished = state_->next->ticket;
        state_->next.reset();
    }
}

std::uint64_t Keeper::save(std::string text) {
    return hand(std::move(text), false);
}

std::uint64_t Keeper::saveIfMissing(std::string text) {
    return hand(std::move(text), true);
}

std::uint64_t Keeper::hand(std::string text, bool onlyIfMissing) {
    if (!thread_.joinable()) {
        // With the first save, so a takt4 that saves nothing has no thread for it.
        thread_ = std::thread([state = state_] { loop(state); });
    }
    std::uint64_t ticket = 0;
    {
        const std::lock_guard<std::mutex> lock(state_->mutex);
        ticket = ++state_->asked;
        state_->next = State::Job{ticket, file_, std::move(text), onlyIfMissing};
    }
    state_->wake.notify_all();
    return ticket;
}

bool Keeper::busy() const {
    const std::lock_guard<std::mutex> lock(state_->mutex);
    return state_->writing || state_->next.has_value();
}

bool Keeper::wait(std::uint64_t ticket, std::chrono::milliseconds limit) {
    std::unique_lock<std::mutex> lock(state_->mutex);
    return state_->done.wait_for(lock, limit, [&] { return state_->finished >= ticket; });
}

std::optional<Keeper::Result> Keeper::result() {
    const std::lock_guard<std::mutex> lock(state_->mutex);
    return std::exchange(state_->result, std::nullopt);
}

void Keeper::setWriter(std::function<bool(std::string_view, const std::filesystem::path&)> writer) {
    const std::lock_guard<std::mutex> lock(state_->mutex);
    state_->writer = std::move(writer);
}

} // namespace takt4::settings
