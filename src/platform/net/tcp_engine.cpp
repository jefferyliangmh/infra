// ============================================================================
// 文件: src/platform/net/tcp_engine.cpp
// 模块: 网络平台实现：线程亲和 TCP 引擎
// 职责: 用一个 io_uring 或一个 IOCP 驱动有界 TCP 连接。
// 核心不变量:
//   - 取消完成和原始读写完成是两次事件。描述符等到原始完成才关闭。
//   - 每条连接最多一个在途接收和一个在途发送。在途缓冲仍占用写队列额度。
//   - 读视图只在回调期间有效，回调返回后才再次武装接收。
//   - Stop 只投递唤醒。所属线程在 Run 派发完成之前切换。
// 平台边界: Linux 直接使用 io_uring 系统调用；Windows 使用 IOCP。
// ============================================================================

#include "infra/net/tcp_engine.hpp"
#include "infra/observability/metrics.hpp"
#include "infra/time/timing_wheel.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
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
#include <mstcpip.h>
#ifndef ECANCELED
#define ECANCELED 125
#endif
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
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
constexpr std::size_t kMaxListeners = 16;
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
#endif
#ifndef __NR_io_uring_register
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

int ShutdownWriteSide(Socket socket) noexcept {
#if defined(_WIN32)
    return ::shutdown(socket, SD_SEND);
#else
    return ::shutdown(socket, SHUT_WR);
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
    if (value == WSAEMFILE || value == WSAENOBUFS || value == WSA_NOT_ENOUGH_MEMORY) {
        return Errc::resource_exhausted;
    }
    if (value == WSAEACCES) return Errc::permission_denied;
    if (value == WSAEOPNOTSUPP || value == WSAEPROTONOSUPPORT) return Errc::not_supported;
    if (value == WSA_OPERATION_ABORTED || value == WSAECANCELLED) return Errc::cancelled;
    return Errc::io_error;
#else
    if (value == EMFILE || value == ENFILE || value == ENOMEM || value == ENOBUFS) {
        return Errc::resource_exhausted;
    }
    if (value == EACCES || value == EPERM) return Errc::permission_denied;
    if (value == EOPNOTSUPP || value == ENOTSUP || value == EPROTONOSUPPORT) return Errc::not_supported;
    if (value == ECANCELED) return Errc::cancelled;
    return Errc::io_error;
#endif
}

Error OsError(const char* what, int value) {
    return Error{MapOs(value), what, std::error_code(value, std::system_category())};
}

std::unexpected<Error> OsFail(const char* what, int value) {
    return std::unexpected(OsError(what, value));
}

enum class OpKind : std::uint8_t { Accept, Connect, Recv, Send, Shutdown, Cancel, Wake };

struct Op {
#if defined(_WIN32)
    OVERLAPPED overlapped{};
#endif
    std::uint32_t generation = 1;
    OpKind kind = OpKind::Wake;
    std::uint32_t slot = 0;
    bool live = false;
    bool cancel_posted = false;
    bool zc_data = false;
    bool zc_notif = false;
    int zc_res = 0;
    int fixed_slot = -1;
    Socket fd = kInvalidSocket;
    sockaddr_in addr{};
    socklen_t addr_len = 0;
    ConnectHandler on_connect = nullptr;
    void* connect_user = nullptr;
#if defined(_WIN32)
    alignas(8) char accept_buf[(sizeof(sockaddr_in) + 16) * 2]{};
    WSABUF wsabuf{};
#endif
};

struct Listener {
    Socket fd = kInvalidSocket;
    int fixed_slot = -1;
    bool active = false;
    bool multishot = true;
    bool saw_accept = false;
    bool cancel_sent = false;
    std::uint32_t inflight = 0;
    AcceptHandler handler = nullptr;
    void* user = nullptr;
};

struct PendingConnect {
    Ipv4Address address{};
    ConnectHandler handler = nullptr;
    void* user = nullptr;
    bool live = false;
};

// 空闲回调的参数必须落在连接槽里。槽位向量在创建后不再扩容，指针保持有效。
struct IdleHook {
    void* impl = nullptr;
    std::uint32_t index = 0;
    std::uint32_t generation = 0;
};

