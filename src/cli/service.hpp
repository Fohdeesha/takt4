#pragma once

// Telling a service manager how takt4-cli is getting on, where one started it.

#include <string_view>

#if defined(__linux__)
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <cstddef>
#include <cstdlib>
#include <cstring>
#endif

namespace takt4::cli {

/// Sends `state` ("READY=1", "STOPPING=1") to the service manager that started this, as systemd's
/// `sd_notify` does: one datagram to the socket it named in NOTIFY_SOCKET, a path or, after an '@',
/// a name in Linux's own namespace. So a unit of `Type=notify` counts as started when the input is
/// open and not before, and what is ordered after it waits for that. Written out here because it is
/// the whole protocol, and libsystemd would be a library to need for it.
///
/// Does nothing where nobody asked, which is everywhere but under systemd. False when nothing was
/// sent: nothing takt4 does hangs on it.
inline bool notifyService(std::string_view state) noexcept {
#if defined(__linux__)
    const char* const name = std::getenv("NOTIFY_SOCKET");
    if (name == nullptr || (name[0] != '/' && name[0] != '@')) {
        return false;
    }
    sockaddr_un to{};
    to.sun_family = AF_UNIX;
    const std::size_t length = std::strlen(name);
    if (length >= sizeof(to.sun_path)) {
        return false;
    }
    std::memcpy(to.sun_path, name, length);
    if (name[0] == '@') {
        to.sun_path[0] = '\0';
    }
    const int out = ::socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (out < 0) {
        return false;
    }
    const auto size = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + length);
    const ssize_t sent = ::sendto(out, state.data(), state.size(), MSG_NOSIGNAL,
                                  reinterpret_cast<const sockaddr*>(&to), size);
    ::close(out);
    return sent == static_cast<ssize_t>(state.size());
#else
    (void)state;
    return false;
#endif
}

} // namespace takt4::cli
