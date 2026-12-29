// ============================================================================
// 文件: src/platform/windows/iocp_async_io.cpp
// 模块: I/O 平台实现：Windows IOCP 原生异步后端
// 职责: 将 OVERLAPPED 文件读写提交到 IOCP，并由多个 completion worker 批量收割完成包。
// 核心不变量:
//   - 每个 Operation 自身内嵌 OVERLAPPED；pending_ 以其地址为键并持有 shared_ptr，直到对应完成包被处理。
//   - ReadFile/WriteFile 成功提交后，内核可能继续访问 OVERLAPPED 与 Buffer；CancelIoEx 只是取消请求，不是终态。
//   - SubmitSync 通过 PostQueuedCompletionStatus 把 FlushFileBuffers 派发到 worker，完成包处理后才履行 future。
//   - GetQueuedCompletionStatusEx 的 entry 数组在 worker 启动前预分配，避免完成热路径动态分配。
//   - Append 的逻辑偏移在提交成功时永久预留；短写由同一 Operation/OVERLAPPED 继续写完剩余段。
//   - Shutdown 等待 pending_ 清空后才投递 stop packet，所有 worker 退出后才关闭 IOCP port。
// 性能与进展: completion_batch_size 控制一次批量出队数量；批次中 stop packet 必须正确分配给全部 worker。
// 平台边界: Windows x64；Linux 对应实现位于 linux/io_uring_async_io.cpp。
// ============================================================================

#define NOMINMAX
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif
#include "native_async_io_backend.hpp"
#include "open_failure_injection.hpp"
#include "open_failure_injection.hpp"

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

// 将 Win32 错误码映射为跨平台 Errc；原始 DWORD 通过 system_category error_code 保留。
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

// IOCP 文件工厂只接受 regular disk file。必须在任何截断操作前检查 HANDLE 类型和目录属性。
Status ValidateRegularFileHandle(HANDLE handle, const char* operation) {
    ::SetLastError(ERROR_SUCCESS);
    const DWORD type = ::GetFileType(handle);
    if (type == FILE_TYPE_UNKNOWN) {
        const DWORD saved = ::GetLastError();
        if (saved != ERROR_SUCCESS) return WinError(operation, saved);
        return Fail(Errc::invalid_argument, "native async path is not a regular disk file");
    }
    if (type != FILE_TYPE_DISK)
        return Fail(Errc::invalid_argument, "native async path is not a regular disk file");

    FILE_STANDARD_INFO info{};
    if (!::GetFileInformationByHandleEx(
            handle, FileStandardInfo, &info, sizeof(info))) {
        const DWORD saved = ::GetLastError();
        return WinError(operation, saved);
    }
    if (info.Directory)
        return Fail(Errc::invalid_argument, "native async path is a directory");
    return {};
}

template <class T>
NativeAsyncIoRequest<T> ReadyRequest(Result<T> result) {
    std::promise<Result<T>> promise;
    auto future = promise.get_future();
    promise.set_value(std::move(result));
    return NativeAsyncIoRequest<T>(std::move(future));
}

// 文件状态持有 HANDLE、权限和逻辑长度/Append 游标。pending Operation 通过 shared_ptr 持有它，
// 确保在 IOCP 返回原始 OVERLAPPED 完成包之前不会 CloseHandle。
class WindowsFileState final : public NativeAsyncFileState {
public:
    WindowsFileState(HANDLE handle, std::uint64_t size,
                     bool readable, bool writable) noexcept
        : handle_(handle), size_(size), append_offset_(size),
          readable_(readable), writable_(writable) {}

    ~WindowsFileState() override {
        if (handle_ != INVALID_HANDLE_VALUE) (void)::CloseHandle(handle_);
    }
    void AdoptHandle(HANDLE handle,std::uint64_t size) noexcept {
        handle_=handle; size_.store(size,std::memory_order_relaxed);
        append_offset_.store(size,std::memory_order_relaxed);
    }
    void SetLogicalSize(std::uint64_t size) noexcept {
        size_.store(size,std::memory_order_relaxed);
        append_offset_.store(size,std::memory_order_relaxed);
    }