struct Conn {
    Socket fd = kInvalidSocket;
    std::uint32_t generation = 1;
    bool used = false;
    bool closing = false;
    bool close_notified = false;
    bool want_recv = false;
    bool recv_inflight = false;
    bool send_inflight = false;
    bool recv_cancel = false;
    bool send_cancel = false;
    bool write_shutdown = false;
    bool write_shut = false;
    bool shutdown_inflight = false;
    int fixed_slot = -1;
    std::uint32_t send_offset = 0;
    std::uint32_t qhead = 0;
    std::uint32_t qtail = 0;
    std::uint32_t qsize = 0;
    std::uint64_t queued_bytes = 0;
    std::uint64_t recv_user = 0;
    std::uint64_t send_user = 0;
    Error close_error{};
    std::vector<Buffer> queue;
    infra::time::TimingWheel<>::Timer idle_timer;
    infra::time::TimingWheel<>::Timer write_timer;
    IdleHook idle_hook{};
    IdleHook write_hook{};
};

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

    unsigned cq_entries = 0;
    bool sqpoll = false;
    bool sqpoll_nonfixed = false;

    [[nodiscard]] Status Open(std::uint32_t depth, std::uint32_t cq_entries_request, bool sqpoll_requested) {
        io_uring_params params{};
        params.flags = IORING_SETUP_CLAMP | IORING_SETUP_CQSIZE;
        if (sqpoll_requested) {
            // SQPOLL 与 COOP_TASKRUN 不能同时设置，内核会直接拒绝。
            params.flags |= IORING_SETUP_SQPOLL;
            params.sq_thread_idle = 1000;
        } else {
            params.flags |= IORING_SETUP_COOP_TASKRUN;
        }
        params.cq_entries = cq_entries_request;
        const int setup = static_cast<int>(syscall(__NR_io_uring_setup, depth, &params));
        if (setup < 0) {
            const int err = errno;
            if (sqpoll_requested && (err == EPERM || err == EACCES)) {
                return Fail(Errc::permission_denied, "SQPOLL", std::error_code(err, std::system_category()));
            }
            if (sqpoll_requested &&
                (err == EINVAL || err == EOPNOTSUPP || err == ENOTSUP || err == ENOSYS)) {
                return Fail(Errc::not_supported, "SQPOLL", std::error_code(err, std::system_category()));
            }
            return OsFail("io_uring_setup", err);
        }
        fd = setup;
        entries = params.sq_entries;
        sq_map_sz = static_cast<std::size_t>(params.sq_off.array) + params.sq_entries * sizeof(unsigned);
        cq_map_sz = static_cast<std::size_t>(params.cq_off.cqes) + params.cq_entries * sizeof(io_uring_cqe);
        if ((params.features & IORING_FEAT_SINGLE_MMAP) != 0) {
            if (cq_map_sz > sq_map_sz) sq_map_sz = cq_map_sz;
            cq_map_sz = sq_map_sz;
        }
        sq_map = mmap(nullptr, sq_map_sz, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, fd,
                      IORING_OFF_SQ_RING);
        if (sq_map == MAP_FAILED) {
            const int err = errno;
            Reset();
            return OsFail("mmap sq", err);
        }
        if ((params.features & IORING_FEAT_SINGLE_MMAP) != 0) {
            cq_map = sq_map;
        } else {
            cq_map = mmap(nullptr, cq_map_sz, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, fd,
                          IORING_OFF_CQ_RING);
            if (cq_map == MAP_FAILED) {
                const int err = errno;
                Reset();
                return OsFail("mmap cq", err);
            }
        }
        sqes = static_cast<io_uring_sqe*>(mmap(nullptr, params.sq_entries * sizeof(io_uring_sqe),
                                              PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, fd,
                                              IORING_OFF_SQES));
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
        cq_entries = params.cq_entries;
        ext_arg = (params.features & IORING_FEAT_EXT_ARG) != 0;
        sqpoll = sqpoll_requested;
        sqpoll_nonfixed = (params.features & IORING_FEAT_SQPOLL_NONFIXED) != 0;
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

    [[nodiscard]] unsigned PendingSubmit() const noexcept { return local_tail - entered_tail; }

    // 溢出或协作 task work 还挂在内核里。必须带 GETEVENTS 再 enter 一次才会冲进完成队列。
    [[nodiscard]] bool NeedsFlush() const noexcept {
        if (sq_flags == nullptr) return false;
        constexpr unsigned kFlush = IORING_SQ_CQ_OVERFLOW | IORING_SQ_TASKRUN;
        return (LoadAcquire(sq_flags) & kFlush) != 0;
    }

    [[nodiscard]] int Enter(unsigned wait, const __kernel_timespec* timeout = nullptr) noexcept {
        const unsigned submit = PendingSubmit();
        unsigned flags = (wait > 0 || submit > 0 || NeedsFlush()) ? IORING_ENTER_GETEVENTS : 0u;
        if (sqpoll) {
            const bool wakeup = sq_flags != nullptr && (LoadAcquire(sq_flags) & IORING_SQ_NEED_WAKEUP) != 0;
            if (wakeup) flags |= IORING_ENTER_SQ_WAKEUP;
            // 线程醒着时它自己取 SQ。enter 的返回值这时是完成数，不能再加进已提交尾标。
            if (!wakeup && wait == 0 && !NeedsFlush()) {
                entered_tail = local_tail;
                return 0;
            }
            flags |= IORING_ENTER_GETEVENTS;
        }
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
                if (sqpoll) entered_tail = local_tail;
                else entered_tail += static_cast<unsigned>(rc);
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

} // namespace

struct TcpEngine::Impl {
    TcpEngineOptions options{};
    std::vector<Conn> conns;
    std::vector<std::uint32_t> free_conns;
    std::vector<Listener> listeners;
    std::vector<Op> ops;
    std::vector<std::uint32_t> free_ops;
    std::vector<PendingConnect> pending;
    std::vector<std::byte> read_bytes;
    std::unique_ptr<infra::time::TimingWheel<>> wheel;
    ReadHandler read_handler = nullptr;
    void* read_user = nullptr;
    CloseHandler close_handler = nullptr;
    void* close_user = nullptr;
    std::atomic<std::thread::id> owner{};
    std::atomic<bool> running{false};
    std::atomic<bool> stop{false};
    infra::observability::Counter stat_queue_full;
    infra::observability::Counter stat_dropped;
    infra::observability::Counter stat_exceptions;
    infra::observability::Gauge stat_connections;
    infra::observability::Counter stat_bytes_received;
    infra::observability::Counter stat_bytes_sent;
    int callback_depth = 0;
    bool draining = false;
    bool fatal = false;
    bool need_pump = false;
    bool accept_multishot = true;
    bool fixed_files = false;
    bool refs_fixed = false;
    int event_slot = -1;
    std::uint32_t managed_off = 0;
    std::uint32_t managed_len = 0;
    std::vector<int> free_managed;
    int enter_failures = 0;
    const char* fatal_detail = nullptr;
    std::uint32_t outstanding = 0;
    std::uint64_t wake_buf = 0;
    std::mutex run_mu;
    std::condition_variable run_cv;
    bool run_active = false;

#if defined(_WIN32)
    HANDLE iocp = nullptr;
    LPFN_ACCEPTEX accept_ex = nullptr;
    LPFN_CONNECTEX connect_ex = nullptr;
    std::vector<OVERLAPPED_ENTRY> completion_buf;
#else
    Ring ring;
    int event_fd = -1;
    void* buf_ring = nullptr;
    std::byte* recv_pool = nullptr;
    unsigned buf_entries = 0;
    unsigned buf_mask = 0;
    std::uint16_t buf_tail = 0;
#endif

#ifdef INFRA_ENABLE_TEST_HOOKS
    std::atomic<std::uint64_t> hook_recv{0};
    std::atomic<std::uint64_t> hook_send{0};
    std::atomic<std::uint64_t> hook_cancel{0};
    std::atomic<std::uint64_t> hook_io{0};
    std::atomic<std::uint64_t> hook_max_recv{0};
    std::atomic<std::uint64_t> hook_max_send{0};
    bool fast_connect_failure = false;
#endif

    ~Impl() { Destroy(); }

    void ReleaseFixedSlot(Conn& conn) noexcept {
        const int slot = conn.fixed_slot;
        conn.fixed_slot = -1;
        ReleaseFixedIndex(slot);
    }

    void ReleaseFixedIndex(int slot) noexcept {
#if !defined(_WIN32)
        if (slot < 0 || ring.fd < 0 || !fixed_files) return;
        const bool managed = slot >= static_cast<int>(managed_off) &&
                             static_cast<std::uint32_t>(slot) < managed_off + managed_len;
        if (!UpdateFixedSlot(slot, -1)) return;
        if (managed && free_managed.size() < free_managed.capacity()) free_managed.push_back(slot);
#else
        (void)slot;
#endif
    }

#if !defined(_WIN32)
    [[nodiscard]] bool UpdateFixedSlot(int slot, int fd) noexcept {
        io_uring_rsrc_update2 update{};
        update.offset = static_cast<std::uint32_t>(slot);
        update.data = reinterpret_cast<std::uint64_t>(&fd);
        update.nr = 1;
        const int rc = static_cast<int>(syscall(__NR_io_uring_register, ring.fd, IORING_REGISTER_FILES_UPDATE2,
                                                &update, sizeof(update)));
        return rc == 1;
    }

    [[nodiscard]] Status InstallFixed(int slot, int fd) {
        if (!UpdateFixedSlot(slot, fd)) return OsFail("fixed-file update", errno);
        return {};
    }

    [[nodiscard]] int AllocManagedSlot() noexcept {
        if (free_managed.empty()) return -1;
        const int slot = free_managed.back();
        free_managed.pop_back();
        return slot;
    }

    void RecycleManagedSlot(int slot) noexcept {
        if (slot < 0 || free_managed.size() >= free_managed.capacity()) return;
        free_managed.push_back(slot);
    }
#endif

    void Destroy() noexcept {
#if !defined(_WIN32)
        for (auto& conn : conns) ReleaseFixedSlot(conn);
        if (buf_ring != nullptr && ring.fd >= 0) {
            io_uring_buf_reg reg{};
            reg.ring_addr = reinterpret_cast<std::uint64_t>(buf_ring);
            reg.ring_entries = buf_entries;
            reg.bgid = 1;
            (void)syscall(__NR_io_uring_register, ring.fd, IORING_UNREGISTER_PBUF_RING, &reg, 1);
        }
        std::free(buf_ring);
        std::free(recv_pool);
        buf_ring = nullptr;
        recv_pool = nullptr;
        if (fixed_files && ring.fd >= 0) {
            (void)syscall(__NR_io_uring_register, ring.fd, IORING_UNREGISTER_FILES, nullptr, 0);
            fixed_files = false;
        }
        if (event_fd >= 0) ::close(event_fd);
        event_fd = -1;
        ring.Reset();
#else
        if (iocp != nullptr) CloseHandle(iocp);
        iocp = nullptr;
#endif
        for (auto& listener : listeners) CloseSocket(listener.fd);
        for (auto& conn : conns) CloseSocket(conn.fd);
    }

    [[nodiscard]] bool OnOwner() const noexcept {
        return std::this_thread::get_id() == owner.load(std::memory_order_acquire);
    }

    [[nodiscard]] Status Admit() const {
        if (!OnOwner()) return Fail(Errc::busy, "tcp engine is owned by another thread");
        if (stop.load(std::memory_order_acquire) || draining) {
            return Fail(Errc::closed, "tcp engine is stopped");
        }
        return {};
    }

    void NoteException() noexcept { stat_exceptions.Increment(); }

    void NoteBytes(bool received, std::uint64_t bytes) noexcept {
        if (bytes == 0) return;
        if (received) stat_bytes_received.Increment(bytes);
        else stat_bytes_sent.Increment(bytes);
    }

    template <class Fn>
    bool Invoke(Fn&& fn) {
        ++callback_depth;
        bool ok = true;
        try {
            std::forward<Fn>(fn)();
        } catch (...) {
            NoteException();
            ok = false;
        }
        --callback_depth;
        return ok;
    }

#ifdef INFRA_ENABLE_TEST_HOOKS
    void Bump(std::atomic<std::uint64_t>& current, std::atomic<std::uint64_t>& peak, bool up) noexcept {
        if (!up) {
            current.fetch_sub(1, std::memory_order_relaxed);
            return;
        }
        const auto value = current.fetch_add(1, std::memory_order_relaxed) + 1;
        auto seen = peak.load(std::memory_order_relaxed);
        while (value > seen && !peak.compare_exchange_weak(seen, value, std::memory_order_relaxed)) {}
    }
#endif

    void NoteIo(bool recv, bool up) noexcept {
#ifdef INFRA_ENABLE_TEST_HOOKS
        if (recv) Bump(hook_recv, hook_max_recv, up);
        else Bump(hook_send, hook_max_send, up);
#else
        (void)recv;
        (void)up;
#endif
    }

    void NoteCompletion(bool cancel) noexcept {
#ifdef INFRA_ENABLE_TEST_HOOKS
        hook_io.fetch_add(1, std::memory_order_relaxed);
        if (cancel) hook_cancel.fetch_add(1, std::memory_order_relaxed);
#else
        (void)cancel;
#endif
    }

    [[nodiscard]] static Result<std::unique_ptr<Impl>> Open(TcpEngineOptions request) {
#if defined(_WIN32)
        if (request.provided_multishot_recv) {
            return Fail(Errc::not_supported, "provided-buffer multishot receive is not a Windows behavior");
        }
        if (request.send_zero_copy) {
            return Fail(Errc::not_supported, "zero-copy send is not a Windows behavior");
        }
        if (request.fixed_file_accept) {
            return Fail(Errc::not_supported, "fixed-file accept is not a Windows behavior");
        }
        if (request.sqpoll) {
            return Fail(Errc::not_supported, "SQPOLL is not a Windows behavior");
        }
#endif
        if (request.max_connections < 1 || request.max_connections > 100000) {
            return Fail(Errc::invalid_argument, "max_connections is out of range");
        }
        if (request.read_buffer_bytes < 1 || request.read_buffer_bytes > 1048576u) {
            return Fail(Errc::invalid_argument, "read_buffer_bytes is out of range");
        }
        if (request.max_queued_buffers < 1 || request.max_queued_buffers > 100000) {
            return Fail(Errc::invalid_argument, "max_queued_buffers is out of range");
        }
        if (request.max_queued_bytes < 1 || request.max_queued_bytes > kGiB) {
            return Fail(Errc::invalid_argument, "max_queued_bytes is out of range");
        }
        if (request.accept_batch < 1 || request.accept_batch > 128 ||
            request.accept_batch > request.max_connections) {
            return Fail(Errc::invalid_argument, "accept_batch is out of range");
        }
        const std::uint64_t minimum = static_cast<std::uint64_t>(request.max_connections) * 2u +
                                      request.accept_batch + 8u;
        if (minimum > std::numeric_limits<std::uint32_t>::max()) {
            return Fail(Errc::invalid_argument, "queue_depth overflow");
        }
        if (request.queue_depth == 0) request.queue_depth = static_cast<std::uint32_t>(minimum);
        if (request.queue_depth < minimum) {
            return Fail(Errc::invalid_argument, "queue_depth is smaller than the in-flight budget");
        }
        if (request.max_connections >
            (std::numeric_limits<std::size_t>::max() / request.read_buffer_bytes)) {
            return Fail(Errc::invalid_argument, "read buffer size overflow");
        }

        auto impl = std::unique_ptr<Impl>();
        try {
            impl.reset(new Impl());
            impl->options = request;
            impl->owner.store(std::this_thread::get_id(), std::memory_order_release);
            impl->conns.resize(request.max_connections);
            impl->free_conns.reserve(request.max_connections);
            for (std::uint32_t i = request.max_connections; i > 0; --i) impl->free_conns.push_back(i - 1);
            impl->listeners.reserve(kMaxListeners);
            impl->ops.resize(request.queue_depth);
            impl->free_ops.reserve(request.queue_depth);
            for (std::uint32_t i = request.queue_depth; i > 0; --i) impl->free_ops.push_back(i - 1);
            impl->pending.reserve(request.max_connections);
            if (!request.provided_multishot_recv) {
                impl->read_bytes.resize(static_cast<std::size_t>(request.max_connections) *
                                        request.read_buffer_bytes);
            }
        } catch (const std::bad_alloc&) {
            return Fail(Errc::out_of_memory, "tcp engine");
        }
        if (Status opened = impl->OpenPlatform(); !opened) return std::unexpected(opened.error());
#if !defined(_WIN32)
        if (request.provided_multishot_recv) {
            if (Status buffers = impl->SetupProvidedBuffers(); !buffers) {
                return std::unexpected(buffers.error());
            }
        }
        if (!impl->ring.ext_arg && (request.idle_timeout_ms > 0 || request.write_timeout_ms > 0)) {
            return Fail(Errc::not_supported, "io_uring wait timeout");
        }
        impl->refs_fixed = request.sqpoll && !impl->ring.sqpoll_nonfixed;
        if (request.fixed_file_accept || impl->refs_fixed) {
            if (Status files = impl->RegisterFixedFiles(); !files) return std::unexpected(files.error());
            if (impl->refs_fixed) {
                if (Status wake = impl->InstallFixed(0, impl->event_fd); !wake) {
                    return std::unexpected(wake.error());
                }
                impl->event_slot = 0;
            }
        }
#endif
        if (request.idle_timeout_ms > 0 || request.write_timeout_ms > 0) {
            try {
                impl->wheel = std::make_unique<infra::time::TimingWheel<>>();
                for (auto& conn : impl->conns) {
                    if (request.idle_timeout_ms > 0) conn.idle_timer = impl->wheel->CreateTimer();
                    if (request.write_timeout_ms > 0) conn.write_timer = impl->wheel->CreateTimer();
                }
            } catch (const std::bad_alloc&) {
                return Fail(Errc::out_of_memory, "timing wheel");
            }
        }
        return impl;
    }

    [[nodiscard]] Status OpenPlatform() {
#if defined(_WIN32)
        iocp = CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0, 1);
        if (iocp == nullptr) return OsFail("CreateIoCompletionPort", OsErrno());
        completion_buf.resize(256);
        return {};
#else
        event_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
        if (event_fd < 0) return OsFail("eventfd", errno);
        const std::uint32_t backlog = (std::max)(std::uint32_t{128}, options.accept_batch);
        // 一次 enter 可能把每个监听的全队列都接进来。完成队列比这个小的话，
        // 多发 accept 在溢出时会丢掉已经装进进程的描述符。
        const std::uint64_t cq_need = static_cast<std::uint64_t>(options.queue_depth) +
                                      static_cast<std::uint64_t>(kMaxListeners) * backlog;
        const std::uint64_t cq_double = static_cast<std::uint64_t>(options.queue_depth) * 2u;
        const std::uint64_t cq_request = cq_need > cq_double ? cq_need : cq_double;
        if (cq_request > std::numeric_limits<std::uint32_t>::max()) {
            return Fail(Errc::invalid_argument, "completion queue overflow");
        }
        if (Status opened = ring.Open(options.queue_depth, static_cast<std::uint32_t>(cq_request), options.sqpoll);
            !opened) {
            return opened;
        }
        if (ring.cq_entries < cq_need) accept_multishot = false;
        return {};
#endif
    }

    [[nodiscard]] std::uint32_t AllocOp() noexcept {
        if (free_ops.empty()) return kNoOp;
        const std::uint32_t index = free_ops.back();
        free_ops.pop_back();
        ops[index].live = true;
        ops[index].fd = kInvalidSocket;
        ops[index].on_connect = nullptr;
        ops[index].connect_user = nullptr;
        ops[index].zc_data = false;
        ops[index].zc_notif = false;
        ops[index].zc_res = 0;
        ops[index].fixed_slot = -1;
        return index;
    }

    void ReleaseOp(std::uint32_t index) noexcept {
        Op& op = ops[index];
        op.live = false;
        op.cancel_posted = false;
        op.fd = kInvalidSocket;
        op.fixed_slot = -1;
        op.on_connect = nullptr;
        ++op.generation;
        if (op.generation == 0) op.generation = 1;
        free_ops.push_back(index);
    }

    [[nodiscard]] std::uint64_t UserData(std::uint32_t index) const noexcept {
        return (static_cast<std::uint64_t>(ops[index].generation) << 32) | index;
    }

    [[nodiscard]] Op* FindOp(std::uint64_t user_data) noexcept {
        const std::uint32_t index = static_cast<std::uint32_t>(user_data);
        if (index >= ops.size()) return nullptr;
        Op& op = ops[index];
        if (!op.live || op.generation != static_cast<std::uint32_t>(user_data >> 32)) return nullptr;
        return &op;
    }

    [[nodiscard]] Connection HandleOf(std::uint32_t index) const noexcept {
        return Connection(index, conns[index].generation);
    }

    [[nodiscard]] Conn* Lookup(Connection connection) noexcept {
        if (!connection.valid() || connection.index() >= conns.size()) return nullptr;
        Conn& conn = conns[connection.index()];
        if (!conn.used || conn.generation != connection.generation()) return nullptr;
        return &conn;
    }

    void ApplySocketOptions(Socket socket) noexcept {
        if (!options.tcp_nodelay && !options.send_zero_copy) return;
        const int on = 1;
#if defined(_WIN32)
        if (options.tcp_nodelay) {
            setsockopt(socket, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&on), sizeof(on));
        }
#else
        if (options.tcp_nodelay) {
            setsockopt(socket, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on));
        }
        if (options.send_zero_copy) {
            setsockopt(socket, SOL_SOCKET, SO_ZEROCOPY, &on, sizeof(on));
        }
