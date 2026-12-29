// ============================================================================
// 文件: src/platform/linux/io_uring_async_io.cpp
// 模块: I/O 平台实现：Linux io_uring 原生异步后端
// 职责: 管理 SQE 提交、CQE 收割、请求注册表、注册资源、Socket multishot 与 SEND_ZC 生命周期。
// 核心不变量:
//   - 每个已提交请求先进入 pending_，再提交 SQE；CQ dispatcher 只能通过 user_data 找到仍然存活的 Operation。
//   - Cancel SQE 的 CQE 只表示取消请求的处理结果；原始 I/O CQE 才是释放 Buffer、文件状态和在途计数的权威终态。
//   - 所有 SQ 提交路径使用 mutex_ 串行化；Dispatcher 独立消费 CQ，不调用会隐式提交 timeout SQE 的等待 helper。
//   - Registered Buffer / Fixed File / provided-buffer ring 在内核可能引用它们期间不得注销、复用或释放。
//   - Append 的完整尾部范围在 SQE 成功提交后永久预留；短写续传只推进请求内部 completed，不回收已预留尾部。
//   - Shutdown 先停止 admission 并请求 multishot 取消，再等待 pending_ 为空，最后注销资源并销毁 ring。
// 性能与进展: SQPOLL、注册资源和 multishot 都是 opt-in；队列容量限制的是已接受请求数量，不承诺 lock-free/wait-free。
// 平台边界: 仅 Linux；Windows 对应实现位于 iocp_async_io.cpp。
// ============================================================================

#include "native_async_io_backend.hpp"
#include "open_failure_injection.hpp"

#include <liburing.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <climits>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <cstring>
#include <cstddef>
#include <cstdint>
#include <fcntl.h>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <utility>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <unistd.h>

namespace infra::io::detail {
namespace {

Errc MapErrno(int value) noexcept {
    if (value == ENOENT || value == ENOTDIR) return Errc::not_found;
    if (value == EACCES || value == EPERM) return Errc::permission_denied;
    if (value == EEXIST) return Errc::already_exists;
    if (value == ECANCELED) return Errc::cancelled;
#ifdef EOPNOTSUPP
    if (value == EOPNOTSUPP) return Errc::not_supported;
#endif
#ifdef ENOTSUP
    if (value == ENOTSUP) return Errc::not_supported;
#endif
    if (value == EINVAL || value == EOVERFLOW) return Errc::out_of_range;
    return Errc::io_error;
}

std::unexpected<Error> LinuxError(const char* operation, int value) {
    return Fail(MapErrno(value), operation,
                std::error_code(value, std::generic_category()));
}

template <class T>
NativeAsyncIoRequest<T> ReadyRequest(Result<T> result) {
    std::promise<Result<T>> promise;
    auto future = promise.get_future();
    promise.set_value(std::move(result));
    return NativeAsyncIoRequest<T>(std::move(future));
}

class LinuxIoUringBackend;

// 一组 io_uring provided buffers。ring 中的 buffer address 必须比任何在飞 multishot SQE 更长寿；
// 只在消费方已归还槽位且原始 multishot 操作终止后，才允许 unregister/free。
struct LinuxProvidedBufferPool final {
    unsigned group_id{0};
    unsigned entries{0};
    std::size_t buffer_size{0};
    io_uring_buf_ring* ring{nullptr};
    std::vector<void*> buffers;

    ~LinuxProvidedBufferPool() {
        for (void* buffer : buffers) std::free(buffer);
    }
};

class LinuxSocketState final : public NativeAsyncSocketState {
public:
    LinuxSocketState(int descriptor, int socket_type,
                     std::weak_ptr<LinuxIoUringBackend> owner,
                     int fixed_slot) noexcept
        : descriptor_(descriptor), socket_type_(socket_type),
          owner_(std::move(owner)), fixed_slot_(fixed_slot) {}
    ~LinuxSocketState() override;

    [[nodiscard]] int Descriptor() const noexcept { return descriptor_; }
    [[nodiscard]] int FixedSlot() const noexcept { return fixed_slot_; }
    [[nodiscard]] int SocketType() const noexcept { return socket_type_; }

private:
    int descriptor_{-1};
    int socket_type_{0};
    std::weak_ptr<LinuxIoUringBackend> owner_;
    int fixed_slot_{-1};
};

// 对应用层暴露的 multishot 队列状态。CQE 到达后先把 provided buffer 复制成独立拥有型 Buffer，再入队；
// Next 取出该副本时即可归还内核槽位，返回给应用的 Buffer 不再依赖 provided-buffer pool 的内存。
class LinuxReadStreamState final
    : public NativeAsyncReadStreamState,
      public std::enable_shared_from_this<LinuxReadStreamState> {
public:
    struct QueuedBuffer final {
        Buffer buffer;
        unsigned buffer_id{0};
    };

    LinuxReadStreamState(
        std::weak_ptr<LinuxIoUringBackend> owner,
        std::shared_ptr<LinuxSocketState> socket,
        std::shared_ptr<LinuxProvidedBufferPool> pool) noexcept
        : owner_(std::move(owner)), socket_(std::move(socket)),
          pool_(std::move(pool)) {}

    [[nodiscard]] Result<std::optional<Buffer>> Next() override;
    void Cancel() noexcept override;

    void SetActive(std::uint64_t id) noexcept {
        std::lock_guard lock(mutex_);
        active_ = true;
        operation_id_ = id;
        rearm_pending_ = false;
    }
    void MarkInactive(bool rearm, std::optional<Error> error = std::nullopt) noexcept {
        std::lock_guard lock(mutex_);
        active_ = false;
        operation_id_ = 0;
        rearm_pending_ = rearm;
        if (error.has_value()) {
            // 保留最初的流错误；后续取消 CQE 只负责结束内核生命周期，不应覆盖原始故障原因。
            if (!terminal_error_.has_value())
                terminal_error_ = std::move(error);
            finished_ = true;
            rearm_pending_ = false;
        }
        changed_.notify_all();
    }
    void MarkFinished(std::optional<Error> error = std::nullopt) noexcept {
        MarkInactive(false, std::move(error));
        std::lock_guard lock(mutex_);
        finished_ = true;
        changed_.notify_all();
    }
    // 队列保存的是从 provided buffer 复制出的拥有型 Buffer。deque 分配可能失败，因此捕获异常并终结应用流；
    // 调用方仍必须取消活动 multishot，并保留 pool，直到原始终态 CQE 到达后才能释放内核缓冲区。
    [[nodiscard]] bool Enqueue(Buffer buffer, unsigned id) noexcept {
        try {
            std::lock_guard lock(mutex_);
            queue_.push_back(QueuedBuffer{std::move(buffer), id});
            changed_.notify_all();
            return true;
        } catch (...) {
            MarkFinished(Error{
                Errc::out_of_memory,
                "multishot receive queue allocation failed", {}});
            return false;
        }
    }
    [[nodiscard]] bool NeedsRearm() const noexcept {
        std::lock_guard lock(mutex_);
        return rearm_pending_ && !active_ && !finished_;
    }
    [[nodiscard]] bool Finished() const noexcept {
        std::lock_guard lock(mutex_);
        return finished_;
    }
    [[nodiscard]] std::uint64_t OperationId() const noexcept {
        std::lock_guard lock(mutex_);
        return operation_id_;
    }
    [[nodiscard]] std::shared_ptr<LinuxProvidedBufferPool> Pool() const noexcept {
        return pool_;
    }
    [[nodiscard]] std::shared_ptr<LinuxSocketState> Socket() const noexcept {
        return socket_;
    }
    [[nodiscard]] std::weak_ptr<LinuxIoUringBackend> Owner() const noexcept {
        return owner_;
    }

private:
    std::weak_ptr<LinuxIoUringBackend> owner_;
    std::shared_ptr<LinuxSocketState> socket_;
    std::shared_ptr<LinuxProvidedBufferPool> pool_;
    mutable std::mutex mutex_;
    std::condition_variable changed_;
    std::deque<QueuedBuffer> queue_;
    std::uint64_t operation_id_{0};
    bool active_{false};
    bool rearm_pending_{false};
    bool finished_{false};
    bool error_delivered_{false};
    std::optional<Error> terminal_error_;
};

// 文件状态持有原生 fd、访问权限、已知长度和逻辑 Append 游标。
// Operation 保存 shared_ptr<LinuxFileState>，保证内核仍可能访问 fd 时状态不会析构。
class LinuxFileState final : public NativeAsyncFileState {
public:
    LinuxFileState(int descriptor, std::uint64_t size,
                   bool readable, bool writable,
                   std::weak_ptr<LinuxIoUringBackend> owner,
                   int fixed_slot) noexcept
        : descriptor_(descriptor),
          size_(size),
          append_offset_(size),
          readable_(readable),
          writable_(writable),
          owner_(std::move(owner)),
          fixed_slot_(fixed_slot) {}

    ~LinuxFileState() override;
    void AdoptNativeResources(int fd,std::uint64_t size,int slot) noexcept {
        descriptor_=fd; fixed_slot_=slot;
        size_.store(size,std::memory_order_relaxed);
        append_offset_.store(size,std::memory_order_relaxed);
    }

