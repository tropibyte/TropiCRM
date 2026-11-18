// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Tropibyte, Inc.

#include "http/socket.hpp"

#include <cstring>
#include <mutex>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
#endif

#include "util/strutil.hpp"

namespace tcrm::net {
namespace {

#ifdef _WIN32
int close_socket(socket_t s) {
    return ::closesocket(static_cast<SOCKET>(s));
}
#else
int close_socket(socket_t s) {
    return ::close(s);
}
#endif

std::string addr_to_string(const sockaddr* sa) {
    char host[INET6_ADDRSTRLEN] = {};
    int port = 0;
    if (sa->sa_family == AF_INET) {
        const auto* in = reinterpret_cast<const sockaddr_in*>(sa);
        inet_ntop(AF_INET, &in->sin_addr, host, sizeof host);
        port = ntohs(in->sin_port);
    } else if (sa->sa_family == AF_INET6) {
        const auto* in6 = reinterpret_cast<const sockaddr_in6*>(sa);
        inet_ntop(AF_INET6, &in6->sin6_addr, host, sizeof host);
        port = ntohs(in6->sin6_port);
    } else {
        return "unknown";
    }
    return std::string(host) + ":" + std::to_string(port);
}

bool public_ipv4(const uint8_t* b) {
    const uint32_t a = (uint32_t{b[0]} << 24) | (uint32_t{b[1]} << 16) | (uint32_t{b[2]} << 8) | b[3];
    auto in = [a](uint32_t net, int bits) { return (a >> (32 - bits)) == (net >> (32 - bits)); };
    return !(in(0x00000000, 8) ||    // "this network"
             in(0x0A000000, 8) ||    // 10/8 private
             in(0x64400000, 10) ||   // 100.64/10 carrier-grade NAT
             in(0x7F000000, 8) ||    // loopback
             in(0xA9FE0000, 16) ||   // 169.254/16 link-local, cloud metadata
             in(0xAC100000, 12) ||   // 172.16/12 private
             in(0xC0000000, 24) ||   // 192.0.0/24 protocol assignments
             in(0xC0000200, 24) ||   // 192.0.2/24 documentation
             in(0xC0A80000, 16) ||   // 192.168/16 private
             in(0xC6120000, 15) ||   // 198.18/15 benchmarking
             in(0xC6336400, 24) ||   // 198.51.100/24 documentation
             in(0xCB007100, 24) ||   // 203.0.113/24 documentation
             in(0xE0000000, 3));     // 224/4 multicast, 240/4 reserved, broadcast
}

bool public_ipv6(const uint8_t* b) {
    auto zero = [b](int from, int to) {
        for (int i = from; i < to; ++i) {
            if (b[i] != 0) return false;
        }
        return true;
    };
    // IPv4-mapped (::ffff:a.b.c.d) and IPv4-compatible (::a.b.c.d) forms.
    // This also covers :: and ::1, whose embedded 0.0.0.0 and 0.0.0.1 fall
    // in 0.0.0.0/8.
    if (zero(0, 10) && ((b[10] == 0xFF && b[11] == 0xFF) || (b[10] == 0 && b[11] == 0))) {
        return public_ipv4(b + 12);
    }
    // NAT64 (64:ff9b::/96) embeds an IPv4 address; 64:ff9b:1::/48 is local.
    if (b[0] == 0x00 && b[1] == 0x64 && b[2] == 0xFF && b[3] == 0x9B) {
        return zero(4, 12) && public_ipv4(b + 12);
    }
    // 6to4 (2002::/16) embeds an IPv4 address.
    if (b[0] == 0x20 && b[1] == 0x02) return public_ipv4(b + 2);
    // Teredo (2001::/32) and documentation (2001:db8::/32).
    if (b[0] == 0x20 && b[1] == 0x01 && ((b[2] == 0 && b[3] == 0) || (b[2] == 0x0D && b[3] == 0xB8))) return false;
    // Only global unicast (2000::/3) is public; this excludes unique-local
    // fc00::/7, link-local fe80::/10, multicast ff00::/8 and the rest.
    return (b[0] & 0xE0) == 0x20;
}

bool public_address(const sockaddr* sa) {
    if (sa->sa_family == AF_INET) {
        return public_ipv4(reinterpret_cast<const uint8_t*>(&reinterpret_cast<const sockaddr_in*>(sa)->sin_addr));
    }
    if (sa->sa_family == AF_INET6) {
        return public_ipv6(reinterpret_cast<const sockaddr_in6*>(sa)->sin6_addr.s6_addr);
    }
    return false;
}

bool set_blocking(socket_t s, bool blocking) {
#ifdef _WIN32
    u_long mode = blocking ? 0 : 1;
    return ioctlsocket(static_cast<SOCKET>(s), FIONBIO, &mode) == 0;
#else
    int flags = fcntl(s, F_GETFL, 0);
    if (flags < 0) return false;
    flags = blocking ? (flags & ~O_NONBLOCK) : (flags | O_NONBLOCK);
    return fcntl(s, F_SETFL, flags) == 0;
#endif
}

}  // namespace

bool initialize() {
#ifdef _WIN32
    static std::once_flag once;
    static bool ok = false;
    std::call_once(once, [] {
        WSADATA data;
        ok = WSAStartup(MAKEWORD(2, 2), &data) == 0;
    });
    return ok;
#else
    return true;
#endif
}

std::string last_error_text() {
#ifdef _WIN32
    return "winsock error " + std::to_string(WSAGetLastError());
#else
    return str::errno_text(errno);
#endif
}

Socket& Socket::operator=(Socket&& other) noexcept {
    if (this != &other) {
        close();
        fd_ = other.fd_;
        other.fd_ = kInvalidSocket;
    }
    return *this;
}

void Socket::close() {
    if (fd_ != kInvalidSocket) {
        close_socket(fd_);
        fd_ = kInvalidSocket;
    }
}

long Socket::recv(char* buf, size_t len) {
#ifdef _WIN32
    const int n = ::recv(static_cast<SOCKET>(fd_), buf, static_cast<int>(len), 0);
    return n == SOCKET_ERROR ? -1 : n;
#else
    while (true) {
        const ssize_t n = ::recv(fd_, buf, len, 0);
        if (n < 0 && errno == EINTR) continue;
        return n < 0 ? -1 : static_cast<long>(n);
    }
#endif
}

bool Socket::send_all(std::string_view data) {
    size_t sent = 0;
    while (sent < data.size()) {
#ifdef _WIN32
        const int n = ::send(static_cast<SOCKET>(fd_), data.data() + sent, static_cast<int>(data.size() - sent), 0);
        if (n == SOCKET_ERROR) return false;
#else
        const ssize_t n = ::send(fd_, data.data() + sent, data.size() - sent, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
#endif
        sent += static_cast<size_t>(n);
    }
    return true;
}

void Socket::shutdown_both() {
    if (!valid()) return;
#ifdef _WIN32
    ::shutdown(static_cast<SOCKET>(fd_), SD_BOTH);
#else
    ::shutdown(fd_, SHUT_RDWR);
#endif
}

bool Socket::set_recv_timeout(int ms) {
#ifdef _WIN32
    DWORD tv = static_cast<DWORD>(ms);
    return setsockopt(static_cast<SOCKET>(fd_), SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tv),
                      sizeof tv) == 0;
#else
    timeval tv{};
    tv.tv_sec = ms / 1000;
    tv.tv_usec = (ms % 1000) * 1000;
    return setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv) == 0;
#endif
}