#endif
    }

    [[nodiscard]] bool QueueWouldFill(const Conn& conn, std::uint64_t bytes) const noexcept {
        if (conn.qsize >= options.max_queued_buffers) return true;
        if (bytes > options.max_queued_bytes) return true;
        return conn.queued_bytes > options.max_queued_bytes - bytes;
    }

    void ClearQueue(Conn& conn) noexcept {
        if (conn.queue.empty()) {
            conn.qsize = 0;
            conn.queued_bytes = 0;
            return;
        }
        for (std::uint32_t n = 0; n < conn.qsize; ++n) {
            const auto slot = (conn.qhead + n) % static_cast<std::uint32_t>(conn.queue.size());
            conn.queue[slot] = Buffer{};
        }
        conn.qhead = 0;
        conn.qtail = 0;
        conn.qsize = 0;
        conn.queued_bytes = 0;
        conn.send_offset = 0;
    }

    [[nodiscard]] std::byte* ReadSlot(std::uint32_t index) noexcept {
        return read_bytes.data() + static_cast<std::size_t>(index) * options.read_buffer_bytes;
    }

    void Finish(std::uint32_t index) {
        Conn& conn = conns[index];
        if (!conn.used || conn.close_notified || conn.recv_inflight || conn.send_inflight ||
            conn.shutdown_inflight) {
            return;
        }
        CancelTimers(conn);
        ReleaseFixedSlot(conn);
        conn.close_notified = true;
        conn.used = false;
        conn.want_recv = false;
        const Connection handle(index, conn.generation);
        const Error error = conn.close_error;
        CloseSocket(conn.fd);
        conn.fd = kInvalidSocket;
        ClearQueue(conn);
        ++conn.generation;
        if (conn.generation == 0) conn.generation = 1;
        free_conns.push_back(index);
        stat_connections.Add(-1);
        if (close_handler != nullptr) (void)Invoke([&] { close_handler(close_user, handle, error); });
        ArmAccepts();
    }

    void BeginClose(std::uint32_t index, Error error) {
        Conn& conn = conns[index];
        if (!conn.used || conn.closing) return;
        conn.closing = true;
        CancelTimers(conn);
        conn.want_recv = false;
        conn.close_error = std::move(error);
        if (conn.recv_inflight && !conn.recv_cancel) CancelUser(conn.recv_user, conn.recv_cancel);
        if (conn.send_inflight && !conn.send_cancel) CancelUser(conn.send_user, conn.send_cancel);
        Finish(index);
    }

    void Adopt(std::uint32_t listener_index, Socket fd, int fixed_slot = -1) {
        if (free_conns.empty() || draining) {
            if (fixed_slot >= 0) {
                Conn dropped;
                dropped.fixed_slot = fixed_slot;
                ReleaseFixedSlot(dropped);
            } else {
                CloseSocket(fd);
            }
            stat_dropped.Increment();
            return;
        }
        const std::uint32_t index = free_conns.back();
        free_conns.pop_back();
        Conn& conn = conns[index];
        try {
            if (conn.queue.size() != options.max_queued_buffers) {
                conn.queue.resize(options.max_queued_buffers);
            }
        } catch (const std::bad_alloc&) {
            free_conns.push_back(index);
            if (fixed_slot >= 0) {
                Conn dropped;
                dropped.fixed_slot = fixed_slot;
                ReleaseFixedSlot(dropped);
            } else {
                CloseSocket(fd);
            }
            stat_dropped.Increment();
            return;
        }
#if !defined(_WIN32)
        if (fixed_slot < 0 && refs_fixed) {
            fixed_slot = AllocManagedSlot();
            if (fixed_slot < 0 || !InstallFixed(fixed_slot, static_cast<int>(fd))) {
                if (fixed_slot >= 0) RecycleManagedSlot(fixed_slot);
                free_conns.push_back(index);
                CloseSocket(fd);
                stat_dropped.Increment();
                return;
            }
        }
#endif
        conn.fd = fd;
        conn.fixed_slot = fixed_slot;
        conn.used = true;
        conn.closing = false;
        conn.close_notified = false;
        conn.want_recv = read_handler != nullptr;
        conn.recv_inflight = false;
        conn.send_inflight = false;
        conn.recv_cancel = false;
        conn.send_cancel = false;
        conn.write_shutdown = false;
        conn.write_shut = false;
        conn.shutdown_inflight = false;
        conn.send_offset = 0;
        conn.qhead = 0;
        conn.qtail = 0;
        conn.qsize = 0;
        conn.queued_bytes = 0;
        conn.close_error = {};
        if (fd != kInvalidSocket) ApplySocketOptions(fd);
        stat_connections.Add(1);
        const std::uint32_t generation = conn.generation;
        const AcceptHandler handler = listeners[listener_index].handler;
        void* user = listeners[listener_index].user;
        const bool ok = Invoke([&] { handler(user, HandleOf(index)); });
        if (!conns[index].used || conns[index].generation != generation) return;
        if (!ok) {
            if (!conns[index].closing) BeginClose(index, Error{Errc::io_error, "accept callback failed"});
            return;
        }
        if (!conns[index].closing && conns[index].want_recv) PostRecv(index);
        ArmIdle(index);
    }

    static void OnIdleFired(void* arg) {
        const auto* hook = static_cast<const IdleHook*>(arg);
        if (hook == nullptr || hook->impl == nullptr) return;
        static_cast<TcpEngine::Impl*>(hook->impl)->HandleIdle(hook->index, hook->generation);
    }

    void HandleIdle(std::uint32_t index, std::uint32_t generation) {
        if (index >= conns.size() || draining) return;
        Conn& conn = conns[index];
        if (!conn.used || conn.closing || conn.generation != generation) return;
        BeginClose(index, Error{Errc::closed, "idle timeout"});
    }

    void ArmIdle(std::uint32_t index) {
        if (wheel == nullptr || options.idle_timeout_ms == 0) return;
        Conn& conn = conns[index];
        if (!conn.used || conn.closing || draining) return;
        conn.idle_hook.impl = this;
        conn.idle_hook.index = index;
        conn.idle_hook.generation = conn.generation;
        const auto when = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(options.idle_timeout_ms);
        (void)conn.idle_timer.ArmAt(when, &TcpEngine::Impl::OnIdleFired, &conn.idle_hook);
    }

    static void OnWriteFired(void* arg) {
        const auto* hook = static_cast<const IdleHook*>(arg);
        if (hook == nullptr || hook->impl == nullptr) return;
        static_cast<TcpEngine::Impl*>(hook->impl)->HandleWrite(hook->index, hook->generation);
    }

    void HandleWrite(std::uint32_t index, std::uint32_t generation) {
        if (index >= conns.size() || draining) return;
        Conn& conn = conns[index];
        if (!conn.used || conn.closing || conn.generation != generation) return;
        BeginClose(index, Error{Errc::closed, "write timeout"});
    }

    // 只在还有未送出的字节、在途发送，或写半关闭尚未完成时计时。进展会重新计时。
    void ArmWrite(std::uint32_t index) {
        if (wheel == nullptr || options.write_timeout_ms == 0) return;
        Conn& conn = conns[index];
        if (!conn.used || conn.closing || draining) return;
        const bool pending = conn.queued_bytes > 0 || conn.send_inflight ||
                             (conn.write_shutdown && !conn.write_shut) || conn.shutdown_inflight;
        if (!pending) {
            conn.write_timer.Cancel();
            return;
        }
        conn.write_hook.impl = this;
        conn.write_hook.index = index;
        conn.write_hook.generation = conn.generation;
        const auto when = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(options.write_timeout_ms);
        (void)conn.write_timer.ArmAt(when, &TcpEngine::Impl::OnWriteFired, &conn.write_hook);
    }

    void CancelTimers(Conn& conn) noexcept {
        conn.idle_timer.Cancel();
        conn.write_timer.Cancel();
    }

    void AdvanceIdle() {
        if (wheel == nullptr) return;
        try {
            wheel->AdvanceTo(std::chrono::steady_clock::now());
        } catch (...) {
            // 快照分配失败时轮的结构不变，下一轮还能推进。不能让异常逃出 Run。
        }
    }

    [[nodiscard]] std::optional<std::chrono::nanoseconds> NextWait() const {
        if (wheel == nullptr) return std::nullopt;
        const auto deadline = wheel->NextDeadline();
        if (!deadline) return std::nullopt;
        const auto now = std::chrono::steady_clock::now();
        if (*deadline <= now) return std::chrono::nanoseconds::zero();
        return *deadline - now;
    }

    void ArmAccepts();
    void CancelListener(std::uint32_t index);
    void RetryCancels();
    void DrainStop();
    void RetireListeners() noexcept;
    [[nodiscard]] bool Idle() const noexcept;
    [[nodiscard]] bool CanSubmit() const noexcept;
    void FailPending();
    void SubmitPending();
    [[nodiscard]] Status SubmitConnect(Ipv4Address address, ConnectHandler handler, void* user);
    [[nodiscard]] bool PostAccept(std::uint32_t listener_index, bool multishot);
    void PostRecv(std::uint32_t index);
    void PostSend(std::uint32_t index);
    [[nodiscard]] Status TryShutdownWrite(std::uint32_t index);
    void CancelUser(std::uint64_t target, bool& flag);
    [[nodiscard]] bool ArmWake();
    void Pump();
    void OnAccept(Op& op, int res, bool more);
    void OnConnect(Op& op, int res);
    void OnRecv(Op& op, int res, unsigned flags);
    void OnSend(Op& op, int res, unsigned flags);
    void OnShutdown(Op& op, int res);
    void OnCancel(std::uint32_t index);
    void OnWake(std::uint32_t index);
    [[nodiscard]] Status Loop();
    void Wake() noexcept;
#if !defined(_WIN32)
    void Reap();
    void HandleLinuxCqe(const io_uring_cqe& cqe);
    [[nodiscard]] Status SetupProvidedBuffers();
    [[nodiscard]] Status RegisterFixedFiles();
    void RecycleRecvBuffer(std::uint16_t bid) noexcept;
    void OnMultishotRecv(Op& op, int res, unsigned flags);
#else
    [[nodiscard]] Status EnsureAcceptEx(Socket socket);
    [[nodiscard]] Status EnsureConnectEx(Socket socket);
    void HandleWindows(const OVERLAPPED_ENTRY& entry);
#endif
};

void TcpEngine::Impl::Wake() noexcept {
#if defined(_WIN32)
    if (iocp != nullptr) PostQueuedCompletionStatus(iocp, 0, 1, nullptr);
#else
    if (event_fd < 0) return;
    const std::uint64_t one = 1;
    if (::write(event_fd, &one, sizeof(one)) < 0 && errno != EAGAIN) {
    }
#endif
}

bool TcpEngine::Impl::Idle() const noexcept {
    if (outstanding != 0) return false;
    for (const auto& conn : conns) {
        if (conn.used) return false;
    }
    return true;
}

