#pragma once

/// The platform's UDP sockets, spelled the same way on all three.
///
/// Internal to `core`: this is a shim over `<winsock2.h>` and `<sys/socket.h>`, not an
/// abstraction, and it pulls the platform's networking headers into whatever includes it.
/// Nothing outside `core/output` and `core/control` should want it.
///
/// It exists because OSC now goes both ways — `output::OscSender` writes datagrams and
/// `control::OscReceiver` reads them — and the second copy of a reference-counted
/// `WSAStartup` guard is the sort of duplication that is right until one of them is
/// fixed and the other is not.

#include <atomic>
#include <string>

#if defined(_WIN32)
#include <winsock2.h>
// ws2tcpip.h must follow winsock2.h.
#include <ws2tcpip.h>
#pragma comment(lib, "ws2_32.lib")
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#include <cerrno>
#endif

#include "core/sandbox.hpp"

#include <cstdint>
#include <cstring>
#include <stdexcept>

namespace takt4::net {

#if defined(_WIN32)

using Socket = SOCKET;
inline constexpr Socket kInvalidSocket = INVALID_SOCKET;

inline void closeSocket(Socket socket) noexcept {
    ::closesocket(socket);
}

inline int lastSocketError() noexcept {
    return ::WSAGetLastError();
}

/// Winsock has to be started before any socket call and stopped after the last one.
/// Everything holding a socket holds one of these, so the library is up exactly while at
/// least one exists. Windows reference-counts `WSAStartup` itself; the counter here is so
/// that `WSACleanup` is not called while another socket in this process is still open.
class WinsockGuard {
public:
    WinsockGuard() {
        if (count_.fetch_add(1, std::memory_order_acq_rel) == 0) {
            WSADATA data{};
            const int error = ::WSAStartup(MAKEWORD(2, 2), &data);
            if (error != 0) {
                count_.fetch_sub(1, std::memory_order_acq_rel);
                throw std::runtime_error("WSAStartup failed with " + std::to_string(error));
            }
        }
    }
    ~WinsockGuard() {
        if (count_.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            ::WSACleanup();
        }
    }
    /// Copying takes its own reference rather than sharing one.
    WinsockGuard(const WinsockGuard&) : WinsockGuard() {}
    WinsockGuard& operator=(const WinsockGuard&) = delete;

private:
    inline static std::atomic<int> count_{0};
};

#else

using Socket = int;
inline constexpr Socket kInvalidSocket = -1;

inline void closeSocket(Socket socket) noexcept {
    ::close(socket);
}

inline int lastSocketError() noexcept {
    return errno;
}

/// Nothing to start anywhere but Windows.
struct WinsockGuard {};

#endif

/// Makes a fresh datagram socket into one the output thread can send on. A new socket is
/// neither of these, and both used to be claimed of it:
///
/// - **Non-blocking.** A blocking `sendto` waits whenever the socket's send buffer is full — a
///   link slower than the traffic, an adapter that is busy or going away — and on the output
///   thread that wait stops the MIDI clock and every rule until the buffer drains. This way
///   the send fails at once with `WSAEWOULDBLOCK` / `EAGAIN`, the sender counts it, and
///   `sendFailure` calls it "the network is not keeping up". A dropped datagram is a missed
///   cue; a stalled output thread is every cue.
/// - **Allowed to broadcast.** A rig built around a broadcast address is one somebody
///   already has, and a socket refuses to send to one until it is told it may.
///
/// Both are asked for and a refusal is ignored. A platform that will not broadcast still
/// sends unicast perfectly well, and a socket left blocking still sends — it can only stall
/// as it always could.
inline void prepareSender(Socket socket) noexcept {
    const int broadcast = 1;
#if defined(_WIN32)
    u_long nonBlocking = 1;
    ::ioctlsocket(socket, FIONBIO, &nonBlocking);
    ::setsockopt(socket, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&broadcast),
                 sizeof broadcast);
#else
    const int flags = ::fcntl(socket, F_GETFL, 0);
    if (flags >= 0) {
        ::fcntl(socket, F_SETFL, flags | O_NONBLOCK);
    }
    ::setsockopt(socket, SOL_SOCKET, SO_BROADCAST, &broadcast, sizeof broadcast);
#endif
}

/// Makes a fresh socket's port its own alone once it is bound — before the bind. Windows lets a
/// later socket bind 127.0.0.1 on a port another holds on every address, measured: from then on
/// every loopback datagram to the port goes to the later socket, and neither is told. With this
/// (`SO_EXCLUSIVEADDRUSE`) the later bind is refused instead. POSIX sockets are exclusive unless
/// asked otherwise, so there it asks for nothing.
inline void bindExclusively(Socket socket) noexcept {
#if defined(_WIN32)
    const BOOL on = TRUE;
    ::setsockopt(socket, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&on),
                 sizeof on);
#else
    (void)socket;
#endif
}

