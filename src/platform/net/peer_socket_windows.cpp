// ============================================================================
// 文件: src/platform/net/peer_socket_windows.cpp
// 职责: Windows 上的阻塞 TCP 对端。这个文件不包含 POSIX 分支。
// ============================================================================

#include "infra/net/peer_socket.hpp"
#include "network_runtime.hpp"

#include <cstring>
#include <mutex>
#include <utility>
#include <vector>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <mstcpip.h>

namespace infra::net {
namespace {

std::unexpected<Error> OsFail(const char* what) {
    return Fail(Errc::io_error, what, std::error_code(WSAGetLastError(), std::system_category()));
}

SOCKET Raw(std::intptr_t fd) noexcept { return static_cast<SOCKET>(static_cast<std::uintptr_t>(fd)); }

std::intptr_t Store(SOCKET fd) noexcept { return static_cast<std::intptr_t>(static_cast<std::uintptr_t>(fd)); }

sockaddr_in ToSockaddr(Ipv4Address address) {
    sockaddr_in out{};
    out.sin_family = AF_INET;
    out.sin_port = htons(address.port);
    std::memcpy(&out.sin_addr.s_addr, address.octets, 4);
    return out;
}

Ipv4Address FromSockaddr(const sockaddr_in& address) {
    Ipv4Address out;
    std::memcpy(out.octets, &address.sin_addr.s_addr, 4);
    out.port = ntohs(address.sin_port);
    return out;
}

bool Wait(SOCKET fd, short events, std::chrono::milliseconds timeout) {
    WSAPOLLFD wait{};
    wait.fd = fd;
    wait.events = events;
    return WSAPoll(&wait, 1, static_cast<INT>(timeout.count())) > 0;
}

Status Apply(SOCKET fd, const PeerOptions& options) {
    u_long blocking = 0;
    if (ioctlsocket(fd, FIONBIO, &blocking) != 0) return OsFail("blocking");
    if (options.io_timeout.count() > 0) {
        const DWORD ms = static_cast<DWORD>(options.io_timeout.count());
        if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&ms), sizeof(ms)) != 0 ||
            setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&ms), sizeof(ms)) != 0) {
            return OsFail("socket timeout");
        }
    }
    const int nodelay = options.no_delay ? 1 : 0;
    if (setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay), sizeof(nodelay)) != 0) {
        return OsFail("TCP_NODELAY");
    }
    if (options.receive_buffer_bytes > 0 &&
        setsockopt(fd, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&options.receive_buffer_bytes),
                   sizeof(options.receive_buffer_bytes)) != 0) {
        return OsFail("SO_RCVBUF");
    }
    return {};
}

SOCKET Open() { return ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP); }

} // namespace

Status EnsureNetworkRuntime() {
    static std::once_flag once;
    static int error = 0;
    std::call_once(once, [] {
        WSADATA data{};
        error = WSAStartup(MAKEWORD(2, 2), &data);
    });
    if (error != 0) return Fail(Errc::io_error, "WSAStartup", std::error_code(error, std::system_category()));
    return {};
}

PeerSocket::PeerSocket(std::intptr_t fd, PeerOptions options) noexcept : fd_(fd), options_(options) {}

PeerSocket::~PeerSocket() { Close(); }

PeerSocket::PeerSocket(PeerSocket&& other) noexcept : fd_(std::exchange(other.fd_, -1)), options_(other.options_) {}

PeerSocket& PeerSocket::operator=(PeerSocket&& other) noexcept {
    if (this != &other) {
        Close();
        fd_ = std::exchange(other.fd_, -1);
        options_ = other.options_;
    }
    return *this;
}

void PeerSocket::Close() noexcept {
    if (fd_ < 0) return;
    closesocket(Raw(fd_));
    fd_ = -1;
}

void PeerSocket::Reset() noexcept {
    if (fd_ < 0) return;
    linger lin{};
    lin.l_onoff = 1;
    lin.l_linger = 0;
    setsockopt(Raw(fd_), SOL_SOCKET, SO_LINGER, reinterpret_cast<const char*>(&lin), sizeof(lin));
    Close();
}