void TcpEngine::Impl::RetireListeners() noexcept {
    if (!draining) return;
    for (auto& listener : listeners) {
        if (!listener.active || listener.inflight != 0) continue;
#if !defined(_WIN32)
        if (listener.fixed_slot >= 0) {
            (void)UpdateFixedSlot(listener.fixed_slot, -1);
            listener.fixed_slot = -1;
        }
#endif
        CloseSocket(listener.fd);
        listener.fd = kInvalidSocket;
        listener.active = false;
    }
}

void TcpEngine::Impl::FailPending() {
    for (auto& item : pending) {
        if (!item.live) continue;
        item.live = false;
        if (item.handler == nullptr) continue;
        (void)Invoke([&] { item.handler(item.user, Fail(Errc::cancelled, "stopped")); });
    }
}

void TcpEngine::Impl::SubmitPending() {
    for (auto& item : pending) {
        if (!item.live) continue;
        item.live = false;
        if (Status submitted = SubmitConnect(item.address, item.handler, item.user); !submitted) {
            if (item.handler != nullptr) {
                (void)Invoke([&] { item.handler(item.user, std::unexpected(submitted.error())); });
            }
        }
    }
}

bool TcpEngine::Impl::CanSubmit() const noexcept {
    return !draining && !stop.load(std::memory_order_acquire);
}

void TcpEngine::Impl::RetryCancels() {
    if (!draining) return;
    for (std::uint32_t i = 0; i < listeners.size(); ++i) {
        if (listeners[i].active && listeners[i].inflight > 0 && !listeners[i].cancel_sent) CancelListener(i);
    }
    for (std::uint32_t i = 0; i < conns.size(); ++i) {
        Conn& conn = conns[i];
        if (!conn.used || !conn.closing) continue;
        if (conn.recv_inflight && !conn.recv_cancel) CancelUser(conn.recv_user, conn.recv_cancel);
        if (conn.send_inflight && !conn.send_cancel) CancelUser(conn.send_user, conn.send_cancel);
    }
}

void TcpEngine::Impl::DrainStop() {
    if (draining) return;
    draining = true;
    FailPending();
    for (std::uint32_t i = 0; i < listeners.size(); ++i) {
        if (listeners[i].active) CancelListener(i);
    }
    for (std::uint32_t i = 0; i < conns.size(); ++i) {
        if (conns[i].used && !conns[i].closing) BeginClose(i, Error{Errc::cancelled, "stopped"});
    }
    RetireListeners();
}

void TcpEngine::Impl::CancelListener(std::uint32_t index) {
    Listener& listener = listeners[index];
    if (!listener.active || listener.inflight == 0) return;
    bool all = true;
    for (std::uint32_t op_index = 0; op_index < ops.size(); ++op_index) {
        Op& op = ops[op_index];
        if (!op.live || op.kind != OpKind::Accept || op.slot != index) continue;
        if (op.cancel_posted) continue;
        bool sent = false;
        CancelUser(UserData(op_index), sent);
        if (sent) op.cancel_posted = true;
        else all = false;
    }
    listener.cancel_sent = all && listener.inflight > 0;
}

void TcpEngine::Impl::ArmAccepts() {
    if (!CanSubmit()) return;
    for (std::uint32_t i = 0; i < listeners.size(); ++i) {
        Listener& listener = listeners[i];
        if (!listener.active || listener.cancel_sent) continue;
        if (free_conns.empty()) {
            if (listener.multishot && listener.saw_accept && listener.inflight > 0) CancelListener(i);
            continue;
        }
        if (listener.multishot) {
            if (listener.inflight == 0 && !PostAccept(i, true)) need_pump = true;
            continue;
        }
        while (listener.inflight < options.accept_batch && listener.inflight < free_conns.size()) {
            if (!PostAccept(i, false)) {
                need_pump = true;
                break;
            }
        }
    }
}

#if !defined(_WIN32)
bool TcpEngine::Impl::PostAccept(std::uint32_t listener_index, bool multishot) {
    Listener& listener = listeners[listener_index];
    const std::uint32_t op_index = AllocOp();
    if (op_index == kNoOp) return false;
    io_uring_sqe* sqe = ring.Next();
    if (sqe == nullptr) {
        ReleaseOp(op_index);
        return false;
    }
    Op& op = ops[op_index];
    op.kind = OpKind::Accept;
    op.slot = listener_index;
    op.addr_len = sizeof(sockaddr_in);
    sqe->opcode = IORING_OP_ACCEPT;
    if (listener.fixed_slot >= 0) {
        sqe->fd = listener.fixed_slot;
        sqe->flags |= IOSQE_FIXED_FILE;
    } else {
        sqe->fd = listener.fd;
    }
    sqe->addr = reinterpret_cast<std::uint64_t>(&op.addr);
    sqe->off = reinterpret_cast<std::uint64_t>(&op.addr_len);
    // 接受的描述符保持阻塞。非阻塞 send 在窗口满时立刻返回 EAGAIN，引擎会把它误当成失败。
    // 内核在提交线程上先试一次，真正会阻塞时转给 io-wq，Run 仍然可以收割其他完成和停止唤醒。
    sqe->accept_flags = options.fixed_file_accept ? 0 : SOCK_CLOEXEC;
    if (options.fixed_file_accept) sqe->file_index = IORING_FILE_INDEX_ALLOC;
    sqe->user_data = UserData(op_index);
    if (multishot) sqe->ioprio = static_cast<std::uint16_t>(IORING_ACCEPT_MULTISHOT);
    ring.Commit();
    ++listener.inflight;
    ++outstanding;
    return true;
}

Status TcpEngine::Impl::SubmitConnect(Ipv4Address address, ConnectHandler handler, void* user) {
#ifdef INFRA_ENABLE_TEST_HOOKS
    (void)fast_connect_failure;
#endif
    if (!CanSubmit()) return Fail(Errc::closed, "tcp engine is stopped");
    const std::uint32_t op_index = AllocOp();
    if (op_index == kNoOp) {
        need_pump = true;
        return Fail(Errc::resource_exhausted, "no operation slot");
    }
    int slot = -1;
    if (fixed_files) {
        slot = AllocManagedSlot();
        if (slot < 0) {
            ReleaseOp(op_index);
            return Fail(Errc::resource_exhausted, "fixed-file table is full");
        }
    }
    const Socket socket = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, IPPROTO_TCP);
    if (socket < 0) {
        const int err = errno;
        RecycleManagedSlot(slot);
        ReleaseOp(op_index);
        return OsFail("socket", err);
    }
    ApplySocketOptions(socket);
    if (slot >= 0 && !InstallFixed(slot, static_cast<int>(socket))) {
        const int err = errno;
        CloseSocket(socket);
        RecycleManagedSlot(slot);
        ReleaseOp(op_index);
        return OsFail("fixed-file update", err);
    }
    io_uring_sqe* sqe = ring.Next();
    if (sqe == nullptr) {
        if (slot >= 0) ReleaseFixedIndex(slot);
        CloseSocket(socket);
        ReleaseOp(op_index);
        need_pump = true;
        return Fail(Errc::resource_exhausted, "submission queue is full");
    }
    Op& op = ops[op_index];
    op.kind = OpKind::Connect;
    op.fixed_slot = slot;
    op.fd = options.fixed_file_accept ? kInvalidSocket : socket;
    if (options.fixed_file_accept) CloseSocket(socket);
    op.addr = ToSockaddr(address);
    op.on_connect = handler;
    op.connect_user = user;
    sqe->opcode = IORING_OP_CONNECT;
    if (slot >= 0) {
        sqe->fd = slot;
        sqe->flags |= IOSQE_FIXED_FILE;
    } else {
        sqe->fd = socket;
    }
    sqe->addr = reinterpret_cast<std::uint64_t>(&op.addr);
    sqe->off = sizeof(sockaddr_in);
    sqe->user_data = UserData(op_index);
    ring.Commit();
    ++outstanding;
    return {};
}

Status TcpEngine::Impl::RegisterFixedFiles() {
    const bool direct = options.fixed_file_accept;
    const std::uint32_t connections = options.max_connections;
    const std::uint32_t infra = refs_fixed ? 1u + static_cast<std::uint32_t>(kMaxListeners) : 0u;
    const std::uint32_t accept_n = direct ? connections : 0u;
    // 主动连接，以及不能 direct accept 时的普通连接，都从这张用户态空闲表取槽。
    // direct accept 的槽由内核在 accept 区间里分配，不进这张表。
    const std::uint32_t managed_n = connections;
    managed_off = infra + accept_n;
    managed_len = managed_n;
    io_uring_rsrc_register reg{};
    reg.nr = infra + accept_n + managed_n;
    reg.flags = IORING_RSRC_REGISTER_SPARSE;
    const int registered = static_cast<int>(syscall(__NR_io_uring_register, ring.fd, IORING_REGISTER_FILES2, &reg,
                                                    sizeof(reg)));
    if (registered < 0) {
        const int err = errno;
        if (err == EPERM || err == EACCES) {
            return Fail(Errc::permission_denied, "fixed-file table", std::error_code(err, std::system_category()));
        }
        if (err == EINVAL || err == ENOSYS || err == EOPNOTSUPP || err == ENOTSUP) {
            return Fail(Errc::not_supported, "fixed-file table", std::error_code(err, std::system_category()));
        }
        return OsFail("io_uring_register_files", err);
    }
    fixed_files = true;
    auto rollback = [&]() {
        (void)syscall(__NR_io_uring_register, ring.fd, IORING_UNREGISTER_FILES, nullptr, 0);
        fixed_files = false;
        managed_off = 0;
        managed_len = 0;
        free_managed.clear();
    };
    if (accept_n > 0) {
        io_uring_file_index_range range{};
        range.off = infra;
        range.len = accept_n;
        const int allocated = static_cast<int>(
            syscall(__NR_io_uring_register, ring.fd, IORING_REGISTER_FILE_ALLOC_RANGE, &range, sizeof(range)));
        if (allocated < 0) {
            const int err = errno;
            rollback();
            if (err == EPERM || err == EACCES) {
                return Fail(Errc::permission_denied, "fixed-file alloc range",
                            std::error_code(err, std::system_category()));
            }
            return Fail(Errc::not_supported, "fixed-file alloc range", std::error_code(err, std::system_category()));
        }
    }
    try {
        free_managed.reserve(managed_n);
        for (std::uint32_t i = 0; i < managed_n; ++i) {
            free_managed.push_back(static_cast<int>(managed_off + i));
        }
    } catch (const std::bad_alloc&) {
        rollback();
        return Fail(Errc::out_of_memory, "fixed-file table");
    }
    return {};
}

Status TcpEngine::Impl::SetupProvidedBuffers() {
    const unsigned capped = std::min(options.max_connections, 32768u);
    const unsigned entries = std::bit_ceil(std::max(2u, capped));
    const std::size_t bytes = options.read_buffer_bytes;
    if (entries > std::numeric_limits<std::uint16_t>::max() ||
        bytes > (std::numeric_limits<std::size_t>::max() / entries)) {
        return Fail(Errc::invalid_argument, "provided buffer ring is too large");
    }
    void* ring_memory = nullptr;
    void* pool_memory = nullptr;
    if (posix_memalign(&ring_memory, 4096, static_cast<std::size_t>(entries) * sizeof(io_uring_buf)) != 0 ||
        posix_memalign(&pool_memory, 4096, static_cast<std::size_t>(entries) * bytes) != 0) {
        std::free(ring_memory);
        std::free(pool_memory);
        return Fail(Errc::out_of_memory, "provided buffer ring");
    }
    std::memset(ring_memory, 0, static_cast<std::size_t>(entries) * sizeof(io_uring_buf));
    // 内核按 C 布局把 tail 叠在 bufs[0].resv（偏移 14），槽从偏移 0 开始。
    // C++ 的空结构体会把 io_uring_buf_ring::bufs 推到偏移 8，内核读到的地址是 0，
    // 选择缓冲区时会把它当成空环并返回 -ENOBUFS。这里只按 io_uring_buf 数组写。
    auto* bufs = static_cast<io_uring_buf*>(ring_memory);
    auto* pool = static_cast<std::byte*>(pool_memory);
    for (unsigned bid = 0; bid < entries; ++bid) {
        bufs[bid].addr = reinterpret_cast<std::uint64_t>(pool + static_cast<std::size_t>(bid) * bytes);
        bufs[bid].len = static_cast<std::uint32_t>(bytes);
        bufs[bid].bid = static_cast<std::uint16_t>(bid);
    }
    std::atomic_ref<std::uint16_t>(bufs[0].resv).store(static_cast<std::uint16_t>(entries),
                                                       std::memory_order_release);
    io_uring_buf_reg reg{};
    reg.ring_addr = reinterpret_cast<std::uint64_t>(ring_memory);
    reg.ring_entries = entries;
    reg.bgid = 1;
    const long rc = syscall(__NR_io_uring_register, ring.fd, IORING_REGISTER_PBUF_RING, &reg, 1);
    if (rc < 0) {
        const int err = errno;
        std::free(ring_memory);
        std::free(pool_memory);
        if (err == EOPNOTSUPP || err == ENOTSUP) return Fail(Errc::not_supported, "provided buffer ring");
        return OsFail("io_uring_register", err);
    }
    buf_ring = ring_memory;
    recv_pool = pool;
    buf_entries = entries;
    buf_mask = entries - 1;
    buf_tail = static_cast<std::uint16_t>(entries);
    return {};
}

