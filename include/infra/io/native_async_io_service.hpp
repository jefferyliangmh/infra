#pragma once

#include "infra/core/buffer.hpp"
#include "infra/core/error.hpp"
#include "infra/io/file_access.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <exception>
#include <future>
#include <functional>
#include <memory>
#include <optional>
#include <utility>

namespace infra::io {
namespace detail {
class NativeAsyncFileState;
class NativeAsyncIoBackend;
#if defined(__linux__)
class NativeAsyncSocketState;
class NativeAsyncReadStreamState;
#endif
}

struct NativeAsyncIoOptions final {
    // Maximum accepted kernel operations (capacity, not an eagerly filled
    // submission depth). 256 balances high-throughput bursts with bounded
    // admission; applications should still pipeline to their measured workload.
    std::size_t queue_depth{256};
    // IOCP completion worker count. Linux io_uring uses one CQ dispatcher.
    std::size_t completion_threads{2};
    // Linux: pin this many reusable buffers into the ring. Requests up to
    // registered_buffer_size use READ_FIXED/WRITE_FIXED; larger requests or
    // an exhausted pool fall back to ordinary owning-buffer I/O.
    std::size_t registered_buffer_count{0};
    std::size_t registered_buffer_size{0};
    // Linux: register this many sparse fixed-file slots. Opened descriptors
    // use IOSQE_FIXED_FILE while a slot is available.
    std::size_t registered_file_count{0};
    // Linux: enable the SQPOLL submission kernel thread. Unsupported or
    // permission-denied kernels return Errc::not_supported; there is no fallback.
    bool sqpoll{false};
    std::uint32_t sqpoll_idle_ms{2000};
    // Windows: maximum IOCP packets removed by one GetQueuedCompletionStatusEx.
    // 32 is the balanced default; larger batches remain explicitly configurable.
    std::size_t completion_batch_size{32};
};

// Move-only completion handle. Destroying or overwriting this handle does not
// cancel accepted kernel I/O: the backend retains the operation, file/socket
// state, and buffers until the original terminal completion (and any required
// SEND_ZC notification) is consumed. Cancel() is only a best-effort request;
// callers that need the result or deterministic completion must Wait()/Get().
template <class T>
class NativeAsyncIoRequest final {
public:
    NativeAsyncIoRequest(std::future<Result<T>> future,
                         std::function<void()> cancel = {}) noexcept
        : future_(std::move(future)), cancel_(std::move(cancel)) {}

    NativeAsyncIoRequest(const NativeAsyncIoRequest&) = delete;
    NativeAsyncIoRequest& operator=(const NativeAsyncIoRequest&) = delete;
    NativeAsyncIoRequest(NativeAsyncIoRequest&&) noexcept = default;
    NativeAsyncIoRequest& operator=(NativeAsyncIoRequest&&) noexcept = default;

    // Cancellation is best-effort once submitted to the kernel. Get() always
    // waits for the terminal completion packet/CQE, which releases the buffer.
    void Cancel() noexcept {
        if (!cancel_) return;
        try {
            cancel_();
        } catch (...) {
            // Cancellation is advisory; the operation remains owned by the backend.
        }
    }

    [[nodiscard]] bool Valid() const noexcept { return future_.valid(); }
    void Wait() const { if (future_.valid()) future_.wait(); }

    template <class Rep, class Period>
    [[nodiscard]] std::future_status WaitFor(
        const std::chrono::duration<Rep, Period>& timeout) const {
        return future_.valid() ? future_.wait_for(timeout)
                               : std::future_status::deferred;
    }

