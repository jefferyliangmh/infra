#define NOMINMAX
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif
#include "native_async_io_backend.hpp"

#include <Windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace infra::io::detail {
namespace {

Errc MapWindowsError(DWORD value) noexcept {
    if (value == ERROR_FILE_NOT_FOUND || value == ERROR_PATH_NOT_FOUND)
        return Errc::not_found;
    if (value == ERROR_ACCESS_DENIED) return Errc::permission_denied;
    if (value == ERROR_ALREADY_EXISTS || value == ERROR_FILE_EXISTS)
        return Errc::already_exists;
    if (value == ERROR_OPERATION_ABORTED) return Errc::cancelled;
    if (value == ERROR_NOT_SUPPORTED || value == ERROR_INVALID_FUNCTION)
        return Errc::not_supported;
    if (value == ERROR_INVALID_PARAMETER || value == ERROR_ARITHMETIC_OVERFLOW)
        return Errc::out_of_range;
    return Errc::io_error;
}

std::unexpected<Error> WinError(const char* operation, DWORD value) {
    return Fail(MapWindowsError(value), operation,
                std::error_code(static_cast<int>(value), std::system_category()));
}

template <class T>
NativeAsyncIoRequest<T> ReadyRequest(Result<T> result) {
    std::promise<Result<T>> promise;
    auto future = promise.get_future();
    promise.set_value(std::move(result));
    return NativeAsyncIoRequest<T>(std::move(future));
}

class WindowsFileState final : public NativeAsyncFileState {
public:
    WindowsFileState(HANDLE handle, std::uint64_t size,
                     bool readable, bool writable) noexcept
        : handle_(handle), size_(size), append_offset_(size),
          readable_(readable), writable_(writable) {}

    ~WindowsFileState() override {
        if (handle_ != INVALID_HANDLE_VALUE) (void)::CloseHandle(handle_);
    }

