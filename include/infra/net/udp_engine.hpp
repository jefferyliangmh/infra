#pragma once

// ============================================================================
// 文件: include/infra/net/udp_engine.hpp
// 模块: 网络组件：线程亲和的内核 UDP 引擎
// 职责: 在一个线程上驱动最多 8 个未连接的 IPv4 数据报套接字。对端只是地址。
// 设计要点:
//   - 一个引擎独占一个 io_uring 或一个 IOCP。不扩展 TcpEngine，也不共享它的实现。
//   - 接收一次唤醒交付一批数据报。视图只在这次回调期间有效，可以指向同一块缓冲。
//   - 发送取走 Buffer。异步失败带回标记，不关闭套接字。成功不回调。
//   - 所属线程可以登记一个 steady_clock 时刻。到点不带数据报回调一次。
//   - Stop 是唯一可以跨线程调用的操作。
// 线程安全与生命周期: 创建线程在 Run 之前是所属线程。回调与 Run 同线程。
//   回调可以 Send、Bind、SetWakeAt、ClearWake，不可以 Run，也不可以销毁引擎。
//   析构若发现 Run 在别的线程，会先 Stop 并等待 Run 返回。
// ============================================================================

#include "infra/core/buffer.hpp"
#include "infra/core/byte_view.hpp"
#include "infra/core/error.hpp"
#include "infra/net/ipv4_address.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>

namespace infra::net {

// 一个引擎上的套接字槽数。第 9 次 Bind 返回 resource_exhausted。槽位活到析构。
inline constexpr std::uint32_t kMaxSockets = 8;

// 一次接收回调里的一个数据报。视图在回调返回后失效。
struct Datagram final {
    Ipv4Address source{};
    ByteView payload{};
    std::uint32_t slot = 0;
};

using ReceiveHandler = void (*)(void* user, std::span<const Datagram> batch);
using SendErrorHandler = void (*)(void* user, std::uint32_t slot, Ipv4Address destination, std::uint64_t tag,
                                  const Error& error);
using WakeHandler = void (*)(void* user);

// 创建后不可变。选项作用于这个引擎的全部槽。
struct UdpEngineOptions final {
    // IPv4 UDP 载荷上限是 65507。带 IP 选项时内核仍可能拒绝，那是同步或异步的 io_error。
    std::uint32_t max_datagram_bytes = 2048;
    // 0 且 coalesce 打开时，取 64 * max_datagram_bytes。coalesce 关闭时忽略。
    std::uint32_t max_coalesced_recv_bytes = 0;
    // 停在内核里的接收个数。接收缓冲是这个数的两倍。
    std::uint32_t receive_slots = 64;
    // 一次回调最多交出的数据报个数，不是缓冲个数。
    std::uint32_t batch_limit = 64;
    std::uint32_t max_queued_datagrams = 1024;
    std::uint64_t max_queued_bytes = 1024 * 1024;
    // 0 表示不改系统默认。不要求读回的数值与传入值相等。
    int receive_buffer_bytes = 0;
    int send_buffer_bytes = 0;
    // Linux 的 GSO/GRO，Windows 的发送分段和 URO。与 send_zero_copy 不能同时打开。
    bool coalesce = false;
    // Linux 发送零拷贝。通知完成前缓冲仍占用队列额度。Windows 返回 not_supported。
    bool send_zero_copy = false;
    // Linux 的 SO_REUSEPORT。不能和端口 0 一起 Bind。Windows 返回 not_supported。
    bool reuse_port = false;
};

// 用户态观测。内核丢掉的包不在这里。字段可从任意线程读取，不作为同步手段。
struct UdpStats final {
    std::uint64_t datagrams_received = 0;
    std::uint64_t bytes_received = 0;
    std::uint64_t datagrams_sent = 0;
    std::uint64_t bytes_sent = 0;
    std::uint64_t queue_full = 0;
    std::uint64_t datagrams_truncated = 0;
    std::uint64_t datagrams_abandoned = 0;
    std::uint64_t send_errors = 0;
    std::uint64_t callback_exceptions = 0;
    std::uint64_t coalesced_completions = 0;
    std::uint64_t coalesced_datagrams = 0;
    std::uint64_t coalesce_fallbacks = 0;
    std::uint64_t multishot_resubmits = 0;
};

// Bind 的结果。slot 在这个引擎里固定，不能单独关闭或改绑。
struct BoundDatagram final {
    std::uint32_t slot = 0;
    Ipv4Address local{};
};

// 线程亲和的 UDP 引擎。不做 DNS、QUIC、可靠层或采集规约。
class UdpEngine final {
public:
    UdpEngine(const UdpEngine&) = delete;
    UdpEngine& operator=(const UdpEngine&) = delete;
    UdpEngine(UdpEngine&&) = delete;
    UdpEngine& operator=(UdpEngine&&) = delete;

