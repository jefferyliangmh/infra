// ============================================================================
// 文件: src/platform/net/datagram_socket_windows.cpp
// 职责: Windows 上的阻塞 UDP 套接字。这个文件不包含 POSIX 分支。
// ============================================================================

#include "infra/net/datagram_socket.hpp"
#include "network_runtime.hpp"
#include "udp_socket.hpp"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>

#include <cstring>
#include <utility>
#include <vector>

namespace infra::net {
namespace {

std::unexpected<Error> OsFail(const char* what) {
    return Fail(Errc::io_error, what, std::error_code(WSAGetLastError(), std::system_category()));
}

SOCKET Raw(std::intptr_t fd) noexcept { return static_cast<SOCKET>(fd); }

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
    closesocket(Raw(fd_));
    fd_ = -1;
}

Result<DatagramSocket> DatagramSocket::Bind(Ipv4Address address, DatagramOptions options) {
    if (Status ready = EnsureNetworkRuntime(); !ready) return std::unexpected(ready.error());
    const SOCKET fd = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (fd == INVALID_SOCKET) return OsFail("socket");
    UdpSocketKnobs knobs;
    knobs.receive_buffer_bytes = options.receive_buffer_bytes;
    knobs.send_buffer_bytes = options.send_buffer_bytes;
    if (Status prepared = PrepareDatagramSocket(static_cast<std::intptr_t>(fd), knobs); !prepared) {
        const Error error = prepared.error();
        closesocket(fd);
        return std::unexpected(error);
    }
    sockaddr_in local = ToSockaddr(address);
    if (::bind(fd, reinterpret_cast<sockaddr*>(&local), sizeof(local)) != 0) {
        const auto error = OsFail("bind");
        closesocket(fd);
        return error;
    }
    if (options.io_timeout.count() > 0) {
        const DWORD ms = static_cast<DWORD>(options.io_timeout.count());
        if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&ms), sizeof(ms)) != 0 ||
            setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&ms), sizeof(ms)) != 0) {
            const auto error = OsFail("socket timeout");
            closesocket(fd);
            return error;
        }
    }
    return DatagramSocket(static_cast<std::intptr_t>(fd), options);
}

Ipv4Address DatagramSocket::LocalAddress() const {
    sockaddr_in local{};
    int len = sizeof(local);
    if (fd_ < 0 || ::getsockname(Raw(fd_), reinterpret_cast<sockaddr*>(&local), &len) != 0) return {};
    return FromSockaddr(local);
}

Status DatagramSocket::SendTo(Ipv4Address destination, ByteView bytes) const {
    if (fd_ < 0) return Fail(Errc::closed, "datagram socket is closed");
    const sockaddr_in remote = ToSockaddr(destination);
    const int sent = ::sendto(Raw(fd_), reinterpret_cast<const char*>(bytes.data()), static_cast<int>(bytes.size()), 0,
                              reinterpret_cast<const sockaddr*>(&remote), sizeof(remote));
    if (sent == SOCKET_ERROR) return OsFail("sendto");
    if (static_cast<std::size_t>(sent) != bytes.size()) return Fail(Errc::io_error, "short datagram send");
    return {};
}

Result<ReceivedDatagram> DatagramSocket::Receive(MutableByteView bytes) const {
    if (fd_ < 0) return Fail(Errc::closed, "datagram socket is closed");
    sockaddr_in remote{};
    int namelen = sizeof(remote);
    WSABUF buffer{};
    buffer.buf = reinterpret_cast<char*>(bytes.data());
    buffer.len = static_cast<ULONG>(bytes.size());
    DWORD got = 0;
    DWORD flags = 0;
    const int rc = WSARecvFrom(Raw(fd_), &buffer, 1, &got, &flags, reinterpret_cast<sockaddr*>(&remote), &namelen,
                               nullptr, nullptr);
    if (rc == SOCKET_ERROR) {
        const int err = WSAGetLastError();
        if (err == WSAEWOULDBLOCK) return Fail(Errc::busy, "receive would block");
        return Fail(Errc::io_error, "WSARecvFrom", std::error_code(err, std::system_category()));
    }
    if ((flags & MSG_PARTIAL) != 0 || namelen < static_cast<int>(sizeof(sockaddr_in))) {
        return Fail(Errc::io_error, "datagram truncated");
    }
    ReceivedDatagram packet;
    packet.source = FromSockaddr(remote);
    packet.size = got;
    return packet;
}

Status DatagramSocket::SetNonBlocking(bool enabled) const {
    if (fd_ < 0) return Fail(Errc::closed, "datagram socket is closed");
    u_long mode = enabled ? 1u : 0u;
    if (ioctlsocket(Raw(fd_), FIONBIO, &mode) != 0) return OsFail("FIONBIO");
    return {};
}

Result<std::size_t> DatagramSocket::WaitReadable(std::span<DatagramSocket*> sockets, std::span<std::size_t> ready,
                                                 std::chrono::milliseconds timeout) {
    if (sockets.size() > ready.size()) return Fail(Errc::invalid_argument, "ready span is too small");
    std::vector<WSAPOLLFD> polls(sockets.size());
    for (std::size_t i = 0; i < sockets.size(); ++i) {
        polls[i].fd = sockets[i] != nullptr && sockets[i]->fd_ >= 0 ? Raw(sockets[i]->fd_) : INVALID_SOCKET;
        polls[i].events = POLLRDNORM;
    }
    const int waited = WSAPoll(polls.data(), static_cast<ULONG>(polls.size()), static_cast<INT>(timeout.count()));
    if (waited == SOCKET_ERROR) return OsFail("WSAPoll");
    std::size_t count = 0;
    for (std::size_t i = 0; i < polls.size(); ++i) {
        if ((polls[i].revents & POLLRDNORM) != 0) ready[count++] = i;
    }
    return count;
}

} // namespace infra::net
