#pragma once

// ============================================================================
// 文件: include/infra/net/tcp_engine.hpp
// 模块: 网络组件：线程亲和的内核 TCP 引擎
// 职责: 在一个线程上驱动有界数量的 TCP 连接，提供监听、接入、主动连接、接收、发送、背压、写半关闭和关闭。
// 设计要点:
//   - 一个引擎独占一个 io_uring 或一个 IOCP。连接、接收缓冲和完成队列不出这个线程。
//   - 读回调看到的 ByteView 只在该次调用期间有效。写路径取走 Buffer 的所有权，满则返回 queue_full 且不取走。
//   - 句柄携带槽位代际。关闭先取消在途操作，等原始完成后再关闭描述符。
//   - Stop 是唯一可以跨线程调用的操作。其余调用在非所属线程上返回 busy。
// 线程安全与生命周期: 创建线程在 Run 之前是所属线程；Run 开始派发完成之前切换到 Run 所在线程。
//   回调与 Run 同线程，可以重入 Write、ShutdownWrite、Close 和 Listen，不得调用 Run，也不得在回调里销毁引擎。
//   接入、连接成功和读回调抛出的异常会被接住，并关闭这次已经产生的连接；异常不逃出 Run。
//   析构若发现 Run 在别的线程，会先 Stop 并等待 Run 返回。
// ============================================================================

#include "infra/core/buffer.hpp"
#include "infra/core/byte_view.hpp"
#include "infra/core/error.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>

namespace infra::net {

// 数值 IPv4。没有 IPv6 字段；增加地址族是以后的 API 变更。port 是主机序。
struct Ipv4Address final {
    std::uint8_t octets[4]{};
    std::uint16_t port = 0;
};

// 创建后不可变。queue_depth 为 0 时使用能覆盖在途接收、发送、accept 和唤醒的最小值。
struct TcpEngineOptions final {
    std::uint32_t max_connections = 1024;
    std::uint32_t read_buffer_bytes = 64 * 1024;
    std::uint32_t max_queued_buffers = 64;
    std::uint64_t max_queued_bytes = 1024 * 1024;
    std::uint32_t accept_batch = 32;
    std::uint32_t queue_depth = 0;
    bool tcp_nodelay = true;
    bool reuse_port = false;
    // 默认关闭，单次 recv 仍是默认路径。打开后 Linux 使用 provided-buffer multishot recv，
    // 槽在读回调返回之后归还；-ENOBUFS 会重新武装。Windows 没有这套行为，Create 返回 not_supported。
    bool provided_multishot_recv = false;
    // 0 表示关闭。非 0 时，连接若这么多毫秒没有收到字节，引擎关闭它，类别是 closed。
    // 所属线程用时间轮登记，并把下一次到期传给 io_uring 或 IOCP 的等待超时。不修改时间轮。
    // 收到字节会重新计时。Linux 内核不支持带超时的 enter 时，Create 返回 not_supported。
    std::uint32_t idle_timeout_ms = 0;
    // 0 表示关闭。非 0 时，引擎还持有未送出的字节、在途发送，或写半关闭还没完成，
    // 并且连续这么多毫秒没有新的发送进展，就关闭连接，类别是 closed。没有待发送数据时不计时。
    // 和空闲超时共用同一只时间轮。Linux 内核不支持带超时的 enter 时，Create 返回 not_supported。
    std::uint32_t write_timeout_ms = 0;
    // 默认关闭，发送仍是普通 send / WSASend。打开后 Linux 使用 SEND_ZC。
    // 数据 CQE 带 IORING_CQE_F_MORE 时，缓冲一直持有到 IORING_CQE_F_NOTIF。
    // 提交成功不表示这次没有拷贝。Windows 没有这套行为，Create 返回 not_supported。
    bool send_zero_copy = false;
    // 默认关闭。打开后 Linux 把本引擎持有的连接放进固定文件表：
    // accept 直接装入表内，不经过进程 fd；主动连接在提交 connect 前装入表并关掉进程 fd。
    // 槽在这条连接的原始收发完成之后才释放。更新失败的槽不再交给下一条连接。
    // 安装或注册失败返回 not_supported 或 permission_denied，不退回普通描述符。Windows 返回 not_supported。
    bool fixed_file_accept = false;
    // 默认关闭。打开后 Linux 用 SQPOLL 创建环。失败返回 not_supported 或 permission_denied，
    // 不降级成普通环。内核不支持 SQPOLL 与非固定描述符混用时，eventfd、监听套接字和连接都装进同一张固定文件表；
    // 这张表注册失败同样返回 not_supported 或 permission_denied，而不是改用普通描述符。Windows 返回 not_supported。
    bool sqpoll = false;
};

// 用户态观测。内核 TCP 计数不在这里。字段都可从任意线程读取，不作为同步手段。
// 计数来自 observability::Counter / Gauge，热路径只做 relaxed 原子加，不分配。
struct TcpStats final {
    std::uint64_t queue_full = 0;
    std::uint64_t dropped_accepts = 0;
    std::uint64_t callback_exceptions = 0;
    std::uint64_t connections = 0;
    // 内核已经交给引擎的接收字节，以及内核已经接受的发送字节。不含还在队列里的未发送字节。
    std::uint64_t bytes_received = 0;
    std::uint64_t bytes_sent = 0;
};

// 连接句柄是值。generation 为 0 表示无效。槽位复用后旧句柄上的操作返回 closed。
class Connection final {
public:
    Connection() = default;