    // 校验容量并创建环或完成端口。失败时不留下环、端口或套接字。
    // 检查顺序：非法参数，平台不支持的选项，分段选项被拒绝，其余系统错误。
    [[nodiscard]] static Result<std::unique_ptr<UdpEngine>> Create(UdpEngineOptions options = {});

    // Run 在别的线程时先 Stop 并等待。回调栈上调用析构会 std::terminate。
    ~UdpEngine();

    // 绑定一个未连接的 IPv4 数据报套接字。端口 0 由系统分配，除非打开了 reuse_port。
    [[nodiscard]] Result<BoundDatagram> Bind(Ipv4Address address);

    // 未设置时不提交接收。数据报留在内核缓冲里，溢出由内核丢弃，接收丢弃计数不增加。
    [[nodiscard]] Status SetReceiveHandler(ReceiveHandler handler, void* user);
    [[nodiscard]] Status SetSendErrorHandler(SendErrorHandler handler, void* user);
    [[nodiscard]] Status SetWakeHandler(WakeHandler handler, void* user);

    // 替换上一个唤醒时刻。等待不能带超时时返回 not_supported，不修改时刻。
    [[nodiscard]] Status SetWakeAt(std::chrono::steady_clock::time_point when);
    // 解除唤醒。非所属线程返回 busy，不修改时刻。
    [[nodiscard]] Status ClearWake();

    // 成功则取走 data。队列满或参数非法时不取走。
    // 空载荷允许，并占用一个排队名额。广播地址不特殊处理。
    [[nodiscard]] Status Send(std::uint32_t slot, Ipv4Address destination, Buffer& data, std::uint64_t tag);

    // 阻塞所属线程，直到 Stop 把已提交操作排空。回调不得重入。
    [[nodiscard]] Status Run();

    // 唯一的跨线程入口。只负责让 Run 返回，不在调用线程上碰套接字。
    void Stop() noexcept;

    [[nodiscard]] UdpStats Stats() const noexcept;

#ifdef INFRA_ENABLE_TEST_HOOKS
    // 进入接收回调时，停在内核里的接收缓冲数。不是公开稳定接口，也不在 Stats 里。
    [[nodiscard]] std::uint64_t TestReceivePosted() const noexcept;
    // 下一次发送完成按这个系统码走异步失败。0 表示不注入。
    void TestInjectAsyncSendError(int system_error) noexcept;
    // 零拷贝通知先按住，用来观察缓冲仍占着队列额度。
    void TestHoldZeroCopyNotifications(bool hold) noexcept;
    void TestReleaseZeroCopyNotifications() noexcept;
    [[nodiscard]] std::uint64_t TestZeroCopyHeld() const noexcept;
    // 先把已经收到的数据报留在引擎里，再由另一次唤醒交给回调。测试用来造同一批里的剩余数据报。
    void TestPauseDelivery(bool paused) noexcept;
    [[nodiscard]] std::uint64_t TestReadyDatagrams() const noexcept;
#endif

private:
    struct Impl;
    explicit UdpEngine(std::unique_ptr<Impl> impl) noexcept;

    std::unique_ptr<Impl> impl_;
};

} // namespace infra::net
