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
#include <utility>

namespace infra::io {
namespace detail {
class NativeAsyncFileState;
class NativeAsyncIoBackend;
}

struct NativeAsyncIoOptions final {
    // Maximum accepted kernel operations. A submission beyond this bound
    // returns Errc::queue_full instead of allocating an unbounded queue.
    std::size_t queue_depth{256};
    // IOCP completion worker count. Linux io_uring uses one CQ dispatcher.
    std::size_t completion_threads{2};
};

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

// Native kernel completion service:
// - Linux: liburing-backed io_uring read/write/fsync operations.
// - Windows: overlapped file handles associated with an I/O completion port.
// Files must be opened through this service to bind them to its backend.
// Shutdown drains accepted operations; service destruction also drains.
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
    // Append completes the entire owned Buffer or returns an error. On a
    // single NativeAsyncFile, tail reservation/submission is serialized while
    // kernel completions may occur out of order over disjoint ranges.
    [[nodiscard]] Result<NativeAsyncIoRequest<std::size_t>> WriteAt(
        const std::shared_ptr<NativeAsyncFile>& file,
        std::uint64_t offset, Buffer data);
    [[nodiscard]] Result<NativeAsyncIoRequest<std::size_t>> Append(
        const std::shared_ptr<NativeAsyncFile>& file, Buffer data);

    // Flush is a no-op completion because writes are issued directly to the OS.
    // Sync requests durable file-data/metadata synchronization.
    [[nodiscard]] Result<NativeAsyncIoRequest<void>> Flush(
        const std::shared_ptr<NativeAsyncFile>& file);
    [[nodiscard]] Result<NativeAsyncIoRequest<void>> Sync(
        const std::shared_ptr<NativeAsyncFile>& file);

    [[nodiscard]] Status Shutdown();
    [[nodiscard]] std::size_t InFlight() const noexcept;
    [[nodiscard]] std::size_t Capacity() const noexcept;

private:
    explicit NativeAsyncIoService(
        std::shared_ptr<detail::NativeAsyncIoBackend> backend) noexcept
        : backend_(std::move(backend)) {}

    [[nodiscard]] Status ValidateFile(
        const std::shared_ptr<NativeAsyncFile>& file) const;

    std::shared_ptr<detail::NativeAsyncIoBackend> backend_;
};

} // namespace infra::io
