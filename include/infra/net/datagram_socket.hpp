#pragma once

// ============================================================================
// 文件: include/infra/net/datagram_socket.hpp
// 模块: 网络组件：阻塞 UDP 套接字
// 职责: 给调用方、测试和基准一个平台无关的阻塞数据报套接字。
// 设计要点:
//   - 公开接口不出现 SOCKET、文件描述符或 Winsock/POSIX 常量。
//   - 与 UdpEngine 共用同一套路径 MTU 和「关掉 UDP 连接重置」设置，但不进入引擎的完成环。
//   - 不做监听、接入、半关闭或 TCP_NODELAY。
// 线程安全与生命周期: 一个 DatagramSocket 不同时被两个线程使用。移动后原对象为空。
//   Bind 失败时不留下套接字。
// ============================================================================

#include "infra/core/byte_view.hpp"
#include "infra/core/error.hpp"
#include "infra/net/ipv4_address.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <span>

namespace infra::net {

// 阻塞数据报套接字的选项。0 长度表示不改系统默认。
struct DatagramOptions final {
    int receive_buffer_bytes = 0;
    int send_buffer_bytes = 0;
    std::chrono::milliseconds io_timeout{2000};
};

// Receive 读到的一个数据报。size 是写入 buffer 的字节数。0 是空载荷，不是关闭。
struct ReceivedDatagram final {
    Ipv4Address source{};
    std::size_t size = 0;
};

// 阻塞 UDP 套接字。句柄在实现里是 intptr_t。
class DatagramSocket final {
public:
    DatagramSocket() noexcept = default;
    ~DatagramSocket();

    DatagramSocket(DatagramSocket&& other) noexcept;
    DatagramSocket& operator=(DatagramSocket&& other) noexcept;
    DatagramSocket(const DatagramSocket&) = delete;
    DatagramSocket& operator=(const DatagramSocket&) = delete;

    [[nodiscard]] explicit operator bool() const noexcept { return fd_ >= 0; }

    // 只绑定。失败时不留下套接字。Winsock 初始化走 EnsureNetworkRuntime。
    [[nodiscard]] static Result<DatagramSocket> Bind(Ipv4Address address, DatagramOptions options = {});

    [[nodiscard]] Ipv4Address LocalAddress() const;

    // 发完或失败。数据报要么整包送出，要么一点不送。
    [[nodiscard]] Status SendTo(Ipv4Address destination, ByteView bytes) const;
    // 读到一个数据报。非阻塞且没有数据时返回 busy。缓冲装不下时返回 io_error，不把截断载荷当成成功。
    [[nodiscard]] Result<ReceivedDatagram> Receive(MutableByteView bytes) const;

    void Close() noexcept;

    [[nodiscard]] Status SetNonBlocking(bool enabled) const;

    // ready 写入本次可读套接字的下标。超时且没有可读套接字时个数为 0。
    [[nodiscard]] static Result<std::size_t> WaitReadable(
        std::span<DatagramSocket*> sockets, std::span<std::size_t> ready, std::chrono::milliseconds timeout);

private:
    explicit DatagramSocket(std::intptr_t fd, DatagramOptions options) noexcept;

    std::intptr_t fd_ = -1;
    DatagramOptions options_{};
};

} // namespace infra::net