void TcpEngine::Impl::RecycleRecvBuffer(std::uint16_t bid) noexcept {
    auto* bufs = static_cast<io_uring_buf*>(buf_ring);
    io_uring_buf* slot = &bufs[buf_tail & buf_mask];
    const std::size_t bytes = options.read_buffer_bytes;
    slot->addr = reinterpret_cast<std::uint64_t>(recv_pool + static_cast<std::size_t>(bid) * bytes);
    slot->len = static_cast<std::uint32_t>(bytes);
    slot->bid = bid;
    const auto next = static_cast<std::uint16_t>(buf_tail + 1);
    std::atomic_ref<std::uint16_t>(bufs[0].resv).store(next, std::memory_order_release);
    buf_tail = next;
}

void TcpEngine::Impl::OnMultishotRecv(Op& op, int res, unsigned flags) {
    const bool more = (flags & IORING_CQE_F_MORE) != 0;
    const std::uint32_t op_index = static_cast<std::uint32_t>(&op - ops.data());
    const std::uint32_t index = op.slot;
    const std::uint32_t generation = conns[index].generation;
    auto same = [&] { return conns[index].used && conns[index].generation == generation; };
    auto finish_op = [&] {
        ReleaseOp(op_index);
        if (outstanding > 0) --outstanding;
        if (conns[index].recv_inflight) NoteIo(true, false);
        conns[index].recv_inflight = false;
        NoteCompletion(res == -ECANCELED);
    };
    if (res > 0) {
        NoteBytes(true, static_cast<std::uint64_t>(res));
        if (same() && !conns[index].closing) ArmIdle(index);
        const unsigned bid = flags >> IORING_CQE_BUFFER_SHIFT;
        const bool bid_ok = (flags & IORING_CQE_F_BUFFER) != 0 && bid < buf_entries &&
                            static_cast<std::size_t>(res) <= options.read_buffer_bytes;
        if (!bid_ok) {
            if (same() && !conns[index].closing) {
                BeginClose(index, Error{Errc::io_error, "multishot receive buffer"});
            }
        } else if (same() && !conns[index].closing && read_handler != nullptr) {
            const ByteView view(recv_pool + static_cast<std::size_t>(bid) * options.read_buffer_bytes,
                                static_cast<std::size_t>(res));
            const bool ok = Invoke([&] { read_handler(read_user, HandleOf(index), view); });
            RecycleRecvBuffer(static_cast<std::uint16_t>(bid));
            if (same() && !ok && !conns[index].closing) {
                BeginClose(index, Error{Errc::io_error, "read callback failed"});
            }
        } else {
            RecycleRecvBuffer(static_cast<std::uint16_t>(bid));
        }
        if (more) return;
        finish_op();
        if (!same()) return;
        if (conns[index].closing) Finish(index);
        else if (conns[index].want_recv) PostRecv(index);
        return;
    }
    if (more) {
        if (same() && !conns[index].closing) BeginClose(index, Error{Errc::io_error, "multishot receive"});
        return;
    }
    finish_op();
    if (!same()) return;
    if (res == -ENOBUFS) {
        if (!conns[index].closing && conns[index].want_recv) PostRecv(index);
        else if (conns[index].closing) Finish(index);
        return;
    }
    if (res == 0 && !conns[index].closing) {
        BeginClose(index, Error{Errc::closed, "peer closed"});
        return;
    }
    if (res < 0 && res != -ECANCELED && !conns[index].closing) {
        BeginClose(index, OsError("recv", -res));
        return;
    }
    if (conns[index].closing) Finish(index);
}

void TcpEngine::Impl::PostRecv(std::uint32_t index) {
    Conn& conn = conns[index];
    if (!CanSubmit()) return;
    if (!conn.want_recv || conn.recv_inflight || conn.closing || !conn.used) return;
    const std::uint32_t op_index = AllocOp();
    if (op_index == kNoOp) {
        need_pump = true;
        return;
    }
    io_uring_sqe* sqe = ring.Next();
    if (sqe == nullptr) {
        ReleaseOp(op_index);
        need_pump = true;
        return;
    }
    Op& op = ops[op_index];
    op.kind = OpKind::Recv;
    op.slot = index;
    sqe->opcode = IORING_OP_RECV;
    if (conn.fixed_slot >= 0) {
        sqe->fd = conn.fixed_slot;
        sqe->flags |= IOSQE_FIXED_FILE;
    } else {
        sqe->fd = conn.fd;
    }
    if (options.provided_multishot_recv) {
        sqe->ioprio = static_cast<std::uint16_t>(IORING_RECV_MULTISHOT);
        sqe->flags |= IOSQE_BUFFER_SELECT;
        sqe->buf_group = 1;
    } else {
        sqe->addr = reinterpret_cast<std::uint64_t>(ReadSlot(index));
        sqe->len = options.read_buffer_bytes;
    }
    sqe->user_data = UserData(op_index);
    ring.Commit();
    conn.recv_inflight = true;
    conn.recv_cancel = false;
    conn.recv_user = sqe->user_data;
    ++outstanding;
    NoteIo(true, true);
}

void TcpEngine::Impl::PostSend(std::uint32_t index) {
    Conn& conn = conns[index];
    if (!CanSubmit()) return;
    if (conn.send_inflight || conn.qsize == 0 || conn.closing || conn.write_shut || !conn.used ||
        conn.queue.empty()) {
        return;
    }
    const std::uint32_t op_index = AllocOp();
    if (op_index == kNoOp) {
        need_pump = true;
        return;
    }
    io_uring_sqe* sqe = ring.Next();
    if (sqe == nullptr) {
        ReleaseOp(op_index);
        need_pump = true;
        return;
    }
    Buffer& front = conn.queue[conn.qhead];
    const auto view = front.View();
    if (conn.send_offset > view.size()) {
        ReleaseOp(op_index);
        return;
    }
    Op& op = ops[op_index];
    op.kind = OpKind::Send;
    op.slot = index;
    sqe->opcode = options.send_zero_copy ? IORING_OP_SEND_ZC : IORING_OP_SEND;
    if (conn.fixed_slot >= 0) {
        sqe->fd = conn.fixed_slot;
        sqe->flags |= IOSQE_FIXED_FILE;
    } else {
        sqe->fd = conn.fd;
    }
    sqe->addr = reinterpret_cast<std::uint64_t>(view.data() + conn.send_offset);
    sqe->len = static_cast<std::uint32_t>(view.size() - conn.send_offset);
    sqe->msg_flags = MSG_NOSIGNAL;
    sqe->user_data = UserData(op_index);
    ring.Commit();
    conn.send_inflight = true;
    conn.send_cancel = false;
    conn.send_user = sqe->user_data;
    ++outstanding;
    NoteIo(false, true);
}

void TcpEngine::Impl::CancelUser(std::uint64_t target, bool& flag) {
    if (flag) return;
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
    sqe->user_data = UserData(op_index);
    ring.Commit();
    flag = true;
    ++outstanding;
}

bool TcpEngine::Impl::ArmWake() {
    const std::uint32_t op_index = AllocOp();
    if (op_index == kNoOp) return false;
    io_uring_sqe* sqe = ring.Next();
    if (sqe == nullptr) {
        ReleaseOp(op_index);
        return false;
    }
    ops[op_index].kind = OpKind::Wake;
    sqe->opcode = IORING_OP_READ;
    if (event_slot >= 0) {
        sqe->fd = event_slot;
        sqe->flags |= IOSQE_FIXED_FILE;
    } else {
        sqe->fd = event_fd;
    }
    sqe->addr = reinterpret_cast<std::uint64_t>(&wake_buf);
    sqe->len = sizeof(wake_buf);
    sqe->user_data = UserData(op_index);
    ring.Commit();
    ++outstanding;
    return true;
}

void TcpEngine::Impl::HandleLinuxCqe(const io_uring_cqe& cqe) {
    Op* op = FindOp(cqe.user_data);
    if (op == nullptr) return;
    const bool more = (cqe.flags & IORING_CQE_F_MORE) != 0;
    const std::uint32_t index = static_cast<std::uint32_t>(cqe.user_data);
    switch (op->kind) {
    case OpKind::Accept: OnAccept(*op, cqe.res, more); break;
    case OpKind::Connect: OnConnect(*op, cqe.res); break;
    case OpKind::Recv: OnRecv(*op, cqe.res, cqe.flags); break;
    case OpKind::Send: OnSend(*op, cqe.res, cqe.flags); break;
    case OpKind::Shutdown: OnShutdown(*op, cqe.res); break;
    case OpKind::Cancel: OnCancel(index); break;
    case OpKind::Wake: OnWake(index); break;
    }
}
#endif

void TcpEngine::Impl::Pump() {
    ArmAccepts();
    if (!need_pump) return;
    need_pump = false;
    for (std::uint32_t i = 0; i < conns.size(); ++i) {
        if (!conns[i].used || conns[i].closing) continue;
        PostRecv(i);
        PostSend(i);
    }
}

void TcpEngine::Impl::OnAccept(Op& op, int res, bool more) {
    const std::uint32_t op_index = static_cast<std::uint32_t>(&op - ops.data());
    Listener& listener = listeners[op.slot];
    if (res == -EINVAL && listener.multishot && !listener.saw_accept) {
        listener.multishot = false;
        if (listener.inflight > 0) --listener.inflight;
        ReleaseOp(op_index);
        if (outstanding > 0) --outstanding;
        listener.cancel_sent = false;
        ArmAccepts();
        return;
    }
    if (options.fixed_file_accept && (res == -EINVAL || res == -EOPNOTSUPP || res == -ENOTSUP)) {
        fatal = true;
        fatal_detail = "fixed-file accept is not supported";
    }
    if (res >= 0) {
        listener.saw_accept = true;
        Adopt(op.slot, options.fixed_file_accept ? kInvalidSocket : static_cast<Socket>(res),
              options.fixed_file_accept ? res : -1);
    } else if (options.fixed_file_accept && res == -ENFILE) {
        stat_dropped.Increment();
    }
    if (more) return;
    if (listener.inflight > 0) --listener.inflight;
    ReleaseOp(op_index);
    if (outstanding > 0) --outstanding;
    listener.cancel_sent = false;
    if (draining) RetireListeners();
    else ArmAccepts();
}

