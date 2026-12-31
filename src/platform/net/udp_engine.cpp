// ============================================================================
// 文件: src/platform/net/udp_engine.cpp
// 模块: 网络平台实现：线程亲和 UDP 引擎
// 职责: 用一个 io_uring 或一个 IOCP 驱动最多 8 个未连接的 IPv4 数据报套接字。
// 核心不变量:
//   - 0 字节是一个数据报，不是关闭，也不结束接收。
//   - 进入接收回调之前，停在内核里的接收缓冲已经补回 receive_slots。
//   - 接收缓冲一共两倍 receive_slots。回调持有的那一组不占已补回的名额。
//   - 截断的数据报不进回调。发送分段失败时这一笔改成逐包提交，然后关掉发送分段。
//   - Stop 只投递唤醒。描述符和发送缓冲等到完成或取消完成才释放。
// 平台边界: 提交和完成解析按平台分开。队列、统计、拆包和回调分发是同一份。
//   不引用 TcpEngine 的实现。环布局按内核 ABI 写，因为 C++ 的 io_uring_buf_ring
//   会把缓冲表推到错误偏移，内核读到的地址是 0。
// ============================================================================

#include "infra/net/udp_engine.hpp"
#include "infra/observability/metrics.hpp"
#include "datagram_plan.hpp"
#include "network_runtime.hpp"
#include "udp_socket.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <limits>
#include <mutex>
#include <new>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mswsock.h>
#include <windows.h>
#include <malloc.h>
#ifndef UDP_SEND_MSG_SIZE
#define UDP_SEND_MSG_SIZE 2
#endif
#ifndef UDP_COALESCED_INFO
#define UDP_COALESCED_INFO 3
#endif
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/udp.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <linux/io_uring.h>
#endif

namespace infra::net {
namespace {

constexpr std::uint64_t kGiB = 1024ull * 1024ull * 1024ull;
constexpr std::uint64_t kBufferCap = 256ull * 1024ull * 1024ull;
constexpr std::uint32_t kNoOp = std::numeric_limits<std::uint32_t>::max();

#if defined(_WIN32)
using Socket = SOCKET;
constexpr Socket kInvalidSocket = INVALID_SOCKET;
#else
using Socket = int;
constexpr Socket kInvalidSocket = -1;
#ifndef __NR_io_uring_setup
#define __NR_io_uring_setup 425
#define __NR_io_uring_enter 426
#define __NR_io_uring_register 427
#endif
#endif

void CloseSocket(Socket socket) noexcept {
    if (socket == kInvalidSocket) return;
#if defined(_WIN32)
    closesocket(socket);
#else
    ::close(socket);
#endif
}

int OsErrno() noexcept {
#if defined(_WIN32)
    return WSAGetLastError();
#else
    return errno;
#endif
}

Errc MapOs(int value) noexcept {
#if defined(_WIN32)
    if (value == WSAEMFILE || value == WSAENOBUFS || value == WSA_NOT_ENOUGH_MEMORY) return Errc::resource_exhausted;
    if (value == WSAEACCES) return Errc::permission_denied;
    if (value == WSAEOPNOTSUPP || value == WSAEPROTONOSUPPORT || value == WSAENOPROTOOPT) return Errc::not_supported;
    return Errc::io_error;
#else
    if (value == EMFILE || value == ENFILE || value == ENOMEM || value == ENOBUFS) return Errc::resource_exhausted;
    if (value == EACCES || value == EPERM) return Errc::permission_denied;
    if (value == EOPNOTSUPP || value == ENOTSUP || value == EPROTONOSUPPORT || value == ENOSYS) {
        return Errc::not_supported;
    }
    return Errc::io_error;
#endif
}

Error OsError(const char* what, int value) {
    return Error{MapOs(value), what, std::error_code(value, std::system_category())};
}

std::unexpected<Error> OsFail(const char* what, int value) {
    return std::unexpected(OsError(what, value));
}

bool CoalesceRejected(int value) noexcept {
#if defined(_WIN32)
    if (value == WSAEINVAL || value == WSAEOPNOTSUPP || value == WSAEPROTONOSUPPORT || value == WSAENOPROTOOPT ||
        value == WSAEMSGSIZE || value == WSAEACCES) {
        return true;
    }
#ifdef WSAEPERM
    return value == WSAEPERM;
#else
    return false;
#endif
#else
    return value == EINVAL || value == EOPNOTSUPP || value == ENOTSUP || value == EIO || value == EMSGSIZE ||
           value == EPERM;
#endif
}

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

#if !defined(_WIN32)
unsigned LoadAcquire(unsigned* word) noexcept {
    return std::atomic_ref<unsigned>(*word).load(std::memory_order_acquire);
}

void StoreRelease(unsigned* word, unsigned value) noexcept {
    std::atomic_ref<unsigned>(*word).store(value, std::memory_order_release);
}

// 内核按 io_uring_buf 数组读环。tail 叠在 bufs[0].resv，不能改用会改变偏移的 C++ 结构。
struct Ring {
    int fd = -1;
    unsigned entries = 0;
    unsigned mask = 0;
    unsigned cq_mask = 0;
    unsigned* sq_head = nullptr;
    unsigned* sq_tail = nullptr;
    unsigned* sq_array = nullptr;
    unsigned* sq_flags = nullptr;
    unsigned* cq_head = nullptr;
    unsigned* cq_tail = nullptr;
    io_uring_sqe* sqes = nullptr;
    io_uring_cqe* cqes = nullptr;
    void* sq_map = nullptr;
    void* cq_map = nullptr;
    std::size_t sq_map_sz = 0;
    std::size_t cq_map_sz = 0;
    unsigned local_tail = 0;
    unsigned entered_tail = 0;
    unsigned local_head = 0;
    bool ext_arg = false;

    ~Ring() { Reset(); }

    void Reset() noexcept {
        if (sqes != nullptr && sqes != MAP_FAILED) munmap(sqes, entries * sizeof(io_uring_sqe));
        if (cq_map != nullptr && cq_map != MAP_FAILED && cq_map != sq_map) munmap(cq_map, cq_map_sz);
        if (sq_map != nullptr && sq_map != MAP_FAILED) munmap(sq_map, sq_map_sz);
        if (fd >= 0) ::close(fd);
        fd = -1;
        sqes = nullptr;
        sq_map = nullptr;
        cq_map = nullptr;
    }

    [[nodiscard]] Status Open(std::uint32_t depth, std::uint32_t cq_entries_request) {
        io_uring_params params{};
        params.flags = IORING_SETUP_CLAMP | IORING_SETUP_CQSIZE | IORING_SETUP_COOP_TASKRUN;
        params.cq_entries = cq_entries_request;
        const int setup = static_cast<int>(syscall(__NR_io_uring_setup, depth, &params));
        if (setup < 0) return OsFail("io_uring_setup", errno);
        fd = setup;
        entries = params.sq_entries;
        sq_map_sz = static_cast<std::size_t>(params.sq_off.array) + params.sq_entries * sizeof(unsigned);
        cq_map_sz = static_cast<std::size_t>(params.cq_off.cqes) + params.cq_entries * sizeof(io_uring_cqe);
        if ((params.features & IORING_FEAT_SINGLE_MMAP) != 0) {
            if (cq_map_sz > sq_map_sz) sq_map_sz = cq_map_sz;
            cq_map_sz = sq_map_sz;
        }
        sq_map = mmap(nullptr, sq_map_sz, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, fd, IORING_OFF_SQ_RING);
        if (sq_map == MAP_FAILED) {
            const int err = errno;
            Reset();
            return OsFail("mmap sq", err);
        }
        if ((params.features & IORING_FEAT_SINGLE_MMAP) != 0) {
            cq_map = sq_map;
        } else {
            cq_map = mmap(nullptr, cq_map_sz, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, fd, IORING_OFF_CQ_RING);
            if (cq_map == MAP_FAILED) {
                const int err = errno;
                Reset();
                return OsFail("mmap cq", err);
            }
        }
        sqes = static_cast<io_uring_sqe*>(mmap(nullptr, params.sq_entries * sizeof(io_uring_sqe), PROT_READ | PROT_WRITE,
                                              MAP_SHARED | MAP_POPULATE, fd, IORING_OFF_SQES));
        if (sqes == MAP_FAILED) {
            const int err = errno;
            Reset();
            return OsFail("mmap sqes", err);
        }
        auto word = [](void* base, unsigned offset) {
            return reinterpret_cast<unsigned*>(static_cast<unsigned char*>(base) + offset);
        };
        sq_head = word(sq_map, params.sq_off.head);
        sq_tail = word(sq_map, params.sq_off.tail);
        sq_array = word(sq_map, params.sq_off.array);
        sq_flags = word(sq_map, params.sq_off.flags);
        mask = *word(sq_map, params.sq_off.ring_mask);
        cq_head = word(cq_map, params.cq_off.head);
        cq_tail = word(cq_map, params.cq_off.tail);
        cq_mask = *word(cq_map, params.cq_off.ring_mask);
        cqes = reinterpret_cast<io_uring_cqe*>(static_cast<unsigned char*>(cq_map) + params.cq_off.cqes);
        local_tail = LoadAcquire(sq_tail);
        entered_tail = local_tail;
        local_head = LoadAcquire(cq_head);
        ext_arg = (params.features & IORING_FEAT_EXT_ARG) != 0;
        return {};
    }

    [[nodiscard]] io_uring_sqe* Next() noexcept {
        if (local_tail - LoadAcquire(sq_head) >= entries) return nullptr;
        io_uring_sqe* sqe = &sqes[local_tail & mask];
        std::memset(sqe, 0, sizeof(*sqe));
        return sqe;
    }

    void Commit() noexcept {
        sq_array[local_tail & mask] = local_tail & mask;
        ++local_tail;
        StoreRelease(sq_tail, local_tail);
    }