    [[nodiscard]] std::uint64_t Size() const noexcept override {
        return size_.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool CanRead() const noexcept override { return readable_; }
    [[nodiscard]] bool CanWrite() const noexcept override { return writable_; }
    [[nodiscard]] HANDLE Handle() const noexcept { return handle_; }
    [[nodiscard]] std::mutex& AppendMutex() noexcept { return append_mutex_; }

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

private:
    static void AdvanceMaximum(
        std::atomic<std::uint64_t>& target, std::uint64_t candidate) noexcept {
        auto current = target.load(std::memory_order_relaxed);
        while (current < candidate &&
               !target.compare_exchange_weak(current, candidate,
                   std::memory_order_release, std::memory_order_relaxed)) {}
    }

    HANDLE handle_{INVALID_HANDLE_VALUE};
    std::atomic<std::uint64_t> size_{0};
    std::atomic<std::uint64_t> append_offset_{0};
    const bool readable_;
    const bool writable_;
    std::mutex append_mutex_;
};

class WindowsIocpBackend final
    : public NativeAsyncIoBackend,
      public std::enable_shared_from_this<WindowsIocpBackend> {
private:
    enum class OperationKind { read, write, sync };

    struct Operation final {
        OVERLAPPED overlapped{};
        OperationKind kind{OperationKind::read};
        std::shared_ptr<WindowsFileState> file;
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
    explicit WindowsIocpBackend(NativeAsyncIoOptions options)
        : capacity_(options.queue_depth),
          completion_threads_(options.completion_threads),
          completion_batch_size_(options.completion_batch_size) {}

    ~WindowsIocpBackend() override {
        const Status status = Shutdown();
        if (!status) std::terminate();
    }

    [[nodiscard]] Status Initialize() {
        port_ = ::CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0,
                                         static_cast<DWORD>(completion_threads_));
        if (port_ == nullptr) {
            const DWORD saved = ::GetLastError();
            return WinError("CreateIoCompletionPort", saved);
        }

        try {
            completion_batches_.resize(completion_threads_);
            for (auto& batch : completion_batches_)
                batch.resize(completion_batch_size_);
            workers_.reserve(completion_threads_);
            for (std::size_t index = 0; index < completion_threads_; ++index)
                workers_.emplace_back([this, index] { Complete(index); });
        } catch (const std::system_error& error) {
            for (std::size_t i = 0; i < workers_.size(); ++i)
                (void)::PostQueuedCompletionStatus(port_, 0, kStopKey, nullptr);
            for (auto& worker : workers_)
                if (worker.joinable()) worker.join();
            (void)::CloseHandle(port_);
            port_ = nullptr;
            return Fail(Errc::construction_failed,
                        "failed to start IOCP completion workers", error.code());
        } catch (const std::bad_alloc&) {
            for (std::size_t i = 0; i < workers_.size(); ++i)
                (void)::PostQueuedCompletionStatus(port_, 0, kStopKey, nullptr);
            for (auto& worker : workers_)
                if (worker.joinable()) worker.join();
            (void)::CloseHandle(port_);
            port_ = nullptr;
            return Fail(Errc::out_of_memory,
                        "IOCP worker allocation failed");
        }
        return {};
    }

    [[nodiscard]] Result<std::shared_ptr<NativeAsyncFileState>> OpenRead(
        const std::filesystem::path& path) override {
        return OpenFile(path, GENERIC_READ, OPEN_EXISTING,
                        true, false, "CreateFileW native async read");
    }

    [[nodiscard]] Result<std::shared_ptr<NativeAsyncFileState>> OpenWrite(
        const std::filesystem::path& path, WriteMode mode) override {
        const DWORD disposition =
            mode == WriteMode::truncate ? CREATE_ALWAYS : OPEN_ALWAYS;
        return OpenFile(path, GENERIC_READ | GENERIC_WRITE, disposition,
                        true, true, "CreateFileW native async write");
    }

    [[nodiscard]] Result<NativeAsyncIoRequest<Buffer>> ReadAt(
        std::shared_ptr<NativeAsyncFileState> file,
        std::uint64_t offset, std::size_t length) override {
        auto native = std::dynamic_pointer_cast<WindowsFileState>(std::move(file));
        if (!native) return Fail(Errc::invalid_argument, "invalid Windows async file");
        if (!ValidRange(offset, length) || length > MAXDWORD)
            return Fail(Errc::out_of_range, "IOCP read range exceeds supported size");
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
            const Status submitted = Submit(operation);
            if (!submitted) return std::unexpected(submitted.error());
            return NativeAsyncIoRequest<Buffer>(
                std::move(future), std::move(cancel));
        } catch (const std::bad_alloc&) {
            return Fail(Errc::out_of_memory, "IOCP read request allocation failed");
        } catch (const std::exception& exception) {
            return Fail(Errc::construction_failed, exception.what());
        }
    }

    [[nodiscard]] Result<NativeAsyncIoRequest<std::size_t>> WriteAt(
        std::shared_ptr<NativeAsyncFileState> file,
        std::uint64_t offset, Buffer data) override {
        auto native = std::dynamic_pointer_cast<WindowsFileState>(std::move(file));
        if (!native) return Fail(Errc::invalid_argument, "invalid Windows async file");
        if (!ValidRange(offset, data.Size()) || data.Size() > MAXDWORD)
            return Fail(Errc::out_of_range, "IOCP write range exceeds supported size");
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
            const Status submitted = Submit(operation);
            if (!submitted) return std::unexpected(submitted.error());
            operation->file->AdvanceAppendOffset(
                offset + static_cast<std::uint64_t>(operation->length));
            return NativeAsyncIoRequest<std::size_t>(
                std::move(future), std::move(cancel));
        } catch (const std::bad_alloc&) {
            return Fail(Errc::out_of_memory, "IOCP write request allocation failed");
        } catch (const std::exception& exception) {
            return Fail(Errc::construction_failed, exception.what());
        }
    }