/// Why a datagram could not be sent, in words an operator can act on, with the code after
/// it for anyone who has to look it up. For the errors a network that is down, unplugged or
/// wrongly addressed gives; anything else is its code.
inline std::string sendFailure(int error) {
    std::string why;
#if defined(_WIN32)
    switch (error) {
    case WSAENETUNREACH:
        why = "the network is unreachable";
        break;
    case WSAEHOSTUNREACH:
        why = "there is no route to that address";
        break;
    case WSAENETDOWN:
        why = "the network is down";
        break;
    case WSAEADDRNOTAVAIL:
        why = "that is not an address this machine can send to";
        break;
    case WSAEACCES:
        why = "not permitted (a broadcast address?)";
        break;
    case WSAENOBUFS:
    case WSAEWOULDBLOCK:
        why = "the network is not keeping up";
        break;
    default:
        why = "error";
        break;
    }
#else
    switch (error) {
    case ENETUNREACH:
        why = "the network is unreachable";
        break;
    case EHOSTUNREACH:
        why = "there is no route to that address";
        break;
    case ENETDOWN:
        why = "the network is down";
        break;
    case EADDRNOTAVAIL:
    // Linux's word for the same thing: a UDP send to a port of 0, or to anything in 0.0.0.0/8
    // other than 0.0.0.0 itself, is refused as an invalid argument (`udp_sendmsg` and
    // `__mkroute_output` in the kernel). The address is the only argument an operator gave.
    case EINVAL:
        why = "that is not an address this machine can send to";
        break;
    case EACCES:
        why = "not permitted (a broadcast address?)";
        break;
    case ENOBUFS:
    case EAGAIN:
        why = "the network is not keeping up";
        break;
    default:
        why = "error";
        break;
    }
#endif
    return why + " (" + std::to_string(error) + ")";
}

/// Why port `port` could not be listened on, in words an operator can act on, with the code
/// after it. The one that matters is the first: another program — a second takt4, Companion,
/// a lighting desk's own OSC input — already has the port, and the fix is to close that or pick
/// another number (2026-09-28: *"if it can't bind the osc port (or any port) it should say so
/// in the UI so it doesn't just silently fail"*).
inline std::string bindFailure(int error, unsigned port) {
    const std::string number = std::to_string(port);
    std::string why;
#if defined(_WIN32)
    switch (error) {
    case WSAEADDRINUSE:
        why = "port " + number + " is in use by another program";
        break;
    case WSAEACCES:
        // A socket bound with SO_EXCLUSIVEADDRUSE by someone else, or a port Windows has set
        // aside for itself (`netsh int ipv4 show excludedportrange`).
        why = "port " + number + " is held exclusively by another program or reserved by Windows";
        break;
    case WSAEADDRNOTAVAIL:
        why = "that is not an address on this machine";
        break;
    default:
        // The system's number only here, where there is no reason to give in words: "in use by
        // another program (10048)" said nothing an operator could use the number for.
        why = "port " + number + " could not be opened (" + std::to_string(error) + ")";
        break;
    }
#else
    switch (error) {
    case EADDRINUSE:
        why = "port " + number + " is in use by another program";
        break;
    case EACCES:
        why = "port " + number + " needs privileges this program has not got";
        break;
    case EADDRNOTAVAIL:
        why = "that is not an address on this machine";
        break;
    default:
        why = "port " + number + " could not be opened (" + std::to_string(error) + ")";
        break;
    }
#endif
    return why;
}

/// Whether the test binaries' sandbox lets a datagram go to `address` — always, outside them.
/// A refusal is counted here. See `sandbox.hpp`: in short, a loopback port a test's own receiver
/// was given, or 0.0.0.1 where the system refuses it, and nothing else. IPv6's loopback is held
/// to the same port rule; every other IPv6 address is off the machine.
inline bool sandboxLets(const sockaddr_storage& address) noexcept {
    if (!sandbox::active()) {
        return true;
    }
    bool allowed = false;
    std::uint16_t port = 0;
    if (address.ss_family == AF_INET) {
        sockaddr_in v4{};
        std::memcpy(&v4, &address, sizeof v4);
        port = ntohs(v4.sin_port);
        allowed = sandbox::allowsSend(ntohl(v4.sin_addr.s_addr), port);
    } else if (address.ss_family == AF_INET6) {
        sockaddr_in6 v6{};
        std::memcpy(&v6, &address, sizeof v6);
        port = ntohs(v6.sin6_port);
        // ::1 is fifteen zero bytes and a one; spelled out, since IN6ADDR_LOOPBACK_INIT is
        // braced differently on every platform.
        unsigned char bytes[16] = {};
        std::memcpy(bytes, &v6.sin6_addr, sizeof bytes);
        bool loopback = bytes[15] == 1;
        for (int i = 0; i < 15 && loopback; ++i) {
            loopback = bytes[i] == 0;
        }
        allowed = loopback && sandbox::allowsSend(0x7F000001u, port);
    }
    if (!allowed) {
        sandbox::refuse(sandbox::Refused::Send, port);
    }
    return allowed;
}

/// "host:port" for an address, numeric, or "?" when it cannot be named. For logs and for
/// a UI that has to say where a message came from.
inline std::string describe(const sockaddr* address, socklen_t length) {
    char host[NI_MAXHOST] = {};
    char service[NI_MAXSERV] = {};
    if (::getnameinfo(address, length, host, sizeof host, service, sizeof service,
                      NI_NUMERICHOST | NI_NUMERICSERV) != 0) {
        return "?";
    }
    return std::string(host) + ":" + service;
}

} // namespace takt4::net