    [[nodiscard]] unsigned Pending() const noexcept { return local_tail - entered_tail; }

    [[nodiscard]] bool NeedsFlush() const noexcept {
        if (sq_flags == nullptr) return false;
        constexpr unsigned kFlush = IORING_SQ_CQ_OVERFLOW | IORING_SQ_TASKRUN;
        return (LoadAcquire(sq_flags) & kFlush) != 0;
    }

    [[nodiscard]] int Enter(unsigned wait, const __kernel_timespec* timeout) noexcept {
        const unsigned submit = Pending();
        unsigned flags = (wait > 0 || submit > 0 || NeedsFlush()) ? IORING_ENTER_GETEVENTS : 0u;
        io_uring_getevents_arg ext{};
        void* arg = nullptr;
        std::size_t arg_sz = 0;
        if (timeout != nullptr) {
            ext.ts = reinterpret_cast<std::uint64_t>(timeout);
            flags |= IORING_ENTER_EXT_ARG;
            arg = &ext;
            arg_sz = sizeof(ext);
        }
        for (;;) {
            const long rc = syscall(__NR_io_uring_enter, fd, submit, wait, flags, arg, arg_sz);
            if (rc >= 0) {
                entered_tail += static_cast<unsigned>(rc);
                return static_cast<int>(rc);
            }
            if (errno == EINTR) continue;
            return -errno;
        }
    }

    [[nodiscard]] io_uring_cqe* Peek() noexcept {
        if (local_head == LoadAcquire(cq_tail)) return nullptr;
        return &cqes[local_head & cq_mask];
    }

    void Advance() noexcept {
        ++local_head;
        StoreRelease(cq_head, local_head);
    }
};
#endif

struct Tx {
    Buffer bytes;
    Ipv4Address dest{};
    std::uint64_t tag = 0;
    std::uint32_t length = 0;
    bool occupied = false;
    bool inflight = false;
    bool waiting_notif = false;
    bool done = false;
};

struct Ready {
    std::uint16_t buffer = 0;
    std::uint32_t offset = 0;
    std::uint32_t length = 0;
    std::uint32_t slot = 0;
    Ipv4Address source{};
};

enum class OpKind : std::uint8_t { Recv, Send, Cancel, Wake };

struct Op {
#if defined(_WIN32)
    OVERLAPPED overlapped{};
#endif
    OpKind kind = OpKind::Wake;
    bool live = false;
    bool multisegment = false;
    bool notif_ready = false;
    bool cancel_posted = false;
    std::uint32_t slot = 0;
    std::uint32_t index = 0;
    std::uint32_t count = 0;
    std::uint32_t bytes = 0;
    std::uint16_t buffer = 0;
    Socket fd = kInvalidSocket;
#if !defined(_WIN32)
    msghdr msg{};
    iovec iov[detail::kMaxSegments]{};
    sockaddr_in addr{};
    alignas(cmsghdr) char control[128]{};
#else
    WSAMSG msg{};
    WSABUF buffers[detail::kMaxSegments]{};
    sockaddr_in addr{};
    alignas(8) char control[128]{};
    INT addr_len = 0;
    LPFN_WSARECVMSG recvmsg = nullptr;
#endif
};

struct Slot {
    Socket fd = kInvalidSocket;
    bool bound = false;
    bool recv_armed = false;
    Ipv4Address local{};
    std::vector<Tx> tx;
    std::uint32_t head = 0;
    std::uint32_t count = 0;
    std::uint64_t bytes = 0;
    std::uint32_t submitted_round = 0;
    int sticky_segment = -1;
#if !defined(_WIN32)
    msghdr recv_msg{};
    iovec recv_iov{};
    sockaddr_in recv_addr{};
    alignas(cmsghdr) char recv_control[128]{};
    std::uint64_t recv_user = 0;
#else
    LPFN_WSARECVMSG recvmsg = nullptr;
#endif
};

} // namespace

struct UdpEngine::Impl {
    UdpEngineOptions options{};
    std::uint32_t payload_cap = 0;
    std::uint32_t header_bytes = 0;
    std::uint32_t block_bytes = 0;
    bool send_coalesce = false;
    bool multishot = false;
    bool multishot_proven = false;
    bool wait_timeout = true;
    bool draining = false;
    int callback_depth = 0;
    std::uint32_t rr = 0;
    std::uint32_t bound = 0;
    std::uint32_t posted = 0;
    std::uint16_t buf_tail = 0;
    std::uint16_t buf_mask = 0;
    std::uint16_t buf_entries = 0;
    Slot slots[kMaxSockets]{};
    std::vector<Op> ops;
    std::vector<std::uint32_t> free_ops;
    std::vector<std::uint16_t> free_bufs;
    std::vector<std::uint16_t> buf_refs;
    std::vector<Ready> ready;
    std::vector<Ready> handing;
    std::uint32_t ready_head = 0;
    std::uint32_t ready_count = 0;
    std::vector<Datagram> batch;
    std::byte* pool = nullptr;
    void* buf_ring = nullptr;
    ReceiveHandler on_receive = nullptr;
    void* receive_user = nullptr;
    SendErrorHandler on_send_error = nullptr;
    void* send_error_user = nullptr;
    WakeHandler on_wake = nullptr;
    void* wake_user = nullptr;
    std::optional<std::chrono::steady_clock::time_point> wake_at;
    bool wake_fired = false;
    std::atomic<std::thread::id> owner{};
    std::atomic<bool> running{false};
    std::atomic<bool> stop{false};
    std::mutex run_mu;
    std::condition_variable run_cv;
    bool run_active = false;
    infra::observability::Counter stat_received;
    infra::observability::Counter stat_bytes_received;
    infra::observability::Counter stat_sent;
    infra::observability::Counter stat_bytes_sent;
    infra::observability::Counter stat_queue_full;
    infra::observability::Counter stat_truncated;
    infra::observability::Counter stat_abandoned;
    infra::observability::Counter stat_send_errors;
    infra::observability::Counter stat_exceptions;
    infra::observability::Counter stat_coalesced_completions;
    infra::observability::Counter stat_coalesced_datagrams;
    infra::observability::Counter stat_fallbacks;
    infra::observability::Counter stat_resubmits;
    std::atomic<std::uint64_t> hook_posted{0};
    std::atomic<std::uint64_t> hook_ready{0};
    std::atomic<int> hook_inject{0};
    std::atomic<bool> hook_hold_zc{false};
    std::atomic<bool> hook_pause{false};
    std::atomic<std::uint64_t> hook_zc_held{0};
#if defined(_WIN32)
    HANDLE iocp = nullptr;
    std::vector<OVERLAPPED_ENTRY> completion_buf;
    ULONG completion_count = 0;
#else
    Ring ring;
    int event_fd = -1;
    std::uint64_t wake_buf = 0;
    bool wake_armed = false;
#endif
    std::uint32_t inflight = 0;

    ~Impl() { Destroy(); }

    void Destroy() noexcept {
#if !defined(_WIN32)
        if (buf_ring != nullptr && ring.fd >= 0) {
            io_uring_buf_reg reg{};
            reg.ring_addr = reinterpret_cast<std::uint64_t>(buf_ring);
            reg.ring_entries = buf_entries;
            reg.bgid = 1;
            (void)syscall(__NR_io_uring_register, ring.fd, IORING_UNREGISTER_PBUF_RING, &reg, 1);
        }
#endif
        for (auto& slot : slots) CloseSocket(slot.fd);
#if defined(_WIN32)
        if (iocp != nullptr) CloseHandle(iocp);
#else
        if (event_fd >= 0) ::close(event_fd);
        ring.Reset();
#endif
        std::free(buf_ring);
#if defined(_WIN32)
        _aligned_free(pool);
#else
        std::free(pool);
#endif
        pool = nullptr;
        buf_ring = nullptr;
    }

    [[nodiscard]] bool OnOwner() const noexcept {
        return std::this_thread::get_id() == owner.load(std::memory_order_acquire);
    }

    [[nodiscard]] Status Admit() const {
        if (!OnOwner()) return Fail(Errc::busy, "udp engine is owned by another thread");
        return {};
    }