void TcpEngine::Impl::OnConnect(Op& op, int res) {
    const std::uint32_t op_index = static_cast<std::uint32_t>(&op - ops.data());
    Socket fd = op.fd;
    const int slot = op.fixed_slot;
    const ConnectHandler handler = op.on_connect;
    void* user = op.connect_user;
    op.fd = kInvalidSocket;
    ReleaseOp(op_index);
    if (outstanding > 0) --outstanding;
    if (res < 0 || draining || free_conns.empty()) {
        ReleaseFixedIndex(slot);
        CloseSocket(fd);
        if (handler == nullptr) return;
        Error error = res < 0 ? OsError("connect", -res) : Error{Errc::resource_exhausted, "no connection slot"};
        if (draining && res >= 0) error = Error{Errc::cancelled, "stopped"};
        (void)Invoke([&] { handler(user, std::unexpected(error)); });
        return;
    }
    const std::uint32_t index = free_conns.back();
    free_conns.pop_back();
    Conn& conn = conns[index];
    try {
        if (conn.queue.size() != options.max_queued_buffers) conn.queue.resize(options.max_queued_buffers);
    } catch (const std::bad_alloc&) {
        free_conns.push_back(index);
        ReleaseFixedIndex(slot);
        CloseSocket(fd);
        if (handler != nullptr) {
            (void)Invoke([&] { handler(user, Fail(Errc::out_of_memory, "connection queue")); });
        }
        return;
    }
    conn.fd = fd;
    conn.used = true;
    conn.closing = false;
    conn.close_notified = false;
    conn.want_recv = read_handler != nullptr;
    conn.recv_inflight = false;
    conn.send_inflight = false;
    conn.recv_cancel = false;
    conn.send_cancel = false;
    conn.write_shutdown = false;
    conn.write_shut = false;
    conn.shutdown_inflight = false;
    conn.fixed_slot = slot;
    conn.send_offset = 0;
    conn.qhead = conn.qtail = conn.qsize = 0;
    conn.queued_bytes = 0;
    stat_connections.Add(1);
    const std::uint32_t generation = conn.generation;
    bool ok = true;
    if (handler != nullptr) ok = Invoke([&] { handler(user, HandleOf(index)); });
    if (!conns[index].used || conns[index].generation != generation) return;
    if (!ok) {
        if (!conns[index].closing) BeginClose(index, Error{Errc::io_error, "connect callback failed"});
        return;
    }
    if (!conns[index].closing && conns[index].want_recv) PostRecv(index);
    ArmIdle(index);
}

Status TcpEngine::Impl::TryShutdownWrite(std::uint32_t index) {
    Conn& conn = conns[index];
    if (!conn.used || conn.closing || !conn.write_shutdown || conn.write_shut) return {};
    if (conn.qsize > 0 || conn.send_inflight || conn.shutdown_inflight) return {};
#if !defined(_WIN32)
    if (conn.fixed_slot >= 0) {
        const std::uint32_t op_index = AllocOp();
        if (op_index == kNoOp) return Fail(Errc::resource_exhausted, "no operation slot");
        io_uring_sqe* sqe = ring.Next();
        if (sqe == nullptr) {
            ReleaseOp(op_index);
            return Fail(Errc::resource_exhausted, "submission queue is full");
        }
        ops[op_index].kind = OpKind::Shutdown;
        ops[op_index].slot = index;
        sqe->opcode = IORING_OP_SHUTDOWN;
        sqe->fd = conn.fixed_slot;
        sqe->flags = IOSQE_FIXED_FILE;
        sqe->len = SHUT_WR;
        sqe->user_data = UserData(op_index);
        ring.Commit();
        conn.shutdown_inflight = true;
        ++outstanding;
        ArmWrite(index);
        return {};
    }
#endif
    if (ShutdownWriteSide(conn.fd) != 0) {
        const int err = OsErrno();
        BeginClose(index, OsError("shutdown", err));
        return OsFail("shutdown", err);
    }
    conn.write_shut = true;
    ArmWrite(index);
    return {};
}

void TcpEngine::Impl::OnRecv(Op& op, int res, unsigned flags) {
#if !defined(_WIN32)
    if (options.provided_multishot_recv) {
        OnMultishotRecv(op, res, flags);
        return;
    }
#else
    (void)flags;
#endif
    const std::uint32_t op_index = static_cast<std::uint32_t>(&op - ops.data());
    const std::uint32_t index = op.slot;
    const std::uint32_t generation = conns[index].generation;
    ReleaseOp(op_index);
    if (outstanding > 0) --outstanding;
    Conn& conn = conns[index];
    if (conn.recv_inflight) NoteIo(true, false);
    conn.recv_inflight = false;
    NoteCompletion(res == -ECANCELED);
    auto same = [&] { return conns[index].used && conns[index].generation == generation; };
    if (!same()) return;
    if (res > 0) NoteBytes(true, static_cast<std::uint64_t>(res));
    if (res > 0 && !conn.closing) ArmIdle(index);
    if (res > 0 && !conn.closing && read_handler != nullptr) {
        const ByteView view(ReadSlot(index), static_cast<std::size_t>(res));
        const bool ok = Invoke([&] { read_handler(read_user, HandleOf(index), view); });
        if (!same()) return;
        if (!ok) {
            if (!conns[index].closing) BeginClose(index, Error{Errc::io_error, "read callback failed"});
            return;
        }
        if (!conns[index].closing && conns[index].want_recv) PostRecv(index);
        return;
    }
    if (res == 0 && !conns[index].closing) {
        BeginClose(index, Error{Errc::closed, "peer closed"});
        return;
    }
    if (res < 0 && res != -ECANCELED && !conns[index].closing) {
        BeginClose(index, OsError("recv", -res));
        return;
    }
    if (conns[index].closing) Finish(index);
}

void TcpEngine::Impl::OnSend(Op& op, int res, unsigned flags) {
    const std::uint32_t op_index = static_cast<std::uint32_t>(&op - ops.data());
    const std::uint32_t index = op.slot;
#if !defined(_WIN32)
    // 数据 CQE 带 F_MORE 时内核还引用着缓冲。操作槽和 user_data 必须留到 NOTIF，
    // 否则通知会落到复用后的槽上，缓冲也会提前释放。
    if (options.send_zero_copy) {
        if ((flags & IORING_CQE_F_NOTIF) != 0) {
            op.zc_notif = true;
        } else {
            op.zc_data = true;
            op.zc_res = res;
            if ((flags & IORING_CQE_F_MORE) == 0) op.zc_notif = true;
        }
        if (!op.zc_data || !op.zc_notif) return;
        res = op.zc_res;
    }
#else
    (void)flags;
#endif
    ReleaseOp(op_index);
    if (outstanding > 0) --outstanding;
    Conn& conn = conns[index];
    if (conn.send_inflight) NoteIo(false, false);
    conn.send_inflight = false;
    NoteCompletion(res == -ECANCELED);
    if (!conn.used) return;
    if (res <= 0) {
        if (!conn.closing && res != -ECANCELED) {
            BeginClose(index, res == 0 ? Error{Errc::closed, "send returned 0"} : OsError("send", -res));
        }
        Finish(index);
        return;
    }
    const auto sent = static_cast<std::uint64_t>(res);
    NoteBytes(false, sent);
    if (sent >= conn.queued_bytes) conn.queued_bytes = 0;
    else conn.queued_bytes -= sent;
    if (conn.qsize == 0 || conn.queue.empty()) {
        if (conn.closing) Finish(index);
        else (void)TryShutdownWrite(index);
        ArmWrite(index);
        return;
    }
    Buffer& front = conn.queue[conn.qhead];
    conn.send_offset += static_cast<std::uint32_t>(res);
    if (conn.send_offset >= front.Size()) {
        front = Buffer{};
        conn.qhead = (conn.qhead + 1) % static_cast<std::uint32_t>(conn.queue.size());
        --conn.qsize;
        conn.send_offset = 0;
    }
    if (conn.closing) {
        Finish(index);
        return;
    }
    if (conn.qsize > 0) PostSend(index);
    else (void)TryShutdownWrite(index);
    ArmWrite(index);
}

void TcpEngine::Impl::OnShutdown(Op& op, int res) {
    const std::uint32_t op_index = static_cast<std::uint32_t>(&op - ops.data());
    const std::uint32_t index = op.slot;
    ReleaseOp(op_index);
    if (outstanding > 0) --outstanding;
    Conn& conn = conns[index];
    conn.shutdown_inflight = false;
    NoteCompletion(res == -ECANCELED);
    if (!conn.used) return;
    if (res < 0 && res != -ECANCELED && !conn.closing) {
        BeginClose(index, OsError("shutdown", -res));
        return;
    }
    if (res == 0) conn.write_shut = true;
    ArmWrite(index);
    if (conn.closing) Finish(index);
}

void TcpEngine::Impl::OnCancel(std::uint32_t index) {
    ReleaseOp(index);
    if (outstanding > 0) --outstanding;
    NoteCompletion(true);
}

void TcpEngine::Impl::OnWake(std::uint32_t index) {
    ReleaseOp(index);
    if (outstanding > 0) --outstanding;
    if (!draining && !stop.load(std::memory_order_acquire)) (void)ArmWake();
    else DrainStop();
}

#if !defined(_WIN32)
void TcpEngine::Impl::Reap() {
    for (int spins = 0; spins < 8; ++spins) {
        while (io_uring_cqe* cqe = ring.Peek()) {
            HandleLinuxCqe(*cqe);
            ring.Advance();
        }
        if (!ring.NeedsFlush()) return;
        const int rc = ring.Enter(0);
        if (rc < 0 && rc != -EAGAIN && rc != -EBUSY) {
            fatal = true;
            fatal_detail = "io_uring_enter failed";
            ++enter_failures;
            return;
        }
    }
    while (io_uring_cqe* cqe = ring.Peek()) {
        HandleLinuxCqe(*cqe);
        ring.Advance();
    }
}
#endif

Status TcpEngine::Impl::Loop() {
#if !defined(_WIN32)
    if (!ArmWake()) return Fail(Errc::resource_exhausted, "cannot arm stop wake");
#endif
    if (stop.load(std::memory_order_acquire)) DrainStop();
    else {
        SubmitPending();
        Pump();
    }
#if !defined(_WIN32)
    int flush_stalls = 0;
#endif
    while (!fatal || !Idle()) {
        if (stop.load(std::memory_order_acquire) || fatal) DrainStop();
        if (draining) RetryCancels();
        else Pump();
#if defined(_WIN32)
        if ((draining || fatal) && Idle()) break;
        AdvanceIdle();
        ULONG count = 0;
        DWORD timeout = INFINITE;
        if (const auto budget = NextWait()) {
            // 已经到期却没排空时歇 1ms，避免把完成端口打成空转。正常到期由下一次 AdvanceIdle 触发。
            if (budget->count() <= 0) {
                timeout = 1;
            } else {
                const auto ms = std::chrono::ceil<std::chrono::milliseconds>(*budget);
                timeout = ms.count() <= 0 ? DWORD{1} : static_cast<DWORD>(std::min<std::int64_t>(ms.count(), INFINITE - 1));
            }
        }
        const BOOL ok = GetQueuedCompletionStatusEx(
            iocp, completion_buf.data(), static_cast<ULONG>(completion_buf.size()), &count,
            timeout, FALSE);
        // 失败的 ConnectEx 仍可能已经取出完成包。先处理包，再把一次也没取到当成等待失败。
        // 等到超时不是失败，空闲定时器要在下一轮 AdvanceIdle 里到期。
        if (count == 0) {
            if (!ok && GetLastError() != WAIT_TIMEOUT) {
                fatal = true;
                fatal_detail = "GetQueuedCompletionStatusEx failed";
                DrainStop();
                if (++enter_failures > 2) break;
            }
            continue;
        }
        enter_failures = 0;
        for (ULONG i = 0; i < count; ++i) HandleWindows(completion_buf[i]);
        RetireListeners();
        if ((draining || fatal) && Idle()) break;
#else
        // 先收割，再决定要不要睡。溢出链表里的 accept 完成已经把描述符装进进程，不看就会泄漏。
        Reap();
        RetireListeners();
        if (ring.NeedsFlush() && ring.Peek() == nullptr) {
            // 标志清不掉就不要空转。已知连接仍由析构关闭。
            if (++flush_stalls > 8) {
                fatal = true;
                fatal_detail = "completion overflow did not flush";
                DrainStop();
                break;
            }
        } else {
            flush_stalls = 0;
        }
        if (fatal && enter_failures > 2) break;
        if ((draining || fatal) && Idle() && !ring.NeedsFlush() && ring.Peek() == nullptr) break;
        AdvanceIdle();
        const bool have = ring.Peek() != nullptr || ring.NeedsFlush();
        __kernel_timespec timeout{};
        const __kernel_timespec* timeout_ptr = nullptr;
        if (!have) {
            if (const auto budget = NextWait()) {
                if (budget->count() <= 0) {
                    timeout.tv_nsec = 1000000;
                } else {
                    const auto sec = std::chrono::duration_cast<std::chrono::seconds>(*budget);
                    timeout.tv_sec = static_cast<std::int64_t>(sec.count());
                    timeout.tv_nsec = static_cast<std::int64_t>((*budget - sec).count());
                }
                timeout_ptr = &timeout;
            }
        }
        const int rc = ring.Enter(have ? 0u : 1u, timeout_ptr);
        // 等到超时不是环故障。空闲定时器在下一轮 AdvanceIdle 里到期。
        if (rc < 0 && rc != -EAGAIN && rc != -EBUSY && rc != -ETIME) {
            fatal = true;
            fatal_detail = "io_uring_enter failed";
            DrainStop();
            if (++enter_failures > 2) break;
            continue;
        }
        enter_failures = 0;
        Reap();
        RetireListeners();
        if ((draining || fatal) && Idle() && !ring.NeedsFlush() && ring.Peek() == nullptr) break;
#endif
    }
    RetireListeners();
    if (!fatal) return {};
    return Fail(Errc::io_error, fatal_detail != nullptr ? fatal_detail : "io submission failed");
}

