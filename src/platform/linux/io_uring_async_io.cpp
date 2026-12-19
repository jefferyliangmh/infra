#include "native_async_io_backend.hpp"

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

    [[nodiscard]] std::uint64_t Size() const noexcept override {
        return size_.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool CanRead() const noexcept override { return readable_; }
    [[nodiscard]] bool CanWrite() const noexcept override { return writable_; }

    void UpdateSize(std::uint64_t offset, std::size_t written) noexcept {
        if (written > (std::numeric_limits<std::uint64_t>::max)() - offset)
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
    [[nodiscard]] int Descriptor() const noexcept { return descriptor_; }
    [[nodiscard]] int FixedSlot() const noexcept { return fixed_slot_; }
    [[nodiscard]] std::mutex& AppendMutex() noexcept { return append_mutex_; }

private:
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
        unsigned kernel_cancel_retries{0};
        int registered_buffer_index{-1};
        std::atomic<bool> cancel_requested{false};
        bool send_zc_data_seen{false};
        bool send_zc_notification_seen{false};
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
        const Status fixed_files = InitializeFixedFiles();
        if (!fixed_files) {
            ::io_uring_queue_exit(&ring_);
            ring_initialized_ = false;
            return fixed_files;
        }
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
        std::lock_guard lock(mutex_);
        if (stopping_) return Fail(Errc::closed, "io_uring service is shutting down");
        const int descriptor = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
        if (descriptor < 0) {
            const int saved = errno;
            return LinuxError("open native async read file", saved);
        }

        struct stat info {};
        if (::fstat(descriptor, &info) != 0) {
            const int saved = errno;
            (void)::close(descriptor);
            return LinuxError("fstat native async read file", saved);
        }
        if (!S_ISREG(info.st_mode) || info.st_size < 0) {
            (void)::close(descriptor);
            return Fail(Errc::invalid_argument,
                        "native async read requires a regular file");
        }
        const auto fixed_slot = RegisterFixedFileLocked(descriptor);
        if (!fixed_slot) {
            (void)::close(descriptor);
            return std::unexpected(fixed_slot.error());
        }
        try {
            return std::shared_ptr<NativeAsyncFileState>(
                std::make_shared<LinuxFileState>(
                    descriptor, static_cast<std::uint64_t>(info.st_size),
                    true, false, weak_from_this(), *fixed_slot));
        } catch (const std::bad_alloc&) {
            if (*fixed_slot >= 0) ReleaseFixedFileLocked(*fixed_slot);
            (void)::close(descriptor);
            return Fail(Errc::out_of_memory,
                        "native async file state allocation failed");
        }
    }

    [[nodiscard]] Result<std::shared_ptr<NativeAsyncFileState>> OpenWrite(
        const std::filesystem::path& path, WriteMode mode) override {
        std::lock_guard lock(mutex_);
        if (stopping_) return Fail(Errc::closed, "io_uring service is shutting down");
        int flags = O_CREAT | O_RDWR | O_CLOEXEC;
        if (mode == WriteMode::truncate) flags |= O_TRUNC;
        const int descriptor = ::open(path.c_str(), flags, 0644);
        if (descriptor < 0) {
            const int saved = errno;
            return LinuxError("open native async write file", saved);
        }

        struct stat info {};
        if (::fstat(descriptor, &info) != 0) {
            const int saved = errno;
            (void)::close(descriptor);
            return LinuxError("fstat native async writable file", saved);
        }
        if (!S_ISREG(info.st_mode) || info.st_size < 0) {
            (void)::close(descriptor);
            return Fail(Errc::invalid_argument,
                        "native async write requires a regular file");
        }
        const auto fixed_slot = RegisterFixedFileLocked(descriptor);
        if (!fixed_slot) {
            (void)::close(descriptor);
            return std::unexpected(fixed_slot.error());
        }
        try {
            return std::shared_ptr<NativeAsyncFileState>(
                std::make_shared<LinuxFileState>(
                    descriptor, static_cast<std::uint64_t>(info.st_size),
                    true, true, weak_from_this(), *fixed_slot));
        } catch (const std::bad_alloc&) {
            if (*fixed_slot >= 0) ReleaseFixedFileLocked(*fixed_slot);
            (void)::close(descriptor);
            return Fail(Errc::out_of_memory,
                        "native async file state allocation failed");
        }
    }

    [[nodiscard]] Result<NativeAsyncIoRequest<Buffer>> ReadAt(
        std::shared_ptr<NativeAsyncFileState> file,
        std::uint64_t offset, std::size_t length) override {
        auto native = std::dynamic_pointer_cast<LinuxFileState>(std::move(file));
        if (!native) return Fail(Errc::invalid_argument, "invalid Linux async file");
        if (!ValidRange(offset, length) || length > UINT_MAX)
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

    [[nodiscard]] Result<NativeAsyncIoRequest<std::size_t>> WriteAt(
        std::shared_ptr<NativeAsyncFileState> file,
        std::uint64_t offset, Buffer data) override {
        auto native = std::dynamic_pointer_cast<LinuxFileState>(std::move(file));
        if (!native) return Fail(Errc::invalid_argument, "invalid Linux async file");
        if (!ValidRange(offset, data.Size()) || data.Size() > UINT_MAX)
            return Fail(Errc::out_of_range, "io_uring write range exceeds supported size");
        const Status running = EnsureRunning();
        if (!running) return std::unexpected(running.error());
        if (data.Empty()) return ReadyRequest<std::size_t>(std::size_t{0});

        try {
            auto operation = std::make_shared<Operation>();
            operation->kind = OperationKind::write;
            operation->file = std::move(native);
            std::lock_guard append_lock(operation->file->AppendMutex());
            operation->offset = offset;
            operation->length = data.Size();
            operation->buffer = std::move(data);
            auto future = operation->write_completion.get_future();
            auto cancel = MakeCancel(operation);
            const auto submitted = Submit(operation);
            if (!submitted) return std::unexpected(submitted.error());
            operation->file->AdvanceAppendOffset(
                offset + static_cast<std::uint64_t>(operation->length));
            return NativeAsyncIoRequest<std::size_t>(
                std::move(future), std::move(cancel));
        } catch (const std::bad_alloc&) {
            return Fail(Errc::out_of_memory, "io_uring write request allocation failed");
        } catch (const std::exception& exception) {
            return Fail(Errc::construction_failed, exception.what());
        }
    }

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
            operation->file = std::move(native);
            std::lock_guard append_lock(operation->file->AppendMutex());
            operation->offset = operation->file->AppendOffset();
            if (!ValidRange(operation->offset, data.Size()))
                return Fail(Errc::out_of_range, "io_uring append range overflow");
            operation->length = data.Size();
            operation->buffer = std::move(data);
            auto future = operation->write_completion.get_future();
            auto cancel = MakeCancel(operation);
            const auto submitted = Submit(operation);
            if (!submitted) return std::unexpected(submitted.error());
            operation->file->AdvanceAppendOffset(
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
            // A submitted fsync is not cancellable; its original CQE reports
            // the durability result and releases the operation state.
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

    [[nodiscard]] Status Shutdown() override {
        std::lock_guard shutdown_lock(shutdown_mutex_);
        {
            std::lock_guard lock(mutex_);
            if (shutdown_complete_) return {};
            stopping_ = true;
            const Status cancelled = CancelAllMultishotLocked();
            if (!cancelled) return cancelled;
            // CreateNativeAsyncIoBackend destroys a partially initialized
            // backend after Initialize() fails. In that case there is no
            // dispatcher to wake and the ring may already have been torn down.
            if (ring_initialized_ && dispatcher_.joinable()) {
                const Status awakened = WakeDispatcherLocked();
                if (!awakened) return awakened;
            }
        }
        pending_changed_.notify_all();

        {
            std::unique_lock lock(mutex_);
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
        {
            std::lock_guard lock(mutex_);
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

        io_uring_sqe* sqe = ::io_uring_get_sqe(&ring_);
        while (sqe == nullptr) {
            int submitted = 0;
            do {
                submitted = ::io_uring_submit(&ring_);
                if (submitted == 0) std::this_thread::yield();
            } while (submitted == 0 || submitted == -EINTR);
            if (submitted < 0) {
                // Wake the consumer, but keep the pool registered and pinned.
                // A failed cancel submission does not prove that the kernel
                // stopped reading from the ring.
                stream->MarkFinished(Error{
                    MapErrno(-submitted), "submit multishot cancellation",
                    std::error_code(-submitted, std::generic_category())});
                return;
            }
            sqe = ::io_uring_get_sqe(&ring_);
        }
        ::io_uring_prep_cancel64(sqe, id, 0);
        sqe->user_data = id | kCancelBit;
        int submitted = 0;
        do {
            submitted = ::io_uring_submit(&ring_);
            if (submitted == 0) std::this_thread::yield();
        } while (submitted == 0 || submitted == -EINTR);
        if (submitted < 0) {
            stream->MarkFinished(Error{
                MapErrno(-submitted), "submit multishot cancellation",
                std::error_code(-submitted, std::generic_category())});
        }
        // Original multishot CQE remains authoritative for releasing the ring.
    }

    // Called by file-state destructors after the last in-flight operation releases
    // its shared file reference. Registration updates are serialized with SQE
    // submission and shutdown.
    
private:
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
        // On update failure keep the slot occupied. Reusing an uncertain slot
        // could direct a later request to a stale kernel file reference.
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
            if (operation->kind != OperationKind::recv_multishot) continue;
            io_uring_sqe* sqe = ::io_uring_get_sqe(&ring_);
            while (sqe == nullptr) {
                int submitted = 0;
                do {
                    submitted = ::io_uring_submit(&ring_);
                    if (submitted == 0) std::this_thread::yield();
                } while (submitted == 0 || submitted == -EINTR);
                if (submitted < 0)
                    return LinuxError("submit pending SQEs before multishot shutdown cancellation",
                                      -submitted);
                sqe = ::io_uring_get_sqe(&ring_);
            }
            ::io_uring_prep_cancel64(sqe, id, 0);
            sqe->user_data = id | kCancelBit;
            queued = true;
        }
        if (queued) {
            int submitted = 0;
            do {
                submitted = ::io_uring_submit(&ring_);
                if (submitted == 0) std::this_thread::yield();
            } while (submitted == 0 || submitted == -EINTR);
            if (submitted < 0)
                return LinuxError("submit multishot shutdown cancellations",
                                  -submitted);
        }
        return {};
    }

    static bool ValidRange(std::uint64_t offset, std::size_t length) noexcept {
        const auto maximum =
            static_cast<std::uint64_t>((std::numeric_limits<off_t>::max)());
        return length <= UINT_MAX && offset <= maximum &&
               static_cast<std::uint64_t>(length) <= maximum - offset;
    }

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

    void Cancel(const std::shared_ptr<Operation>& operation) noexcept {
        std::lock_guard lock(mutex_);
        if (stopping_ || !pending_.contains(operation->id)) return;
        // fsync is submitted directly to the kernel and may already be carrying
        // out a durability operation. Do not send an async-cancel SQE for it;
        // wait for its original CQE and report the actual durability result.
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
        // The original request's CQE remains authoritative. Its buffer and
        // file reference stay pinned until that CQE is consumed.
    }

    void Dispatch() noexcept {
        for (;;) {
            io_uring_cqe* cqe = nullptr;
            // Do not use io_uring_wait_cqe_timeout() here. On kernels without
            // IORING_FEAT_EXT_ARG liburing implements it with an internal
            // timeout SQE, which mutates the submission queue. The backend has
            // a separate completion thread and concurrent submitters, so that
            // helper would violate the split SQ/CQ synchronization contract.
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
                // Preserve pending operation and all buffers across transient
                // CQ wait failures; a kernel request may still be using them.
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }

            std::lock_guard lock(mutex_);
            if (stopping_ && pending_.empty()) return;
        }
    }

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
                if (result >= 0 && result != 0) {
                    if ((flags & IORING_CQE_F_BUFFER) == 0) {
                        failure = Error{
                            Errc::internal_error,
                            "multishot receive completion omitted its provided-buffer ID",
                            {}};
                        terminal = true;
                        stream_finish = true;
                    } else {
                        const unsigned buffer_id =
                            flags >> IORING_CQE_BUFFER_SHIFT;
                        if (!operation->provided_pool ||
                            buffer_id >= operation->provided_pool->buffers.size()) {
                            failure = Error{
                                Errc::internal_error,
                                "multishot receive returned an invalid buffer ID",
                                {}};
                            terminal = true;
                            stream_finish = true;
                        } else {
                            try {
                                const auto received_size = static_cast<std::size_t>(result);
                                if (received_size >
                                    operation->provided_pool->buffer_size) {
                                    failure = Error{
                                        Errc::internal_error,
                                        "multishot receive exceeded its provided buffer size",
                                        {}};
                                    terminal = true;
                                    stream_finish = true;
                                } else {
                                    Buffer received(received_size);
                                    std::memcpy(
                                        received.MutableView().data(),
                                        operation->provided_pool->buffers[buffer_id],
                                        received_size);
                                if ((flags & IORING_CQE_F_MORE) != 0) {
                                    if (!operation->stream->Enqueue(
                                            std::move(received), buffer_id)) {
                                        failure = Error{
                                            Errc::out_of_memory,
                                            "multishot receive queue could not retain a packet",
                                            {}};
                                        terminal = true;
                                        stream_finish = true;
                                    } else {
                                        // The multishot SQE remains active. The
                                        // buffer ID is recycled only by Stream::Next.
                                        return;
                                    }
                                } else {
                                    // Publish the inactive state before waking a
                                    // consumer that can immediately recycle a buffer
                                    // and request re-arming.
                                    operation->stream->MarkInactive(true);
                                    if (!operation->stream->Enqueue(
                                            std::move(received), buffer_id)) {
                                        failure = Error{
                                            Errc::out_of_memory,
                                            "multishot receive queue could not retain a packet",
                                            {}};
                                        terminal = true;
                                        stream_finish = true;
                                    } else {
                                        terminal = true;
                                    }
                                }
                                }
                            } catch (const std::bad_alloc&) {
                                failure = Error{
                                    Errc::out_of_memory,
                                    "multishot receive payload allocation failed", {}};
                                terminal = true;
                                stream_finish = true;
                            }
                        }
                    }
                } else if (result == 0) {
                    terminal = true;
                    stream_finish = true;
                } else if (result == -ENOBUFS) {
                    // The provided-buffer ring is temporarily empty because
                    // queued packets have not been consumed by the application.
                    operation->stream->MarkInactive(true);
                    terminal = true;
                } else {
                    const int error = -result;
                    failure = Error{
                        MapErrno(error), "io_uring multishot receive",
                        std::error_code(error, std::generic_category())};
                    terminal = true;
                    stream_finish = true;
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
                    // Without F_MORE there is no later notification CQE and
                    // the payload is no longer referenced by the kernel.
                    if ((flags & IORING_CQE_F_MORE) == 0)
                        operation->send_zc_notification_seen = true;
                }

                send_zc_terminal = operation->send_zc_data_seen &&
                                   operation->send_zc_notification_seen;
                if (send_zc_terminal) {
                    pending_.erase(found);
                    in_flight_.fetch_sub(1, std::memory_order_relaxed);
                } else {
                    // In particular, keep the payload pinned after the data
                    // CQE with F_MORE until the notification CQE arrives.
                    return;
                }
            } else {
                if (result == -ECANCELED &&
                    operation->kind == OperationKind::write &&
                    !operation->cancel_requested.load(std::memory_order_acquire) &&
                    !stopping_ && operation->kernel_cancel_retries < 2) {
                    // A kernel-side ECANCELED without an application cancellation
                    // is not a completed write. Retry the exact same file range;
                    // for Append this is only the not-yet-completed tail. pwrite
                    // to the same offset is idempotent if the kernel made partial
                    // progress before reporting cancellation.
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
                operation->read_completion.set_value(std::unexpected(*failure));
            } else if (operation->kind == OperationKind::write) {
                if (operation->append_full_write && operation->completed != 0)
                    operation->file->UpdateSize(
                        operation->offset, operation->completed);
                operation->write_completion.set_value(std::unexpected(*failure));
            } else {
                operation->sync_completion.set_value(std::unexpected(*failure));
            }
            return;
        }

        switch (operation->kind) {
        case OperationKind::read: {
            const auto bytes = static_cast<std::size_t>(result);
            if (bytes > operation->length) {
                operation->read_completion.set_value(
                    Fail(Errc::internal_error,
                         "io_uring returned an oversized read completion"));
                break;
            }
            operation->buffer.Resize(bytes);
            operation->read_completion.set_value(std::move(operation->buffer));
            break;
        }
        case OperationKind::write: {
            const auto bytes = operation->append_full_write
                ? operation->completed : static_cast<std::size_t>(result);
            operation->file->UpdateSize(operation->offset, bytes);
            operation->write_completion.set_value(bytes);
            break;
        }
        case OperationKind::sync:
            operation->sync_completion.set_value(Status{});
            break;
        case OperationKind::recv_multishot:
        case OperationKind::send_zc:
            break;
        }
    }



    static constexpr std::uint64_t kCancelBit = std::uint64_t{1} << 63;
    // Operation IDs begin at one; zero is reserved for the shutdown wake NOP.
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