    [[nodiscard]] bool valid() const noexcept { return generation_ != 0; }
    [[nodiscard]] std::uint32_t index() const noexcept { return index_; }
    [[nodiscard]] std::uint32_t generation() const noexcept { return generation_; }

    [[nodiscard]] friend bool operator==(Connection a, Connection b) noexcept {
        return a.index_ == b.index_ && a.generation_ == b.generation_;
    }

private:
    friend class TcpEngine;
    Connection(std::uint32_t index, std::uint32_t generation) noexcept
        : index_(index), generation_(generation) {}

    std::uint32_t index_ = 0;
    std::uint32_t generation_ = 0;
};

using AcceptHandler = void (*)(void* user, Connection connection);
using ConnectHandler = void (*)(void* user, Result<Connection> result);
using ReadHandler = void (*)(void* user, Connection connection, ByteView bytes);
using CloseHandler = void (*)(void* user, Connection connection, const Error& error);

// 线程亲和的 TCP 引擎。不实现 HTTP、TLS、DNS 或用户态拥塞控制。
class TcpEngine final {
public:
    TcpEngine(const TcpEngine&) = delete;
    TcpEngine& operator=(const TcpEngine&) = delete;
    TcpEngine(TcpEngine&&) = delete;
    TcpEngine& operator=(TcpEngine&&) = delete;

    // 校验容量并创建环或完成端口。失败时不留下环、端口或套接字。
    [[nodiscard]] static Result<std::unique_ptr<TcpEngine>> Create(
        TcpEngineOptions options = {});

    // Run 在别的线程时先 Stop 并等待。回调栈上调用析构会 std::terminate。
    ~TcpEngine();

    // 立刻 bind/listen。端口 0 时返回系统分配的端口。接入回调在所属线程上调用。
    [[nodiscard]] Result<Ipv4Address> Listen(
        Ipv4Address address, AcceptHandler handler, void* user);

    // 提交一次连接。结果只通过回调交付，失败回调没有可用句柄。
    [[nodiscard]] Status Connect(
        Ipv4Address address, ConnectHandler handler, void* user);

    // 未设置读回调时不接收。设置之后才会为已打开的连接武装接收。
    [[nodiscard]] Status SetReadHandler(ReadHandler handler, void* user);
    [[nodiscard]] Status SetCloseHandler(CloseHandler handler, void* user);

    // 成功则把 data 移入引擎，调用方得到一个已移走的缓冲。
    // 个数或未发送字节数到达上限时返回 queue_full，data 保持不变。
    // 打开的连接上空缓冲是成功的空操作；已关闭句柄或写方向已关闭时返回 closed，空缓冲也不算成功。
    [[nodiscard]] Status Write(Connection connection, Buffer& data);

    // 关闭写方向并继续接收。已经排队的字节发完后才发出 FIN。
    // 成功只表示请求已被接受，不表示对端已经看到 FIN，也不触发关闭回调。
    // 之后的 Write 返回 closed。可重复调用。全关闭仍使用 Close。
    [[nodiscard]] Status ShutdownWrite(Connection connection);

    // 可重复调用。先取消在途读写，等原始完成后再关闭描述符，并恰好回调一次。
    [[nodiscard]] Status Close(Connection connection);

    // 阻塞所属线程，直到 Stop 把已提交操作排空。回调不得重入。
    [[nodiscard]] Status Run();

    // 唯一的跨线程入口。只负责让 Run 返回，不在调用线程上碰连接。
    void Stop() noexcept;

    [[nodiscard]] TcpStats Stats() const noexcept;

#ifdef INFRA_ENABLE_TEST_HOOKS
    // 测试可见的在途计数。不是公开稳定接口。
    struct TestObservation final {
        std::uint64_t recv_inflight = 0;
        std::uint64_t send_inflight = 0;
        std::uint64_t cancel_completions = 0;
        std::uint64_t io_completions = 0;
        std::uint64_t max_recv_inflight = 0;
        std::uint64_t max_send_inflight = 0;
    };
    [[nodiscard]] TestObservation TestState() const noexcept;
    // 固定这条连接的发送缓冲，让大块写在对端不读时保持在途。不是公开稳定接口。
    [[nodiscard]] Status TestSetSendBuffer(Connection connection, int bytes);
    // Windows 上关闭 SYN 重传。0 表示默认，大约两秒；不重传才会马上失败。
    [[nodiscard]] Status TestArmFastConnectFailure();
#endif

private:
    struct Impl;
    explicit TcpEngine(std::unique_ptr<Impl> impl) noexcept;

    std::unique_ptr<Impl> impl_;
};

} // namespace infra::net