    [[nodiscard]] static Result<std::unique_ptr<Impl>> Open(UdpEngineOptions request) {
        if (request.send_zero_copy && request.coalesce) {
            return Fail(Errc::invalid_argument, "send_zero_copy and coalesce cannot both be set");
        }
        if (request.max_datagram_bytes < 1 || request.max_datagram_bytes > 65507u) {
            return Fail(Errc::invalid_argument, "max_datagram_bytes is out of range");
        }
        if (request.receive_slots < 1 || request.receive_slots > 1024u) {
            return Fail(Errc::invalid_argument, "receive_slots is out of range");
        }
        if (request.batch_limit < 1 || request.batch_limit > 1024u) {
            return Fail(Errc::invalid_argument, "batch_limit is out of range");
        }
        if (request.max_queued_datagrams < 1 || request.max_queued_datagrams > 100000u) {
            return Fail(Errc::invalid_argument, "max_queued_datagrams is out of range");
        }
        if (request.max_queued_bytes < 1 || request.max_queued_bytes > kGiB) {
            return Fail(Errc::invalid_argument, "max_queued_bytes is out of range");
        }
        if (request.receive_buffer_bytes < 0 || request.send_buffer_bytes < 0) {
            return Fail(Errc::invalid_argument, "socket buffer size is negative");
        }
        std::uint32_t payload = request.max_datagram_bytes;
        if (request.coalesce) {
            if (request.max_coalesced_recv_bytes == 0) {
                if (request.max_datagram_bytes > std::numeric_limits<std::uint32_t>::max() / detail::kMaxSegments) {
                    return Fail(Errc::invalid_argument, "coalesced receive size overflow");
                }
                request.max_coalesced_recv_bytes = detail::kMaxSegments * request.max_datagram_bytes;
            }
            if (request.max_coalesced_recv_bytes < request.max_datagram_bytes) {
                return Fail(Errc::invalid_argument, "max_coalesced_recv_bytes is smaller than one datagram");
            }
            payload = request.max_coalesced_recv_bytes;
        }
        const std::uint64_t blocks = 2ull * request.receive_slots;
        if (payload != 0 && blocks > std::numeric_limits<std::uint64_t>::max() / payload) {
            return Fail(Errc::invalid_argument, "receive buffer size overflow");
        }
        if (blocks * payload > kBufferCap) return Fail(Errc::invalid_argument, "receive buffer exceeds 256 MiB");
#if defined(_WIN32)
        if (request.reuse_port || request.send_zero_copy) {
            return Fail(Errc::not_supported, request.send_zero_copy ? "send_zero_copy" : "SO_REUSEPORT");
        }
#endif
        if (request.coalesce) {
            if (Status probed = ProbeCoalesceSupport(payload); !probed) return std::unexpected(probed.error());
        }

        auto impl = std::unique_ptr<Impl>();
        try {
            impl.reset(new Impl());
            impl->options = request;
            impl->payload_cap = payload;
            impl->send_coalesce = request.coalesce;
            impl->owner.store(std::this_thread::get_id(), std::memory_order_release);
#if !defined(_WIN32)
            impl->header_bytes = static_cast<std::uint32_t>(sizeof(io_uring_recvmsg_out) + sizeof(sockaddr_in) +
                                                           CMSG_SPACE(sizeof(std::uint16_t)));
#else
            impl->header_bytes = 0;
#endif
            impl->block_bytes = impl->header_bytes + payload;
            const std::uint32_t buffers = request.receive_slots * 2u;
            const std::uint64_t bytes = static_cast<std::uint64_t>(buffers) * impl->block_bytes;
            if (impl->block_bytes != 0 && bytes / impl->block_bytes != buffers) {
                return Fail(Errc::invalid_argument, "receive buffer size overflow");
            }
            const std::uint32_t depth = std::max<std::uint32_t>(256u, buffers + kMaxSockets * detail::kMaxSegments + 64u);
            if (Status opened = impl->OpenPlatform(depth); !opened) return std::unexpected(opened.error());
#if !defined(_WIN32)
            impl->wait_timeout = impl->ring.ext_arg;
            if (request.send_zero_copy) {
                if (Status zc = impl->ProbeZeroCopy(); !zc) return std::unexpected(zc.error());
            }
#endif
            impl->ops.resize(depth);
            impl->free_ops.reserve(depth);
            for (std::uint32_t i = depth; i > 0; --i) impl->free_ops.push_back(i - 1);
            impl->buf_refs.assign(buffers, 0);
            impl->free_bufs.reserve(buffers);
            impl->ready.resize(static_cast<std::size_t>(request.receive_slots) * detail::kMaxSegments);
            impl->handing.resize(request.batch_limit);
            impl->batch.resize(request.batch_limit);
            for (auto& slot : impl->slots) {
                slot.tx.resize(request.max_queued_datagrams);
            }
            const std::size_t pool_bytes = static_cast<std::size_t>((bytes + 4095u) & ~4095u);
#if defined(_WIN32)
            void* memory = _aligned_malloc(pool_bytes, 4096);
#else
            void* memory = std::aligned_alloc(4096, pool_bytes);
#endif
            if (memory == nullptr) return Fail(Errc::out_of_memory, "receive buffers");
            impl->pool = static_cast<std::byte*>(memory);
            std::memset(impl->pool, 0, static_cast<std::size_t>(bytes));
#if !defined(_WIN32)
            if (Status buffers_ready = impl->SetupBuffers(); !buffers_ready) {
                impl->multishot = false;
            }
#endif
            for (std::uint32_t i = 0; i < buffers; ++i) impl->free_bufs.push_back(static_cast<std::uint16_t>(i));
            impl->posted = 0;
            impl->hook_posted.store(0, std::memory_order_relaxed);
        } catch (const std::bad_alloc&) {
            return Fail(Errc::out_of_memory, "udp engine");
        }
        return impl;
    }

    [[nodiscard]] Status OpenPlatform(std::uint32_t depth) {
#if defined(_WIN32)
        iocp = CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0, 1);
        if (iocp == nullptr) return OsFail("CreateIoCompletionPort", OsErrno());
        completion_buf.resize(std::max<std::uint32_t>(depth, options.receive_slots + 64u));
        wait_timeout = true;
        return {};
#else
        event_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
        if (event_fd < 0) return OsFail("eventfd", errno);
        const std::uint32_t cq = depth * 2u;
        return ring.Open(depth, cq);
#endif
    }

#if !defined(_WIN32)
    [[nodiscard]] Status ProbeZeroCopy() {
        const std::size_t bytes = sizeof(io_uring_probe) + sizeof(io_uring_probe_op) * IORING_OP_LAST;
        auto* probe = static_cast<io_uring_probe*>(std::calloc(1, bytes));
        if (probe == nullptr) return Fail(Errc::out_of_memory, "io_uring probe");
        probe->last_op = IORING_OP_LAST;
        probe->ops_len = IORING_OP_LAST;
        const int rc = static_cast<int>(syscall(__NR_io_uring_register, ring.fd, IORING_REGISTER_PROBE, probe,
                                                 IORING_OP_LAST));
        const bool supported = rc >= 0 && IORING_OP_SENDMSG_ZC < probe->ops_len &&
                               (probe->ops[IORING_OP_SENDMSG_ZC].flags & IO_URING_OP_SUPPORTED) != 0;
        std::free(probe);
        if (!supported) return Fail(Errc::not_supported, "IORING_OP_SENDMSG_ZC");
        return {};
    }

    [[nodiscard]] Status SetupBuffers() {
        const unsigned entries = std::bit_ceil(std::max(2u, options.receive_slots));
        const std::size_t ring_bytes = static_cast<std::size_t>(entries) * sizeof(io_uring_buf);
        void* memory = std::aligned_alloc(4096, (ring_bytes + 4095u) & ~4095u);
        if (memory == nullptr) {
            return Fail(Errc::out_of_memory, "provided buffer ring");
        }
        std::memset(memory, 0, static_cast<std::size_t>(entries) * sizeof(io_uring_buf));
        io_uring_buf_reg reg{};
        reg.ring_addr = reinterpret_cast<std::uint64_t>(memory);
        reg.ring_entries = entries;
        reg.bgid = 1;
        const long rc = syscall(__NR_io_uring_register, ring.fd, IORING_REGISTER_PBUF_RING, &reg, 1);
        if (rc < 0) {
            std::free(memory);
            return OsFail("provided buffer ring", errno);
        }
        buf_ring = memory;
        buf_entries = static_cast<std::uint16_t>(entries);
        buf_mask = static_cast<std::uint16_t>(entries - 1);
        buf_tail = 0;
        multishot = true;
        return {};
    }

    void Publish(std::uint16_t bid) noexcept {
        auto* bufs = static_cast<io_uring_buf*>(buf_ring);
        io_uring_buf* slot = &bufs[buf_tail & buf_mask];
        slot->addr = reinterpret_cast<std::uint64_t>(pool + static_cast<std::size_t>(bid) * block_bytes);
        slot->len = block_bytes;
        slot->bid = bid;
        const auto next = static_cast<std::uint16_t>(buf_tail + 1);
        std::atomic_ref<std::uint16_t>(bufs[0].resv).store(next, std::memory_order_release);
        buf_tail = next;
    }
#endif

    [[nodiscard]] std::uint32_t AllocOp() noexcept {
        if (free_ops.empty()) return kNoOp;
        const std::uint32_t index = free_ops.back();
        free_ops.pop_back();
        ops[index] = Op{};
        ops[index].live = true;
        return index;
    }

    void ReleaseOp(std::uint32_t index) noexcept {
        if (index >= ops.size() || !ops[index].live) return;
        ops[index].live = false;
        free_ops.push_back(index);
    }

    [[nodiscard]] std::byte* Block(std::uint16_t bid) noexcept {
        return pool + static_cast<std::size_t>(bid) * block_bytes;
    }

    void NotePosted(std::uint32_t value) noexcept { hook_posted.store(value, std::memory_order_relaxed); }

    void FreeBuffer(std::uint16_t bid) noexcept {
        if (buf_refs[bid] != 0) return;
        free_bufs.push_back(bid);
    }

    void Hold(std::uint16_t bid, std::uint16_t refs) noexcept { buf_refs[bid] = refs; }

    void ReleasePiece(std::uint16_t bid) noexcept {
        if (buf_refs[bid] == 0) return;
        if (--buf_refs[bid] == 0) FreeBuffer(bid);
    }

    void PushReady(const Ready& item) noexcept {
        if (ready_count >= ready.size()) {
            stat_truncated.Increment();
            ReleasePiece(item.buffer);
            return;
        }
        const std::uint32_t index = (ready_head + ready_count) % static_cast<std::uint32_t>(ready.size());
        ready[index] = item;
        ++ready_count;
        hook_ready.store(ready_count, std::memory_order_relaxed);
    }

    [[nodiscard]] bool PopReady(Ready& item) noexcept {
        if (ready_count == 0) return false;
        item = ready[ready_head];
        ready_head = (ready_head + 1) % static_cast<std::uint32_t>(ready.size());
        --ready_count;
        hook_ready.store(ready_count, std::memory_order_relaxed);
        return true;
    }

    void AbandonReady() noexcept {
        Ready item;
        while (PopReady(item)) {
            stat_abandoned.Increment();
            ReleasePiece(item.buffer);
        }
    }