#if defined(_WIN32)

Status TcpEngine::Impl::EnsureAcceptEx(Socket socket) {
    if (accept_ex != nullptr) return {};
    DWORD bytes = 0;
    GUID guid = WSAID_ACCEPTEX;
    if (WSAIoctl(socket, SIO_GET_EXTENSION_FUNCTION_POINTER, &guid, sizeof(guid), &accept_ex,
                 sizeof(accept_ex), &bytes, nullptr, nullptr) != 0) {
        return OsFail("AcceptEx", WSAGetLastError());
    }
    return {};
}

Status TcpEngine::Impl::EnsureConnectEx(Socket socket) {
    if (connect_ex != nullptr) return {};
    DWORD bytes = 0;
    GUID guid = WSAID_CONNECTEX;
    if (WSAIoctl(socket, SIO_GET_EXTENSION_FUNCTION_POINTER, &guid, sizeof(guid), &connect_ex,
                 sizeof(connect_ex), &bytes, nullptr, nullptr) != 0) {
        return OsFail("ConnectEx", WSAGetLastError());
    }
    return {};
}

bool TcpEngine::Impl::PostAccept(std::uint32_t listener_index, bool) {
    Listener& listener = listeners[listener_index];
    if (Status loaded = EnsureAcceptEx(listener.fd); !loaded) return false;
    const std::uint32_t op_index = AllocOp();
    if (op_index == kNoOp) return false;
    const Socket child = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (child == kInvalidSocket) {
        ReleaseOp(op_index);
        return false;
    }
    if (CreateIoCompletionPort(reinterpret_cast<HANDLE>(child), iocp, 0, 0) == nullptr) {
        CloseSocket(child);
        ReleaseOp(op_index);
        return false;
    }
    Op& op = ops[op_index];
    op.kind = OpKind::Accept;
    op.slot = listener_index;
    op.fd = child;
    op.overlapped = {};
    DWORD bytes = 0;
    const BOOL ok = accept_ex(listener.fd, child, op.accept_buf, 0, sizeof(sockaddr_in) + 16,
                              sizeof(sockaddr_in) + 16, &bytes, &op.overlapped);
    if (!ok && WSAGetLastError() != ERROR_IO_PENDING) {
        CloseSocket(child);
        op.fd = kInvalidSocket;
        ReleaseOp(op_index);
        return false;
    }
    ++listener.inflight;
    ++outstanding;
    return true;
}

Status TcpEngine::Impl::SubmitConnect(Ipv4Address address, ConnectHandler handler, void* user) {
    if (!CanSubmit()) return Fail(Errc::closed, "tcp engine is stopped");
    const std::uint32_t op_index = AllocOp();
    if (op_index == kNoOp) {
        need_pump = true;
        return Fail(Errc::resource_exhausted, "no operation slot");
    }
    const Socket socket = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (socket == kInvalidSocket) {
        const int err = WSAGetLastError();
        ReleaseOp(op_index);
        return OsFail("socket", err);
    }
    ApplySocketOptions(socket);
    sockaddr_in any{};
    any.sin_family = AF_INET;
    if (bind(socket, reinterpret_cast<sockaddr*>(&any), sizeof(any)) != 0 ||
        CreateIoCompletionPort(reinterpret_cast<HANDLE>(socket), iocp, 0, 0) == nullptr) {
        const int err = WSAGetLastError();
        CloseSocket(socket);
        ReleaseOp(op_index);
        return OsFail("connect setup", err);
    }
    if (Status loaded = EnsureConnectEx(socket); !loaded) {
        CloseSocket(socket);
        ReleaseOp(op_index);
        return loaded;
    }
#ifdef INFRA_ENABLE_TEST_HOOKS
    if (fast_connect_failure) {
        TCP_INITIAL_RTO_PARAMETERS rto{};
        // 0 是“默认重传”，这台运行环境大约 2 秒才失败，和测试时限撞在一起。
        // 254 表示一次都不重传，关掉的环回端口会马上完成。
        rto.Rtt = TCP_INITIAL_RTO_UNSPECIFIED_RTT;
        rto.MaxSynRetransmissions = TCP_INITIAL_RTO_NO_SYN_RETRANSMISSIONS;
        DWORD ignored = 0;
        if (WSAIoctl(socket, SIO_TCP_INITIAL_RTO, &rto, sizeof(rto), nullptr, 0, &ignored, nullptr,
                     nullptr) != 0) {
            const int err = WSAGetLastError();
            CloseSocket(socket);
            ReleaseOp(op_index);
            return OsFail("SIO_TCP_INITIAL_RTO", err);
        }
    }
#endif
    Op& op = ops[op_index];
    op.kind = OpKind::Connect;
    op.fd = socket;
    op.addr = ToSockaddr(address);
    op.on_connect = handler;
    op.connect_user = user;
    op.overlapped = {};
    const BOOL ok = connect_ex(socket, reinterpret_cast<sockaddr*>(&op.addr), sizeof(op.addr), nullptr, 0,
                               nullptr, &op.overlapped);
    if (!ok && WSAGetLastError() != ERROR_IO_PENDING) {
        const int err = WSAGetLastError();
        CloseSocket(socket);
        op.fd = kInvalidSocket;
        ReleaseOp(op_index);
        return OsFail("ConnectEx", err);
    }
    ++outstanding;
    return {};
}

void TcpEngine::Impl::PostRecv(std::uint32_t index) {
    Conn& conn = conns[index];
    if (!CanSubmit()) return;
    if (!conn.want_recv || conn.recv_inflight || conn.closing || !conn.used) return;
    const std::uint32_t op_index = AllocOp();
    if (op_index == kNoOp) {
        need_pump = true;
        return;
    }
    Op& op = ops[op_index];
    op.kind = OpKind::Recv;
    op.slot = index;
    op.overlapped = {};
    op.wsabuf.buf = reinterpret_cast<char*>(ReadSlot(index));
    op.wsabuf.len = options.read_buffer_bytes;
    DWORD flags = 0;
    DWORD bytes = 0;
    const int rc = WSARecv(conn.fd, &op.wsabuf, 1, &bytes, &flags, &op.overlapped, nullptr);
    if (rc != 0 && WSAGetLastError() != ERROR_IO_PENDING) {
        const int err = WSAGetLastError();
        ReleaseOp(op_index);
        if (conn.used && !conn.closing) BeginClose(index, OsError("recv", err));
        return;
    }
    conn.recv_inflight = true;
    conn.recv_cancel = false;
    conn.recv_user = UserData(op_index);
    ++outstanding;
    NoteIo(true, true);
}

void TcpEngine::Impl::PostSend(std::uint32_t index) {
    Conn& conn = conns[index];
    if (!CanSubmit()) return;
    if (conn.send_inflight || conn.qsize == 0 || conn.closing || conn.write_shut || !conn.used ||
        conn.queue.empty()) {
        return;
    }
    const std::uint32_t op_index = AllocOp();
    if (op_index == kNoOp) {
        need_pump = true;
        return;
    }
    Buffer& front = conn.queue[conn.qhead];
    const auto view = front.View();
    if (conn.send_offset > view.size()) {
        ReleaseOp(op_index);
        return;
    }
    Op& op = ops[op_index];
    op.kind = OpKind::Send;
    op.slot = index;
    op.overlapped = {};
    op.wsabuf.buf = const_cast<char*>(reinterpret_cast<const char*>(view.data() + conn.send_offset));
    op.wsabuf.len = static_cast<ULONG>(view.size() - conn.send_offset);
    DWORD bytes = 0;
    const int rc = WSASend(conn.fd, &op.wsabuf, 1, &bytes, 0, &op.overlapped, nullptr);
    if (rc != 0 && WSAGetLastError() != ERROR_IO_PENDING) {
        const int err = WSAGetLastError();
        ReleaseOp(op_index);
        if (conn.used && !conn.closing) BeginClose(index, OsError("send", err));
        return;
    }
    conn.send_inflight = true;
    conn.send_cancel = false;
    conn.send_user = UserData(op_index);
    ++outstanding;
    NoteIo(false, true);
}

void TcpEngine::Impl::CancelUser(std::uint64_t target, bool& flag) {
    if (flag) return;
    Op* op = FindOp(target);
    if (op == nullptr) {
        flag = true;
        return;
    }
    Socket socket = op->fd;
    if (op->kind == OpKind::Recv || op->kind == OpKind::Send) socket = conns[op->slot].fd;
    else if (op->kind == OpKind::Accept) socket = listeners[op->slot].fd;
    if (socket != kInvalidSocket) CancelIoEx(reinterpret_cast<HANDLE>(socket), &op->overlapped);
    flag = true;
}

bool TcpEngine::Impl::ArmWake() { return true; }

void TcpEngine::Impl::HandleWindows(const OVERLAPPED_ENTRY& entry) {
    if (entry.lpCompletionKey == 1 || entry.lpOverlapped == nullptr) {
        DrainStop();
        return;
    }
    Op* op = reinterpret_cast<Op*>(entry.lpOverlapped);
    if (!op->live) return;
    Socket socket = op->fd;
    if (op->kind == OpKind::Recv || op->kind == OpKind::Send) socket = conns[op->slot].fd;
    DWORD bytes = 0;
    DWORD flags = 0;
    const BOOL ok = socket == kInvalidSocket
                        ? FALSE
                        : WSAGetOverlappedResult(socket, &op->overlapped, &bytes, FALSE, &flags);
    int res = 0;
    if (!ok) {
        const int err = WSAGetLastError();
        res = err == WSA_OPERATION_ABORTED ? -ECANCELED : -err;
    } else if (op->kind == OpKind::Recv || op->kind == OpKind::Send) {
        res = static_cast<int>(bytes);
    }
    if (op->kind == OpKind::Accept) {
        const std::uint32_t op_index = static_cast<std::uint32_t>(op - ops.data());
        const std::uint32_t slot = op->slot;
        Listener& listener = listeners[slot];
        if (res == 0) {
            const Socket listen_fd = listener.fd;
            setsockopt(op->fd, SOL_SOCKET, SO_UPDATE_ACCEPT_CONTEXT,
                       reinterpret_cast<const char*>(&listen_fd), sizeof(listen_fd));
            const Socket accepted = op->fd;
            op->fd = kInvalidSocket;
            if (listener.inflight > 0) --listener.inflight;
            ReleaseOp(op_index);
            if (outstanding > 0) --outstanding;
            Adopt(slot, accepted);
        } else {
            // 对端在 AcceptEx 完成前已经复位或关闭。这次握手在 Linux 上仍会 accept 成功，
            // 随后由 recv 的 EOF 或错误关掉。这里同样交付，不能把套接字直接丢掉。
            const int err = -res;
            const bool peer_gone = err == WSAECONNRESET || err == WSAECONNABORTED || err == WSAENETRESET ||
                                   err == WSAESHUTDOWN || err == ERROR_NETNAME_DELETED ||
                                   err == ERROR_CONNECTION_ABORTED;
            if (peer_gone && op->fd != kInvalidSocket) {
                const Socket listen_fd = listener.fd;
                setsockopt(op->fd, SOL_SOCKET, SO_UPDATE_ACCEPT_CONTEXT,
                           reinterpret_cast<const char*>(&listen_fd), sizeof(listen_fd));
                const Socket accepted = op->fd;
                op->fd = kInvalidSocket;
                if (listener.inflight > 0) --listener.inflight;
                ReleaseOp(op_index);
                if (outstanding > 0) --outstanding;
                Adopt(slot, accepted);
            } else {
                CloseSocket(op->fd);
                op->fd = kInvalidSocket;
                if (listener.inflight > 0) --listener.inflight;
                ReleaseOp(op_index);
                if (outstanding > 0) --outstanding;
            }
        }
        if (draining) RetireListeners();
        else ArmAccepts();
        return;
    }
    if (op->kind == OpKind::Connect && res == 0) {
        setsockopt(op->fd, SOL_SOCKET, SO_UPDATE_CONNECT_CONTEXT, nullptr, 0);
    }
    switch (op->kind) {
    case OpKind::Connect: OnConnect(*op, res); break;
    case OpKind::Recv: OnRecv(*op, res, 0); break;
    case OpKind::Send: OnSend(*op, res, 0); break;
    case OpKind::Shutdown: break;
    case OpKind::Cancel: OnCancel(static_cast<std::uint32_t>(op - ops.data())); break;
    case OpKind::Wake: OnWake(static_cast<std::uint32_t>(op - ops.data())); break;
    case OpKind::Accept: break;
    }
}
#endif