    [[nodiscard]] Result<NativeAsyncIoRequest<std::size_t>> Append(
        std::shared_ptr<NativeAsyncFileState> file, Buffer data) override {
        auto native = std::dynamic_pointer_cast<WindowsFileState>(std::move(file));
        if (!native) return Fail(Errc::invalid_argument, "invalid Windows async file");
        if (data.Size() > MAXDWORD)
            return Fail(Errc::out_of_range, "IOCP append exceeds maximum request size");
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
                return Fail(Errc::out_of_range, "IOCP append range overflow");
            operation->length = data.Size();
            operation->buffer = std::move(data);
            auto future = operation->write_completion.get_future();
            auto cancel = MakeCancel(operation);
            const Status submitted = Submit(operation);
            if (!submitted) return std::unexpected(submitted.error());
            operation->file->AdvanceAppendOffset(
                operation->offset + static_cast<std::uint64_t>(operation->length));
            return NativeAsyncIoRequest<std::size_t>(
                std::move(future), std::move(cancel));
        } catch (const std::bad_alloc&) {
            return Fail(Errc::out_of_memory, "IOCP append request allocation failed");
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
        auto native = std::dynamic_pointer_cast<WindowsFileState>(std::move(file));
        if (!native) return Fail(Errc::invalid_argument, "invalid Windows async file");

        try {
            auto operation = std::make_shared<Operation>();
            operation->kind = OperationKind::sync;
            operation->file = std::move(native);
            auto future = operation->sync_completion.get_future();
            const Status submitted = SubmitSync(operation);
            if (!submitted) return std::unexpected(submitted.error());
            // Sync is a non-cancellable durability operation. The original
            // IOCP work packet dispatches FlushFileBuffers and owns the state
            // until the completion worker reports the result.
            return NativeAsyncIoRequest<void>(std::move(future));
        } catch (const std::bad_alloc&) {
            return Fail(Errc::out_of_memory, "IOCP sync request allocation failed");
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

        {
            std::unique_lock lock(mutex_);
            pending_changed_.wait(lock, [this] { return pending_.empty(); });
        }

        for (std::size_t index = 0; index < workers_.size(); ++index) {
            if (!::PostQueuedCompletionStatus(port_, 0, kStopKey, nullptr)) {
                const DWORD saved = ::GetLastError();
                return WinError("PostQueuedCompletionStatus shutdown", saved);
            }
        }
        for (auto& worker : workers_)
            if (worker.joinable()) worker.join();
        workers_.clear();

        if (port_ != nullptr) {
            if (!::CloseHandle(port_)) {
                const DWORD saved = ::GetLastError();
                port_ = nullptr;
                return WinError("CloseHandle IOCP", saved);
            }
            port_ = nullptr;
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
            return Fail(Errc::closed, "IOCP service is shutting down");
        return {};
    }

    [[nodiscard]] std::size_t InFlight() const noexcept override {
        return in_flight_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::size_t Capacity() const noexcept override {
        return capacity_;
    }

private:
    static constexpr ULONG_PTR kFileKey = 1;
    static constexpr ULONG_PTR kSyncKey = 2;
    static constexpr ULONG_PTR kStopKey = 3;

    static bool ValidRange(std::uint64_t offset, std::size_t length) noexcept {
        const auto maximum = static_cast<std::uint64_t>(
            (std::numeric_limits<LONGLONG>::max)());
        return offset <= maximum &&
               static_cast<std::uint64_t>(length) <= maximum - offset;
    }

    [[nodiscard]] Result<std::shared_ptr<NativeAsyncFileState>> OpenFile(
        const std::filesystem::path& path,
        DWORD desired_access,
        DWORD creation_disposition,
        bool readable,
        bool writable,
        const char* operation) {
        if (path.empty())
            return Fail(Errc::invalid_argument, "native async file path is empty");

        // Hold the admission mutex over CreateFileW and IOCP association. In
        // particular, CREATE_ALWAYS must not truncate a path after Shutdown
        // has already closed admission.
        std::lock_guard lock(mutex_);
        if (stopping_ || shutdown_complete_ || port_ == nullptr)
            return Fail(Errc::closed, "IOCP service is shutting down");

        HANDLE handle = ::CreateFileW(
            path.c_str(), desired_access,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
            creation_disposition,
            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, nullptr);
        if (handle == INVALID_HANDLE_VALUE) {
            const DWORD saved = ::GetLastError();
            return WinError(operation, saved);
        }

        LARGE_INTEGER size{};
        if (!::GetFileSizeEx(handle, &size)) {
            const DWORD saved = ::GetLastError();
            (void)::CloseHandle(handle);
            return WinError("GetFileSizeEx native async file", saved);
        }
        if (size.QuadPart < 0) {
            (void)::CloseHandle(handle);
            return Fail(Errc::io_error,
                        "Windows returned a negative native async file size");
        }

        if (::CreateIoCompletionPort(handle, port_, kFileKey, 0) == nullptr) {
            const DWORD saved = ::GetLastError();
            (void)::CloseHandle(handle);
            return WinError("CreateIoCompletionPort associate file", saved);
        }

        try {
            return std::shared_ptr<NativeAsyncFileState>(
                std::make_shared<WindowsFileState>(
                    handle, static_cast<std::uint64_t>(size.QuadPart),
                    readable, writable));
        } catch (const std::bad_alloc&) {
            (void)::CloseHandle(handle);
            return Fail(Errc::out_of_memory,
                        "IOCP native file state allocation failed");
        }
    }

    [[nodiscard]] Status Submit(const std::shared_ptr<Operation>& operation) {
        std::lock_guard lock(mutex_);
        if (stopping_) return Fail(Errc::closed, "IOCP service is shutting down");
        if (pending_.size() >= capacity_)
            return Fail(Errc::queue_full, "IOCP in-flight limit reached");

        operation->overlapped.Offset =
            static_cast<DWORD>(operation->offset & 0xFFFFFFFFull);
        operation->overlapped.OffsetHigh =
            static_cast<DWORD>(operation->offset >> 32);

        try {
            pending_.emplace(&operation->overlapped, operation);
        } catch (const std::bad_alloc&) {
            return Fail(Errc::out_of_memory, "IOCP operation registry allocation failed");
        }

        in_flight_.fetch_add(1, std::memory_order_relaxed);
        BOOL issued = FALSE;
        if (operation->kind == OperationKind::read) {
            DWORD immediate = 0;
            issued = ::ReadFile(
                operation->file->Handle(),
                operation->buffer.MutableView().data(),
                static_cast<DWORD>(operation->length),
                &immediate,
                &operation->overlapped);
        } else {
            DWORD immediate = 0;
            issued = ::WriteFile(
                operation->file->Handle(),
                operation->buffer.View().data(),
                static_cast<DWORD>(operation->length),
                &immediate,
                &operation->overlapped);
        }

        if (!issued) {
            const DWORD saved = ::GetLastError();
            if (saved == ERROR_HANDLE_EOF &&
                operation->kind == OperationKind::read) {
                pending_.erase(&operation->overlapped);
                in_flight_.fetch_sub(1, std::memory_order_relaxed);
                operation->buffer.Resize(0);
                operation->read_completion.set_value(
                    std::move(operation->buffer));
                return {};
            }
            if (saved != ERROR_IO_PENDING) {
                pending_.erase(&operation->overlapped);
                in_flight_.fetch_sub(1, std::memory_order_relaxed);
                return WinError("overlapped file operation submission", saved);
            }
        }
        return {};
    }

    [[nodiscard]] Status SubmitSync(const std::shared_ptr<Operation>& operation) {
        std::lock_guard lock(mutex_);
        if (stopping_) return Fail(Errc::closed, "IOCP service is shutting down");
        if (pending_.size() >= capacity_)
            return Fail(Errc::queue_full, "IOCP in-flight limit reached");

        try {
            pending_.emplace(&operation->overlapped, operation);
        } catch (const std::bad_alloc&) {
            return Fail(Errc::out_of_memory, "IOCP sync registry allocation failed");
        }
        in_flight_.fetch_add(1, std::memory_order_relaxed);
        if (!::PostQueuedCompletionStatus(
                port_, 0, kSyncKey, &operation->overlapped)) {
            const DWORD saved = ::GetLastError();
            pending_.erase(&operation->overlapped);
            in_flight_.fetch_sub(1, std::memory_order_relaxed);
            return WinError("PostQueuedCompletionStatus sync", saved);
        }
        return {};
    }

    [[nodiscard]] std::function<void()> MakeCancel(
        const std::shared_ptr<Operation>& operation) {
        std::weak_ptr<WindowsIocpBackend> weak_backend = shared_from_this();
        std::weak_ptr<Operation> weak_operation = operation;
        return [weak_backend, weak_operation] {
            const auto request = weak_operation.lock();
            const auto backend = weak_backend.lock();
            if (request && backend) backend->Cancel(request);
        };
    }

    void Cancel(const std::shared_ptr<Operation>& operation) noexcept {
        std::lock_guard lock(mutex_);
        const auto found = pending_.find(&operation->overlapped);
        if (found == pending_.end()) return;
        if (operation->kind == OperationKind::sync) {
            operation->cancel_requested.store(true, std::memory_order_release);
        } else {
            // Serialize with continuation OVERLAPPED reset/resubmission.
            (void)::CancelIoEx(
                operation->file->Handle(), &operation->overlapped);
        }
    }

    [[nodiscard]] static DWORD NtStatusToWin32(ULONG_PTR internal) noexcept {
        const auto status = static_cast<LONG>(internal);
        if (status >= 0) return ERROR_SUCCESS;
        using ConvertStatus = ULONG (WINAPI*)(LONG);
        const HMODULE ntdll = ::GetModuleHandleW(L"ntdll.dll");
        const auto convert = ntdll == nullptr ? nullptr :
            reinterpret_cast<ConvertStatus>(
                ::GetProcAddress(ntdll, "RtlNtStatusToDosError"));
        return convert != nullptr ? convert(status) : ERROR_GEN_FAILURE;
    }

    void CompleteOperation(const OVERLAPPED_ENTRY& entry) noexcept {
        const ULONG_PTR key = entry.lpCompletionKey;
        const bool succeeded =
            static_cast<LONG>(entry.Internal) >= 0 || key == kSyncKey;
        DWORD completion_error = succeeded
            ? ERROR_SUCCESS : NtStatusToWin32(entry.Internal);
        const DWORD bytes = entry.dwNumberOfBytesTransferred;
        OVERLAPPED* overlapped = entry.lpOverlapped;

        std::shared_ptr<Operation> operation;
        std::optional<Error> failure;
        bool terminal = false;
        {
            std::lock_guard lock(mutex_);
            const auto found = pending_.find(overlapped);
            if (found == pending_.end()) return;
            operation = found->second;

            if (operation->kind == OperationKind::write &&
                operation->append_full_write && succeeded) {
                const auto remaining = operation->length - operation->completed;
                if (bytes == 0) {
                    failure = Error{
                        Errc::io_error,
                        "IOCP append write made no forward progress",
                        std::error_code(ERROR_WRITE_FAULT, std::system_category())};
                    terminal = true;
                } else if (bytes > remaining) {
                    failure = Error{
                        Errc::internal_error,
                        "IOCP append completion exceeded remaining bytes", {}};
                    terminal = true;
                } else {
                    operation->completed += static_cast<std::size_t>(bytes);
                    if (operation->completed < operation->length) {
                        operation->overlapped = OVERLAPPED{};
                        const auto next_offset =
                            operation->offset + operation->completed;
                        operation->overlapped.Offset =
                            static_cast<DWORD>(next_offset & 0xFFFFFFFFull);
                        operation->overlapped.OffsetHigh =
                            static_cast<DWORD>(next_offset >> 32);
                        const auto next_length =
                            operation->length - operation->completed;
                        DWORD immediate = 0;
                        const BOOL issued = ::WriteFile(
                            operation->file->Handle(),
                            operation->buffer.View().data() +
                                operation->completed,
                            static_cast<DWORD>(next_length),
                            &immediate, &operation->overlapped);
                        if (issued || ::GetLastError() == ERROR_IO_PENDING)
                            return;
                        completion_error = ::GetLastError();
                        failure = WinError(
                            "overlapped append continuation",
                            completion_error).error();
                        terminal = true;
                    } else {
                        terminal = true;
                    }
                }
            } else {
                terminal = true;
                if (!succeeded) {
                    if (!(operation->kind == OperationKind::read &&
                          completion_error == ERROR_HANDLE_EOF)) {
                        failure = WinError(
                            operation->kind == OperationKind::read
                                ? "IOCP ReadFile completion"
                                : operation->kind == OperationKind::write
                                    ? "IOCP WriteFile completion"
                                    : "IOCP sync completion",
                            completion_error).error();
                    }
                }
            }

            if (terminal) {
                pending_.erase(found);
                in_flight_.fetch_sub(1, std::memory_order_relaxed);
            }
        }

        if (!terminal) return;
        pending_changed_.notify_all();

        if (operation->kind == OperationKind::sync || key == kSyncKey) {
            if (operation->cancel_requested.load(std::memory_order_acquire)) {
                operation->sync_completion.set_value(
                    Fail(Errc::cancelled, "IOCP sync cancelled before execution"));
            } else if (!failure.has_value() &&
                       ::FlushFileBuffers(operation->file->Handle())) {
                operation->sync_completion.set_value(Status{});
            } else {
                const DWORD saved = failure.has_value()
                    ? completion_error : ::GetLastError();
                operation->sync_completion.set_value(
                    WinError("FlushFileBuffers native async sync", saved));
            }
            return;
        }

        if (failure.has_value()) {
            if (operation->kind == OperationKind::read) {
                operation->read_completion.set_value(
                    std::unexpected(*failure));
            } else {
                if (operation->append_full_write && operation->completed != 0)
                    operation->file->UpdateSize(
                        operation->offset, operation->completed);
                operation->write_completion.set_value(
                    std::unexpected(*failure));
            }
            return;
        }

        if (operation->kind == OperationKind::read) {
            if (!succeeded && completion_error == ERROR_HANDLE_EOF) {
                operation->buffer.Resize(0);
                operation->read_completion.set_value(
                    std::move(operation->buffer));
            } else if (bytes > operation->length) {
                operation->read_completion.set_value(
                    Fail(Errc::internal_error,
                         "IOCP returned an oversized read completion"));
            } else {
                operation->buffer.Resize(bytes);
                operation->read_completion.set_value(
                    std::move(operation->buffer));
            }
        } else {
            const auto written = operation->append_full_write
                ? operation->completed : static_cast<std::size_t>(bytes);
            operation->file->UpdateSize(operation->offset, written);
            operation->write_completion.set_value(written);
        }
    }

    void Complete(std::size_t worker_index) noexcept {
        auto& entries = completion_batches_[worker_index];
        for (;;) {
            ULONG removed = 0;
            const BOOL dequeued = ::GetQueuedCompletionStatusEx(
                port_, entries.data(),
                static_cast<ULONG>(entries.size()),
                &removed, INFINITE, FALSE);
            if (!dequeued) {
                const DWORD saved = ::GetLastError();
                if (saved == ERROR_ABANDONED_WAIT_0) return;
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
                continue;
            }

            std::size_t stop_packets = 0;
            for (ULONG index = 0; index < removed; ++index) {
                const auto& entry = entries[index];
                if (entry.lpOverlapped == nullptr &&
                    entry.lpCompletionKey == kStopKey) {
                    ++stop_packets;
                    continue;
                }
                if (entry.lpOverlapped != nullptr)
                    CompleteOperation(entry);
            }

            if (stop_packets != 0) {
                // A batch can contain more than one stop packet. Requeue all
                // but one so every completion worker receives its own stop.
                for (std::size_t index = 1; index < stop_packets; ++index)
                    (void)::PostQueuedCompletionStatus(
                        port_, 0, kStopKey, nullptr);
                return;
            }
        }
    }



    const std::size_t capacity_;
    const std::size_t completion_threads_;
    const std::size_t completion_batch_size_;
    HANDLE port_{nullptr};
    mutable std::mutex mutex_;
    std::mutex shutdown_mutex_;
    std::condition_variable pending_changed_;
    std::unordered_map<OVERLAPPED*, std::shared_ptr<Operation>> pending_;
    std::atomic<std::size_t> in_flight_{0};
    bool stopping_{false};
    bool shutdown_complete_{false};
    std::vector<std::vector<OVERLAPPED_ENTRY>> completion_batches_;
    std::vector<std::thread> workers_;
};

} // namespace

Result<std::shared_ptr<NativeAsyncIoBackend>> CreateNativeAsyncIoBackend(
    NativeAsyncIoOptions options) {
    try {
        auto backend = std::make_shared<WindowsIocpBackend>(options);
        const Status initialized = backend->Initialize();
        if (!initialized) return std::unexpected(initialized.error());
        return std::static_pointer_cast<NativeAsyncIoBackend>(std::move(backend));
    } catch (const std::bad_alloc&) {
        return Fail(Errc::out_of_memory, "IOCP backend allocation failed");
    } catch (const std::exception& exception) {
        return Fail(Errc::construction_failed, exception.what());
    }
}

} // namespace infra::io::detail