    void AcceptPieces(std::uint32_t slot, std::uint16_t bid, Ipv4Address source, const detail::SplitResult& split,
                      std::uint32_t payload_base) noexcept {
        if (split.truncated || split.count == 0) {
            stat_truncated.Increment();
            FreeBuffer(bid);
            return;
        }
        Hold(bid, static_cast<std::uint16_t>(split.count));
        if (split.count > 1) {
            stat_coalesced_completions.Increment();
            stat_coalesced_datagrams.Increment(split.count);
        }
        for (std::uint32_t i = 0; i < split.count; ++i) {
            Ready item;
            item.buffer = bid;
            item.offset = payload_base + split.pieces[i].offset;
            item.length = split.pieces[i].length;
            item.slot = slot;
            item.source = source;
            PushReady(item);
        }
    }

#if !defined(_WIN32)
    void ParseMultishot(std::uint32_t slot, std::uint16_t bid, int res) noexcept {
        auto* base = Block(bid);
        const auto header = static_cast<int>(sizeof(io_uring_recvmsg_out));
        if (res < header) {
            stat_truncated.Increment();
            FreeBuffer(bid);
            return;
        }
        const auto* out = reinterpret_cast<const io_uring_recvmsg_out*>(base);
        const auto name_bytes = static_cast<std::uint32_t>(sizeof(sockaddr_in));
        const auto control_bytes = static_cast<std::uint32_t>(CMSG_SPACE(sizeof(std::uint16_t)));
        const std::size_t payload_at = sizeof(io_uring_recvmsg_out) + name_bytes + control_bytes;
        if (payload_at > block_bytes || out->payloadlen > payload_cap) {
            stat_truncated.Increment();
            FreeBuffer(bid);
            return;
        }
        Ipv4Address source{};
        if (out->namelen >= name_bytes) {
            sockaddr_in addr{};
            std::memcpy(&addr, base + sizeof(io_uring_recvmsg_out), sizeof(addr));
            source = FromSockaddr(addr);
        }
        std::uint32_t segments[detail::kMaxSegments];
        std::uint32_t segment_count = 0;
        const std::uint32_t* segment_ptr = nullptr;
        bool gro_bad = false;
        if (out->controllen >= sizeof(cmsghdr)) {
            msghdr view{};
            view.msg_control = base + sizeof(io_uring_recvmsg_out) + name_bytes;
            view.msg_controllen = out->controllen;
            for (cmsghdr* cmsg = CMSG_FIRSTHDR(&view); cmsg != nullptr; cmsg = CMSG_NXTHDR(&view, cmsg)) {
                if (cmsg->cmsg_level == SOL_UDP && cmsg->cmsg_type == UDP_GRO &&
                    cmsg->cmsg_len >= CMSG_LEN(sizeof(std::uint16_t))) {
                    std::uint16_t segment = 0;
                    std::memcpy(&segment, CMSG_DATA(cmsg), sizeof(segment));
                    if (!detail::ExpandGro(out->payloadlen, segment, segments, segment_count)) gro_bad = true;
                    else segment_ptr = segments;
                    break;
                }
            }
        }
        if (gro_bad) {
            stat_truncated.Increment();
            FreeBuffer(bid);
            return;
        }
        const auto split = detail::SplitInbound(out->namelen, out->payloadlen, (out->flags & MSG_TRUNC) != 0, 0,
                                                payload_cap, segment_ptr, segment_count);
        AcceptPieces(slot, bid, source, split, header_bytes);
    }

    void ParseSingle(std::uint32_t slot, std::uint16_t bid, Op& op, int res) noexcept {
        const bool truncated = res < 0 || (op.msg.msg_flags & MSG_TRUNC) != 0 ||
                               op.msg.msg_namelen < sizeof(sockaddr_in) ||
                               static_cast<std::uint32_t>(res) > payload_cap;
        if (truncated) {
            stat_truncated.Increment();
            FreeBuffer(bid);
            return;
        }
        std::uint32_t segments[detail::kMaxSegments];
        std::uint32_t segment_count = 0;
        const std::uint32_t* segment_ptr = nullptr;
        bool gro_bad = false;
        if (options.coalesce && op.msg.msg_controllen >= sizeof(cmsghdr)) {
            for (cmsghdr* cmsg = CMSG_FIRSTHDR(&op.msg); cmsg != nullptr; cmsg = CMSG_NXTHDR(&op.msg, cmsg)) {
                if (cmsg->cmsg_level == SOL_UDP && cmsg->cmsg_type == UDP_GRO &&
                    cmsg->cmsg_len >= CMSG_LEN(sizeof(std::uint16_t))) {
                    std::uint16_t segment = 0;
                    std::memcpy(&segment, CMSG_DATA(cmsg), sizeof(segment));
                    if (!detail::ExpandGro(static_cast<std::uint32_t>(res), segment, segments, segment_count)) {
                        gro_bad = true;
                    } else {
                        segment_ptr = segments;
                    }
                    break;
                }
            }
        }
        if (gro_bad) {
            stat_truncated.Increment();
            FreeBuffer(bid);
            return;
        }
        const auto split = detail::SplitInbound(static_cast<std::uint32_t>(op.msg.msg_namelen),
                                                static_cast<std::uint32_t>(res), false,
                                                static_cast<std::uint32_t>(res), payload_cap, segment_ptr,
                                                segment_count);
        AcceptPieces(slot, bid, FromSockaddr(op.addr), split, 0);
    }
#endif

    void TopUp() noexcept {
        while (posted < options.receive_slots && !free_bufs.empty() && on_receive != nullptr && bound > 0) {
            const std::uint16_t bid = free_bufs.back();
            free_bufs.pop_back();
#if !defined(_WIN32)
            if (multishot) {
                Publish(bid);
                ++posted;
                NotePosted(posted);
            } else if (!PostSingleRecv(bid)) {
                free_bufs.push_back(bid);
                break;
            }
#else
            if (!PostSingleRecv(bid)) {
                free_bufs.push_back(bid);
                break;
            }
#endif
        }
    }

    [[nodiscard]] int NextSlot() noexcept {
        for (std::uint32_t n = 0; n < kMaxSockets; ++n) {
            const std::uint32_t index = (rr + n) % kMaxSockets;
            if (slots[index].bound) {
                rr = (index + 1) % kMaxSockets;
                return static_cast<int>(index);
            }
        }
        return -1;
    }

#if !defined(_WIN32)
    [[nodiscard]] bool PostSingleRecv(std::uint16_t bid) noexcept {
        const int slot_index = NextSlot();
        if (slot_index < 0) return false;
        const std::uint32_t op_index = AllocOp();
        if (op_index == kNoOp) return false;
        io_uring_sqe* sqe = ring.Next();
        if (sqe == nullptr) {
            ReleaseOp(op_index);
            return false;
        }
        Slot& slot = slots[slot_index];
        Op& op = ops[op_index];
        op.kind = OpKind::Recv;
        op.slot = static_cast<std::uint32_t>(slot_index);
        op.buffer = bid;
        op.fd = slot.fd;
        op.addr = sockaddr_in{};
        op.iov[0].iov_base = Block(bid);
        op.iov[0].iov_len = payload_cap;
        std::memset(&op.msg, 0, sizeof(op.msg));
        std::memset(op.control, 0, sizeof(op.control));
        op.msg.msg_name = &op.addr;
        op.msg.msg_namelen = sizeof(op.addr);
        op.msg.msg_iov = op.iov;
        op.msg.msg_iovlen = 1;
        if (options.coalesce) {
            op.msg.msg_control = op.control;
            op.msg.msg_controllen = CMSG_SPACE(sizeof(std::uint16_t));
        }
        sqe->opcode = IORING_OP_RECVMSG;
        sqe->fd = slot.fd;
        sqe->addr = reinterpret_cast<std::uint64_t>(&op.msg);
        sqe->len = 1;
        sqe->user_data = op_index;
        ring.Commit();
        ++posted;
        ++inflight;
        NotePosted(posted);
        return true;
    }

    void ArmMultishot(std::uint32_t slot_index) noexcept {
        Slot& slot = slots[slot_index];
        if (!multishot || slot.recv_armed || !slot.bound || on_receive == nullptr || draining) return;
        const std::uint32_t op_index = AllocOp();
        if (op_index == kNoOp) return;
        io_uring_sqe* sqe = ring.Next();
        if (sqe == nullptr) {
            ReleaseOp(op_index);
            return;
        }
        Op& op = ops[op_index];
        op.kind = OpKind::Recv;
        op.slot = slot_index;
        op.buffer = static_cast<std::uint16_t>(0xFFFF);
        op.fd = slot.fd;
        std::memset(&slot.recv_msg, 0, sizeof(slot.recv_msg));
        std::memset(slot.recv_control, 0, sizeof(slot.recv_control));
        slot.recv_iov.iov_base = nullptr;
        slot.recv_iov.iov_len = 0;
        slot.recv_msg.msg_name = &slot.recv_addr;
        slot.recv_msg.msg_namelen = sizeof(slot.recv_addr);
        slot.recv_msg.msg_iov = &slot.recv_iov;
        slot.recv_msg.msg_iovlen = 1;
        slot.recv_msg.msg_control = slot.recv_control;
        slot.recv_msg.msg_controllen = CMSG_SPACE(sizeof(std::uint16_t));
        sqe->opcode = IORING_OP_RECVMSG;
        sqe->fd = slot.fd;
        sqe->addr = reinterpret_cast<std::uint64_t>(&slot.recv_msg);
        sqe->len = 0;
        sqe->ioprio = IORING_RECV_MULTISHOT;
        sqe->flags = IOSQE_BUFFER_SELECT;
        sqe->buf_group = 1;
        sqe->user_data = op_index;
        ring.Commit();
        slot.recv_armed = true;
        slot.recv_user = op_index;
        ++inflight;
    }