    [[nodiscard]] std::uint64_t Size() const noexcept override {
        return size_.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool CanRead() const noexcept override { return readable_; }
    [[nodiscard]] bool CanWrite() const noexcept override { return writable_; }
    [[nodiscard]] HANDLE Handle() const noexcept { return handle_; }
    [[nodiscard]] std::mutex& AppendMutex() noexcept { return append_mutex_; }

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
    // 定位写只在自己仍占着尾部预留时收回未提交的部分。后来的预留不回退。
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

private:
    // 并发写请求的完成顺序可能不同，文件长度与 Append 游标只能单调增加，不能被旧完成回退。
    // release CAS 与 Size/AppendOffset 的 acquire load 配对，发布每次更新的最大 end offset。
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

    // OVERLAPPED 必须在请求整个生命周期内保持同一地址：pending_ 以 &overlapped 为键，系统也持有该地址。
    // 因此 Operation 通过 shared_ptr 固定分配，直到原始完成包到达并从 pending_ 移除后才能销毁。
    // Buffer 与 file shared_ptr 同 Operation 绑定，不能因用户请求句柄销毁或取消请求而提前释放。
    struct Operation final {
        OVERLAPPED overlapped{};
        OperationKind kind{OperationKind::read};
        std::shared_ptr<WindowsFileState> file;
        Buffer buffer;
        std::uint64_t offset{0};
        std::size_t length{0};
        std::size_t completed{0};
        bool append_full_write{false};
        std::uint64_t append_before{0};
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

    // 先创建 completion port，再按 worker 数量预分配各自的 OVERLAPPED_ENTRY 数组，最后启动线程。
    // 部分线程启动失败时发送 stop packet 并 join 已启动线程，再关闭 port，保证不会遗留 joinable worker。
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
            for (std::size_t index = 0; index < completion_threads_; ++index) {
                workers_.emplace_back([this, index] { Complete(index); });
                // Test-only failpoint: exercise cleanup after at least one worker is live.
                if (index == 0 && detail::ConsumeOpenAllocationFailure(
                        detail::OpenAllocationPoint::iocp_worker_start_after_first)) {
                    StopWorkersAfterInitializationFailure();
                    return Fail(Errc::construction_failed,
                                "injected IOCP worker startup failure");
                }
            }
        } catch (const std::system_error& error) {
            StopWorkersAfterInitializationFailure();
            return Fail(Errc::construction_failed,
                        "failed to start IOCP completion workers", error.code());
        } catch (const std::bad_alloc&) {
            StopWorkersAfterInitializationFailure();
            return Fail(Errc::out_of_memory,
                        "IOCP worker allocation failed");
        }
        return {};
    }

    [[nodiscard]] Result<std::shared_ptr<NativeAsyncFileState>> OpenRead(
        const std::filesystem::path& path) override {
        return OpenFile(path, GENERIC_READ, OPEN_EXISTING,
                        true, false, false, "CreateFileW native async read");
    }

    [[nodiscard]] Result<std::shared_ptr<NativeAsyncFileState>> OpenWrite(
        const std::filesystem::path& path, WriteMode mode) override {
        if (mode != WriteMode::truncate && mode != WriteMode::append)
            return Fail(Errc::invalid_argument, "native async write mode is invalid");
        // 统一先以 OPEN_ALWAYS 非破坏性打开；确认 HANDLE 为 regular disk file 后才截断。
        return OpenFile(path, GENERIC_READ | GENERIC_WRITE, OPEN_ALWAYS,
                        true, true, mode == WriteMode::truncate,
                        "CreateFileW native async write");
    }