bool Socket::set_send_timeout(int ms) {
#ifdef _WIN32
    DWORD tv = static_cast<DWORD>(ms);
    return setsockopt(static_cast<SOCKET>(fd_), SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&tv),
                      sizeof tv) == 0;
#else
    timeval tv{};
    tv.tv_sec = ms / 1000;
    tv.tv_usec = (ms % 1000) * 1000;
    return setsockopt(fd_, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv) == 0;
#endif
}

bool Socket::set_nodelay(bool on) {
    int v = on ? 1 : 0;
    return setsockopt(fd_, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&v), sizeof v) == 0;
}

Socket listen_tcp(const std::string& host, int port, int backlog, std::string* error, int* bound_port) {
    initialize();
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_PASSIVE;
    addrinfo* res = nullptr;
    const std::string port_text = std::to_string(port);
    const int rc = getaddrinfo(host.empty() ? nullptr : host.c_str(), port_text.c_str(), &hints, &res);
    if (rc != 0) {
        if (error) *error = std::string("getaddrinfo: ") + gai_strerror(rc);
        return Socket();
    }
    Socket result;
    for (addrinfo* ai = res; ai != nullptr; ai = ai->ai_next) {
        Socket s(static_cast<socket_t>(::socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol)));
        if (!s.valid()) continue;
        int one = 1;
        setsockopt(s.fd(), SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&one), sizeof one);
        if (::bind(s.fd(), ai->ai_addr, static_cast<int>(ai->ai_addrlen)) != 0) continue;
        if (::listen(s.fd(), backlog) != 0) continue;
        result = std::move(s);
        break;
    }
    freeaddrinfo(res);
    if (!result.valid()) {
        if (error) *error = "cannot listen on " + host + ":" + port_text + ": " + last_error_text();
        return result;
    }
    if (bound_port) {
        sockaddr_storage ss{};
        socklen_t len = sizeof ss;
        if (getsockname(result.fd(), reinterpret_cast<sockaddr*>(&ss), &len) == 0) {
            if (ss.ss_family == AF_INET) {
                *bound_port = ntohs(reinterpret_cast<sockaddr_in*>(&ss)->sin_port);
            } else if (ss.ss_family == AF_INET6) {
                *bound_port = ntohs(reinterpret_cast<sockaddr_in6*>(&ss)->sin6_port);
            }
        }
    }
    return result;
}

