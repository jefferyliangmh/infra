// ============================================================================
// 文件: src/platform/net/datagram_socket_posix.cpp
// 职责: Linux 上的阻塞 UDP 套接字。这个文件不包含 Windows 分支。
// ============================================================================

#include "infra/net/datagram_socket.hpp"
#include "network_runtime.hpp"
#include "udp_socket.hpp"

#include <cerrno>
#include <cstring>
#include <utility>
#include <vector>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

namespace infra::net {
namespace {

std::unexpected<Error> OsFail(const char* what) {
    return Fail(Errc::io_error, what, std::error_code(errno, std::system_category()));
}

int Raw(std::intptr_t fd) noexcept { return static_cast<int>(fd); }

sockaddr_in ToSockaddr(Ipv4Address address) noexcept {
    sockaddr_in out{};
    out.sin_family = AF_INET;
    out.sin_port = htons(address.port);
    std::memcpy(&out.sin_addr, address.octets, 4);
    return out;
}

Ipv4Address FromSockaddr(const sockaddr_in& address) noexcept {
    Ipv4Address out;
    std::memcpy(out.octets, &address.sin_addr, 4);
    out.port = ntohs(address.sin_port);
    return out;
}

} // namespace

DatagramSocket::DatagramSocket(std::intptr_t fd, DatagramOptions options) noexcept
    : fd_(fd), options_(options) {}

DatagramSocket::~DatagramSocket() { Close(); }

DatagramSocket::DatagramSocket(DatagramSocket&& other) noexcept
    : fd_(std::exchange(other.fd_, -1)), options_(other.options_) {}

DatagramSocket& DatagramSocket::operator=(DatagramSocket&& other) noexcept {
    if (this != &other) {
        Close();
        fd_ = std::exchange(other.fd_, -1);
        options_ = other.options_;
    }
    return *this;
}

void DatagramSocket::Close() noexcept {
    if (fd_ < 0) return;
    ::close(Raw(fd_));
    fd_ = -1;
}

Result<DatagramSocket> DatagramSocket::Bind(Ipv4Address address, DatagramOptions options) {
    if (Status ready = EnsureNetworkRuntime(); !ready) return std::unexpected(ready.error());
    const int fd = ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, IPPROTO_UDP);
    if (fd < 0) return OsFail("socket");
    UdpSocketKnobs knobs;
    knobs.receive_buffer_bytes = options.receive_buffer_bytes;
    knobs.send_buffer_bytes = options.send_buffer_bytes;
    if (Status prepared = PrepareDatagramSocket(fd, knobs); !prepared) {
        const Error error = prepared.error();
        ::close(fd);
        return std::unexpected(error);
    }
    sockaddr_in local = ToSockaddr(address);
    if (::bind(fd, reinterpret_cast<sockaddr*>(&local), sizeof(local)) != 0) {
        const auto error = OsFail("bind");
        ::close(fd);
        return error;
    }
    if (options.io_timeout.count() > 0) {
        timeval tv{};
        tv.tv_sec = static_cast<time_t>(options.io_timeout.count() / 1000);
        tv.tv_usec = static_cast<suseconds_t>((options.io_timeout.count() % 1000) * 1000);
        if (::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) != 0 ||
            ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)) != 0) {
            const auto error = OsFail("socket timeout");
            ::close(fd);
            return error;
        }
    }
    return DatagramSocket(fd, options);
}

Ipv4Address DatagramSocket::LocalAddress() const {
    sockaddr_in local{};
    socklen_t len = sizeof(local);
    if (fd_ < 0 || ::getsockname(Raw(fd_), reinterpret_cast<sockaddr*>(&local), &len) != 0) return {};
    return FromSockaddr(local);
}

Status DatagramSocket::SendTo(Ipv4Address destination, ByteView bytes) const {
    if (fd_ < 0) return Fail(Errc::closed, "datagram socket is closed");
    const sockaddr_in remote = ToSockaddr(destination);
    iovec iov{};
    iov.iov_base = const_cast<std::byte*>(bytes.data());
    iov.iov_len = bytes.size();
    msghdr msg{};
    msg.msg_name = const_cast<sockaddr_in*>(&remote);
    msg.msg_namelen = sizeof(remote);
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    for (;;) {
        const ssize_t sent = ::sendmsg(Raw(fd_), &msg, 0);
        if (sent < 0) {
            if (errno == EINTR) continue;
            return OsFail("sendmsg");
        }
        if (static_cast<std::size_t>(sent) != bytes.size()) return Fail(Errc::io_error, "short datagram send");
        return {};
    }
}

Result<ReceivedDatagram> DatagramSocket::Receive(MutableByteView bytes) const {
    if (fd_ < 0) return Fail(Errc::closed, "datagram socket is closed");
    sockaddr_in remote{};
    iovec iov{};
    iov.iov_base = bytes.data();
    iov.iov_len = bytes.size();
    msghdr msg{};
    msg.msg_name = &remote;
    msg.msg_namelen = sizeof(remote);
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    for (;;) {
        const ssize_t got = ::recvmsg(Raw(fd_), &msg, 0);
        if (got < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) return Fail(Errc::busy, "receive would block");
            return OsFail("recvmsg");
        }
        if ((msg.msg_flags & MSG_TRUNC) != 0 || msg.msg_namelen < sizeof(sockaddr_in)) {
            return Fail(Errc::io_error, "datagram truncated");
        }
        ReceivedDatagram packet;
        packet.source = FromSockaddr(remote);
        packet.size = static_cast<std::size_t>(got);
        return packet;
    }
}

Status DatagramSocket::SetNonBlocking(bool enabled) const {
    if (fd_ < 0) return Fail(Errc::closed, "datagram socket is closed");
    const int flags = ::fcntl(Raw(fd_), F_GETFL, 0);
    if (flags < 0) return OsFail("fcntl");
    const int next = enabled ? (flags | O_NONBLOCK) : (flags & ~O_NONBLOCK);
    if (::fcntl(Raw(fd_), F_SETFL, next) != 0) return OsFail("fcntl");
    return {};
}

Result<std::size_t> DatagramSocket::WaitReadable(std::span<DatagramSocket*> sockets, std::span<std::size_t> ready,
                                                 std::chrono::milliseconds timeout) {
    if (sockets.size() > ready.size()) return Fail(Errc::invalid_argument, "ready span is too small");
    std::vector<pollfd> polls(sockets.size());
    for (std::size_t i = 0; i < sockets.size(); ++i) {
        polls[i].fd = sockets[i] != nullptr && sockets[i]->fd_ >= 0 ? Raw(sockets[i]->fd_) : -1;
        polls[i].events = POLLIN;
    }
    int waited = -1;
    do {
        waited = ::poll(polls.data(), static_cast<nfds_t>(polls.size()), static_cast<int>(timeout.count()));
    } while (waited < 0 && errno == EINTR);
    if (waited < 0) return OsFail("poll");
    std::size_t count = 0;
    for (std::size_t i = 0; i < polls.size(); ++i) {
        if ((polls[i].revents & POLLIN) != 0) ready[count++] = i;
    }
    return count;
}

} // namespace infra::net