    void ArmWake() noexcept {
        if (wake_armed || event_fd < 0) return;
        const std::uint32_t op_index = AllocOp();
        if (op_index == kNoOp) return;
        io_uring_sqe* sqe = ring.Next();
        if (sqe == nullptr) {
            ReleaseOp(op_index);
            return;
        }
        ops[op_index].kind = OpKind::Wake;
        sqe->opcode = IORING_OP_READ;
        sqe->fd = event_fd;
        sqe->addr = reinterpret_cast<std::uint64_t>(&wake_buf);
        sqe->len = sizeof(wake_buf);
        sqe->user_data = op_index;
        ring.Commit();
        wake_armed = true;
        ++inflight;
    }

    void Wake() noexcept {
        const std::uint64_t one = 1;
        if (event_fd >= 0) (void)::write(event_fd, &one, sizeof(one));
    }
#else
    [[nodiscard]] bool EnsureRecvMsg(Slot& slot) noexcept {
        if (slot.recvmsg != nullptr) return true;
        GUID id = WSAID_WSARECVMSG;
        DWORD bytes = 0;
        LPFN_WSARECVMSG function = nullptr;
        if (WSAIoctl(slot.fd, SIO_GET_EXTENSION_FUNCTION_POINTER, &id, sizeof(id), &function, sizeof(function), &bytes,
                     nullptr, nullptr) != 0 ||
            function == nullptr) {
            return false;
        }
        slot.recvmsg = function;
        return true;
    }

    [[nodiscard]] bool PostSingleRecv(std::uint16_t bid) noexcept {
        const int slot_index = NextSlot();
        if (slot_index < 0) return false;
        Slot& slot = slots[static_cast<std::uint32_t>(slot_index)];
        if (!EnsureRecvMsg(slot)) return false;
        const std::uint32_t op_index = AllocOp();
        if (op_index == kNoOp) return false;
        Op& op = ops[op_index];
        op.kind = OpKind::Recv;
        op.slot = static_cast<std::uint32_t>(slot_index);
        op.buffer = bid;
        op.fd = slot.fd;
        op.addr = sockaddr_in{};
        op.addr_len = sizeof(op.addr);
        op.buffers[0].buf = reinterpret_cast<char*>(Block(bid));
        op.buffers[0].len = payload_cap;
        std::memset(&op.msg, 0, sizeof(op.msg));
        std::memset(op.control, 0, sizeof(op.control));
        op.msg.name = reinterpret_cast<sockaddr*>(&op.addr);
        op.msg.namelen = sizeof(op.addr);
        op.msg.lpBuffers = op.buffers;
        op.msg.dwBufferCount = 1;
        if (options.coalesce) {
            op.msg.Control.buf = op.control;
            op.msg.Control.len = sizeof(op.control);
        }
        const int rc = slot.recvmsg(slot.fd, &op.msg, nullptr, &op.overlapped, nullptr);
        if (rc == SOCKET_ERROR && WSAGetLastError() != WSA_IO_PENDING) {
            ReleaseOp(op_index);
            return false;
        }
        ++posted;
        ++inflight;
        NotePosted(posted);
        return true;
    }

    void ParseWindows(std::uint32_t slot, std::uint16_t bid, Op& op, int res) noexcept {
        const bool truncated = (op.msg.dwFlags & MSG_PARTIAL) != 0 || op.msg.namelen < static_cast<INT>(sizeof(sockaddr_in)) ||
                               static_cast<std::uint32_t>(res) > payload_cap;
        if (truncated) {
            stat_truncated.Increment();
            FreeBuffer(bid);
            return;
        }
        std::uint32_t segments[detail::kMaxSegments];
        std::uint32_t segment_count = 0;
        const std::uint32_t* segment_ptr = nullptr;
        bool gro_bad = false;
        if (options.coalesce && op.msg.Control.len >= sizeof(WSACMSGHDR)) {
            for (WSACMSGHDR* cmsg = WSA_CMSG_FIRSTHDR(&op.msg); cmsg != nullptr; cmsg = WSA_CMSG_NXTHDR(&op.msg, cmsg)) {
                if (cmsg->cmsg_level == IPPROTO_UDP && cmsg->cmsg_type == UDP_COALESCED_INFO &&
                    cmsg->cmsg_len >= WSA_CMSG_LEN(sizeof(DWORD))) {
                    DWORD segment = 0;
                    std::memcpy(&segment, WSA_CMSG_DATA(cmsg), sizeof(segment));
                    if (!detail::ExpandGro(static_cast<std::uint32_t>(res), static_cast<std::uint32_t>(segment),
                                           segments, segment_count)) {
                        gro_bad = true;
                    } else {
                        segment_ptr = segments;
                    }
                    break;
                }
            }
        }
        if (gro_bad) {
            stat_truncated.Increment();
            FreeBuffer(bid);
            return;
        }
        const auto split =
            detail::SplitInbound(static_cast<std::uint32_t>(op.msg.namelen), static_cast<std::uint32_t>(res), false,
                                 static_cast<std::uint32_t>(res), payload_cap, segment_ptr, segment_count);
        AcceptPieces(slot, bid, FromSockaddr(op.addr), split, 0);
    }

    void FinishRecv(Op& op, int res) noexcept {
        const std::uint32_t op_index = static_cast<std::uint32_t>(&op - ops.data());
        if (posted > 0) --posted;
        if (inflight > 0) --inflight;
        NotePosted(posted);
        if (!draining && on_receive != nullptr && res >= 0) ParseWindows(op.slot, op.buffer, op, res);
        else FreeBuffer(op.buffer);
        ReleaseOp(op_index);
    }

    void Reap() noexcept {
        for (ULONG index = 0; index < completion_count; ++index) {
            const OVERLAPPED_ENTRY& entry = completion_buf[index];
            if (entry.lpOverlapped == nullptr) continue;
            auto* op = reinterpret_cast<Op*>(entry.lpOverlapped);
            if (op == nullptr || !op->live) continue;
            DWORD bytes = 0;
            int res = 0;
            if (!GetOverlappedResult(reinterpret_cast<HANDLE>(op->fd), &op->overlapped, &bytes, FALSE)) {
                res = -static_cast<int>(GetLastError());
            } else {
                res = static_cast<int>(bytes);
            }
            if (op->kind == OpKind::Recv) FinishRecv(*op, res);
            else if (op->kind == OpKind::Send) OnSend(*op, res, 0);
        }
        completion_count = 0;
    }

    [[nodiscard]] int Wait(bool block) noexcept {
        DWORD timeout = INFINITE;
        if (!block) {
            timeout = 0;
        } else if (!stop.load(std::memory_order_acquire) && wake_at.has_value()) {
            const auto now = std::chrono::steady_clock::now();
            if (now >= *wake_at) {
                timeout = 0;
            } else {
                const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(*wake_at - now).count();
                auto milliseconds = (ns + 999999) / 1000000;
                if (milliseconds < 1) milliseconds = 1;
                if (milliseconds > 0xFFFFFFFE) milliseconds = 0xFFFFFFFE;
                timeout = static_cast<DWORD>(milliseconds);
            }
        }
        ULONG removed = 0;
        const BOOL ok = GetQueuedCompletionStatusEx(iocp, completion_buf.data(),
                                                    static_cast<ULONG>(completion_buf.size()), &removed, timeout, FALSE);
        if (!ok) {
            completion_count = 0;
            const DWORD err = GetLastError();
            if (err == WAIT_TIMEOUT) return 0;
            return -static_cast<int>(err);
        }
        completion_count = removed;
        return static_cast<int>(removed);
    }

    void CancelRecvs() noexcept {
        for (auto& op : ops) {
            if (!op.live || op.kind != OpKind::Recv || op.cancel_posted) continue;
            if (CancelIoEx(reinterpret_cast<HANDLE>(op.fd), &op.overlapped) != 0 || GetLastError() == ERROR_NOT_FOUND) {
                op.cancel_posted = true;
            }
        }
    }

    void Wake() noexcept {
        if (iocp != nullptr) PostQueuedCompletionStatus(iocp, 0, 0, nullptr);
    }
#endif

    void ArmAllRecv() noexcept {
        if (on_receive == nullptr || draining) return;
#if !defined(_WIN32)
        if (multishot) {
            for (std::uint32_t i = 0; i < kMaxSockets; ++i) ArmMultishot(i);
        }
#endif
        TopUp();
    }

    [[nodiscard]] Tx* At(Slot& slot, std::uint32_t index) noexcept {
        return &slot.tx[index % slot.tx.size()];
    }

    void PopDone(Slot& slot) noexcept {
        const std::uint32_t cap = static_cast<std::uint32_t>(slot.tx.size());
        while (slot.count > 0 && slot.tx[slot.head].done) {
            slot.tx[slot.head] = Tx{};
            slot.head = (slot.head + 1) % cap;
            --slot.count;
        }
    }

    void FinishSend(std::uint32_t slot_index, std::uint32_t index, std::uint32_t count, bool release_bytes) noexcept {
        Slot& slot = slots[slot_index];
        const std::uint32_t cap = static_cast<std::uint32_t>(slot.tx.size());
        for (std::uint32_t n = 0; n < count; ++n) {
            Tx& item = *At(slot, index + n);
            item.inflight = false;
            if (release_bytes) {
                if (slot.bytes >= item.length) slot.bytes -= item.length;
                else slot.bytes = 0;
                item.bytes = Buffer{};
                item.waiting_notif = false;
                item.done = true;
            }
        }
        PopDone(slot);
        (void)cap;
    }

    void FailSend(std::uint32_t slot_index, std::uint32_t index, std::uint32_t count, int err) noexcept {
        FinishSend(slot_index, index, count, true);
        stat_send_errors.Increment(count);
        if (on_send_error == nullptr || draining) return;
        for (std::uint32_t n = 0; n < count; ++n) {
            // 缓冲已经释放。标记和地址要在释放前取走，所以这里重新不允许。调用方在 Finish 之前保存。
            (void)n;
            (void)err;
        }
    }