TcpEngine::TcpEngine(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

Result<std::unique_ptr<TcpEngine>> TcpEngine::Create(TcpEngineOptions options) {
#if defined(_WIN32)
    static bool started = false;
    if (!started) {
        WSADATA data{};
        if (WSAStartup(MAKEWORD(2, 2), &data) != 0) return OsFail("WSAStartup", WSAGetLastError());
        started = true;
    }
#endif
    auto impl = Impl::Open(std::move(options));
    if (!impl) return std::unexpected(impl.error());
    return std::unique_ptr<TcpEngine>(new TcpEngine(std::move(*impl)));
}

TcpEngine::~TcpEngine() {
    if (impl_ == nullptr) return;
    // callback_depth 只由所属线程改。别的线程析构时不能读它，否则和 Invoke 竞争。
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

Result<Ipv4Address> TcpEngine::Listen(Ipv4Address address, AcceptHandler handler, void* user) {
    if (Status admitted = impl_->Admit(); !admitted) return std::unexpected(admitted.error());
    if (handler == nullptr) return Fail(Errc::invalid_argument, "accept handler is required");
    if (impl_->listeners.size() >= kMaxListeners) return Fail(Errc::resource_exhausted, "too many listeners");
    const Socket socket =
#if defined(_WIN32)
        ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
#else
        ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, IPPROTO_TCP);
#endif
    if (socket == kInvalidSocket) return OsFail("socket", OsErrno());
    const int on = 1;
#if defined(_WIN32)
    setsockopt(socket, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&on), sizeof(on));
    if (impl_->iocp != nullptr &&
        CreateIoCompletionPort(reinterpret_cast<HANDLE>(socket), impl_->iocp, 0, 0) == nullptr) {
        const int err = OsErrno();
        CloseSocket(socket);
        return OsFail("associate listener", err);
    }
#else
    setsockopt(socket, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
    if (impl_->options.fixed_file_accept) impl_->ApplySocketOptions(socket);
#endif
    if (impl_->options.reuse_port) {
#if defined(SO_REUSEPORT) && !defined(_WIN32)
        if (setsockopt(socket, SOL_SOCKET, SO_REUSEPORT, &on, sizeof(on)) != 0) {
            const int err = errno;
            CloseSocket(socket);
            return OsFail("SO_REUSEPORT", err);
        }
#else
        CloseSocket(socket);
        return Fail(Errc::not_supported, "SO_REUSEPORT is not available");
#endif
    }
    sockaddr_in bound = ToSockaddr(address);
    if (bind(socket, reinterpret_cast<sockaddr*>(&bound), sizeof(bound)) != 0) {
        const int err = OsErrno();
        CloseSocket(socket);
        return OsFail("bind", err);
    }
    const int backlog = static_cast<int>((std::max)(std::uint32_t{128}, impl_->options.accept_batch));
    if (listen(socket, backlog) != 0) {
        const int err = OsErrno();
        CloseSocket(socket);
        return OsFail("listen", err);
    }
    socklen_t len = sizeof(bound);
    if (getsockname(socket, reinterpret_cast<sockaddr*>(&bound), &len) != 0) {
        const int err = OsErrno();
        CloseSocket(socket);
        return OsFail("getsockname", err);
    }
    Listener listener;
    listener.fd = socket;
    listener.active = true;
    listener.handler = handler;
    listener.user = user;
#if defined(_WIN32)
    listener.multishot = false;
#else
    listener.multishot = impl_->accept_multishot;
    if (impl_->refs_fixed) {
        const int slot = 1 + static_cast<int>(impl_->listeners.size());
        if (Status installed = impl_->InstallFixed(slot, static_cast<int>(socket)); !installed) {
            CloseSocket(socket);
            return std::unexpected(installed.error());
        }
        listener.fixed_slot = slot;
    }
#endif
    try {
        impl_->listeners.push_back(listener);
    } catch (const std::bad_alloc&) {
#if !defined(_WIN32)
        if (listener.fixed_slot >= 0) (void)impl_->UpdateFixedSlot(listener.fixed_slot, -1);
#endif
        CloseSocket(socket);
        return Fail(Errc::out_of_memory, "listener");
    }
    if (impl_->running.load(std::memory_order_acquire)) impl_->ArmAccepts();
    return FromSockaddr(bound);
}

Status TcpEngine::Connect(Ipv4Address address, ConnectHandler handler, void* user) {
    if (Status admitted = impl_->Admit(); !admitted) return admitted;
    if (handler == nullptr) return Fail(Errc::invalid_argument, "connect handler is required");
    if (!impl_->running.load(std::memory_order_acquire)) {
        if (impl_->pending.size() >= impl_->options.max_connections) {
            return Fail(Errc::resource_exhausted, "too many pending connects");
        }
        try {
            impl_->pending.push_back(PendingConnect{address, handler, user, true});
        } catch (const std::bad_alloc&) {
            return Fail(Errc::out_of_memory, "pending connect");
        }
        return {};
    }
    return impl_->SubmitConnect(address, handler, user);
}

Status TcpEngine::SetReadHandler(ReadHandler handler, void* user) {
    if (Status admitted = impl_->Admit(); !admitted) return admitted;
    impl_->read_handler = handler;
    impl_->read_user = user;
    if (handler == nullptr) {
        for (auto& conn : impl_->conns) conn.want_recv = false;
        return {};
    }
    for (auto& conn : impl_->conns) {
        if (conn.used && !conn.closing) conn.want_recv = true;
    }
    impl_->need_pump = true;
    impl_->Pump();
    return {};
}

Status TcpEngine::SetCloseHandler(CloseHandler handler, void* user) {
    if (Status admitted = impl_->Admit(); !admitted) return admitted;
    impl_->close_handler = handler;
    impl_->close_user = user;
    return {};
}

Status TcpEngine::Write(Connection connection, Buffer& data) {
    if (Status admitted = impl_->Admit(); !admitted) return admitted;
    Conn* conn = impl_->Lookup(connection);
    if (conn == nullptr || conn->closing || conn->write_shutdown) {
        return Fail(Errc::closed, "connection is closed");
    }
    if (data.Empty()) return {};
    if (conn->queue.empty() || impl_->QueueWouldFill(*conn, data.Size())) {
        impl_->stat_queue_full.Increment();
        return Fail(Errc::queue_full, "write queue is full");
    }
    const auto bytes = data.Size();
    conn->queue[conn->qtail] = std::move(data);
    conn->qtail = (conn->qtail + 1) % static_cast<std::uint32_t>(conn->queue.size());
    ++conn->qsize;
    conn->queued_bytes += bytes;
    impl_->PostSend(connection.index());
    impl_->ArmWrite(connection.index());
    return {};
}

Status TcpEngine::ShutdownWrite(Connection connection) {
    if (Status admitted = impl_->Admit(); !admitted) return admitted;
    Conn* conn = impl_->Lookup(connection);
    if (conn == nullptr || conn->closing) return Fail(Errc::closed, "connection is closed");
    if (!conn->write_shutdown) conn->write_shutdown = true;
    const Status status = impl_->TryShutdownWrite(connection.index());
    impl_->ArmWrite(connection.index());
    return status;
}

Status TcpEngine::Close(Connection connection) {
    if (!impl_->OnOwner()) return Fail(Errc::busy, "tcp engine is owned by another thread");
    Conn* conn = impl_->Lookup(connection);
    if (conn == nullptr) return Fail(Errc::closed, "connection is closed");
    if (conn->closing) return {};
    impl_->BeginClose(connection.index(), Error{Errc::closed, "closed"});
    return {};
}

Status TcpEngine::Run() {
    // 不在这里读 callback_depth：那是所属线程的普通整数。run_active 在锁内，
    // 第二次 Run（含回调里重入）都会得到 busy。
    {
        std::lock_guard lock(impl_->run_mu);
        if (impl_->run_active || impl_->running.load(std::memory_order_relaxed)) {
            return Fail(Errc::busy, "tcp engine is already running");
        }
        impl_->owner.store(std::this_thread::get_id(), std::memory_order_release);
        impl_->running.store(true, std::memory_order_release);
        impl_->run_active = true;
    }
    struct Exit {
        Impl* impl;
        ~Exit() {
            impl->running.store(false, std::memory_order_release);
            // 持锁清标志再唤醒。否则等待析构的线程会在 notify_all 返回前销毁条件变量。
            std::lock_guard lock(impl->run_mu);
            impl->run_active = false;
            impl->run_cv.notify_all();
        }
    } exit{impl_.get()};
    if (impl_->stop.load(std::memory_order_acquire)) {
        impl_->draining = true;
        impl_->FailPending();
        impl_->RetireListeners();
        return {};
    }
    return impl_->Loop();
}

void TcpEngine::Stop() noexcept {
    impl_->stop.store(true, std::memory_order_release);
    impl_->Wake();
}

TcpStats TcpEngine::Stats() const noexcept {
    TcpStats stats;
    stats.queue_full = impl_->stat_queue_full.Value();
    stats.dropped_accepts = impl_->stat_dropped.Value();
    stats.callback_exceptions = impl_->stat_exceptions.Value();
    const auto connections = impl_->stat_connections.Value();
    stats.connections = connections > 0 ? static_cast<std::uint64_t>(connections) : 0;
    stats.bytes_received = impl_->stat_bytes_received.Value();
    stats.bytes_sent = impl_->stat_bytes_sent.Value();
    return stats;
}

#ifdef INFRA_ENABLE_TEST_HOOKS
TcpEngine::TestObservation TcpEngine::TestState() const noexcept {
    TestObservation out;
    out.recv_inflight = impl_->hook_recv.load(std::memory_order_relaxed);
    out.send_inflight = impl_->hook_send.load(std::memory_order_relaxed);
    out.cancel_completions = impl_->hook_cancel.load(std::memory_order_relaxed);
    out.io_completions = impl_->hook_io.load(std::memory_order_relaxed);
    out.max_recv_inflight = impl_->hook_max_recv.load(std::memory_order_relaxed);
    out.max_send_inflight = impl_->hook_max_send.load(std::memory_order_relaxed);
    return out;
}

Status TcpEngine::TestSetSendBuffer(Connection connection, int bytes) {
    if (Status admitted = impl_->Admit(); !admitted) return admitted;
    Conn* conn = impl_->Lookup(connection);
    if (conn == nullptr || conn->closing) return Fail(Errc::closed, "connection is closed");
    if (conn->fd == kInvalidSocket) return Fail(Errc::not_supported, "fixed-file connection has no process descriptor");
#if defined(_WIN32)
    if (setsockopt(conn->fd, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&bytes), sizeof(bytes)) != 0) {
        return OsFail("SO_SNDBUF", OsErrno());
    }
#else
    if (setsockopt(conn->fd, SOL_SOCKET, SO_SNDBUF, &bytes, sizeof(bytes)) != 0) {
        return OsFail("SO_SNDBUF", OsErrno());
    }
#endif
    return {};
}

Status TcpEngine::TestArmFastConnectFailure() {
    if (Status admitted = impl_->Admit(); !admitted) return admitted;
    impl_->fast_connect_failure = true;
    return {};
}
#endif

} // namespace infra::net
