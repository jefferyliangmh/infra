#pragma once

// ============================================================================
// 文件: include/infra/net/peer_socket.hpp
// 模块: 网络组件：阻塞 TCP 对端
// 职责: 给调用方、测试和基准一个平台无关的阻塞 TCP 对端。
// 设计要点:
//   - 公开接口不出现 SOCKET、文件描述符或 Winsock/POSIX 常量。
//   - 句柄、半关闭、复位、非阻塞轮询和进程描述符计数都在平台源文件里。
//   - 这不是引擎。它不进入 TcpEngine 的所属线程，也不提交 io_uring 或 IOCP。
// 线程安全与生命周期: 一个 PeerSocket 不同时被两个线程使用。移动后原对象为空。
// ============================================================================

#include "infra/core/byte_view.hpp"
#include "infra/core/error.hpp"
#include "infra/net/tcp_engine.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <span>

namespace infra::net {

// 阻塞对端的套接字选项。0 长度的接收缓冲表示不改系统默认。
struct PeerOptions final {
    int receive_buffer_bytes = 0;
    bool no_delay = true;
    std::chrono::milliseconds io_timeout{2000};
    std::chrono::milliseconds connect_timeout{2000};
};

// 进程级采样。wall 是单调时钟，cpu 是本进程用户态加内核态。给基准比较用，不是引擎统计。
struct ProcessSample final {
    double wall_ns = 0;
    double cpu_ns = 0;
};

// 阻塞 TCP 对端。Connect、Listen、Bind 失败时不留下套接字。
class PeerSocket final {
public:
    PeerSocket() noexcept = default;
    ~PeerSocket();

    PeerSocket(PeerSocket&& other) noexcept;
    PeerSocket& operator=(PeerSocket&& other) noexcept;
    PeerSocket(const PeerSocket&) = delete;
    PeerSocket& operator=(const PeerSocket&) = delete;

    [[nodiscard]] explicit operator bool() const noexcept { return fd_ >= 0; }

    [[nodiscard]] static Result<PeerSocket> Connect(Ipv4Address address, PeerOptions options = {});
    [[nodiscard]] static Result<PeerSocket> Listen(Ipv4Address address, PeerOptions options = {});
    // 只绑定，不 listen。用来让对端连接立刻被拒绝。
    [[nodiscard]] static Result<PeerSocket> Bind(Ipv4Address address);

    [[nodiscard]] Result<PeerSocket> Accept() const;
    [[nodiscard]] Ipv4Address LocalAddress() const;

    // 发完或失败。非阻塞时等到可写，等待上限是 io_timeout。
    [[nodiscard]] Status Send(ByteView bytes) const;
    // 收满。对端先关闭时返回 closed。
    [[nodiscard]] Status Receive(MutableByteView bytes) const;
    // 读到一次系统调用的结果。对端关闭是成功的 0。非阻塞且没有数据时返回 busy。
    [[nodiscard]] Result<std::size_t> ReceiveSome(MutableByteView bytes) const;

    [[nodiscard]] Status ShutdownWrite() const;
    // 用 RST 关掉连接。之后对象为空。
    void Reset() noexcept;
    void Close() noexcept;

    [[nodiscard]] Status SetNonBlocking(bool enabled) const;
    [[nodiscard]] Status SetNoDelay(bool enabled) const;

    // ready 写入本次可读套接字的下标。超时且没有可读套接字时个数为 0。
    [[nodiscard]] static Result<std::size_t> WaitReadable(
        std::span<PeerSocket*> sockets, std::span<std::size_t> ready, std::chrono::milliseconds timeout);

private:
    explicit PeerSocket(std::intptr_t fd, PeerOptions options) noexcept;

    std::intptr_t fd_ = -1;
    PeerOptions options_{};
};

// 当前进程打开的描述符或句柄数。失败返回 -1。只比较同一进程里的前后差值。
// Linux 上这次探测自己打开的目录也算在内，所以基线要在同一次调用方式下取得。
[[nodiscard]] int ProcessHandleCount() noexcept;

[[nodiscard]] ProcessSample SampleProcess() noexcept;

} // namespace infra::net