    [[nodiscard]] std::uint64_t Size() const noexcept override {
        return size_.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool CanRead() const noexcept override { return readable_; }
    [[nodiscard]] bool CanWrite() const noexcept override { return writable_; }

    void UpdateSize(std::uint64_t offset, std::size_t written) noexcept {
        // A zero-byte completion has no committed prefix; its offset must not enlarge the logical file size.
        if (written == 0 ||
            written > (std::numeric_limits<std::uint64_t>::max)() - offset)
            return;
        const auto candidate = offset + static_cast<std::uint64_t>(written);
        AdvanceMaximum(size_, candidate);
        AdvanceMaximum(append_offset_, candidate);
    }

    [[nodiscard]] std::uint64_t AppendOffset() const noexcept {
        return append_offset_.load(std::memory_order_acquire);
    }
    void AdvanceAppendOffset(std::uint64_t offset) noexcept {
        AdvanceMaximum(append_offset_, offset);
    }
    // 定位写提交时会把游标抬到请求末尾，避免并发 Append 覆盖仍可能被内核写入的区间。
    // 完成后若游标仍停在这次预留的末尾，收回未提交的尾部。已经再向前预留的不动。
    void ReleasePositionedTail(std::uint64_t reserved_end,
                               std::uint64_t committed_end) noexcept {
        if (committed_end > reserved_end) return;
        auto current = append_offset_.load(std::memory_order_relaxed);
        while (current == reserved_end && committed_end < current) {
            if (append_offset_.compare_exchange_weak(
                    current, committed_end, std::memory_order_release,
                    std::memory_order_relaxed))
                return;
        }
    }
    [[nodiscard]] int Descriptor() const noexcept { return descriptor_; }
    [[nodiscard]] int FixedSlot() const noexcept { return fixed_slot_; }
    [[nodiscard]] std::mutex& AppendMutex() noexcept { return append_mutex_; }

private:
    // 并发完成可能乱序到达，文件长度只能单调增加，不能被较早/较小的完成覆盖。
    // CAS 循环以 release 发布新上界；读取方使用 acquire 观察更新后的 Size/AppendOffset。
    static void AdvanceMaximum(
        std::atomic<std::uint64_t>& target, std::uint64_t candidate) noexcept {
        auto current = target.load(std::memory_order_relaxed);
        while (current < candidate &&
               !target.compare_exchange_weak(current, candidate,
                   std::memory_order_release, std::memory_order_relaxed)) {}
    }

private:
    int descriptor_{-1};
    std::atomic<std::uint64_t> size_{0};
    std::atomic<std::uint64_t> append_offset_{0};
    const bool readable_;
    const bool writable_;
    std::weak_ptr<LinuxIoUringBackend> owner_;
    int fixed_slot_{-1};
    std::mutex append_mutex_;
};

class LinuxIoUringBackend final
    : public NativeAsyncIoBackend,
      public std::enable_shared_from_this<LinuxIoUringBackend> {
private:
    enum class OperationKind { read, write, sync, recv_multishot, send_zc };

    // 一个 Operation 对应一个用户请求及其内核生命周期。pending_ 持有 shared_ptr，直到原始终态 CQE；
    // buffer/file/socket/stream/provided_pool 都放在同一对象中，避免请求句柄销毁后资源提前释放。
    // SEND_ZC 可能有数据 CQE 与后续 NOTIF CQE，故必须分别记录两者是否到达。
    struct Operation final {
        std::uint64_t id{0};
        OperationKind kind{OperationKind::read};
        std::shared_ptr<LinuxFileState> file;
        std::shared_ptr<LinuxSocketState> socket;
        std::shared_ptr<LinuxReadStreamState> stream;
        std::shared_ptr<LinuxProvidedBufferPool> provided_pool;
        Buffer buffer;
        std::uint64_t offset{0};
        std::size_t length{0};
        std::size_t completed{0};
        bool append_full_write{false};
        std::uint64_t append_before{0};
        unsigned kernel_cancel_retries{0};
        int registered_buffer_index{-1};
        std::atomic<bool> cancel_requested{false};
        bool send_zc_data_seen{false};
        bool send_zc_notification_seen{false};
        // Stream-side processing failure is not the kernel SQE terminal event when CQE_F_MORE is set.
        // Keep the Operation and provided-buffer pool alive until cancellation and the original terminal CQE.
        bool recv_failure_reported{false};
        bool recv_cancel_submitted{false};
        std::size_t send_zc_bytes{0};
        std::optional<Error> send_zc_failure;
        std::promise<Result<Buffer>> read_completion;
        std::promise<Result<std::size_t>> write_completion;
        std::promise<Status> sync_completion;
    };

public:
    explicit LinuxIoUringBackend(NativeAsyncIoOptions options)
        : options_(options), capacity_(options.queue_depth) {}

    ~LinuxIoUringBackend() override {
        const Status status = Shutdown();
        if (!status) std::terminate();
    }

    // 初始化顺序很重要：先创建 ring，再注册固定文件/Buffer，最后启动唯一 CQ dispatcher。
    // 任一阶段失败都按逆序释放已创建资源；不得遗留已经注册的用户态地址或可接收 CQE 的半成品线程。
    [[nodiscard]] Status Initialize() {
        io_uring_params parameters{};
        if (options_.sqpoll) {
            parameters.flags |= IORING_SETUP_SQPOLL;
            parameters.sq_thread_idle = options_.sqpoll_idle_ms;
        }
        const int result = ::io_uring_queue_init_params(
            static_cast<unsigned>(capacity_), &ring_, &parameters);
        if (result < 0) {
            const int error = -result;
            if (error == EPERM || error == EACCES || error == ENOSYS ||
                error == EOPNOTSUPP || error == EINVAL) {
                return Fail(Errc::not_supported,
                            "io_uring is unavailable or blocked by the host",
                            std::error_code(error, std::generic_category()));
            }
            return LinuxError("io_uring_queue_init_params", error);
        }

        ring_initialized_ = true;
        if (options_.sqpoll &&
            (parameters.features & IORING_FEAT_SQPOLL_NONFIXED) == 0 &&
            options_.registered_file_count == 0) {
            ::io_uring_queue_exit(&ring_);
            ring_initialized_ = false;
            return Fail(Errc::not_supported,
                        "this SQPOLL kernel requires a registered fixed-file table");
        }
        // 固定文件表在 ring 存活期间注册；后续打开文件时才分配具体 slot。
        const Status fixed_files = InitializeFixedFiles();
        if (!fixed_files) {
            ::io_uring_queue_exit(&ring_);
            ring_initialized_ = false;
            return fixed_files;
        }
        // 注册 Buffer 依赖 ring 与元数据表都已就绪；失败时注销/释放部分注册，之后才能安全销毁 ring。
        const Status fixed_buffers = InitializeRegisteredBuffers();
        if (!fixed_buffers) {
            DestroyRegisteredBuffers();
            if (fixed_files_registered_) {
                (void)::io_uring_unregister_files(&ring_);
                fixed_files_registered_ = false;
            }
            ::io_uring_queue_exit(&ring_);
            ring_initialized_ = false;
            return fixed_buffers;
        }
        try {
            dispatcher_ = std::thread([this] { Dispatch(); });
        } catch (const std::system_error& error) {
            DestroyRegisteredBuffers();
            if (fixed_files_registered_) {
                (void)::io_uring_unregister_files(&ring_);
                fixed_files_registered_ = false;
            }
            ::io_uring_queue_exit(&ring_);
            ring_initialized_ = false;
            return Fail(Errc::construction_failed,
                        "failed to start io_uring completion dispatcher",
                        error.code());
        }
        return {};
    }

    [[nodiscard]] Result<std::shared_ptr<NativeAsyncFileState>> OpenRead(
        const std::filesystem::path& path) override {
        std::shared_ptr<LinuxFileState> staged;
        try { staged=std::make_shared<LinuxFileState>(-1,0,true,false,weak_from_this(),-1); }
        catch(const std::bad_alloc&) { return Fail(Errc::out_of_memory,"native async file state allocation failed"); }
        std::lock_guard lock(mutex_);
        if(stopping_) return Fail(Errc::closed,"io_uring service is shutting down");
        const int fd=::open(path.c_str(),O_RDONLY|O_CLOEXEC|O_NONBLOCK);
        if(fd<0) { const int e=errno; return LinuxError("open native async read file",e); }
        struct stat info{};
        if(::fstat(fd,&info)!=0) { const int e=errno; (void)::close(fd); return LinuxError("fstat native async read file",e); }
        if(!S_ISREG(info.st_mode)||info.st_size<0) {
            (void)::close(fd);
            return Fail(Errc::invalid_argument,"native async read requires a regular file");
        }
        const auto slot=RegisterFixedFileLocked(fd);
        if(!slot) { (void)::close(fd); return std::unexpected(slot.error()); }
        staged->AdoptNativeResources(fd,static_cast<std::uint64_t>(info.st_size),*slot);
        return std::static_pointer_cast<NativeAsyncFileState>(staged);
    }

    [[nodiscard]] Result<std::shared_ptr<NativeAsyncFileState>> OpenWrite(
        const std::filesystem::path& path, WriteMode mode) override {
        if(mode!=WriteMode::truncate&&mode!=WriteMode::append)
            return Fail(Errc::invalid_argument,"native async write mode is invalid");
        std::shared_ptr<LinuxFileState> staged;
        if(detail::ConsumeOpenAllocationFailure(detail::OpenAllocationPoint::native_async_file_state))
            return Fail(Errc::out_of_memory,"injected native async file state allocation failure");
        try { staged=std::make_shared<LinuxFileState>(-1,0,true,true,weak_from_this(),-1); }
        catch(const std::bad_alloc&) { return Fail(Errc::out_of_memory,"native async file state allocation failed"); }

        std::lock_guard lock(mutex_);
        if(stopping_) return Fail(Errc::closed,"io_uring service is shutting down");
        // 固定文件表容量是提交前即可确定的条件；先检查，避免表满时 O_CREAT 留下空文件。
        if (fixed_files_registered_ &&
            std::find(registered_files_.begin(), registered_files_.end(), -1) ==
                registered_files_.end()) {
            return Fail(Errc::queue_full, "io_uring fixed-file table is full");
        }
        const int fd=::open(path.c_str(),O_CREAT|O_RDWR|O_CLOEXEC|O_NONBLOCK,0644);
        if(fd<0) { const int e=errno; return LinuxError("open native async write file",e); }
        struct stat info{};
        if(::fstat(fd,&info)!=0) { const int e=errno; (void)::close(fd); return LinuxError("fstat native async writable file",e); }
        if(!S_ISREG(info.st_mode)||info.st_size<0) {
            (void)::close(fd);
            return Fail(Errc::invalid_argument,"native async write requires a regular file");
        }
        const auto slot=RegisterFixedFileLocked(fd);
        if(!slot) { (void)::close(fd); return std::unexpected(slot.error()); }
        if(mode==WriteMode::truncate) {
            if(::ftruncate(fd,0)!=0) {
                const int e=errno;
                if(*slot>=0) ReleaseFixedFileLocked(*slot);
                (void)::close(fd);
                return LinuxError("ftruncate native async writable file",e);
            }
            info.st_size=0;
        }
        staged->AdoptNativeResources(fd,static_cast<std::uint64_t>(info.st_size),*slot);
        return std::static_pointer_cast<NativeAsyncFileState>(staged);
    }

    // 创建拥有型读请求并预先分配目标 Buffer。Submit 会先登记 Operation，再写入 SQE 并提交，
    // 因此即使内核立即完成，Dispatcher 也能在 pending_ 中找到对应状态。
    [[nodiscard]] Result<NativeAsyncIoRequest<Buffer>> ReadAt(
        std::shared_ptr<NativeAsyncFileState> file,
        std::uint64_t offset, std::size_t length) override {
        auto native = std::dynamic_pointer_cast<LinuxFileState>(std::move(file));
        if (!native) return Fail(Errc::invalid_argument, "invalid Linux async file");
        if (length != 0 &&
            (!ValidRange(offset, length) || length > UINT_MAX))
            return Fail(Errc::out_of_range, "io_uring read range exceeds supported size");
        const Status running = EnsureRunning();
        if (!running) return std::unexpected(running.error());
        if (length == 0) return ReadyRequest<Buffer>(Buffer{});

        try {
            auto operation = std::make_shared<Operation>();
            operation->kind = OperationKind::read;
            operation->file = std::move(native);
            operation->offset = offset;
            operation->length = length;
            operation->buffer.Resize(length);
            auto future = operation->read_completion.get_future();
            auto cancel = MakeCancel(operation);
            const auto submitted = Submit(operation);
            if (!submitted) return std::unexpected(submitted.error());
            return NativeAsyncIoRequest<Buffer>(
                std::move(future), std::move(cancel));
        } catch (const std::bad_alloc&) {
            return Fail(Errc::out_of_memory, "io_uring read request allocation failed");
        } catch (const std::exception& exception) {
            return Fail(Errc::construction_failed, exception.what());
        }
    }

    // 同一文件上的定位写与 Append 共用 AppendMutex，串行化 offset/append_offset 更新和 SQE 提交。
    // 定位写在提交成功后暂时把游标抬到请求末尾；完成时若没有更新的预留，未写入的尾部会收回。
    // Append 的预留在提交成功后不收回。提交失败时不得预留一个没有对应内核请求的区间。
    [[nodiscard]] Result<NativeAsyncIoRequest<std::size_t>> WriteAt(
        std::shared_ptr<NativeAsyncFileState> file,
        std::uint64_t offset, Buffer data) override {
        auto native = std::dynamic_pointer_cast<LinuxFileState>(std::move(file));
        if (!native) return Fail(Errc::invalid_argument, "invalid Linux async file");
        if (!data.Empty() &&
            (!ValidRange(offset, data.Size()) || data.Size() > UINT_MAX))
            return Fail(Errc::out_of_range, "io_uring write range exceeds supported size");
        const Status running = EnsureRunning();
        if (!running) return std::unexpected(running.error());
        if (data.Empty()) return ReadyRequest<std::size_t>(std::size_t{0});

        try {
            auto operation = std::make_shared<Operation>();
            operation->kind = OperationKind::write;
            // Keep a submission-stack reference: the CQ dispatcher may finish immediately after Submit,
            // but this frame still holds AppendMutex and must advance the reservation before returning.
            auto file_state = native;
            operation->file = std::move(native);
            std::lock_guard append_lock(file_state->AppendMutex());
            operation->offset = offset;
            operation->length = data.Size();
            operation->buffer = std::move(data);
            operation->append_before = file_state->AppendOffset();
            auto future = operation->write_completion.get_future();
            auto cancel = MakeCancel(operation);
            const auto submitted = Submit(operation);
            if (!submitted) return std::unexpected(submitted.error());
            file_state->AdvanceAppendOffset(
                offset + static_cast<std::uint64_t>(operation->length));
            return NativeAsyncIoRequest<std::size_t>(
                std::move(future), std::move(cancel));
        } catch (const std::bad_alloc&) {
            return Fail(Errc::out_of_memory, "io_uring write request allocation failed");
        } catch (const std::exception& exception) {
            return Fail(Errc::construction_failed, exception.what());
        }
    }

    // Append 的偏移由逻辑游标分配，而非依赖内核 O_APPEND 语义。
    // 在 AppendMutex 内读取当前尾部、验证范围、提交 SQE，并且仅在 Submit 成功后永久推进游标；
    // 后续取消/失败不会回滚，避免已可能被内核访问的区间被另一个 Append 覆盖。
    [[nodiscard]] Result<NativeAsyncIoRequest<std::size_t>> Append(
        std::shared_ptr<NativeAsyncFileState> file, Buffer data) override {
        auto native = std::dynamic_pointer_cast<LinuxFileState>(std::move(file));
        if (!native) return Fail(Errc::invalid_argument, "invalid Linux async file");
        if (data.Size() > UINT_MAX)
            return Fail(Errc::out_of_range, "io_uring append exceeds maximum request size");
        const Status running = EnsureRunning();
        if (!running) return std::unexpected(running.error());
        if (data.Empty()) return ReadyRequest<std::size_t>(std::size_t{0});

        try {
            auto operation = std::make_shared<Operation>();
            operation->kind = OperationKind::write;
            operation->append_full_write = true;
            // Pin the file state independently of Operation until the submit frame
            // releases AppendMutex and commits the reservation, even if a CQE arrives immediately.
            auto file_state = native;
            operation->file = std::move(native);
            std::lock_guard append_lock(file_state->AppendMutex());
            operation->offset = file_state->AppendOffset();
            if (!ValidRange(operation->offset, data.Size()))
                return Fail(Errc::out_of_range, "io_uring append range overflow");
            operation->length = data.Size();
            operation->buffer = std::move(data);
            auto future = operation->write_completion.get_future();
            auto cancel = MakeCancel(operation);
            const auto submitted = Submit(operation);
            if (!submitted) return std::unexpected(submitted.error());
            file_state->AdvanceAppendOffset(
                operation->offset + static_cast<std::uint64_t>(operation->length));
            return NativeAsyncIoRequest<std::size_t>(
                std::move(future), std::move(cancel));
        } catch (const std::bad_alloc&) {
            return Fail(Errc::out_of_memory, "io_uring append request allocation failed");
        } catch (const std::exception& exception) {
            return Fail(Errc::construction_failed, exception.what());
        }
    }

    [[nodiscard]] Result<NativeAsyncIoRequest<void>> Flush(
        std::shared_ptr<NativeAsyncFileState>) override {
        const Status running = EnsureRunning();
        if (!running) return std::unexpected(running.error());
        return ReadyRequest<void>(Status{});
    }

    // fsync 作为不可取消操作提交；Cancel API 不为该操作建立取消 SQE。
    // 原始 fsync CQE 返回真实耐久性结果，并负责释放 Operation 与文件状态引用。
    [[nodiscard]] Result<NativeAsyncIoRequest<void>> Sync(
        std::shared_ptr<NativeAsyncFileState> file) override {
        auto native = std::dynamic_pointer_cast<LinuxFileState>(std::move(file));
        if (!native) return Fail(Errc::invalid_argument, "invalid Linux async file");

        try {
            auto operation = std::make_shared<Operation>();
            operation->kind = OperationKind::sync;
            operation->file = std::move(native);
            auto future = operation->sync_completion.get_future();
            const auto submitted = Submit(operation);
            if (!submitted) return std::unexpected(submitted.error());
            // 已提交的 fsync 不可取消；必须等待原始 CQE 返回真实的耐久性结果，
            // 并由该完成事件释放请求状态。
            return NativeAsyncIoRequest<void>(std::move(future));
        } catch (const std::bad_alloc&) {
            return Fail(Errc::out_of_memory, "io_uring sync request allocation failed");
        } catch (const std::exception& exception) {
            return Fail(Errc::construction_failed, exception.what());
        }
    }

    [[nodiscard]] Result<std::shared_ptr<NativeAsyncSocketState>> AdoptSocket(
        std::uintptr_t native_socket) override {
        if (native_socket > static_cast<std::uintptr_t>(INT_MAX))
            return Fail(Errc::invalid_argument,
                        "native socket descriptor is outside the Linux fd range");
        const int source = static_cast<int>(native_socket);
        int socket_type = 0;
        socklen_t type_size = sizeof(socket_type);
        if (::getsockopt(source, SOL_SOCKET, SO_TYPE,
                         &socket_type, &type_size) != 0) {
            const int saved = errno;
            return LinuxError("getsockopt native async socket", saved);
        }
        if (socket_type != SOCK_STREAM)
            return Fail(Errc::not_supported,
                        "native async socket extensions currently require SOCK_STREAM");

        const int descriptor = ::fcntl(source, F_DUPFD_CLOEXEC, 0);
        if (descriptor < 0) {
            const int saved = errno;
            return LinuxError("duplicate native async socket", saved);
        }

        std::lock_guard lock(mutex_);
        if (stopping_ || shutdown_complete_) {
            (void)::close(descriptor);
            return Fail(Errc::closed, "io_uring service is shutting down");
        }
        const auto fixed_slot = RegisterFixedFileLocked(descriptor);
        if (!fixed_slot) {
            (void)::close(descriptor);
            return std::unexpected(fixed_slot.error());
        }
        try {
            return std::shared_ptr<NativeAsyncSocketState>(
                std::make_shared<LinuxSocketState>(
                    descriptor, socket_type, weak_from_this(), *fixed_slot));
        } catch (const std::bad_alloc&) {
            if (*fixed_slot >= 0) ReleaseFixedFileLocked(*fixed_slot);
            (void)::close(descriptor);
            return Fail(Errc::out_of_memory,
                        "native async socket state allocation failed");
        }
    }

    [[nodiscard]] Result<std::shared_ptr<NativeAsyncReadStreamState>>
    // 为每条流创建独立的 buffer group 和对齐内存池；buffer_count 必须是 2 的幂以满足 ring mask 算法。
    // pool 与 stream 均由 shared_ptr 持有，直到所有 CQE、队列消息和应用侧 Buffer 回收约定完成。
    ReceiveMultishot(
        std::shared_ptr<NativeAsyncSocketState> socket,
        std::size_t buffer_size,
        std::size_t buffer_count) override {
        auto native = std::dynamic_pointer_cast<LinuxSocketState>(std::move(socket));
        if (!native)
            return Fail(Errc::invalid_argument, "invalid Linux async socket");
        constexpr std::size_t max_provided_buffer_memory =
            256u * 1024u * 1024u;
        if (buffer_size == 0 || buffer_size > 16u * 1024u * 1024u ||
            buffer_count < 2 || buffer_count > 32768 ||
            (buffer_count & (buffer_count - 1)) != 0 ||
            buffer_size > max_provided_buffer_memory / buffer_count)
            return Fail(Errc::invalid_argument,
                        "multishot buffers require a power-of-two count in [2, 32768] and a size in [1, UINT_MAX]");

        std::lock_guard lock(mutex_);
        if (stopping_ || shutdown_complete_)
            return Fail(Errc::closed, "io_uring service is shutting down");
        if (pending_.size() >= capacity_)
            return Fail(Errc::queue_full, "io_uring in-flight limit reached");

        std::uint32_t group_id = 0;
        bool found_group = false;
        for (std::uint32_t candidate = 1; candidate <= UINT16_MAX; ++candidate) {
            const bool used = std::any_of(
                buffer_pools_.begin(), buffer_pools_.end(),
                [candidate](const auto& pool) {
                    return pool->group_id == candidate && pool->ring != nullptr;
                });
            if (!used) {
                group_id = candidate;
                found_group = true;
                break;
            }
        }
        if (!found_group)
            return Fail(Errc::resource_exhausted,
                        "io_uring provided-buffer group IDs are exhausted");

        std::shared_ptr<LinuxProvidedBufferPool> pool;
        std::shared_ptr<LinuxReadStreamState> stream;
        try {
            pool = std::make_shared<LinuxProvidedBufferPool>();
            pool->group_id = group_id;
            pool->entries = static_cast<unsigned>(buffer_count);
            pool->buffer_size = buffer_size;
            pool->buffers.reserve(buffer_count);
            stream = std::make_shared<LinuxReadStreamState>(
                weak_from_this(), native, pool);
        } catch (const std::bad_alloc&) {
            return Fail(Errc::out_of_memory,
                        "multishot receive pool allocation failed");
        }

        int ring_error = 0;
        pool->ring = ::io_uring_setup_buf_ring(
            &ring_, pool->entries, static_cast<int>(pool->group_id), 0,
            &ring_error);
        if (pool->ring == nullptr)
            return LinuxError("io_uring_setup_buf_ring",
                              ring_error < 0 ? -ring_error : EIO);

        try {
            for (unsigned index = 0; index < pool->entries; ++index) {
                void* memory = nullptr;
                const int allocation = ::posix_memalign(&memory, 4096, buffer_size);
                if (allocation != 0) {
                    FreeProvidedBufferPoolLocked(pool);
                    return Fail(Errc::out_of_memory,
                                "multishot receive buffer allocation failed",
                                std::error_code(allocation, std::generic_category()));
                }
                pool->buffers.push_back(memory);
                ::io_uring_buf_ring_add(
                    pool->ring, memory, static_cast<unsigned>(buffer_size),
                    static_cast<unsigned short>(index),
                    ::io_uring_buf_ring_mask(pool->entries), index);
            }
            ::io_uring_buf_ring_advance(pool->ring, pool->entries);
            buffer_pools_.push_back(pool);
            streams_.push_back(stream);
        } catch (const std::bad_alloc&) {
            ReleaseStreamPoolLocked(stream);
            return Fail(Errc::out_of_memory,
                        "multishot receive registration allocation failed");
        }

        const Status submitted = SubmitMultishotLocked(native, stream, pool);
        if (!submitted) {
            stream->MarkFinished(submitted.error());
            ReleaseStreamPoolLocked(stream);
            return std::unexpected(submitted.error());
        }
        return std::static_pointer_cast<NativeAsyncReadStreamState>(stream);
    }

    // SEND_ZC 的 payload 在数据完成后不一定立即可释放；若数据 CQE 带 F_MORE，还要等 NOTIF CQE。
    // operation 保存 Buffer 并分别记录 data/notification 状态，两个阶段都完成后才履行 future。
    [[nodiscard]] Result<NativeAsyncIoRequest<std::size_t>> SendZeroCopy(
        std::shared_ptr<NativeAsyncSocketState> socket, Buffer data) override {
        auto native = std::dynamic_pointer_cast<LinuxSocketState>(std::move(socket));
        if (!native)
            return Fail(Errc::invalid_argument, "invalid Linux async socket");
        if (native->SocketType() != SOCK_STREAM)
            return Fail(Errc::not_supported,
                        "io_uring SEND_ZC currently requires a stream socket");
        if (data.Size() > UINT_MAX)
            return Fail(Errc::out_of_range,
                        "io_uring zero-copy send exceeds maximum request size");
        const Status running = EnsureRunning();
        if (!running) return std::unexpected(running.error());
        if (data.Empty()) return ReadyRequest<std::size_t>(std::size_t{0});

        try {
            auto operation = std::make_shared<Operation>();
            operation->kind = OperationKind::send_zc;
            operation->socket = std::move(native);
            operation->length = data.Size();
            operation->buffer = std::move(data);
            auto future = operation->write_completion.get_future();
            auto cancel = MakeCancel(operation);
            const auto submitted = Submit(operation);
            if (!submitted) return std::unexpected(submitted.error());
            return NativeAsyncIoRequest<std::size_t>(
                std::move(future), std::move(cancel));
        } catch (const std::bad_alloc&) {
            return Fail(Errc::out_of_memory,
                        "io_uring zero-copy send request allocation failed");
        } catch (const std::exception& exception) {
            return Fail(Errc::construction_failed, exception.what());
        }
    }

    // Shutdown 以 shutdown_mutex_ 串行化多个关闭调用。先关 admission 并为 multishot 请求提交 cancel，
    // 再等待 pending_ 为空；此时原始终态 CQE 和 SEND_ZC 通知均已处理，才允许释放 pool/注册资源/ring。
    [[nodiscard]] Status Shutdown() override {
        std::lock_guard shutdown_lock(shutdown_mutex_);
        {
            std::lock_guard lock(mutex_);
            if (shutdown_complete_) return {};
            stopping_ = true;
            const Status cancelled = CancelAllMultishotLocked();
            if (!cancelled) return cancelled;
            // Initialize() 失败时，CreateNativeAsyncIoBackend 会销毁尚未完整初始化的后端。
            // 此时可能尚未创建 dispatcher 可供唤醒，且 ring 也可能已在失败清理中销毁。
            if (ring_initialized_ && dispatcher_.joinable()) {
                const Status awakened = WakeDispatcherLocked();
                if (!awakened) return awakened;
            }
        }
        pending_changed_.notify_all();

        {
            std::unique_lock lock(mutex_);
            // 不能仅等待 cancel SQE 完成：pending_ 只有在原始 I/O/Socket operation 的终态 CQE 被处理后才清空。
            pending_changed_.wait(lock, [this] { return pending_.empty(); });
            for (auto& weak_stream : streams_) {
                if (auto stream = weak_stream.lock())
                    stream->MarkFinished(Error{
                        Errc::closed, "native async service has shut down", {}});
            }
            streams_.clear();
            for (const auto& pool : buffer_pools_)
                FreeProvidedBufferPoolLocked(pool);
            buffer_pools_.clear();
        }

        if (dispatcher_.joinable()) dispatcher_.join();
        Status cleanup_status{};
        {
            // 文件/Socket 状态可能在 Shutdown 期间由应用线程释放；其析构会调用
            // ReleaseFixedFile()，并访问同一个 ring 与 fixed-file 表。
            // 因此最终注销注册资源和销毁 ring 必须与句柄析构路径使用同一把 mutex_ 串行化。
            // 此时 admission 已关闭、pending_ 为空且 dispatcher 已 join，不会再有 SQE/CQE 访问 ring。
            std::lock_guard lock(mutex_);
            if (ring_initialized_) {
                DestroyRegisteredBuffers();
                if (fixed_files_registered_) {
                    const int result = ::io_uring_unregister_files(&ring_);
                    if (result < 0)
                        cleanup_status = LinuxError("io_uring_unregister_files", -result);
                    fixed_files_registered_ = false;
                    registered_files_.clear();
                }
                ::io_uring_queue_exit(&ring_);
                ring_initialized_ = false;
            }
            shutdown_complete_ = true;
        }
        return cleanup_status;
    }

    [[nodiscard]] Status EnsureRunning() const {
        std::lock_guard lock(mutex_);
        if (stopping_ || shutdown_complete_)
            return Fail(Errc::closed, "io_uring service is shutting down");
        return {};
    }

    [[nodiscard]] std::size_t InFlight() const noexcept override {
        return in_flight_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::size_t Capacity() const noexcept override {
        return capacity_;
    }

    void ReleaseFixedFile(int slot, int) noexcept {
        if (slot < 0) return;
        std::lock_guard lock(mutex_);
        if (!ring_initialized_ || shutdown_complete_ || !fixed_files_registered_)
            return;
        ReleaseFixedFileLocked(slot);
    }

    // 只有 Next 已将消息从内部队列取出并把 Buffer 所有权交给用户后，才会调用此处回收槽位。
    // 若流因 ENOBUFS 终止并标记 rearm_pending，归还任意已消费槽位后可尝试重新提交 multishot。
    void RecycleStreamBuffer(
        const std::shared_ptr<LinuxProvidedBufferPool>& pool,
        const std::shared_ptr<LinuxReadStreamState>& stream,
        unsigned buffer_id) noexcept {
        std::lock_guard lock(mutex_);
        if (!ring_initialized_ || stopping_ || !pool || pool->ring == nullptr ||
            buffer_id >= pool->buffers.size())
            return;
        ::io_uring_buf_ring_add(
            pool->ring, pool->buffers[buffer_id],
            static_cast<unsigned>(pool->buffer_size),
            static_cast<unsigned short>(buffer_id),
            ::io_uring_buf_ring_mask(pool->entries), 0);
        ::io_uring_buf_ring_advance(pool->ring, 1);
        if (stream->NeedsRearm()) {
            const Status status = SubmitMultishotLocked(
                stream->Socket(), stream, pool);
            if (!status) {
                stream->MarkFinished(status.error());
                ReleaseStreamPoolLocked(stream);
            }
        }
    }

    // 调用方持有 mutex_。循环提交到 SQ ring 中的全部待提交项，避免正值的短提交
    // 被误认为 cancel SQE 已送入内核；SQPOLL 下 submit 返回值本身也不代表 kernel 已消费全部条目。
    [[nodiscard]] Status SubmitPendingSqesLocked(const char* operation) {
        while (::io_uring_sq_ready(&ring_) != 0) {
            const int submitted = ::io_uring_submit(&ring_);
            if (submitted == -EINTR) continue;
            if (submitted < 0)
                return LinuxError(operation, -submitted);
            if (submitted == 0) std::this_thread::yield();
        }
        return {};
    }

    // 调用方持有 mutex_。取消 CQE 只确认 cancel 请求本身，不代表原始 multishot 已停止；
    // pool 仍必须保留到原始 user_data 对应的终态 CQE。
    [[nodiscard]] Status SubmitMultishotCancelLocked(std::uint64_t id) {
        io_uring_sqe* sqe = ::io_uring_get_sqe(&ring_);
        while (sqe == nullptr) {
            const Status flushed = SubmitPendingSqesLocked(
                "submit pending SQEs before multishot cancellation");
            if (!flushed) return flushed;
            sqe = ::io_uring_get_sqe(&ring_);
            if (sqe == nullptr) std::this_thread::yield();
        }

        ::io_uring_prep_cancel64(sqe, id, 0);
        sqe->user_data = id | kCancelBit;
        return SubmitPendingSqesLocked("submit multishot cancellation");
    }

    // Cancel 只提交针对原始 multishot user_data 的异步取消请求，不在这里注销 buffer ring。
    // 即使 cancel SQE 提交成功，内核可能仍在使用 ring；必须等原始 multishot 终态 CQE 后由 Complete 释放。
    void CancelStream(const std::shared_ptr<LinuxReadStreamState>& stream) noexcept {
        std::lock_guard lock(mutex_);
        if (!stream || stream->Finished()) return;
        const auto id = stream->OperationId();
        if (id == 0 || !pending_.contains(id)) {
            stream->MarkFinished(Error{
                Errc::cancelled, "multishot receive cancelled", {}});
            ReleaseStreamPoolLocked(stream);
            return;
        }

        const Status submitted = SubmitMultishotCancelLocked(id);
        if (!submitted) {
            // 取消提交失败不能证明内核已停止使用 pool；保留 pending 与注册资源。
            // 同时把 Operation 标为“错误已对用户可见、仍等待内核终态”，使后续 CQE 不再入队，
            // 并在可用 CQE 到达时重试取消；Shutdown 也会再次尝试取消。
            const auto found = pending_.find(id);
            if (found != pending_.end())
                found->second->recv_failure_reported = true;
            stream->MarkFinished(submitted.error());
            return;
        }
        if (const auto found = pending_.find(id); found != pending_.end())
            found->second->recv_cancel_submitted = true;
        // 原始 multishot CQE 才是释放 ring 的最终依据。
    }

    // 最后一个在途 Operation 释放共享文件引用后，由文件状态析构函数调用。
    // 注册表更新必须与 SQE 提交和 Shutdown 串行化。
    
private:
    // 注册 sparse fixed-file 表，初始 slot 全部为空；打开文件/Socket 时通过 register_files_update 填充。
    // 表本身不持有应用文件状态，具体 slot 的清理由对应 FileState/SocketState 析构路径驱动。
    [[nodiscard]] Status InitializeFixedFiles() {
        if (options_.registered_file_count == 0) return {};
        try {
            registered_files_.assign(options_.registered_file_count, -1);
        } catch (const std::bad_alloc&) {
            return Fail(Errc::out_of_memory,
                        "io_uring fixed-file table allocation failed");
        }
        const int result = ::io_uring_register_files_sparse(
            &ring_, static_cast<unsigned>(registered_files_.size()));
        if (result < 0) {
            const int error = -result;
            if (error == EINVAL || error == ENOSYS || error == EOPNOTSUPP)
                return Fail(Errc::not_supported,
                            "kernel does not support sparse io_uring fixed-file registration",
                            std::error_code(error, std::generic_category()));
            return LinuxError("io_uring_register_files_sparse", error);
        }
        fixed_files_registered_ = true;
        return {};
    }

    // 每个注册 Buffer 以页对齐内存分配并构造 iovec，随后一次性向 ring 注册。
    // free_registered_buffers_ 保存可租用 slot；请求终态 CQE 到达后才能归还 slot。
    [[nodiscard]] Status InitializeRegisteredBuffers() {
        if (options_.registered_buffer_count == 0) return {};
        try {
            registered_buffer_memory_.assign(
                options_.registered_buffer_count, nullptr);
            registered_buffer_iovecs_.resize(options_.registered_buffer_count);
            free_registered_buffers_.reserve(options_.registered_buffer_count);
        } catch (const std::bad_alloc&) {
            return Fail(Errc::out_of_memory,
                        "io_uring registered-buffer metadata allocation failed");
        }

        for (std::size_t index = 0;
             index < options_.registered_buffer_count; ++index) {
            void* memory = nullptr;
            const int allocation = ::posix_memalign(
                &memory, 4096, options_.registered_buffer_size);
            if (allocation != 0) {
                DestroyRegisteredBuffers();
                return Fail(Errc::out_of_memory,
                            "io_uring registered buffer allocation failed",
                            std::error_code(allocation, std::generic_category()));
            }
            registered_buffer_memory_[index] = memory;
            registered_buffer_iovecs_[index] = {
                memory, options_.registered_buffer_size};
        }

        const int result = ::io_uring_register_buffers(
            &ring_, registered_buffer_iovecs_.data(),
            static_cast<unsigned>(registered_buffer_iovecs_.size()));
        if (result < 0) {
            DestroyRegisteredBuffers();
            return LinuxError("io_uring_register_buffers", -result);
        }
        registered_buffers_registered_ = true;
        for (std::size_t index = options_.registered_buffer_count; index > 0; --index)
            free_registered_buffers_.push_back(
                static_cast<unsigned>(index - 1));
        return {};
    }

    // 先向内核 unregister，再释放用户态内存；顺序不可交换，否则在飞请求仍可能访问已释放地址。
    // 调用方必须已确认 pending_ 不再包含引用这些 Buffer 的 Operation。
    void DestroyRegisteredBuffers() noexcept {
        if (registered_buffers_registered_ && ring_initialized_) {
            (void)::io_uring_unregister_buffers(&ring_);
            registered_buffers_registered_ = false;
        }
        for (void* memory : registered_buffer_memory_)
            std::free(memory);
        registered_buffer_memory_.clear();
        registered_buffer_iovecs_.clear();
        free_registered_buffers_.clear();
    }

    [[nodiscard]] Result<int> RegisterFixedFileLocked(int descriptor) {
        if (!fixed_files_registered_) return -1;
        for (std::size_t index = 0; index < registered_files_.size(); ++index) {
            if (registered_files_[index] != -1) continue;
            const int result = ::io_uring_register_files_update(
                &ring_, static_cast<unsigned>(index), &descriptor, 1);
            if (result < 0)
                return LinuxError("io_uring_register_files_update", -result);
            if (result != 1)
                return Fail(Errc::io_error,
                            "io_uring fixed-file update did not install one descriptor");
            registered_files_[index] = descriptor;
            return static_cast<int>(index);
        }
        return Fail(Errc::queue_full, "io_uring fixed-file table is full");
    }

    void ReleaseFixedFileLocked(int slot) noexcept {
        if (!fixed_files_registered_ || slot < 0 ||
            static_cast<std::size_t>(slot) >= registered_files_.size() ||
            registered_files_[static_cast<std::size_t>(slot)] == -1)
            return;
        const int invalid_descriptor = -1;
        const int result = ::io_uring_register_files_update(
            &ring_, static_cast<unsigned>(slot), &invalid_descriptor, 1);
        if (result == 1)
            registered_files_[static_cast<std::size_t>(slot)] = -1;
        // 更新失败时必须继续占用该 slot；复用状态不确定的 slot，
        // 可能使后续请求指向内核中已过期的文件引用。
    }

    void AcquireRegisteredBufferLocked(Operation& operation) noexcept {
        if (registered_buffer_memory_.empty() ||
            operation.length > options_.registered_buffer_size ||
            free_registered_buffers_.empty())
            return;
        const unsigned index = free_registered_buffers_.back();
        free_registered_buffers_.pop_back();
        operation.registered_buffer_index = static_cast<int>(index);
        if (operation.kind == OperationKind::write) {
            std::memcpy(registered_buffer_memory_[index],
                        operation.buffer.View().data(), operation.length);
        }
    }

    [[nodiscard]] void* RegisteredBuffer(int index) const noexcept {
        if (index < 0 ||
            static_cast<std::size_t>(index) >= registered_buffer_memory_.size())
            return nullptr;
        return registered_buffer_memory_[static_cast<std::size_t>(index)];
    }

    void ReleaseRegisteredBufferLocked(Operation& operation) noexcept {
        if (operation.registered_buffer_index < 0) return;
        free_registered_buffers_.push_back(
            static_cast<unsigned>(operation.registered_buffer_index));
        operation.registered_buffer_index = -1;
    }

    void FreeProvidedBufferPoolLocked(
        const std::shared_ptr<LinuxProvidedBufferPool>& pool) noexcept {
        if (!pool) return;
        if (pool->ring != nullptr) {
            if (ring_initialized_) {
                (void)::io_uring_free_buf_ring(
                    &ring_, pool->ring, pool->entries,
                    static_cast<int>(pool->group_id));
            }
            pool->ring = nullptr;
        }
        for (void* buffer : pool->buffers) std::free(buffer);
        pool->buffers.clear();
    }

    void ReleaseStreamPoolLocked(
        const std::shared_ptr<LinuxReadStreamState>& stream) noexcept {
        if (!stream) return;
        const auto pool = stream->Pool();
        FreeProvidedBufferPoolLocked(pool);
        std::erase_if(buffer_pools_, [&pool](const auto& entry) {
            return entry == pool;
        });
        std::erase_if(streams_, [&stream](const auto& entry) {
            const auto current = entry.lock();
            return !current || current == stream;
        });
    }

    // 调用方持有 mutex_。先在 pending_ 放入 Operation，再构造带 BUFFER_SELECT 的 SQE，
    // 提交成功后 stream 标记 active；如果提交失败，撤销 pending_ 和 in_flight 账本。
    [[nodiscard]] Status SubmitMultishotLocked(
        const std::shared_ptr<LinuxSocketState>& socket,
        const std::shared_ptr<LinuxReadStreamState>& stream,
        const std::shared_ptr<LinuxProvidedBufferPool>& pool) {
        if (stopping_ || shutdown_complete_)
            return Fail(Errc::closed, "io_uring service is shutting down");
        if (!socket || !stream || !pool || pool->ring == nullptr)
            return Fail(Errc::invalid_argument,
                        "multishot receive requires live socket and buffer pool");
        if (pending_.size() >= capacity_)
            return Fail(Errc::queue_full, "io_uring in-flight limit reached");
        if (next_id_ >= kCancelBit)
            return Fail(Errc::resource_exhausted,
                        "io_uring request id space exhausted");

        std::shared_ptr<Operation> operation;
        try {
            operation = std::make_shared<Operation>();
            operation->kind = OperationKind::recv_multishot;
            operation->socket = socket;
            operation->stream = stream;
            operation->provided_pool = pool;
            operation->id = next_id_++;
            pending_.emplace(operation->id, operation);
        } catch (const std::bad_alloc&) {
            return Fail(Errc::out_of_memory,
                        "multishot receive operation allocation failed");
        }

        io_uring_sqe* sqe = ::io_uring_get_sqe(&ring_);
        if (sqe == nullptr) {
            pending_.erase(operation->id);
            return Fail(Errc::queue_full,
                        "io_uring submission queue is full for multishot receive");
        }

        const int descriptor = socket->FixedSlot() >= 0
            ? socket->FixedSlot() : socket->Descriptor();
        ::io_uring_prep_recv_multishot(sqe, descriptor, nullptr, 0, 0);
        sqe->flags |= IOSQE_BUFFER_SELECT;
        if (socket->FixedSlot() >= 0)
            sqe->flags |= IOSQE_FIXED_FILE;
        sqe->buf_group = static_cast<unsigned short>(pool->group_id);
        sqe->user_data = operation->id;
        stream->SetActive(operation->id);
        in_flight_.fetch_add(1, std::memory_order_relaxed);

        int result = 0;
        do {
            result = ::io_uring_submit(&ring_);
            if (result == 0) std::this_thread::yield();
        } while (result == 0 || result == -EINTR);

        if (result < 0) {
            pending_.erase(operation->id);
            in_flight_.fetch_sub(1, std::memory_order_relaxed);
            return LinuxError("io_uring_submit multishot receive", -result);
        }
        return {};
    }

    // CQ dispatcher 使用无超时 io_uring_wait_cqe 阻塞等待；Shutdown 通过保留 ID=0 的 NOP 唤醒它。
    // ID=0 与普通请求 ID（从 1 开始）及高位取消 ID 命名空间不冲突，且不计入 pending_/in_flight。
    [[nodiscard]] Status WakeDispatcherLocked() {
        io_uring_sqe* sqe = ::io_uring_get_sqe(&ring_);
        while (sqe == nullptr) {
            int submitted = 0;
            do {
                submitted = ::io_uring_submit(&ring_);
                if (submitted == 0) std::this_thread::yield();
            } while (submitted == 0 || submitted == -EINTR);
            if (submitted < 0)
                return LinuxError("submit pending SQEs before dispatcher wake",
                                  -submitted);
            sqe = ::io_uring_get_sqe(&ring_);
        }

        ::io_uring_prep_nop(sqe);
        sqe->user_data = kWakeId;
        int submitted = 0;
        do {
            submitted = ::io_uring_submit(&ring_);
            if (submitted == 0) std::this_thread::yield();
        } while (submitted == 0 || submitted == -EINTR);
        if (submitted < 0)
            return LinuxError("submit io_uring dispatcher wake NOP",
                              -submitted);
        return {};
    }

    [[nodiscard]] Status CancelAllMultishotLocked() {
        bool queued = false;
        for (const auto& [id, operation] : pending_) {
            if (operation->kind != OperationKind::recv_multishot ||
                operation->recv_cancel_submitted)
                continue;
            io_uring_sqe* sqe = ::io_uring_get_sqe(&ring_);
            while (sqe == nullptr) {
                const Status flushed = SubmitPendingSqesLocked(
                    "submit pending SQEs before multishot shutdown cancellation");
                if (!flushed) return flushed;
                sqe = ::io_uring_get_sqe(&ring_);
                if (sqe == nullptr) std::this_thread::yield();
            }
            ::io_uring_prep_cancel64(sqe, id, 0);
            sqe->user_data = id | kCancelBit;
            queued = true;
        }
        if (queued) {
            const Status submitted = SubmitPendingSqesLocked(
                "submit multishot shutdown cancellations");
            if (!submitted) return submitted;

            // 只有确认整批 cancel SQE 已提交后才标记，避免 Complete 在 CQE 到达时重复提交取消。
            for (auto& [id, operation] : pending_) {
                (void)id;
                if (operation->kind == OperationKind::recv_multishot)
                    operation->recv_cancel_submitted = true;
            }
        }
        return {};
    }

    static bool ValidRange(std::uint64_t offset, std::size_t length) noexcept {
        const auto maximum =
            static_cast<std::uint64_t>((std::numeric_limits<off_t>::max)());
        return length <= UINT_MAX && offset <= maximum &&
               static_cast<std::uint64_t>(length) <= maximum - offset;
    }

    // SQE 提交临界区。mutex_ 同时保护 admission、pending_、注册 Buffer slot 和 submission queue；
    // 必须先 pending_.emplace，再获取/填写 SQE 并 submit，因为 CQE 可能在 submit 返回前就被 dispatcher 收到。
    // 若 get_sqe/submit 失败，撤销注册表、in_flight 与 Buffer slot，保证账本与实际已提交请求一致。
    [[nodiscard]] Status Submit(const std::shared_ptr<Operation>& operation) {
        std::lock_guard lock(mutex_);
        if (stopping_) return Fail(Errc::closed, "io_uring service is shutting down");
        if (pending_.size() >= capacity_)
            return Fail(Errc::queue_full, "io_uring in-flight limit reached");
        if (next_id_ >= kCancelBit)
            return Fail(Errc::resource_exhausted, "io_uring request id space exhausted");

        operation->id = next_id_++;
        try {
            pending_.emplace(operation->id, operation);
        } catch (const std::bad_alloc&) {
            return Fail(Errc::out_of_memory, "io_uring operation registry allocation failed");
        }

        io_uring_sqe* sqe = ::io_uring_get_sqe(&ring_);
        if (sqe == nullptr) {
            pending_.erase(operation->id);
            return Fail(Errc::queue_full, "io_uring submission queue is full");
        }

        if (operation->kind == OperationKind::read ||
            operation->kind == OperationKind::write)
            AcquireRegisteredBufferLocked(*operation);

        int descriptor = -1;
        if (operation->file) {
            descriptor = operation->file->FixedSlot() >= 0
                ? operation->file->FixedSlot()
                : operation->file->Descriptor();
        } else if (operation->socket) {
            descriptor = operation->socket->FixedSlot() >= 0
                ? operation->socket->FixedSlot()
                : operation->socket->Descriptor();
        }

        switch (operation->kind) {
        case OperationKind::read:
            if (operation->registered_buffer_index >= 0) {
                ::io_uring_prep_read_fixed(
                    sqe, descriptor,
                    RegisteredBuffer(operation->registered_buffer_index),
                    static_cast<unsigned>(operation->length), operation->offset,
                    operation->registered_buffer_index);
            } else {
                ::io_uring_prep_read(
                    sqe, descriptor, operation->buffer.MutableView().data(),
                    static_cast<unsigned>(operation->length), operation->offset);
            }
            break;
        case OperationKind::write:
            if (operation->registered_buffer_index >= 0) {
                ::io_uring_prep_write_fixed(
                    sqe, descriptor,
                    RegisteredBuffer(operation->registered_buffer_index),
                    static_cast<unsigned>(operation->length), operation->offset,
                    operation->registered_buffer_index);
            } else {
                ::io_uring_prep_write(
                    sqe, descriptor, operation->buffer.View().data(),
                    static_cast<unsigned>(operation->length), operation->offset);
            }
            break;
        case OperationKind::sync:
            ::io_uring_prep_fsync(sqe, descriptor, 0);
            break;
        case OperationKind::recv_multishot:
            pending_.erase(operation->id);
            return Fail(Errc::invalid_argument,
                        "multishot receive must use its provided-buffer submission path");
        case OperationKind::send_zc:
            ::io_uring_prep_send_zc(
                sqe, descriptor, operation->buffer.View().data(),
                static_cast<unsigned>(operation->length), MSG_NOSIGNAL, 0);
            break;
        }

        if ((operation->file && operation->file->FixedSlot() >= 0) ||
            (operation->socket && operation->socket->FixedSlot() >= 0))
            sqe->flags |= IOSQE_FIXED_FILE;
        sqe->user_data = operation->id;
        in_flight_.fetch_add(1, std::memory_order_relaxed);

        int result = 0;
        do {
            result = ::io_uring_submit(&ring_);
            if (result == 0) std::this_thread::yield();
        } while (result == 0 || result == -EINTR);

        if (result < 0) {
            pending_.erase(operation->id);
            in_flight_.fetch_sub(1, std::memory_order_relaxed);
            ReleaseRegisteredBufferLocked(*operation);
            return LinuxError("io_uring_submit", -result);
        }
        return {};
    }

    // 返回的闭包只弱引用 backend/operation，不延长请求生命周期；调用时重新 lock，防止悬空裸指针。
    // 若请求已经终结或服务已析构，Cancel 变成无操作。
    [[nodiscard]] std::function<void()> MakeCancel(
        const std::shared_ptr<Operation>& operation) {
        std::weak_ptr<LinuxIoUringBackend> weak_backend = shared_from_this();
        std::weak_ptr<Operation> weak_operation = operation;
        return [weak_backend, weak_operation] {
            const auto request = weak_operation.lock();
            const auto backend = weak_backend.lock();
            if (request && backend) backend->Cancel(request);
        };
    }

    // Cancel 仅尽力提交 cancel SQE。cancel CQE 使用高位 user_data 标记并由 Dispatch 忽略业务完成处理；
    // 原始请求 CQE 才会进入 Complete、减少 in_flight 并释放 Operation Buffer/FileState。
    void Cancel(const std::shared_ptr<Operation>& operation) noexcept {
        std::lock_guard lock(mutex_);
        if (stopping_ || !pending_.contains(operation->id)) return;
        // fsync 已直接提交给内核，并可能已经在执行耐久性操作；不要为它提交异步取消 SQE，
        // 应等待原始 CQE 并报告实际耐久性结果。
        if (operation->kind == OperationKind::sync) return;
        operation->cancel_requested.store(true, std::memory_order_release);
        io_uring_sqe* sqe = ::io_uring_get_sqe(&ring_);
        if (sqe == nullptr) return; // Cancellation is best-effort under SQ pressure.
        ::io_uring_prep_cancel64(sqe, operation->id, 0);
        sqe->user_data = operation->id | kCancelBit;
        int result = 0;
        do {
            result = ::io_uring_submit(&ring_);
            if (result == 0) std::this_thread::yield();
        } while (result == 0 || result == -EINTR);
        // 原始请求的 CQE 才是终态依据；在该 CQE 被消费前，
        // 请求缓冲区和文件引用必须保持固定且有效。
    }

    // 唯一 CQ 消费线程。所有 CQE 先复制 user_data/result/flags，再立即 io_uring_cqe_seen；
    // 只有普通请求 ID 才交给 Complete，取消 CQE 和关闭唤醒 NOP 不能被误认为原始 I/O 完成。
    void Dispatch() noexcept {
        for (;;) {
            io_uring_cqe* cqe = nullptr;
            // 此处不要调用 io_uring_wait_cqe_timeout()。对于不支持 IORING_FEAT_EXT_ARG 的内核，
            // liburing 会通过内部 timeout SQE 实现该接口，而该 SQE 会修改提交队列。后端同时存在
            // 独立完成线程和并发提交方，因此该辅助接口会破坏 SQ 与 CQ 分离的同步约定。
            const int waited = ::io_uring_wait_cqe(&ring_, &cqe);

            if (waited == 0 && cqe != nullptr) {
                const auto user_data = cqe->user_data;
                const int result = cqe->res;
                const unsigned flags = cqe->flags;
                ::io_uring_cqe_seen(&ring_, cqe);

                if (user_data != kWakeId &&
                    (user_data & kCancelBit) == 0)
                    Complete(user_data, result, flags);
            } else if (waited != -EINTR && waited < 0) {
                // 暂时性 CQ 等待失败时，必须继续保留 pending 请求及其全部缓冲区，
                // 因为内核请求仍可能正在访问它们。
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }

            std::lock_guard lock(mutex_);
            if (stopping_ && pending_.empty()) return;
        }
    }

    // 处理原始请求的 CQE；pending_ 查找与状态推进在 mutex_ 下进行，promise 的履行在锁外完成。
    // 终态判定必须覆盖不同操作的额外阶段（Append 续写、multishot 多 CQE、SEND_ZC 通知 CQE）。
    void Complete(std::uint64_t id, int result, unsigned flags) noexcept {
        std::shared_ptr<Operation> operation;
        std::optional<Error> failure;
        bool terminal = false;
        bool stream_finish = false;
        bool send_zc_terminal = false;

        {
            std::lock_guard lock(mutex_);
            const auto found = pending_.find(id);
            if (found == pending_.end()) return;
            operation = found->second;

            if (operation->kind == OperationKind::recv_multishot) {
                const bool kernel_more = (flags & IORING_CQE_F_MORE) != 0;

                if (operation->recv_failure_reported) {
                    // 已向应用报告流错误后，不再排队新 payload；等待原始 SQE 的终态 CQE。
                    // 若前一次 cancel 提交失败，则借后续 CQE/Shutdown 再尝试，期间 pool 始终保持有效。
                    stream_finish = true;
                    if (!kernel_more) {
                        terminal = true;
                    } else if (!operation->recv_cancel_submitted) {
                        const Status cancelled =
                            SubmitMultishotCancelLocked(operation->id);
                        operation->recv_cancel_submitted = cancelled.has_value();
                    }
                } else {
                    auto fail_multishot = [&] {
                        stream_finish = true;
                        if (kernel_more) {
                            // F_MORE 表示内核仍持有原始 multishot 请求。先标记失败，再请求取消；
                            // pending_、provided buffer ring 和全部 buffer 都必须继续存活。
                            operation->recv_failure_reported = true;
                            terminal = false;
                            const Status cancelled =
                                SubmitMultishotCancelLocked(operation->id);
                            operation->recv_cancel_submitted = cancelled.has_value();
                        } else {
                            terminal = true;
                        }
                    };

                    if (result > 0) {
                        if ((flags & IORING_CQE_F_BUFFER) == 0) {
                            failure = Error{
                                Errc::internal_error,
                                "multishot receive completion omitted its provided-buffer ID",
                                {}};
                            fail_multishot();
                        } else {
                            const unsigned buffer_id =
                                flags >> IORING_CQE_BUFFER_SHIFT;
                            if (!operation->provided_pool ||
                                buffer_id >= operation->provided_pool->buffers.size()) {
                                failure = Error{
                                    Errc::internal_error,
                                    "multishot receive returned an invalid buffer ID",
                                    {}};
                                fail_multishot();
                            } else {
                                try {
                                    const auto received_size =
                                        static_cast<std::size_t>(result);
                                    if (received_size >
                                        operation->provided_pool->buffer_size) {
                                        failure = Error{
                                            Errc::internal_error,
                                            "multishot receive exceeded its provided buffer size",
                                            {}};
                                        fail_multishot();
                                    } else {
                                        Buffer received(received_size);
                                        std::memcpy(
                                            received.MutableView().data(),
                                            operation->provided_pool->buffers[buffer_id],
                                            received_size);
                                        if (kernel_more) {
                                            if (!operation->stream->Enqueue(
                                                    std::move(received), buffer_id)) {
                                                failure = Error{
                                                    Errc::out_of_memory,
                                                    "multishot receive queue could not retain a packet",
                                                    {}};
                                                fail_multishot();
                                            } else {
                                                // F_MORE 仍表示 SQE 活跃；Next 取得独立 Buffer 副本后才归还槽位。
                                                return;
                                            }
                                        } else {
                                            // 终态 CQE 到达后可标记 inactive，再排队最后一个 payload。
                                            // Next 归还槽位时可据 rearm_pending 提交下一轮 multishot。
                                            operation->stream->MarkInactive(true);
                                            if (!operation->stream->Enqueue(
                                                    std::move(received), buffer_id)) {
                                                failure = Error{
                                                    Errc::out_of_memory,
                                                    "multishot receive queue could not retain a packet",
                                                    {}};
                                                fail_multishot();
                                            } else {
                                                terminal = true;
                                            }
                                        }
                                    }
                                } catch (const std::bad_alloc&) {
                                    failure = Error{
                                        Errc::out_of_memory,
                                        "multishot receive payload allocation failed", {}};
                                    fail_multishot();
                                }
                            }
                        }
                    } else if (result == 0) {
                        if (kernel_more) {
                            failure = Error{
                                Errc::internal_error,
                                "multishot receive returned zero bytes while remaining active",
                                {}};
                            fail_multishot();
                        } else {
                            terminal = true;
                            stream_finish = true;
                        }
                    } else if (result == -ENOBUFS) {
                        if (kernel_more) {
                            failure = Error{
                                Errc::internal_error,
                                "multishot receive reported ENOBUFS while remaining active",
                                {}};
                            fail_multishot();
                        } else {
                            // ENOBUFS 的终态 CQE 表示当前 SQE 已结束；队列中的 Buffer 被 Next 取走并归还后可 re-arm。
                            operation->stream->MarkInactive(true);
                            terminal = true;
                        }
                    } else {
                        const int error = -result;
                        failure = Error{
                            MapErrno(error), "io_uring multishot receive",
                            std::error_code(error, std::generic_category())};
                        fail_multishot();
                    }
                }

                if (terminal) {
                    pending_.erase(found);
                    in_flight_.fetch_sub(1, std::memory_order_relaxed);
                    if (stream_finish)
                        ReleaseStreamPoolLocked(operation->stream);
                }
            } else if (operation->kind == OperationKind::send_zc) {
                if ((flags & IORING_CQE_F_NOTIF) != 0) {
                    operation->send_zc_notification_seen = true;
                } else {
                    operation->send_zc_data_seen = true;
                    if (result < 0) {
                        const int error = -result;
                        operation->send_zc_failure = Error{
                            MapErrno(error), "io_uring zero-copy send",
                            std::error_code(error, std::generic_category())};
                    } else if (static_cast<std::size_t>(result) >
                               operation->length) {
                        operation->send_zc_failure = Error{
                            Errc::internal_error,
                            "io_uring zero-copy send completion exceeded payload size",
                            {}};
                    } else {
                        operation->send_zc_bytes =
                            static_cast<std::size_t>(result);
                    }
                    // 数据 CQE 不带 F_MORE 时，内核不会再发送 NOTIF，payload 可在此阶段视为不再被引用。
                    // 若带 F_MORE，则必须继续保留 Operation/Buffer，直到后续 NOTIF CQE 到达。
                    if ((flags & IORING_CQE_F_MORE) == 0)
                        operation->send_zc_notification_seen = true;
                }

                send_zc_terminal = operation->send_zc_data_seen &&
                                   operation->send_zc_notification_seen;
                if (send_zc_terminal) {
                    pending_.erase(found);
                    in_flight_.fetch_sub(1, std::memory_order_relaxed);
                } else {
                    // 关键生命周期规则：数据 CQE + F_MORE 不是最终完成；保持 pending_ 与 Buffer pin，
                    // 直到通知 CQE 也被消费，才可删除 Operation 并履行用户 future。
                    return;
                }
            } else {
                if (result == -ECANCELED &&
                    operation->kind == OperationKind::write &&
                    !operation->cancel_requested.load(std::memory_order_acquire) &&
                    !stopping_ && operation->kernel_cancel_retries < 2) {
                    // 内核返回 ECANCELED 但用户未请求取消时，不能直接把写操作报告为取消失败。
                    // 在服务仍接收请求且重试次数未超限时，对同一文件区间做有限重试；Append 只重试尚未完成的尾部。
                    // 使用相同 offset/data 可覆盖内核可能已写入但未报告的部分进度，避免重复追加造成偏移漂移。
                    io_uring_sqe* retry_sqe = ::io_uring_get_sqe(&ring_);
                    while (retry_sqe == nullptr) {
                        int flushed = 0;
                        do {
                            flushed = ::io_uring_submit(&ring_);
                            if (flushed == 0) std::this_thread::yield();
                        } while (flushed == 0 || flushed == -EINTR);
                        if (flushed < 0) break;
                        retry_sqe = ::io_uring_get_sqe(&ring_);
                    }

                    if (retry_sqe != nullptr) {
                        const std::size_t already_written =
                            operation->append_full_write ? operation->completed : 0;
                        const std::size_t retry_length =
                            operation->length - already_written;
                        const std::uint64_t retry_offset =
                            operation->offset + already_written;
                        const int descriptor =
                            operation->file->FixedSlot() >= 0
                                ? operation->file->FixedSlot()
                                : operation->file->Descriptor();
                        if (operation->registered_buffer_index >= 0) {
                            ::io_uring_prep_write_fixed(
                                retry_sqe, descriptor,
                                static_cast<std::byte*>(RegisteredBuffer(
                                    operation->registered_buffer_index)) +
                                    already_written,
                                static_cast<unsigned>(retry_length),
                                retry_offset,
                                operation->registered_buffer_index);
                        } else {
                            ::io_uring_prep_write(
                                retry_sqe, descriptor,
                                operation->buffer.View().data() + already_written,
                                static_cast<unsigned>(retry_length),
                                retry_offset);
                        }
                        if (operation->file->FixedSlot() >= 0)
                            retry_sqe->flags |= IOSQE_FIXED_FILE;
                        retry_sqe->user_data = operation->id;

                        int submitted = 0;
                        do {
                            submitted = ::io_uring_submit(&ring_);
                            if (submitted == 0) std::this_thread::yield();
                        } while (submitted == 0 || submitted == -EINTR);
                        if (submitted > 0) {
                            ++operation->kernel_cancel_retries;
                            return;
                        }
                    }
                }

                if (result < 0) {
                    const int error = -result;
                    if (operation->kind == OperationKind::write &&
                        operation->append_full_write) {
                        failure = Error{
                            MapErrno(error),
                            "io_uring append id=" + std::to_string(id) +
                                " offset=" + std::to_string(operation->offset) +
                                " length=" + std::to_string(operation->length) +
                                " completed=" + std::to_string(operation->completed) +
                                " cancel_requested=" +
                                (operation->cancel_requested.load(
                                     std::memory_order_acquire) ? "true" : "false"),
                            std::error_code(error, std::generic_category())};
                    } else {
                        failure = Error{
                            MapErrno(error), "io_uring operation",
                            std::error_code(error, std::generic_category())};
                    }
                    terminal = true;
                } else if (operation->kind == OperationKind::write &&
                           operation->append_full_write) {
                    const auto bytes = static_cast<std::size_t>(result);
                    const auto remaining =
                        operation->length - operation->completed;
                    if (bytes == 0) {
                        failure = Error{
                            Errc::io_error,
                            "io_uring append write made no forward progress",
                            std::error_code(EIO, std::generic_category())};
                        terminal = true;
                    } else if (bytes > remaining) {
                        failure = Error{
                            Errc::internal_error,
                            "io_uring append completion exceeded remaining bytes",
                            {}};
                        terminal = true;
                    } else {
                        operation->completed += bytes;
                        if (operation->completed < operation->length &&
                            operation->cancel_requested.load(std::memory_order_acquire)) {
                            failure = Error{
                                Errc::cancelled,
                                "io_uring append cancelled before remaining bytes were submitted",
                                std::error_code(ECANCELED, std::generic_category())};
                            terminal = true;
                        } else if (operation->completed < operation->length) {
                            io_uring_sqe* sqe = ::io_uring_get_sqe(&ring_);
                            if (sqe == nullptr) {
                                failure = Error{
                                    Errc::queue_full,
                                    "io_uring submission queue is full during append continuation",
                                    {}};
                                terminal = true;
                            } else {
                                const auto next_offset =
                                    operation->offset + operation->completed;
                                const auto next_length =
                                    operation->length - operation->completed;
                                const int descriptor =
                                    operation->file->FixedSlot() >= 0
                                        ? operation->file->FixedSlot()
                                        : operation->file->Descriptor();
                                if (operation->registered_buffer_index >= 0) {
                                    ::io_uring_prep_write_fixed(
                                        sqe, descriptor,
                                        static_cast<std::byte*>(RegisteredBuffer(
                                            operation->registered_buffer_index)) +
                                            operation->completed,
                                        static_cast<unsigned>(next_length),
                                        next_offset,
                                        operation->registered_buffer_index);
                                } else {
                                    ::io_uring_prep_write(
                                        sqe, descriptor,
                                        operation->buffer.View().data() +
                                            operation->completed,
                                        static_cast<unsigned>(next_length),
                                        next_offset);
                                }
                                if (operation->file->FixedSlot() >= 0)
                                    sqe->flags |= IOSQE_FIXED_FILE;
                                sqe->user_data = operation->id;

                                int submitted = 0;
                                do {
                                    submitted = ::io_uring_submit(&ring_);
                                    if (submitted == 0) std::this_thread::yield();
                                } while (submitted == 0 || submitted == -EINTR);

                                if (submitted < 0) {
                                    const int error = -submitted;
                                    failure = Error{
                                        MapErrno(error),
                                        "io_uring_submit append continuation",
                                        std::error_code(error, std::generic_category())};
                                    terminal = true;
                                } else {
                                    return;
                                }
                            }
                        } else {
                            terminal = true;
                        }
                    }
                } else {
                    terminal = true;
                }

                if (terminal) {
                    if (operation->kind == OperationKind::read &&
                        !failure.has_value() &&
                        operation->registered_buffer_index >= 0 && result >= 0) {
                        const auto bytes = static_cast<std::size_t>(result);
                        if (bytes <= operation->length) {
                            std::memcpy(
                                operation->buffer.MutableView().data(),
                                RegisteredBuffer(
                                    operation->registered_buffer_index), bytes);
                        }
                    }
                    ReleaseRegisteredBufferLocked(*operation);
                    pending_.erase(found);
                    in_flight_.fetch_sub(1, std::memory_order_relaxed);
                }
            }
        }

        pending_changed_.notify_all();

        if (operation->kind == OperationKind::recv_multishot) {
            if (failure.has_value())
                operation->stream->MarkFinished(std::move(failure));
            else if (stream_finish)
                operation->stream->MarkFinished();
            return;
        }

        if (operation->kind == OperationKind::send_zc && send_zc_terminal) {
            // Both the data CQE and required notification CQE have been consumed.
            // The kernel no longer references the payload or socket; release both
            // before making the terminal result visible to NativeAsyncIoRequest::Get().
            operation->socket.reset();
            operation->buffer = Buffer{};
            if (operation->send_zc_failure.has_value()) {
                operation->write_completion.set_value(
                    std::unexpected(*operation->send_zc_failure));
            } else {
                operation->write_completion.set_value(
                    operation->send_zc_bytes);
            }
            return;
        }

        if (failure.has_value()) {
            if (operation->kind == OperationKind::read) {
                operation->file.reset();
                operation->read_completion.set_value(std::unexpected(*failure));
            } else if (operation->kind == OperationKind::write) {
                if (operation->append_full_write && operation->completed != 0)
                    operation->file->UpdateSize(
                        operation->offset, operation->completed);
                else if (!operation->append_full_write)
                    operation->file->ReleasePositionedTail(
                        operation->offset + static_cast<std::uint64_t>(operation->length),
                        operation->append_before);
                operation->file.reset();
                operation->write_completion.set_value(std::unexpected(*failure));
            } else {
                operation->file.reset();
                operation->sync_completion.set_value(std::unexpected(*failure));
            }
            return;
        }

        switch (operation->kind) {
        case OperationKind::read: {
            const auto bytes = static_cast<std::size_t>(result);
            if (bytes > operation->length) {
                operation->file.reset();
                operation->read_completion.set_value(
                    Fail(Errc::internal_error,
                         "io_uring returned an oversized read completion"));
                break;
            }
            operation->buffer.Resize(bytes);
            operation->file.reset();
            operation->read_completion.set_value(std::move(operation->buffer));
            break;
        }
        case OperationKind::write: {
            const auto bytes = operation->append_full_write
                ? operation->completed : static_cast<std::size_t>(result);
            operation->file->UpdateSize(operation->offset, bytes);
            if (!operation->append_full_write) {
                std::uint64_t committed = operation->append_before;
                if (bytes != 0 &&
                    bytes <= (std::numeric_limits<std::uint64_t>::max)() - operation->offset) {
                    committed = (std::max)(
                        committed,
                        operation->offset + static_cast<std::uint64_t>(bytes));
                }
                operation->file->ReleasePositionedTail(
                    operation->offset + static_cast<std::uint64_t>(operation->length),
                    committed);
            }
            operation->file.reset();
            operation->write_completion.set_value(bytes);
            break;
        }
        case OperationKind::sync:
            operation->file.reset();
            operation->sync_completion.set_value(Status{});
            break;
        case OperationKind::recv_multishot:
        case OperationKind::send_zc:
            break;
        }
    }



    // user_data 高位区分取消请求 CQE；普通 Operation ID 禁止占用该位。
    static constexpr std::uint64_t kCancelBit = std::uint64_t{1} << 63;
    // Operation ID 从 1 开始分配；0 保留为 Shutdown 时唤醒 dispatcher 的 NOP 请求 ID。
    static constexpr std::uint64_t kWakeId = 0;
    const NativeAsyncIoOptions options_;
    const std::size_t capacity_;
    io_uring ring_{};
    bool ring_initialized_{false};
    mutable std::mutex mutex_;
    std::mutex shutdown_mutex_;
    std::condition_variable pending_changed_;
    std::unordered_map<std::uint64_t, std::shared_ptr<Operation>> pending_;
    std::vector<int> registered_files_;
    bool fixed_files_registered_{false};
    std::vector<void*> registered_buffer_memory_;
    std::vector<iovec> registered_buffer_iovecs_;
    std::vector<unsigned> free_registered_buffers_;
    bool registered_buffers_registered_{false};
    std::vector<std::shared_ptr<LinuxProvidedBufferPool>> buffer_pools_;
    std::vector<std::weak_ptr<LinuxReadStreamState>> streams_;
    std::uint64_t next_id_{1};
    std::atomic<std::size_t> in_flight_{0};
    bool stopping_{false};
    bool shutdown_complete_{false};
    std::thread dispatcher_;
};

LinuxFileState::~LinuxFileState() {
    if (fixed_slot_ >= 0) {
        if (auto owner = owner_.lock())
            owner->ReleaseFixedFile(fixed_slot_, descriptor_);
    }
    if (descriptor_ >= 0) (void)::close(descriptor_);
}

LinuxSocketState::~LinuxSocketState() {
    if (fixed_slot_ >= 0) {
        if (auto owner = owner_.lock())
            owner->ReleaseFixedFile(fixed_slot_, descriptor_);
    }
    if (descriptor_ >= 0) (void)::close(descriptor_);
}

Result<std::optional<Buffer>> LinuxReadStreamState::Next() {
    QueuedBuffer item;
    {
        std::unique_lock lock(mutex_);
        changed_.wait(lock, [this] {
            return !queue_.empty() || finished_ || terminal_error_.has_value();
        });
        if (queue_.empty()) {
            if (terminal_error_.has_value() && !error_delivered_) {
                error_delivered_ = true;
                return std::unexpected(*terminal_error_);
            }
            return std::optional<Buffer>{};
        }
        item = std::move(queue_.front());
        queue_.pop_front();
    }

    if (auto owner = owner_.lock())
        owner->RecycleStreamBuffer(pool_, shared_from_this(), item.buffer_id);
    return std::optional<Buffer>{std::move(item.buffer)};
}

void LinuxReadStreamState::Cancel() noexcept {
    if (auto owner = owner_.lock()) {
        owner->CancelStream(shared_from_this());
    } else {
        MarkFinished(Error{
            Errc::cancelled, "multishot receive owner is no longer available", {}});
    }
}

} // namespace

Result<std::shared_ptr<NativeAsyncIoBackend>> CreateNativeAsyncIoBackend(
    NativeAsyncIoOptions options) {
    try {
        auto backend = std::make_shared<LinuxIoUringBackend>(options);
        const Status initialized = backend->Initialize();
        if (!initialized) return std::unexpected(initialized.error());
        return std::static_pointer_cast<NativeAsyncIoBackend>(std::move(backend));
    } catch (const std::bad_alloc&) {
        return Fail(Errc::out_of_memory, "io_uring backend allocation failed");
    } catch (const std::exception& exception) {
        return Fail(Errc::construction_failed, exception.what());
    }
}

} // namespace infra::io::detail