    struct SentMeta {
        Ipv4Address dest{};
        std::uint64_t tag = 0;
    };

    void FailSendItems(std::uint32_t slot_index, std::uint32_t index, std::uint32_t count, int err) noexcept {
        Slot& slot = slots[slot_index];
        if (count > detail::kMaxSegments) count = detail::kMaxSegments;
        SentMeta meta[detail::kMaxSegments];
        for (std::uint32_t n = 0; n < count; ++n) {
            Tx& item = *At(slot, index + n);
            meta[n].dest = item.dest;
            meta[n].tag = item.tag;
        }
        FinishSend(slot_index, index, count, true);
        stat_send_errors.Increment(count);
        if (on_send_error == nullptr) return;
        ++callback_depth;
        for (std::uint32_t n = 0; n < count; ++n) {
            try {
                on_send_error(send_error_user, slot_index, meta[n].dest, meta[n].tag, OsError("send", err));
            } catch (...) {
                stat_exceptions.Increment();
            }
        }
        --callback_depth;
    }

    void FallbackGroup(std::uint32_t slot_index, std::uint32_t index, std::uint32_t count) noexcept {
        Slot& slot = slots[slot_index];
        for (std::uint32_t n = 0; n < count; ++n) At(slot, index + n)->inflight = false;
        send_coalesce = false;
        stat_fallbacks.Increment();
    }

    void SubmitSends(bool capped) noexcept {
        if (draining && stop.load(std::memory_order_acquire) && callback_depth > 0) return;
        for (std::uint32_t s = 0; s < kMaxSockets; ++s) {
            Slot& slot = slots[s];
            if (!slot.bound) continue;
            while (slot.count > 0 && (!capped || slot.submitted_round < detail::kMaxSegments)) {
                const std::uint32_t cap = static_cast<std::uint32_t>(slot.tx.size());
                std::uint32_t index = slot.head;
                std::uint32_t seen = 0;
                while (seen < slot.count) {
                    const Tx& item = slot.tx[index];
                    if (item.occupied && !item.inflight && !item.done && !item.waiting_notif) break;
                    index = (index + 1) % cap;
                    ++seen;
                }
                if (seen == slot.count) break;
                detail::OutboundDatagram view[detail::kMaxSegments];
                std::uint32_t available = 0;
                std::uint32_t cursor = index;
                while (available < detail::kMaxSegments && available < slot.count - seen) {
                    const Tx& item = slot.tx[cursor];
                    if (!item.occupied || item.inflight || item.done || item.waiting_notif) break;
                    view[available].destination = item.dest;
                    view[available].length = item.length;
                    view[available].slot = s;
                    ++available;
                    cursor = (cursor + 1) % cap;
                }
                if (available == 0) break;
                const std::uint32_t room = capped ? detail::kMaxSegments - slot.submitted_round : available;
                if (room == 0) break;
                auto group = detail::PlanSendGroup(view, std::min(available, room), send_coalesce);
                if (group.count == 0) break;
                if (!PostSend(s, index, group)) return;
                slot.submitted_round += group.count;
            }
        }
    }

    [[nodiscard]] bool PostSend(std::uint32_t slot_index, std::uint32_t index, detail::SendGroup group) noexcept {
        const std::uint32_t op_index = AllocOp();
        if (op_index == kNoOp) return false;
#if defined(_WIN32)
        Slot& slot = slots[slot_index];
        const int segment = group.segmented ? static_cast<int>(group.segment_size) : 0;
        if (slot.sticky_segment != segment) {
            const DWORD value = static_cast<DWORD>(segment);
            if (setsockopt(slot.fd, IPPROTO_UDP, UDP_SEND_MSG_SIZE, reinterpret_cast<const char*>(&value),
                           sizeof(value)) != 0) {
                const int err = WSAGetLastError();
                ReleaseOp(op_index);
                if (group.segmented && CoalesceRejected(err)) {
                    FallbackGroup(slot_index, index, group.count);
                    return true;
                }
                FailSendItems(slot_index, index, group.count, err);
                return true;
            }
            slot.sticky_segment = segment;
        }
        Op& op = ops[op_index];
        op.kind = OpKind::Send;
        op.slot = slot_index;
        op.index = index;
        op.count = group.count;
        op.multisegment = group.segmented;
        op.fd = slot.fd;
        std::memset(&op.msg, 0, sizeof(op.msg));
        const std::uint32_t cap = static_cast<std::uint32_t>(slot.tx.size());
        op.addr = ToSockaddr(slot.tx[index % cap].dest);
        std::uint32_t bytes = 0;
        static char empty_datagram = 0;
        for (std::uint32_t n = 0; n < group.count; ++n) {
            Tx& item = slot.tx[(index + n) % cap];
            item.inflight = true;
            op.buffers[n].buf =
                item.length == 0 ? &empty_datagram : reinterpret_cast<char*>(item.bytes.MutableView().data());
            op.buffers[n].len = item.length;
            bytes += item.length;
        }
        op.bytes = bytes;
        op.msg.name = reinterpret_cast<sockaddr*>(&op.addr);
        op.msg.namelen = sizeof(op.addr);
        op.msg.lpBuffers = op.buffers;
        op.msg.dwBufferCount = group.count;
        DWORD sent = 0;
        const int rc = WSASendMsg(slot.fd, &op.msg, 0, &sent, &op.overlapped, nullptr);
        if (rc == SOCKET_ERROR && WSAGetLastError() != WSA_IO_PENDING) {
            const int err = WSAGetLastError();
            for (std::uint32_t n = 0; n < group.count; ++n) slot.tx[(index + n) % cap].inflight = false;
            ReleaseOp(op_index);
            if (group.segmented && CoalesceRejected(err)) {
                FallbackGroup(slot_index, index, group.count);
                return true;
            }
            FailSendItems(slot_index, index, group.count, err);
            return true;
        }
        ++inflight;
        return true;
#else
        io_uring_sqe* sqe = ring.Next();
        if (sqe == nullptr) {
            ReleaseOp(op_index);
            return false;
        }
        Slot& slot = slots[slot_index];
        Op& op = ops[op_index];
        op.kind = OpKind::Send;
        op.slot = slot_index;
        op.index = index;
        op.count = group.count;
        op.multisegment = group.segmented;
        op.fd = slot.fd;
        std::memset(&op.msg, 0, sizeof(op.msg));
        std::memset(op.control, 0, sizeof(op.control));
        std::uint32_t bytes = 0;
        const std::uint32_t cap = static_cast<std::uint32_t>(slot.tx.size());
        op.addr = ToSockaddr(slot.tx[index % cap].dest);
        for (std::uint32_t n = 0; n < group.count; ++n) {
            Tx& item = slot.tx[(index + n) % cap];
            item.inflight = true;
            op.iov[n].iov_base = item.bytes.Empty() ? nullptr : item.bytes.MutableView().data();
            op.iov[n].iov_len = item.length;
            bytes += item.length;
        }
        op.bytes = bytes;
        op.msg.msg_name = &op.addr;
        op.msg.msg_namelen = sizeof(op.addr);
        op.msg.msg_iov = op.iov;
        op.msg.msg_iovlen = group.count;
        if (group.segmented) {
            auto* cmsg = reinterpret_cast<cmsghdr*>(op.control);
            cmsg->cmsg_len = CMSG_LEN(sizeof(std::uint16_t));
            cmsg->cmsg_level = SOL_UDP;
            cmsg->cmsg_type = UDP_SEGMENT;
            const auto segment = static_cast<std::uint16_t>(group.segment_size);
            std::memcpy(CMSG_DATA(cmsg), &segment, sizeof(segment));
            op.msg.msg_control = op.control;
            op.msg.msg_controllen = CMSG_SPACE(sizeof(std::uint16_t));
        }
        sqe->opcode = options.send_zero_copy ? IORING_OP_SENDMSG_ZC : IORING_OP_SENDMSG;
        sqe->fd = slot.fd;
        sqe->addr = reinterpret_cast<std::uint64_t>(&op.msg);
        sqe->len = 1;
        sqe->user_data = op_index;
        ring.Commit();
        ++inflight;
        return true;
#endif
    }

    void OnSend(Op& op, int res, unsigned flags) noexcept {
        const std::uint32_t op_index = static_cast<std::uint32_t>(&op - ops.data());
#if !defined(_WIN32)
        if ((flags & IORING_CQE_F_NOTIF) != 0) {
            if (hook_hold_zc.load(std::memory_order_relaxed)) {
                op.notif_ready = true;
                hook_zc_held.fetch_add(1, std::memory_order_relaxed);
                return;
            }
            ReleaseNotif(op_index);
            return;
        }
#endif
        int inject = hook_inject.exchange(0, std::memory_order_relaxed);
        if (inject != 0 && res >= 0 && !options.send_zero_copy) res = -inject;
        if (inflight > 0) --inflight;
        if (res < 0 && op.multisegment && CoalesceRejected(-res) && send_coalesce) {
            FallbackGroup(op.slot, op.index, op.count);
            ReleaseOp(op_index);
            return;
        }
        if (res < 0) {
            FailSendItems(op.slot, op.index, op.count, -res);
            ReleaseOp(op_index);
            return;
        }
        stat_sent.Increment(op.count);
        stat_bytes_sent.Increment(static_cast<std::uint64_t>(res));
#if !defined(_WIN32)
        const bool more = (flags & IORING_CQE_F_MORE) != 0;
        if (options.send_zero_copy && more) {
            Slot& slot = slots[op.slot];
            const std::uint32_t cap = static_cast<std::uint32_t>(slot.tx.size());
            for (std::uint32_t n = 0; n < op.count; ++n) {
                Tx& item = slot.tx[(op.index + n) % cap];
                item.inflight = false;
                item.waiting_notif = true;
            }
            op.notif_ready = false;
            ++inflight;
            return;
        }
#else
        (void)flags;
#endif
        FinishSend(op.slot, op.index, op.count, true);
        ReleaseOp(op_index);
    }