Result<PeerSocket> PeerSocket::Connect(Ipv4Address address, PeerOptions options) {
    if (Status ready = EnsureNetworkRuntime(); !ready) return std::unexpected(ready.error());
    const SOCKET fd = Open();
    if (fd == INVALID_SOCKET) return OsFail("socket");
    u_long nonblock = 1;
    if (ioctlsocket(fd, FIONBIO, &nonblock) != 0) {
        closesocket(fd);
        return OsFail("nonblock");
    }
    const sockaddr_in remote = ToSockaddr(address);
    const int connected = ::connect(fd, reinterpret_cast<const sockaddr*>(&remote), sizeof(remote));
    if (connected != 0 && WSAGetLastError() != WSAEWOULDBLOCK && WSAGetLastError() != WSAEINPROGRESS) {
        const auto error = OsFail("connect");
        closesocket(fd);
        return error;
    }
    if (connected != 0 && !Wait(fd, POLLOUT, options.connect_timeout)) {
        closesocket(fd);
        return Fail(Errc::io_error, "connect timed out");
    }
    int err = 0;
    int len = sizeof(err);
    if (getsockopt(fd, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&err), &len) != 0 || err != 0) {
        const auto error = err != 0
                               ? Fail(Errc::io_error, "connect", std::error_code(err, std::system_category()))
                               : OsFail("connect");
        closesocket(fd);
        return error;
    }
    if (Status applied = Apply(fd, options); !applied) {
        const auto error = applied.error();
        closesocket(fd);
        return std::unexpected(error);
    }
    return PeerSocket(Store(fd), options);
}

Result<PeerSocket> PeerSocket::Bind(Ipv4Address address) {
    if (Status ready = EnsureNetworkRuntime(); !ready) return std::unexpected(ready.error());
    const SOCKET fd = Open();
    if (fd == INVALID_SOCKET) return OsFail("socket");
    sockaddr_in local = ToSockaddr(address);
    if (address.octets[0] == 0) local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::bind(fd, reinterpret_cast<sockaddr*>(&local), sizeof(local)) != 0) {
        const auto error = OsFail("bind");
        closesocket(fd);
        return error;
    }
    return PeerSocket(Store(fd), {});
}

Result<PeerSocket> PeerSocket::Listen(Ipv4Address address, PeerOptions options) {
    auto bound = Bind(address);
    if (!bound) return bound;
    if (::listen(Raw(bound->fd_), SOMAXCONN) != 0) {
        const auto error = OsFail("listen");
        return error;
    }
    bound->options_ = options;
    return bound;
}

Result<PeerSocket> PeerSocket::Accept() const {
    if (fd_ < 0) return Fail(Errc::closed, "listener is closed");
    if (!Wait(Raw(fd_), POLLIN, options_.io_timeout.count() > 0 ? options_.io_timeout : std::chrono::milliseconds(2000))) {
        return Fail(Errc::io_error, "accept timed out");
    }
    const SOCKET fd = ::accept(Raw(fd_), nullptr, nullptr);
    if (fd == INVALID_SOCKET) return OsFail("accept");
    PeerOptions options = options_;
    options.receive_buffer_bytes = 0;
    if (Status applied = Apply(fd, options); !applied) {
        const auto error = applied.error();
        closesocket(fd);
        return std::unexpected(error);
    }
    return PeerSocket(Store(fd), options);
}

Ipv4Address PeerSocket::LocalAddress() const {
    sockaddr_in local{};
    int len = sizeof(local);
    if (fd_ < 0 || getsockname(Raw(fd_), reinterpret_cast<sockaddr*>(&local), &len) != 0) return {};
    return FromSockaddr(local);
}

Status PeerSocket::Send(ByteView bytes) const {
    std::size_t sent = 0;
    while (sent < bytes.size()) {
        const int n = ::send(Raw(fd_), reinterpret_cast<const char*>(bytes.data() + sent),
                             static_cast<int>(bytes.size() - sent), 0);
        if (n == SOCKET_ERROR) {
            if (WSAGetLastError() == WSAEWOULDBLOCK) {
                if (!Wait(Raw(fd_), POLLOUT, options_.io_timeout)) return Fail(Errc::io_error, "send timed out");
                continue;
            }
            return OsFail("send");
        }
        if (n == 0) return Fail(Errc::closed, "send");
        sent += static_cast<std::size_t>(n);
    }
    return {};
}

