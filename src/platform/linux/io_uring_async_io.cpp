#include "native_async_io_backend.hpp"

#include <liburing.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <climits>
#include <condition_variable>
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
#include <sys/stat.h>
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

class LinuxFileState final : public NativeAsyncFileState {
public:
    LinuxFileState(int descriptor, std::uint64_t size,
                   bool readable, bool writable) noexcept
        : descriptor_(descriptor),
          size_(size),
          append_offset_(size),
          readable_(readable),
          writable_(writable) {}

    ~LinuxFileState() override {
        if (descriptor_ >= 0) (void)::close(descriptor_);
    }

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
    std::mutex append_mutex_;
};

class LinuxIoUringBackend final
    : public NativeAsyncIoBackend,
      public std::enable_shared_from_this<LinuxIoUringBackend> {
private:
    enum class OperationKind { read, write, sync };

    struct Operation final {
        std::uint64_t id{0};
        OperationKind kind{OperationKind::read};
        std::shared_ptr<LinuxFileState> file;
        Buffer buffer;
        std::uint64_t offset{0};
        std::size_t length{0};
        std::size_t completed{0};
        bool append_full_write{false};
        std::atomic<bool> cancel_requested{false};
        std::promise<Result<Buffer>> read_completion;
        std::promise<Result<std::size_t>> write_completion;
        std::promise<Status> sync_completion;
    };

public:
    explicit LinuxIoUringBackend(NativeAsyncIoOptions options)
        : capacity_(options.queue_depth) {}

    ~LinuxIoUringBackend() override {
        const Status status = Shutdown();
        if (!status) std::terminate();
    }

    [[nodiscard]] Status Initialize() {
        io_uring_params parameters{};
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
        try {
            dispatcher_ = std::thread([this] { Dispatch(); });
        } catch (const std::system_error& error) {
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
        try {
            return std::shared_ptr<NativeAsyncFileState>(
                std::make_shared<LinuxFileState>(
                    descriptor, static_cast<std::uint64_t>(info.st_size),
                    true, false));
        } catch (const std::bad_alloc&) {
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
        try {
            return std::shared_ptr<NativeAsyncFileState>(
                std::make_shared<LinuxFileState>(
                    descriptor, static_cast<std::uint64_t>(info.st_size),
                    true, true));
        } catch (const std::bad_alloc&) {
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
            auto cancel = MakeCancel(operation);
            const auto submitted = Submit(operation);
            if (!submitted) return std::unexpected(submitted.error());
            return NativeAsyncIoRequest<void>(
                std::move(future), std::move(cancel));
        } catch (const std::bad_alloc&) {
            return Fail(Errc::out_of_memory, "io_uring sync request allocation failed");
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
        }
        pending_changed_.notify_all();

        {
            std::unique_lock lock(mutex_);
            pending_changed_.wait(lock, [this] { return pending_.empty(); });
        }

        if (dispatcher_.joinable()) dispatcher_.join();
        if (ring_initialized_) {
            ::io_uring_queue_exit(&ring_);
            ring_initialized_ = false;
        }
        {
            std::lock_guard lock(mutex_);
            shutdown_complete_ = true;
        }
        return {};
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

private:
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

        in_flight_.fetch_add(1, std::memory_order_relaxed);
        io_uring_sqe* sqe = ::io_uring_get_sqe(&ring_);
        if (sqe == nullptr) {
            pending_.erase(operation->id);
            in_flight_.fetch_sub(1, std::memory_order_relaxed);
            return Fail(Errc::queue_full, "io_uring submission queue is full");
        }

        switch (operation->kind) {
        case OperationKind::read:
            ::io_uring_prep_read(
                sqe, operation->file->Descriptor(),
                operation->buffer.MutableView().data(),
                static_cast<unsigned>(operation->length), operation->offset);
            break;
        case OperationKind::write:
            ::io_uring_prep_write(
                sqe, operation->file->Descriptor(),
                operation->buffer.View().data(),
                static_cast<unsigned>(operation->length), operation->offset);
            break;
        case OperationKind::sync:
            ::io_uring_prep_fsync(sqe, operation->file->Descriptor(), 0);
            break;
        }
        sqe->user_data = operation->id;

        int result = 0;
        do {
            result = ::io_uring_submit(&ring_);
            if (result == 0) std::this_thread::yield();
        } while (result == 0 || result == -EINTR);

        if (result < 0) {
            pending_.erase(operation->id);
            in_flight_.fetch_sub(1, std::memory_order_relaxed);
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
            __kernel_timespec timeout{};
            timeout.tv_sec = 0;
            timeout.tv_nsec = 100000000;
            io_uring_cqe* cqe = nullptr;
            const int waited =
                ::io_uring_wait_cqe_timeout(&ring_, &cqe, &timeout);

            if (waited == 0 && cqe != nullptr) {
                const auto user_data = cqe->user_data;
                const int result = cqe->res;
                ::io_uring_cqe_seen(&ring_, cqe);

                if ((user_data & kCancelBit) == 0)
                    Complete(user_data, result);
            } else if (waited != -ETIME && waited != -EINTR && waited < 0) {
                // Retain every operation buffer and file reference until the
                // kernel eventually posts its terminal CQE. Releasing pending
                // operations on a transient CQ wait error could cause a kernel
                // use-after-free if an operation is still touching its buffer.
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }

            std::lock_guard lock(mutex_);
            if (stopping_ && pending_.empty()) return;
        }
    }

    void Complete(std::uint64_t id, int result) noexcept {
        std::shared_ptr<Operation> operation;
        std::optional<Error> failure;
        bool terminal = false;

        {
            std::lock_guard lock(mutex_);
            const auto found = pending_.find(id);
            if (found == pending_.end()) return;
            operation = found->second;

            if (result < 0) {
                const int error = -result;
                failure = Error{
                    MapErrno(error), "io_uring operation",
                    std::error_code(error, std::generic_category())};
                terminal = true;
            } else if (operation->kind == OperationKind::write &&
                       operation->append_full_write) {
                const auto bytes = static_cast<std::size_t>(result);
                const auto remaining = operation->length - operation->completed;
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
                            ::io_uring_prep_write(
                                sqe, operation->file->Descriptor(),
                                operation->buffer.View().data() +
                                    operation->completed,
                                static_cast<unsigned>(next_length), next_offset);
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
                                // Keep the original operation, file and buffer
                                // pinned in pending_ until the continuation CQE.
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
                pending_.erase(found);
                in_flight_.fetch_sub(1, std::memory_order_relaxed);
            }
        }

        if (!terminal) return;
        pending_changed_.notify_all();

        if (failure.has_value()) {
            if (operation->kind == OperationKind::read)
                operation->read_completion.set_value(std::unexpected(*failure));
            else if (operation->kind == OperationKind::write) {
                if (operation->append_full_write && operation->completed != 0)
                    operation->file->UpdateSize(
                        operation->offset, operation->completed);
                operation->write_completion.set_value(std::unexpected(*failure));
            } else
                operation->sync_completion.set_value(std::unexpected(*failure));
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
                ? operation->completed
                : static_cast<std::size_t>(result);
            operation->file->UpdateSize(operation->offset, bytes);
            operation->write_completion.set_value(bytes);
            break;
        }
        case OperationKind::sync:
            operation->sync_completion.set_value(Status{});
            break;
        }
    }

    static constexpr std::uint64_t kCancelBit = std::uint64_t{1} << 63;
    const std::size_t capacity_;
    io_uring ring_{};
    bool ring_initialized_{false};
    mutable std::mutex mutex_;
    std::mutex shutdown_mutex_;
    std::condition_variable pending_changed_;
    std::unordered_map<std::uint64_t, std::shared_ptr<Operation>> pending_;
    std::uint64_t next_id_{1};
    std::atomic<std::size_t> in_flight_{0};
    bool stopping_{false};
    bool shutdown_complete_{false};
    std::thread dispatcher_;
};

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