    void ReleaseNotif(std::uint32_t op_index) noexcept {
        Op& op = ops[op_index];
        if (op.notif_ready && hook_zc_held.load(std::memory_order_relaxed) > 0) {
            hook_zc_held.fetch_sub(1, std::memory_order_relaxed);
        }
        if (inflight > 0) --inflight;
        FinishSend(op.slot, op.index, op.count, true);
        ReleaseOp(op_index);
    }

    void FlushHeldNotifications() noexcept {
        if (hook_hold_zc.load(std::memory_order_relaxed)) return;
        for (std::uint32_t i = 0; i < ops.size(); ++i) {
            if (ops[i].live && ops[i].kind == OpKind::Send && ops[i].notif_ready) ReleaseNotif(i);
        }
    }

    void Deliver() noexcept {
        if (stop.load(std::memory_order_acquire)) {
            AbandonReady();
            return;
        }
        if (hook_pause.load(std::memory_order_acquire) || on_receive == nullptr) return;
        while (ready_count > 0 && !stop.load(std::memory_order_acquire)) {
            TopUp();
            NotePosted(posted);
            const std::uint32_t count = std::min<std::uint32_t>(options.batch_limit, ready_count);
            for (std::uint32_t i = 0; i < count; ++i) {
                if (!PopReady(handing[i])) break;
                Datagram& datagram = batch[i];
                datagram.slot = handing[i].slot;
                datagram.source = handing[i].source;
                const std::byte* base = Block(handing[i].buffer);
                datagram.payload = ByteView(base + handing[i].offset, handing[i].length);
                stat_received.Increment();
                stat_bytes_received.Increment(handing[i].length);
            }
            ++callback_depth;
            bool threw = false;
            try {
                on_receive(receive_user, std::span<const Datagram>(batch.data(), count));
            } catch (...) {
                threw = true;
                stat_exceptions.Increment();
            }
            --callback_depth;
            for (std::uint32_t i = 0; i < count; ++i) ReleasePiece(handing[i].buffer);
            if (threw) AbandonReady();
        }
    }

    void FireDue() noexcept {
        if (stop.load(std::memory_order_acquire) || !wake_at.has_value()) return;
        if (std::chrono::steady_clock::now() < *wake_at) return;
        if (on_wake != nullptr) {
            ++callback_depth;
            try {
                on_wake(wake_user);
            } catch (...) {
                stat_exceptions.Increment();
            }
            --callback_depth;
        }
        const auto now = std::chrono::steady_clock::now();
        if (!wake_at.has_value() || *wake_at <= now) wake_at.reset();
    }

    [[nodiscard]] bool HasUnsent() const noexcept {
        for (const auto& slot : slots) {
            if (!slot.bound) continue;
            const std::uint32_t cap = static_cast<std::uint32_t>(slot.tx.size());
            for (std::uint32_t n = 0; n < slot.count; ++n) {
                const Tx& item = slot.tx[(slot.head + n) % cap];
                if (item.occupied && !item.inflight && !item.done && !item.waiting_notif) return true;
            }
        }
        return false;
    }

#if !defined(_WIN32)
    void DisableMultishot() noexcept {
        multishot = false;
        multishot_proven = false;
        posted = 0;
        free_bufs.clear();
        for (std::uint16_t bid = 0; bid < buf_refs.size(); ++bid) {
            if (buf_refs[bid] == 0) free_bufs.push_back(bid);
        }
        for (auto& slot : slots) slot.recv_armed = false;
        NotePosted(0);
    }

    void OnRecv(Op& op, int res, unsigned flags) noexcept {
        const std::uint32_t op_index = static_cast<std::uint32_t>(&op - ops.data());
        const bool more = (flags & IORING_CQE_F_MORE) != 0;
        if (op.buffer == static_cast<std::uint16_t>(0xFFFF)) {
            if (!multishot_proven && res < 0 &&
                (res == -EINVAL || res == -EOPNOTSUPP || res == -ENOSYS || res == -EFAULT)) {
                if (inflight > 0) --inflight;
                slots[op.slot].recv_armed = false;
                ReleaseOp(op_index);
                if (multishot) DisableMultishot();
                return;
            }
            if (res < 0) {
                if (inflight > 0) --inflight;
                slots[op.slot].recv_armed = false;
                ReleaseOp(op_index);
                if (!draining && on_receive != nullptr) {
                    stat_resubmits.Increment();
                    ArmMultishot(op.slot);
                }
                return;
            }
            if ((flags & IORING_CQE_F_BUFFER) == 0) {
                if (!more) {
                    if (inflight > 0) --inflight;
                    slots[op.slot].recv_armed = false;
                    ReleaseOp(op_index);
                    stat_resubmits.Increment();
                    if (!draining && on_receive != nullptr) ArmMultishot(op.slot);
                }
                return;
            }
            const auto bid = static_cast<std::uint16_t>(flags >> IORING_CQE_BUFFER_SHIFT);
            if (posted > 0) --posted;
            NotePosted(posted);
            multishot_proven = true;
            if (draining || on_receive == nullptr || bid >= buf_refs.size()) {
                if (bid < buf_refs.size()) FreeBuffer(bid);
            } else {
                ParseMultishot(op.slot, bid, res);
            }
            if (more) return;
            if (inflight > 0) --inflight;
            slots[op.slot].recv_armed = false;
            ReleaseOp(op_index);
            stat_resubmits.Increment();
            if (!draining && on_receive != nullptr) ArmMultishot(op.slot);
            return;
        }
        if (posted > 0) --posted;
        if (inflight > 0) --inflight;
        NotePosted(posted);
        if (!draining && on_receive != nullptr && res >= 0) ParseSingle(op.slot, op.buffer, op, res);
        else FreeBuffer(op.buffer);
        ReleaseOp(op_index);
    }

    void CancelRecv(std::uint32_t target) noexcept {
        Op& recv = ops[target];
        if (!recv.live || recv.cancel_posted) return;
        const std::uint32_t op_index = AllocOp();
        if (op_index == kNoOp) return;
        io_uring_sqe* sqe = ring.Next();
        if (sqe == nullptr) {
            ReleaseOp(op_index);
            return;
        }
        ops[op_index].kind = OpKind::Cancel;
        sqe->opcode = IORING_OP_ASYNC_CANCEL;
        sqe->fd = -1;
        sqe->addr = target;
        sqe->user_data = op_index;
        ring.Commit();
        recv.cancel_posted = true;
        ++inflight;
    }

    void CancelRecvs() noexcept {
        for (std::uint32_t i = 0; i < ops.size(); ++i) {
            if (ops[i].live && ops[i].kind == OpKind::Recv) CancelRecv(i);
        }
        if (wake_armed) {
            for (std::uint32_t i = 0; i < ops.size(); ++i) {
                if (ops[i].live && ops[i].kind == OpKind::Wake) CancelRecv(i);
            }
        }
    }

    void Reap() noexcept {
        while (const io_uring_cqe* cqe = ring.Peek()) {
            const auto index = static_cast<std::uint32_t>(cqe->user_data);
            const int res = cqe->res;
            const unsigned flags = cqe->flags;
            ring.Advance();
            if (index >= ops.size() || !ops[index].live) continue;
            Op& op = ops[index];
            switch (op.kind) {
            case OpKind::Recv: OnRecv(op, res, flags); break;
            case OpKind::Send: OnSend(op, res, flags); break;
            case OpKind::Cancel:
                if (inflight > 0) --inflight;
                ReleaseOp(index);
                break;
            case OpKind::Wake:
                if (inflight > 0) --inflight;
                wake_armed = false;
                ReleaseOp(index);
                if (!stop.load(std::memory_order_acquire)) ArmWake();
                break;
            }
        }
    }

    [[nodiscard]] int Wait(bool block) noexcept {
        __kernel_timespec timeout{};
        const __kernel_timespec* ts = nullptr;
        unsigned wait = block ? 1u : 0u;
        if (block && !stop.load(std::memory_order_acquire) && wake_at.has_value() && wait_timeout) {
            const auto now = std::chrono::steady_clock::now();
            if (now >= *wake_at) {
                wait = 0;
            } else {
                const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(*wake_at - now).count();
                timeout.tv_sec = static_cast<__kernel_time_t>(ns / 1000000000);
                timeout.tv_nsec = static_cast<long>(ns % 1000000000);
                ts = &timeout;
            }
        }
        return ring.Enter(wait, ts);
    }
#endif

    [[nodiscard]] Status Loop() {
#if !defined(_WIN32)
        ArmWake();
#endif
        TopUp();
        ArmAllRecv();
        for (int guard = 0; guard < 1000000; ++guard) {
            FlushHeldNotifications();
#if !defined(_WIN32)
            ArmWake();
#endif
            Reap();
            Deliver();
            if (!stop.load(std::memory_order_acquire)) FireDue();
            SubmitSends(!draining);
            if (!draining) {
                TopUp();
                ArmAllRecv();
            }
            if (stop.load(std::memory_order_acquire) && inflight == 0 && !HasUnsent()) return {};
            if (stop.load(std::memory_order_acquire)) {
                draining = true;
                CancelRecvs();
                SubmitSends(false);
            }
            if (ready_count > 0 && !hook_pause.load(std::memory_order_acquire) &&
                !stop.load(std::memory_order_acquire)) {
                continue;
            }
            for (auto& slot : slots) slot.submitted_round = 0;
            const int waited = Wait(true);
            if (waited < 0 && waited != -ETIME && waited != -EINTR) {
                return OsFail(
#if defined(_WIN32)
                    "GetQueuedCompletionStatusEx",
#else
                    "io_uring_enter",
#endif
                    -waited);
            }
        }
        return Fail(Errc::internal_error, "udp engine did not drain");
    }
};