Status PeerSocket::Receive(MutableByteView bytes) const {
    std::size_t got = 0;
    while (got < bytes.size()) {
        const int n = ::recv(Raw(fd_), reinterpret_cast<char*>(bytes.data() + got), static_cast<int>(bytes.size() - got), 0);
        if (n == SOCKET_ERROR) return OsFail("recv");
        if (n == 0) return Fail(Errc::closed, "peer closed");
        got += static_cast<std::size_t>(n);
    }
    return {};
}

Result<std::size_t> PeerSocket::ReceiveSome(MutableByteView bytes) const {
    const int n = ::recv(Raw(fd_), reinterpret_cast<char*>(bytes.data()), static_cast<int>(bytes.size()), 0);
    if (n == SOCKET_ERROR) {
        if (WSAGetLastError() == WSAEWOULDBLOCK) return Fail(Errc::busy, "recv");
        return OsFail("recv");
    }
    return static_cast<std::size_t>(n);
}

Status PeerSocket::ShutdownWrite() const {
    if (::shutdown(Raw(fd_), SD_SEND) != 0) return OsFail("shutdown");
    return {};
}

Status PeerSocket::SetNonBlocking(bool enabled) const {
    u_long mode = enabled ? 1UL : 0UL;
    if (ioctlsocket(Raw(fd_), FIONBIO, &mode) != 0) return OsFail("nonblock");
    return {};
}

Status PeerSocket::SetNoDelay(bool enabled) const {
    const int value = enabled ? 1 : 0;
    if (setsockopt(Raw(fd_), IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&value), sizeof(value)) != 0) {
        return OsFail("TCP_NODELAY");
    }
    return {};
}

Result<std::size_t> PeerSocket::WaitReadable(std::span<PeerSocket*> sockets, std::span<std::size_t> ready,
                                             std::chrono::milliseconds timeout) {
    std::vector<WSAPOLLFD> polled(sockets.size());
    for (std::size_t i = 0; i < sockets.size(); ++i) {
        polled[i].fd = sockets[i] != nullptr && *sockets[i] ? Raw(sockets[i]->fd_) : INVALID_SOCKET;
        polled[i].events = POLLIN;
        polled[i].revents = 0;
    }
    const int count = WSAPoll(polled.data(), static_cast<ULONG>(polled.size()), static_cast<INT>(timeout.count()));
    if (count == SOCKET_ERROR) return OsFail("poll");
    std::size_t written = 0;
    for (std::size_t i = 0; i < polled.size() && written < ready.size(); ++i) {
        if ((polled[i].revents & POLLIN) == 0) continue;
        ready[written++] = i;
    }
    return written;
}

int ProcessHandleCount() noexcept {
    DWORD count = 0;
    if (!GetProcessHandleCount(GetCurrentProcess(), &count)) return -1;
    return static_cast<int>(count);
}

ProcessSample SampleProcess() noexcept {
    ProcessSample sample;
    LARGE_INTEGER counter{};
    LARGE_INTEGER frequency{};
    QueryPerformanceCounter(&counter);
    QueryPerformanceFrequency(&frequency);
    sample.wall_ns = static_cast<double>(counter.QuadPart) * 1e9 / static_cast<double>(frequency.QuadPart);
    FILETIME created{};
    FILETIME exited{};
    FILETIME kernel{};
    FILETIME user{};
    GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user);
    ULARGE_INTEGER kernel_ticks{};
    ULARGE_INTEGER user_ticks{};
    kernel_ticks.LowPart = kernel.dwLowDateTime;
    kernel_ticks.HighPart = kernel.dwHighDateTime;
    user_ticks.LowPart = user.dwLowDateTime;
    user_ticks.HighPart = user.dwHighDateTime;
    sample.cpu_ns = static_cast<double>(kernel_ticks.QuadPart + user_ticks.QuadPart) * 100.0;
    return sample;
}

} // namespace infra::net