Socket accept_connection(const Socket& listener, std::string* remote_addr) {
    sockaddr_storage ss{};
    socklen_t len = sizeof ss;
    while (true) {
        const auto fd = ::accept(listener.fd(), reinterpret_cast<sockaddr*>(&ss), &len);
#ifdef _WIN32
        if (fd == INVALID_SOCKET) return Socket();
#else
        if (fd < 0) {
            if (errno == EINTR || errno == ECONNABORTED) continue;
            return Socket();
        }
#endif
        if (remote_addr) *remote_addr = addr_to_string(reinterpret_cast<sockaddr*>(&ss));
        return Socket(static_cast<socket_t>(fd));
    }
}

int wait_readable(const Socket& s, int timeout_ms) {
#ifdef _WIN32
    WSAPOLLFD pfd{};
    pfd.fd = static_cast<SOCKET>(s.fd());
    pfd.events = POLLRDNORM;
    const int r = WSAPoll(&pfd, 1, timeout_ms);
    return r == SOCKET_ERROR ? -1 : r;
#else
    pollfd pfd{};
    pfd.fd = s.fd();
    pfd.events = POLLIN;
    const int r = ::poll(&pfd, 1, timeout_ms);
    if (r < 0 && errno == EINTR) return 0;
    return r;
#endif
}

std::optional<bool> ip_literal_is_public(const std::string& host) {
    sockaddr_in v4{};
    if (inet_pton(AF_INET, host.c_str(), &v4.sin_addr) == 1) {
        v4.sin_family = AF_INET;
        return public_address(reinterpret_cast<const sockaddr*>(&v4));
    }
    sockaddr_in6 v6{};
    if (inet_pton(AF_INET6, host.c_str(), &v6.sin6_addr) == 1) {
        v6.sin6_family = AF_INET6;
        return public_address(reinterpret_cast<const sockaddr*>(&v6));
    }
    return std::nullopt;
}

Socket connect_tcp(const std::string& host, int port, int timeout_ms, std::string* error, bool public_only) {
    initialize();
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* res = nullptr;
    const std::string port_text = std::to_string(port);
    const int rc = getaddrinfo(host.c_str(), port_text.c_str(), &hints, &res);
    if (rc != 0) {
        if (error) *error = std::string("cannot resolve ") + host + ": " + gai_strerror(rc);
        return Socket();
    }
    Socket result;
    bool blocked = false;
    for (addrinfo* ai = res; ai != nullptr; ai = ai->ai_next) {
        if (public_only && !public_address(ai->ai_addr)) {
            blocked = true;
            continue;
        }
        Socket s(static_cast<socket_t>(::socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol)));
        if (!s.valid()) continue;
        set_blocking(s.fd(), false);
        int c = ::connect(s.fd(), ai->ai_addr, static_cast<int>(ai->ai_addrlen));
        bool connected = c == 0;
        if (!connected) {
#ifdef _WIN32
            const bool pending = WSAGetLastError() == WSAEWOULDBLOCK;
#else
            const bool pending = errno == EINPROGRESS;
#endif
            if (pending) {
#ifdef _WIN32
                WSAPOLLFD pfd{};
                pfd.fd = static_cast<SOCKET>(s.fd());
                pfd.events = POLLOUT;
                const int pr = WSAPoll(&pfd, 1, timeout_ms);
#else
                pollfd pfd{};
                pfd.fd = s.fd();
                pfd.events = POLLOUT;
                const int pr = ::poll(&pfd, 1, timeout_ms);
#endif
                if (pr > 0) {
                    int err = 0;
                    socklen_t len = sizeof err;
                    getsockopt(s.fd(), SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&err), &len);
                    connected = err == 0;
                }
            }
        }
        if (!connected) continue;
        set_blocking(s.fd(), true);
        s.set_recv_timeout(timeout_ms);
        s.set_send_timeout(timeout_ms);
        result = std::move(s);
        break;
    }
    freeaddrinfo(res);
    if (!result.valid() && error) {
        *error = blocked ? host + " resolves to a private or reserved address, which isn't allowed"
                         : "cannot connect to " + host + ":" + port_text;
    }
    return result;
}

}  // namespace tcrm::net