UdpEngine::UdpEngine(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

Result<std::unique_ptr<UdpEngine>> UdpEngine::Create(UdpEngineOptions options) {
    if (Status ready = EnsureNetworkRuntime(); !ready) return std::unexpected(ready.error());
    auto impl = Impl::Open(std::move(options));
    if (!impl) return std::unexpected(impl.error());
    return std::unique_ptr<UdpEngine>(new UdpEngine(std::move(*impl)));
}

UdpEngine::~UdpEngine() {
    if (impl_ == nullptr) return;
    if (impl_->OnOwner() && impl_->callback_depth > 0) std::terminate();
    bool active = false;
    {
        std::lock_guard lock(impl_->run_mu);
        active = impl_->run_active;
    }
    if (active) {
        if (impl_->OnOwner()) std::terminate();
        Stop();
        std::unique_lock lock(impl_->run_mu);
        impl_->run_cv.wait(lock, [&] { return !impl_->run_active; });
    }
}

Result<BoundDatagram> UdpEngine::Bind(Ipv4Address address) {
    if (Status admitted = impl_->Admit(); !admitted) return std::unexpected(admitted.error());
    if (impl_->options.reuse_port && address.port == 0) {
        return Fail(Errc::invalid_argument, "reuse_port cannot bind port 0");
    }
    if (impl_->bound >= kMaxSockets) return Fail(Errc::resource_exhausted, "too many sockets");
    std::uint32_t slot_index = kMaxSockets;
    for (std::uint32_t i = 0; i < kMaxSockets; ++i) {
        if (!impl_->slots[i].bound) {
            slot_index = i;
            break;
        }
    }
    if (slot_index == kMaxSockets) return Fail(Errc::resource_exhausted, "too many sockets");
#if defined(_WIN32)
    const Socket fd = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
#else
    const Socket fd = ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, IPPROTO_UDP);
#endif
    if (fd == kInvalidSocket) return OsFail("socket", OsErrno());
    UdpSocketKnobs knobs;
    knobs.receive_buffer_bytes = impl_->options.receive_buffer_bytes;
    knobs.send_buffer_bytes = impl_->options.send_buffer_bytes;
    knobs.receive_coalesce = impl_->options.coalesce;
    knobs.coalesced_receive_bytes = impl_->payload_cap;
    knobs.reuse_port = impl_->options.reuse_port;
    if (Status prepared = PrepareDatagramSocket(static_cast<std::intptr_t>(fd), knobs); !prepared) {
        CloseSocket(fd);
        return std::unexpected(prepared.error());
    }
    sockaddr_in local = ToSockaddr(address);
    if (bind(fd, reinterpret_cast<sockaddr*>(&local), sizeof(local)) != 0) {
        const int err = OsErrno();
        CloseSocket(fd);
        return OsFail("bind", err);
    }
    socklen_t len = sizeof(local);
    if (getsockname(fd, reinterpret_cast<sockaddr*>(&local), &len) != 0) {
        const int err = OsErrno();
        CloseSocket(fd);
        return OsFail("getsockname", err);
    }
#if defined(_WIN32)
    if (CreateIoCompletionPort(reinterpret_cast<HANDLE>(fd), impl_->iocp, 0, 0) == nullptr) {
        const int err = OsErrno();
        CloseSocket(fd);
        return OsFail("associate socket", err);
    }
#endif
    Slot& slot = impl_->slots[slot_index];
    slot.fd = fd;
    slot.bound = true;
    slot.local = FromSockaddr(local);
    ++impl_->bound;
    if (impl_->running.load(std::memory_order_acquire)) impl_->ArmAllRecv();
    return BoundDatagram{slot_index, slot.local};
}

Status UdpEngine::SetReceiveHandler(ReceiveHandler handler, void* user) {
    if (Status admitted = impl_->Admit(); !admitted) return admitted;
    impl_->on_receive = handler;
    impl_->receive_user = user;
    if (impl_->running.load(std::memory_order_acquire)) impl_->ArmAllRecv();
    return {};
}

Status UdpEngine::SetSendErrorHandler(SendErrorHandler handler, void* user) {
    if (Status admitted = impl_->Admit(); !admitted) return admitted;
    impl_->on_send_error = handler;
    impl_->send_error_user = user;
    return {};
}

Status UdpEngine::SetWakeHandler(WakeHandler handler, void* user) {
    if (Status admitted = impl_->Admit(); !admitted) return admitted;
    impl_->on_wake = handler;
    impl_->wake_user = user;
    return {};
}

Status UdpEngine::SetWakeAt(std::chrono::steady_clock::time_point when) {
    if (Status admitted = impl_->Admit(); !admitted) return admitted;
    if (!impl_->wait_timeout) return Fail(Errc::not_supported, "wait timeout");
    impl_->wake_at = when;
    impl_->wake_fired = false;
    return {};
}

Status UdpEngine::ClearWake() {
    if (Status admitted = impl_->Admit(); !admitted) return admitted;
    impl_->wake_at.reset();
    impl_->wake_fired = false;
    return {};
}

Status UdpEngine::Send(std::uint32_t slot_index, Ipv4Address destination, Buffer& data, std::uint64_t tag) {
    if (Status admitted = impl_->Admit(); !admitted) return admitted;
    if (slot_index >= kMaxSockets || !impl_->slots[slot_index].bound) {
        return Fail(Errc::invalid_argument, "socket slot is not bound");
    }
    if (data.Size() > impl_->options.max_datagram_bytes) {
        return Fail(Errc::invalid_argument, "datagram exceeds max_datagram_bytes");
    }
    Slot& slot = impl_->slots[slot_index];
    if (slot.count >= impl_->options.max_queued_datagrams ||
        slot.bytes + data.Size() > impl_->options.max_queued_bytes) {
        impl_->stat_queue_full.Increment();
        return Fail(Errc::queue_full, "send queue is full");
    }
    // io_uring / IOCP 的失败发生在 Send 返回之后，只能走异步失败回调。
    // 不在这里同步 sendmsg：收割之前就把缓冲发出去，队列上限就守不住。
    const std::uint32_t cap = static_cast<std::uint32_t>(slot.tx.size());
    const std::uint32_t index = (slot.head + slot.count) % cap;
    Tx& item = slot.tx[index];
    item = Tx{};
    item.length = static_cast<std::uint32_t>(data.Size());
    item.dest = destination;
    item.tag = tag;
    item.occupied = true;
    item.bytes = std::move(data);
    slot.bytes += item.length;
    ++slot.count;
    return {};
}

Status UdpEngine::Run() {
    if (impl_->callback_depth > 0) return Fail(Errc::busy, "udp engine cannot Run from a callback");
    {
        std::lock_guard lock(impl_->run_mu);
        if (impl_->run_active || impl_->running.load(std::memory_order_relaxed)) {
            return Fail(Errc::busy, "udp engine is already running");
        }
        impl_->owner.store(std::this_thread::get_id(), std::memory_order_release);
        impl_->running.store(true, std::memory_order_release);
        impl_->run_active = true;
    }
    struct Exit {
        Impl* impl;
        ~Exit() {
            impl->running.store(false, std::memory_order_release);
            std::lock_guard lock(impl->run_mu);
            impl->run_active = false;
            impl->run_cv.notify_all();
        }
    } exit{impl_.get()};
    if (impl_->stop.load(std::memory_order_acquire)) return {};
    return impl_->Loop();
}

void UdpEngine::Stop() noexcept {
    impl_->stop.store(true, std::memory_order_release);
    impl_->Wake();
}

UdpStats UdpEngine::Stats() const noexcept {
    UdpStats stats;
    stats.datagrams_received = impl_->stat_received.Value();
    stats.bytes_received = impl_->stat_bytes_received.Value();
    stats.datagrams_sent = impl_->stat_sent.Value();
    stats.bytes_sent = impl_->stat_bytes_sent.Value();
    stats.queue_full = impl_->stat_queue_full.Value();
    stats.datagrams_truncated = impl_->stat_truncated.Value();
    stats.datagrams_abandoned = impl_->stat_abandoned.Value();
    stats.send_errors = impl_->stat_send_errors.Value();
    stats.callback_exceptions = impl_->stat_exceptions.Value();
    stats.coalesced_completions = impl_->stat_coalesced_completions.Value();
    stats.coalesced_datagrams = impl_->stat_coalesced_datagrams.Value();
    stats.coalesce_fallbacks = impl_->stat_fallbacks.Value();
    stats.multishot_resubmits = impl_->stat_resubmits.Value();
    return stats;
}

#ifdef INFRA_ENABLE_TEST_HOOKS
std::uint64_t UdpEngine::TestReceivePosted() const noexcept {
    return impl_->hook_posted.load(std::memory_order_relaxed);
}
void UdpEngine::TestInjectAsyncSendError(int system_error) noexcept {
    impl_->hook_inject.store(system_error, std::memory_order_relaxed);
}
void UdpEngine::TestHoldZeroCopyNotifications(bool hold) noexcept {
    impl_->hook_hold_zc.store(hold, std::memory_order_relaxed);
    if (!hold) impl_->Wake();
}
void UdpEngine::TestReleaseZeroCopyNotifications() noexcept { TestHoldZeroCopyNotifications(false); }
std::uint64_t UdpEngine::TestZeroCopyHeld() const noexcept {
    return impl_->hook_zc_held.load(std::memory_order_relaxed);
}
void UdpEngine::TestPauseDelivery(bool paused) noexcept {
    impl_->hook_pause.store(paused, std::memory_order_release);
    impl_->Wake();
}
std::uint64_t UdpEngine::TestReadyDatagrams() const noexcept {
    return impl_->hook_ready.load(std::memory_order_relaxed);
}
#endif

} // namespace infra::net
