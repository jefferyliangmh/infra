// ============================================================================
// 文件: src/platform/net/peer_socket_posix.cpp
// 职责: Linux 上的阻塞 TCP 对端。这个文件不包含 Windows 分支。
// ============================================================================

#include "infra/net/peer_socket.hpp"
#include "network_runtime.hpp"

#include <cerrno>
#include <cstring>
#include <utility>
#include <vector>

#include <arpa/inet.h>
#include <dirent.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

namespace infra::net {
namespace {

std::unexpected<Error> OsFail(const char* what) {
    return Fail(Errc::io_error, what, std::error_code(errno, std::system_category()));
}

int Raw(std::intptr_t fd) noexcept { return static_cast<int>(fd); }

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

bool Wait(int fd, short events, std::chrono::milliseconds timeout) {
    pollfd wait{};
    wait.fd = fd;
    wait.events = events;
    const int ready = ::poll(&wait, 1, static_cast<int>(timeout.count()));
    return ready > 0;
}

Status Apply(int fd, const PeerOptions& options) {
    int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags < 0 || ::fcntl(fd, F_SETFL, flags & ~O_NONBLOCK) != 0) return OsFail("blocking");
    if (options.io_timeout.count() > 0) {
        timeval tv{};
        tv.tv_sec = static_cast<time_t>(options.io_timeout.count() / 1000);
        tv.tv_usec = static_cast<suseconds_t>((options.io_timeout.count() % 1000) * 1000);
        if (::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) != 0 ||
            ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)) != 0) {
            return OsFail("socket timeout");
        }
    }
    const int nodelay = options.no_delay ? 1 : 0;
    if (::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay)) != 0) return OsFail("TCP_NODELAY");
    if (options.receive_buffer_bytes > 0 &&
        ::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &options.receive_buffer_bytes, sizeof(options.receive_buffer_bytes)) != 0) {
        return OsFail("SO_RCVBUF");
    }
    return {};
}

int Open() { return ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, IPPROTO_TCP); }

} // namespace

Status EnsureNetworkRuntime() { return {}; }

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
    ::close(Raw(fd_));
    fd_ = -1;
}

void PeerSocket::Reset() noexcept {
    if (fd_ < 0) return;
    linger lin{};
    lin.l_onoff = 1;
    lin.l_linger = 0;
    ::setsockopt(Raw(fd_), SOL_SOCKET, SO_LINGER, &lin, sizeof(lin));
    Close();
}

Result<PeerSocket> PeerSocket::Connect(Ipv4Address address, PeerOptions options) {
    if (Status ready = EnsureNetworkRuntime(); !ready) return std::unexpected(ready.error());
    const int fd = Open();
    if (fd < 0) return OsFail("socket");
    const int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags < 0 || ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0) {
        ::close(fd);
        return OsFail("nonblock");
    }
    const sockaddr_in remote = ToSockaddr(address);
    const int connected = ::connect(fd, reinterpret_cast<const sockaddr*>(&remote), sizeof(remote));
    if (connected != 0 && errno != EINPROGRESS) {
        const auto error = OsFail("connect");
        ::close(fd);
        return error;
    }
    if (connected != 0 && !Wait(fd, POLLOUT, options.connect_timeout)) {
        ::close(fd);
        return Fail(Errc::io_error, "connect timed out");
    }
    int err = 0;
    socklen_t len = sizeof(err);
    if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) != 0 || err != 0) {
        if (err != 0) errno = err;
        const auto error = OsFail("connect");
        ::close(fd);
        return error;
    }
    if (Status applied = Apply(fd, options); !applied) {
        const auto error = applied.error();
        ::close(fd);
        return std::unexpected(error);
    }
    return PeerSocket(fd, options);
}

Result<PeerSocket> PeerSocket::Bind(Ipv4Address address) {
    if (Status ready = EnsureNetworkRuntime(); !ready) return std::unexpected(ready.error());
    const int fd = Open();
    if (fd < 0) return OsFail("socket");
    sockaddr_in local = ToSockaddr(address);
    if (address.octets[0] == 0) local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::bind(fd, reinterpret_cast<sockaddr*>(&local), sizeof(local)) != 0) {
        const auto error = OsFail("bind");
        ::close(fd);
        return error;
    }
    return PeerSocket(fd, {});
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
    const int fd = ::accept4(Raw(fd_), nullptr, nullptr, SOCK_CLOEXEC);
    if (fd < 0) return OsFail("accept");
    PeerOptions options = options_;
    options.receive_buffer_bytes = 0;
    if (Status applied = Apply(fd, options); !applied) {
        const auto error = applied.error();
        ::close(fd);
        return std::unexpected(error);
    }
    return PeerSocket(fd, options);
}