    [[nodiscard]] Result<T> Get() {
        if (!future_.valid())
            return Fail(Errc::invalid_argument,
                        "native async I/O result already consumed");
        try {
            return future_.get();
        } catch (const std::exception& exception) {
            return Fail(Errc::internal_error, exception.what());
        } catch (...) {
            return Fail(Errc::internal_error,
                        "native async I/O completion failed");
        }
    }

private:
    std::future<Result<T>> future_;
    std::function<void()> cancel_;
};

// An opaque file handle opened and associated by one NativeAsyncIoService.
// It cannot be submitted to a different service/IOCP instance.
class NativeAsyncFile final {
public:
    NativeAsyncFile(const NativeAsyncFile&) = delete;
    NativeAsyncFile& operator=(const NativeAsyncFile&) = delete;
    NativeAsyncFile(NativeAsyncFile&&) = delete;
    NativeAsyncFile& operator=(NativeAsyncFile&&) = delete;
    ~NativeAsyncFile() = default;

    [[nodiscard]] std::uint64_t Size() const noexcept;

private:
    friend class NativeAsyncIoService;
    NativeAsyncFile(std::shared_ptr<detail::NativeAsyncFileState> state,
                    std::weak_ptr<detail::NativeAsyncIoBackend> owner) noexcept
        : state_(std::move(state)), owner_(std::move(owner)) {}

    std::shared_ptr<detail::NativeAsyncFileState> state_;
    std::weak_ptr<detail::NativeAsyncIoBackend> owner_;
};

#if defined(__linux__)
// Linux socket extensions. AdoptSocket duplicates the supplied descriptor;
// the caller retains ownership of its original descriptor.
class NativeAsyncSocket final {
public:
    NativeAsyncSocket(const NativeAsyncSocket&) = delete;
    NativeAsyncSocket& operator=(const NativeAsyncSocket&) = delete;
    NativeAsyncSocket(NativeAsyncSocket&&) = delete;
    NativeAsyncSocket& operator=(NativeAsyncSocket&&) = delete;
    ~NativeAsyncSocket() = default;

private:
    friend class NativeAsyncIoService;
    NativeAsyncSocket(
        std::shared_ptr<detail::NativeAsyncSocketState> state,
        std::weak_ptr<detail::NativeAsyncIoBackend> owner) noexcept
        : state_(std::move(state)), owner_(std::move(owner)) {}

    std::shared_ptr<detail::NativeAsyncSocketState> state_;
    std::weak_ptr<detail::NativeAsyncIoBackend> owner_;
};

// A bounded multishot receive stream. Next() is single-consumer and blocks
// until a message arrives or the stream is cancelled/closed.
class NativeAsyncReadStream final {
public:
    NativeAsyncReadStream(const NativeAsyncReadStream&) = delete;
    NativeAsyncReadStream& operator=(const NativeAsyncReadStream&) = delete;
    NativeAsyncReadStream(NativeAsyncReadStream&& other) noexcept
        : state_(std::move(other.state_)) {}
    NativeAsyncReadStream& operator=(NativeAsyncReadStream&& other) noexcept {
        if (this != &other) {
            Cancel();
            state_ = std::move(other.state_);
        }
        return *this;
    }
    ~NativeAsyncReadStream() { Cancel(); }

    [[nodiscard]] Result<std::optional<Buffer>> Next();
    void Cancel() noexcept;

private:
    friend class NativeAsyncIoService;
    explicit NativeAsyncReadStream(
        std::shared_ptr<detail::NativeAsyncReadStreamState> state) noexcept
        : state_(std::move(state)) {}

    std::shared_ptr<detail::NativeAsyncReadStreamState> state_;
};
#endif

// Native kernel completion service:
// - Linux: io_uring file I/O, optional registered resources/SQPOLL, and
//   Linux-only stream socket multishot receive/SEND_ZC extensions.
// - Windows: overlapped file handles, IOCP batched completion dequeue.
// Files and sockets must be adopted/opened through this service.
// Shutdown drains accepted operations and terminal notification CQEs.
class NativeAsyncIoService final {
public:
    [[nodiscard]] static Result<std::unique_ptr<NativeAsyncIoService>> Create(
        NativeAsyncIoOptions options = {});