    // 创建拥有型读 Buffer 与稳定 OVERLAPPED；Submit 在调用 ReadFile 前先登记 Operation，
    // 以应对操作快速完成并立即产生 IOCP packet 的竞态。
    [[nodiscard]] Result<NativeAsyncIoRequest<Buffer>> ReadAt(
        std::shared_ptr<NativeAsyncFileState> file,
        std::uint64_t offset, std::size_t length) override {
        auto native = std::dynamic_pointer_cast<WindowsFileState>(std::move(file));
        if (!native) return Fail(Errc::invalid_argument, "invalid Windows async file");
        if (length != 0 &&
            (!ValidRange(offset, length) || length > MAXDWORD))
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

    // 定位写与 Append 共用 AppendMutex，串行化逻辑游标与提交动作；仅 Submit 成功后推进 Append 游标。
    // Buffer 按值移动到 Operation，内核完成包处理前持续保留。
    [[nodiscard]] Result<NativeAsyncIoRequest<std::size_t>> WriteAt(
        std::shared_ptr<NativeAsyncFileState> file,
        std::uint64_t offset, Buffer data) override {
        auto native = std::dynamic_pointer_cast<WindowsFileState>(std::move(file));
        if (!native) return Fail(Errc::invalid_argument, "invalid Windows async file");
        if (!data.Empty() &&
            (!ValidRange(offset, data.Size()) || data.Size() > MAXDWORD))
            return Fail(Errc::out_of_range, "IOCP write range exceeds supported size");
        const Status running = EnsureRunning();
        if (!running) return std::unexpected(running.error());
        if (data.Empty()) return ReadyRequest<std::size_t>(std::size_t{0});

        try {
            auto operation = std::make_shared<Operation>();
            operation->kind = OperationKind::write;
            // Keep a submission-stack reference: an immediate IOCP packet may complete
            // before this frame releases AppendMutex and advances the append reservation.
            auto file_state = native;
            operation->file = std::move(native);
            std::lock_guard append_lock(file_state->AppendMutex());
            operation->offset = offset;
            operation->length = data.Size();
            operation->buffer = std::move(data);
            operation->append_before = file_state->AppendOffset();
            auto future = operation->write_completion.get_future();
            auto cancel = MakeCancel(operation);
            const Status submitted = Submit(operation);
            if (!submitted) return std::unexpected(submitted.error());
            file_state->AdvanceAppendOffset(
                offset + static_cast<std::uint64_t>(operation->length));
            return NativeAsyncIoRequest<std::size_t>(
                std::move(future), std::move(cancel));
        } catch (const std::bad_alloc&) {
            return Fail(Errc::out_of_memory, "IOCP write request allocation failed");
        } catch (const std::exception& exception) {
            return Fail(Errc::construction_failed, exception.what());
        }
    }

    // 在互斥量内读取当前 Append 游标并永久预留完整 data 长度；提交失败时不推进游标。
    // 成功提交后即使取消或部分写入失败，后续 Append 仍从预留区间之后开始，可能产生文件空洞。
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
            // Keep the native file state alive until this submit frame releases
            // AppendMutex and commits the reservation, even if completion is immediate.
            auto file_state = native;
            operation->file = std::move(native);
            std::lock_guard append_lock(file_state->AppendMutex());
            operation->offset = file_state->AppendOffset();
            if (!ValidRange(operation->offset, data.Size()))
                return Fail(Errc::out_of_range, "IOCP append range overflow");
            operation->length = data.Size();
            operation->buffer = std::move(data);
            auto future = operation->write_completion.get_future();
            auto cancel = MakeCancel(operation);
            const Status submitted = Submit(operation);
            if (!submitted) return std::unexpected(submitted.error());
            file_state->AdvanceAppendOffset(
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

    // Sync 不直接在提交线程执行 FlushFileBuffers，而是发一个 IOCP 内部 work packet 给 worker。
    // 这样耐久性调用不阻塞业务提交线程，Operation/HANDLE 生命周期仍由 pending_ 管理。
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
            // Sync 是不可取消的耐久性操作。原始 IOCP 内部 work packet 会执行 FlushFileBuffers，
            // 并持续持有请求状态，直到 completion worker 报告执行结果。
            return NativeAsyncIoRequest<void>(std::move(future));
        } catch (const std::bad_alloc&) {
            return Fail(Errc::out_of_memory, "IOCP sync request allocation failed");
        } catch (const std::exception& exception) {
            return Fail(Errc::construction_failed, exception.what());
        }
    }

    // 先关闭 admission，再等待所有已接受 Operation 从 pending_ 终结；只有没有原始 I/O 在途时才投递 stop packet。
    // 每个 worker 都必须收到一个 stop 事件后退出，之后才可以关闭 port 和释放批量数组。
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
    // 初始化失败时没有已接收的业务请求；停止已启动 worker、回收 port，并把 backend 置为
    // 可安全再次 Shutdown/析构的终态。若 stop packet 无法投递，关闭 port 唤醒阻塞的 worker。
    void StopWorkersAfterInitializationFailure() noexcept {
        bool stop_packet_failed = false;
        if (port_ != nullptr) {
            for (std::size_t index = 0; index < workers_.size(); ++index) {
                if (!::PostQueuedCompletionStatus(port_, 0, kStopKey, nullptr)) {
                    stop_packet_failed = true;
                    break;
                }
            }
        } else {
            stop_packet_failed = !workers_.empty();
        }

        if (stop_packet_failed && port_ != nullptr) {
            (void)::CloseHandle(port_);
            port_ = nullptr;
        }

        for (auto& worker : workers_)
            if (worker.joinable()) worker.join();
        workers_.clear();

        if (port_ != nullptr) {
            (void)::CloseHandle(port_);
            port_ = nullptr;
        }
        {
            std::lock_guard lock(mutex_);
            stopping_ = true;
            shutdown_complete_ = true;
        }
    }

    static constexpr ULONG_PTR kFileKey = 1;
    static constexpr ULONG_PTR kSyncKey = 2;
    static constexpr ULONG_PTR kStopKey = 3;