Ipv4Address PeerSocket::LocalAddress() const {
    sockaddr_in local{};
    socklen_t len = sizeof(local);
    if (fd_ < 0 || ::getsockname(Raw(fd_), reinterpret_cast<sockaddr*>(&local), &len) != 0) return {};
    return FromSockaddr(local);
}

Status PeerSocket::Send(ByteView bytes) const {
    std::size_t sent = 0;
    while (sent < bytes.size()) {
        const ssize_t n = ::send(Raw(fd_), bytes.data() + sent, bytes.size() - sent, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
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
        const ssize_t n = ::recv(Raw(fd_), bytes.data() + got, bytes.size() - got, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return OsFail("recv");
        }
        if (n == 0) return Fail(Errc::closed, "peer closed");
        got += static_cast<std::size_t>(n);
    }
    return {};
}

Result<std::size_t> PeerSocket::ReceiveSome(MutableByteView bytes) const {
    for (;;) {
        const ssize_t n = ::recv(Raw(fd_), bytes.data(), bytes.size(), 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) return Fail(Errc::busy, "recv");
            return OsFail("recv");
        }
        return static_cast<std::size_t>(n);
    }
}

Status PeerSocket::ShutdownWrite() const {
    if (::shutdown(Raw(fd_), SHUT_WR) != 0) return OsFail("shutdown");
    return {};
}

Status PeerSocket::SetNonBlocking(bool enabled) const {
    const int flags = ::fcntl(Raw(fd_), F_GETFL, 0);
    if (flags < 0) return OsFail("fcntl");
    const int next = enabled ? (flags | O_NONBLOCK) : (flags & ~O_NONBLOCK);
    if (::fcntl(Raw(fd_), F_SETFL, next) != 0) return OsFail("fcntl");
    return {};
}

Status PeerSocket::SetNoDelay(bool enabled) const {
    const int value = enabled ? 1 : 0;
    if (::setsockopt(Raw(fd_), IPPROTO_TCP, TCP_NODELAY, &value, sizeof(value)) != 0) return OsFail("TCP_NODELAY");
    return {};
}

Result<std::size_t> PeerSocket::WaitReadable(std::span<PeerSocket*> sockets, std::span<std::size_t> ready,
                                             std::chrono::milliseconds timeout) {
    std::vector<pollfd> polled(sockets.size());
    for (std::size_t i = 0; i < sockets.size(); ++i) {
        polled[i].fd = sockets[i] != nullptr && *sockets[i] ? Raw(sockets[i]->fd_) : -1;
        polled[i].events = POLLIN;
        polled[i].revents = 0;
    }
    const int count = ::poll(polled.data(), static_cast<nfds_t>(polled.size()), static_cast<int>(timeout.count()));
    if (count < 0) {
        if (errno == EINTR) return std::size_t{0};
        return OsFail("poll");
    }
    std::size_t written = 0;
    for (std::size_t i = 0; i < polled.size() && written < ready.size(); ++i) {
        if ((polled[i].revents & POLLIN) == 0) continue;
        ready[written++] = i;
    }
    return written;
}

int ProcessHandleCount() noexcept {
    DIR* dir = ::opendir("/proc/self/fd");
    if (dir == nullptr) return -1;
    int count = 0;
    while (::readdir(dir) != nullptr) ++count;
    ::closedir(dir);
    return count - 2;
}

ProcessSample SampleProcess() noexcept {
    ProcessSample sample;
    timespec wall{};
    ::clock_gettime(CLOCK_MONOTONIC, &wall);
    sample.wall_ns = static_cast<double>(wall.tv_sec) * 1e9 + static_cast<double>(wall.tv_nsec);
    rusage usage{};
    ::getrusage(RUSAGE_SELF, &usage);
    sample.cpu_ns = (static_cast<double>(usage.ru_utime.tv_sec) + static_cast<double>(usage.ru_stime.tv_sec)) * 1e9 +
                    (static_cast<double>(usage.ru_utime.tv_usec) + static_cast<double>(usage.ru_stime.tv_usec)) * 1e3;
    return sample;
}

} // namespace infra::net
