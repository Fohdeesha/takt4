#include "core/io/event_log.hpp"

#include <cstddef>
#include <ctime>
#include <fstream>
#include <ios>
#include <system_error>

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

} // namespace takt4::io
