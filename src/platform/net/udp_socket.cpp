// ============================================================================
// 文件: src/platform/net/udp_socket.cpp
// 模块: UDP 组件内部：套接字选项
// 职责: 路径 MTU、缓冲、端口复用、接收合并和 Windows 的 UDP 连接重置只有这一份。
// ============================================================================

#include "udp_socket.hpp"

#include <cerrno>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mswsock.h>
#ifndef UDP_RECV_MAX_COALESCED_SIZE
#define UDP_RECV_MAX_COALESCED_SIZE 3
#endif
#ifndef UDP_SEND_MSG_SIZE
#define UDP_SEND_MSG_SIZE 2
#endif
#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif
#else
#include <netinet/in.h>
#include <netinet/udp.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace infra::net {
namespace {

#if defined(_WIN32)
std::unexpected<Error> OsFail(const char* what) {
    return Fail(Errc::io_error, what, std::error_code(WSAGetLastError(), std::system_category()));
}

std::unexpected<Error> Unsupported(const char* what) {
    return Fail(Errc::not_supported, what, std::error_code(WSAGetLastError(), std::system_category()));
}
#else
std::unexpected<Error> OsFail(const char* what) {
    return Fail(Errc::io_error, what, std::error_code(errno, std::system_category()));
}

std::unexpected<Error> Unsupported(const char* what) {
    return Fail(Errc::not_supported, what, std::error_code(errno, std::system_category()));
}
#endif

} // namespace

Status PrepareDatagramSocket(std::intptr_t handle, const UdpSocketKnobs& knobs) {
#if defined(_WIN32)
    const SOCKET fd = static_cast<SOCKET>(handle);
    // 第一笔收发之前关掉。否则 ICMP 端口不可达会让下一次接收直接失败。
    BOOL report_reset = FALSE;
    DWORD returned = 0;
    if (WSAIoctl(fd, SIO_UDP_CONNRESET, &report_reset, sizeof(report_reset), nullptr, 0, &returned, nullptr,
                 nullptr) == SOCKET_ERROR) {
        return OsFail("SIO_UDP_CONNRESET");
    }
    // 不设置 IP_DONTFRAGMENT。与 Linux 的 IP_PMTUDISC_DONT 对齐：默认都不置不分片位。
    if (knobs.reuse_port) return Fail(Errc::not_supported, "SO_REUSEPORT");
    if (knobs.receive_buffer_bytes > 0) {
        const int bytes = knobs.receive_buffer_bytes;
        if (setsockopt(fd, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&bytes), sizeof(bytes)) != 0) {
            return OsFail("SO_RCVBUF");
        }
    }
    if (knobs.send_buffer_bytes > 0) {
        const int bytes = knobs.send_buffer_bytes;
        if (setsockopt(fd, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&bytes), sizeof(bytes)) != 0) {
            return OsFail("SO_SNDBUF");
        }
    }
    if (knobs.receive_coalesce) {
        int bytes = static_cast<int>(knobs.coalesced_receive_bytes);
        if (setsockopt(fd, IPPROTO_UDP, UDP_RECV_MAX_COALESCED_SIZE, reinterpret_cast<const char*>(&bytes),
                       sizeof(bytes)) != 0) {
            return Unsupported("UDP_RECV_MAX_COALESCED_SIZE");
        }
    }
    return {};
#else
    const int fd = static_cast<int>(handle);
    const int discover = IP_PMTUDISC_DONT;
    if (setsockopt(fd, IPPROTO_IP, IP_MTU_DISCOVER, &discover, sizeof(discover)) != 0) {
        return OsFail("IP_MTU_DISCOVER");
    }
    if (knobs.reuse_port) {
        const int on = 1;
        if (setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &on, sizeof(on)) != 0) return OsFail("SO_REUSEPORT");
    }
    if (knobs.receive_buffer_bytes > 0 &&
        setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &knobs.receive_buffer_bytes, sizeof(knobs.receive_buffer_bytes)) != 0) {
        return OsFail("SO_RCVBUF");
    }
    if (knobs.send_buffer_bytes > 0 &&
        setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &knobs.send_buffer_bytes, sizeof(knobs.send_buffer_bytes)) != 0) {
        return OsFail("SO_SNDBUF");
    }
    if (knobs.receive_coalesce) {
        const int on = 1;
        if (setsockopt(fd, IPPROTO_UDP, UDP_GRO, &on, sizeof(on)) != 0) return Unsupported("UDP_GRO");
    }
    return {};
#endif
}

Status ProbeCoalesceSupport(std::uint32_t coalesced_receive_bytes) {
#if defined(_WIN32)
    const SOCKET fd = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (fd == INVALID_SOCKET) return OsFail("socket");
    UdpSocketKnobs knobs;
    knobs.receive_coalesce = true;
    knobs.coalesced_receive_bytes = coalesced_receive_bytes;
    Status prepared = PrepareDatagramSocket(static_cast<std::intptr_t>(fd), knobs);
    if (prepared) {
        int segment = 1;
        if (setsockopt(fd, IPPROTO_UDP, UDP_SEND_MSG_SIZE, reinterpret_cast<const char*>(&segment),
                       sizeof(segment)) != 0) {
            prepared = Unsupported("UDP_SEND_MSG_SIZE");
        }
    }
    closesocket(fd);
    return prepared;
#else
    const int fd = ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, IPPROTO_UDP);
    if (fd < 0) return OsFail("socket");
    UdpSocketKnobs knobs;
    knobs.receive_coalesce = true;
    knobs.coalesced_receive_bytes = coalesced_receive_bytes;
    Status prepared = PrepareDatagramSocket(fd, knobs);
    if (prepared) {
        // 探测选项是否存在。真正发送仍用每次 sendmsg 的 cmsg，不把粘性选项留在引擎套接字上。
        const int segment = 1200;
        if (setsockopt(fd, IPPROTO_UDP, UDP_SEGMENT, &segment, sizeof(segment)) != 0) {
            prepared = Unsupported("UDP_SEGMENT");
        }
    }
    ::close(fd);
    return prepared;
#endif
}

} // namespace infra::net