    static bool ValidRange(std::uint64_t offset, std::size_t length) noexcept {
        const auto maximum = static_cast<std::uint64_t>(
            (std::numeric_limits<LONGLONG>::max)());
        return offset <= maximum &&
               static_cast<std::uint64_t>(length) <= maximum - offset;
    }

    // admission mutex 覆盖 CreateFileW、类型验证、可选截断和 IOCP 关联全过程。
    // 文件 HANDLE 在被关联到 port 后，后续 ReadFile/WriteFile 使用同一 completion key。
    [[nodiscard]] Result<std::shared_ptr<NativeAsyncFileState>> OpenFile(
        const std::filesystem::path& path, DWORD desired_access,
        DWORD creation_disposition, bool readable, bool writable,
        bool truncate_after_validation, const char* operation) {
        if(path.empty()) return Fail(Errc::invalid_argument,"native async file path is empty");
        std::shared_ptr<WindowsFileState> staged;
        if(writable&&detail::ConsumeOpenAllocationFailure(detail::OpenAllocationPoint::native_async_file_state))
            return Fail(Errc::out_of_memory,"injected native async file state allocation failure");
        try { staged=std::make_shared<WindowsFileState>(INVALID_HANDLE_VALUE,0,readable,writable); }
        catch(const std::bad_alloc&) { return Fail(Errc::out_of_memory,"IOCP native file state allocation failed"); }

        std::lock_guard lock(mutex_);
        if(stopping_||shutdown_complete_||port_==nullptr)
            return Fail(Errc::closed,"IOCP service is shutting down");
        HANDLE handle=::CreateFileW(path.c_str(),desired_access,
            FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,nullptr,
            creation_disposition,FILE_ATTRIBUTE_NORMAL|FILE_FLAG_OVERLAPPED,nullptr);
        if(handle==INVALID_HANDLE_VALUE) { const DWORD e=::GetLastError(); return WinError(operation,e); }
        staged->AdoptHandle(handle,0);

        const Status regular=ValidateRegularFileHandle(handle,"validate native async file handle");
        if(!regular) return std::unexpected(regular.error());
        LARGE_INTEGER size{};
        if(!::GetFileSizeEx(handle,&size)) { const DWORD e=::GetLastError(); return WinError("GetFileSizeEx native async file",e); }
        if(size.QuadPart<0) return Fail(Errc::io_error,"Windows returned a negative native async file size");
        staged->SetLogicalSize(static_cast<std::uint64_t>(size.QuadPart));

        if(::CreateIoCompletionPort(handle,port_,kFileKey,0)==nullptr) {
            const DWORD e=::GetLastError(); return WinError("CreateIoCompletionPort associate file",e);
        }
        if(truncate_after_validation) {
            FILE_END_OF_FILE_INFO end_of_file{};
            end_of_file.EndOfFile.QuadPart=0;
            if(!::SetFileInformationByHandle(handle,FileEndOfFileInfo,&end_of_file,sizeof(end_of_file))) {
                const DWORD e=::GetLastError(); return WinError("truncate validated native async file",e);
            }
            staged->SetLogicalSize(0);
        }
        return std::static_pointer_cast<NativeAsyncFileState>(staged);
    }

    // Submit 的原子步骤：在锁内检查 admission/capacity，设置 OVERLAPPED offset，先登记 pending_，
    // 再调用 ReadFile/WriteFile。ERROR_IO_PENDING 表示请求已被接受，完成包稍后到达；其他错误立即回滚账本。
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

    // 将 Sync Operation 登记后通过 PostQueuedCompletionStatus 投递内部 kSyncKey 包。
    // 此包只是 worker 调度信号；真正的 FlushFileBuffers 在 CompleteOperation 中执行并返回实际结果。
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