    NativeAsyncIoService(const NativeAsyncIoService&) = delete;
    NativeAsyncIoService& operator=(const NativeAsyncIoService&) = delete;
    NativeAsyncIoService(NativeAsyncIoService&&) = delete;
    NativeAsyncIoService& operator=(NativeAsyncIoService&&) = delete;
    ~NativeAsyncIoService();

    [[nodiscard]] Result<std::shared_ptr<NativeAsyncFile>> OpenRead(
        const std::filesystem::path& path);
    [[nodiscard]] Result<std::shared_ptr<NativeAsyncFile>> OpenWrite(
        const std::filesystem::path& path, WriteMode mode);

    // ReadAt returns an owned Buffer containing the bytes actually read.
    [[nodiscard]] Result<NativeAsyncIoRequest<Buffer>> ReadAt(
        const std::shared_ptr<NativeAsyncFile>& file,
        std::uint64_t offset, std::size_t length);

    // WriteAt returns the number of bytes written by its kernel operation; a
    // short write is reported and may be resumed by the caller at offset + count.
    // Append attempts to write the entire owned Buffer. A successful submission
    // reserves its complete tail range before returning; that reservation is never
    // rolled back if the request is later cancelled or fails after partial progress.
    // Later appends therefore use the next reserved range, and a failed append may
    // leave a hole. Completion order may differ over disjoint reserved ranges.
    [[nodiscard]] Result<NativeAsyncIoRequest<std::size_t>> WriteAt(
        const std::shared_ptr<NativeAsyncFile>& file,
        std::uint64_t offset, Buffer data);
    [[nodiscard]] Result<NativeAsyncIoRequest<std::size_t>> Append(
        const std::shared_ptr<NativeAsyncFile>& file, Buffer data);

    // Flush is a no-op completion because writes are issued directly to the OS.
    // Sync submits a non-cancellable durability operation (fsync /
    // FlushFileBuffers); Get() reports the backend's actual synchronization result.
    [[nodiscard]] Result<NativeAsyncIoRequest<void>> Flush(
        const std::shared_ptr<NativeAsyncFile>& file);
    [[nodiscard]] Result<NativeAsyncIoRequest<void>> Sync(
        const std::shared_ptr<NativeAsyncFile>& file);

#if defined(__linux__)
    [[nodiscard]] Result<std::shared_ptr<NativeAsyncSocket>> AdoptSocket(
        std::uintptr_t native_socket);
    [[nodiscard]] Result<NativeAsyncReadStream> ReceiveMultishot(
        const std::shared_ptr<NativeAsyncSocket>& socket,
        std::size_t buffer_size = 64 * 1024,
        std::size_t buffer_count = 32);
    // The returned request retains the payload until the SEND_ZC notification
    // CQE confirms that the kernel no longer references the user buffer.
    [[nodiscard]] Result<NativeAsyncIoRequest<std::size_t>> SendZeroCopy(
        const std::shared_ptr<NativeAsyncSocket>& socket, Buffer data);
#endif

    // Rejects new submissions and drains all accepted operations and terminal
    // kernel notifications before stopping the completion dispatcher/workers.
    [[nodiscard]] Status Shutdown();
    [[nodiscard]] std::size_t InFlight() const noexcept;
    [[nodiscard]] std::size_t Capacity() const noexcept;

private:
    explicit NativeAsyncIoService(
        std::shared_ptr<detail::NativeAsyncIoBackend> backend) noexcept
        : backend_(std::move(backend)) {}

    [[nodiscard]] Status ValidateFile(
        const std::shared_ptr<NativeAsyncFile>& file) const;
#if defined(__linux__)
    [[nodiscard]] Status ValidateSocket(
        const std::shared_ptr<NativeAsyncSocket>& socket) const;
#endif

    std::shared_ptr<detail::NativeAsyncIoBackend> backend_;
};

} // namespace infra::io