    // CancelIoEx 发出异步取消请求，不会同步终结 OVERLAPPED，也不会立即释放 Buffer/HANDLE。
    // 完成包仍必须由 CompleteOperation 收割，才能移除 pending_ 并减少 in_flight。
    void Cancel(const std::shared_ptr<Operation>& operation) noexcept {
        std::lock_guard lock(mutex_);
        const auto found = pending_.find(&operation->overlapped);
        if (found == pending_.end()) return;
        if (operation->kind == OperationKind::sync) {
            operation->cancel_requested.store(true, std::memory_order_release);
        } else {
            // 与 Append 短写续写过程中的 OVERLAPPED 重置和重新提交串行化。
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

    // 单个完成包处理：先在 mutex_ 下按 OVERLAPPED 地址找到并更新 Operation 状态，
    // 对 Append 短写可重置同一个 OVERLAPPED 并续投剩余字节；只有真正终态才移除 pending_。
    // 锁外履行 promise，避免 future 唤醒方在持有后端锁时重入服务。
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
        bool sync_operation = false;
        {
            std::lock_guard lock(mutex_);
            const auto found = pending_.find(overlapped);
            if (found == pending_.end()) return;
            operation = found->second;

            if (operation->kind == OperationKind::sync) {
                // kSyncKey packet only dispatches the work. Keep the operation
                // admitted until FlushFileBuffers has actually returned.
                sync_operation = true;
            } else if (operation->kind == OperationKind::write &&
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
                        // 同一 Operation 的 Append 续写仍复用原 OVERLAPPED 地址（pending_ key 不变），
                        // 只清零内容并更新下一段 offset；不得创建新 Operation 或释放原 Buffer。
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

        if (sync_operation) {
            // FlushFileBuffers can block, so run it without mutex_. Keep pending_
            // and in_flight_ intact until its real durability result is available.
            Status sync_result;
            if (::FlushFileBuffers(operation->file->Handle())) {
                sync_result = Status{};
            } else {
                const DWORD saved = ::GetLastError();
                sync_result = WinError(
                    "FlushFileBuffers native async sync", saved);
            }

            // The completed request no longer needs the file HANDLE. Release this
            // last operation-owned reference before making the terminal result visible.
            operation->file.reset();
            {
                std::lock_guard lock(mutex_);
                const auto found = pending_.find(overlapped);
                if (found != pending_.end() && found->second == operation) {
                    pending_.erase(found);
                    in_flight_.fetch_sub(1, std::memory_order_relaxed);
                }
            }
            // Get() may now return: the file HANDLE and admission slot are reusable.
            // Shutdown joins every worker, so it cannot return while this handler is
            // still publishing the completion result.
            operation->sync_completion.set_value(std::move(sync_result));
            pending_changed_.notify_all();
            return;
        }

        if (!terminal) return;
        pending_changed_.notify_all();

        if (failure.has_value()) {
            if (operation->kind == OperationKind::read) {
                operation->file.reset();
                operation->read_completion.set_value(
                    std::unexpected(*failure));
            } else {
                if (operation->append_full_write && operation->completed != 0)
                    operation->file->UpdateSize(
                        operation->offset, operation->completed);
                else if (!operation->append_full_write && operation->file)
                    operation->file->ReleasePositionedTail(
                        operation->offset + static_cast<std::uint64_t>(operation->length),
                        operation->append_before);
                operation->file.reset();
                operation->write_completion.set_value(
                    std::unexpected(*failure));
            }
            return;
        }

        if (operation->kind == OperationKind::read) {
            if (!succeeded && completion_error == ERROR_HANDLE_EOF) {
                operation->buffer.Resize(0);
                operation->file.reset();
                operation->read_completion.set_value(
                    std::move(operation->buffer));
            } else if (bytes > operation->length) {
                operation->file.reset();
                operation->read_completion.set_value(
                    Fail(Errc::internal_error,
                         "IOCP returned an oversized read completion"));
            } else {
                operation->buffer.Resize(bytes);
                operation->file.reset();
                operation->read_completion.set_value(
                    std::move(operation->buffer));
            }
        } else {
            const auto written = operation->append_full_write
                ? operation->completed : static_cast<std::size_t>(bytes);
            operation->file->UpdateSize(operation->offset, written);
            if (!operation->append_full_write) {
                std::uint64_t committed = operation->append_before;
                if (written != 0 &&
                    written <= (std::numeric_limits<std::uint64_t>::max)() - operation->offset) {
                    committed = (std::max)(
                        committed,
                        operation->offset + static_cast<std::uint64_t>(written));
                }
                operation->file->ReleasePositionedTail(
                    operation->offset + static_cast<std::uint64_t>(operation->length),
                    committed);
            }
            operation->file.reset();
            operation->write_completion.set_value(written);
        }
    }

    // 每个 worker 独占自己的预分配 entries 数组，故 GetQueuedCompletionStatusEx 返回后无需申请临时数组。
    // 同一批次可能混合文件 I/O 完成、Sync work packet 和 stop packet；每一项都必须独立处理。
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

            // 批量出队可能一次取走多个 stop packet；当前 worker 消耗其中一个后，
            // 将其余 stop packet 重新投递，使每个剩余 worker 都有机会取到一个退出信号。
            if (stop_packets != 0) {
                // 一次批量出队可能包含多个 stop packet。重新投递除当前 worker 消耗之外的其余 stop packet，
                // 确保每个完成 worker 都能收到自己的退出事件。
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
