// ============================================================================
// 文件: src/platform/native_async_io.cpp
// 模块: I/O 组件：原生异步服务公共门面
// 职责: 校验跨平台公共参数、绑定资源与服务身份，并将操作委派给 Linux io_uring / Windows IOCP 后端。
// 设计要点:
//   - 本文件不处理 SQE/CQE 或 OVERLAPPED 细节，只保持统一 API 的参数/所有权/错误语义。
//   - NativeAsyncFile/Socket 保存 weak_ptr 后端身份，避免跨服务误用文件描述符或 completion port 资源。
//   - 请求参数在提交时按值转移给后端；后端必须在原始终态完成前保留 Buffer 和文件状态。
// 生命周期: 服务析构会执行 Shutdown；Shutdown 失败属于无法安全回收后端资源的严重状态，析构路径终止。
// ============================================================================

#include "infra/io/native_async_io_service.hpp"
#include "open_failure_injection.hpp"
#include "native_async_io_backend.hpp"

#include <new>
#include <limits>
#include <exception>
#include <utility>

namespace infra::io {

std::uint64_t NativeAsyncFile::Size() const noexcept {
    return state_ ? state_->Size() : 0;
}

#if defined(__linux__)
Result<std::optional<Buffer>> NativeAsyncReadStream::Next() {
    if (!state_)
        return Fail(Errc::closed, "native async read stream is empty");
    return state_->Next();
}

void NativeAsyncReadStream::Cancel() noexcept {
    if (state_) state_->Cancel();
}
#endif

// Create 是平台后端初始化前的统一防线：先检查尺寸范围、资源预算和平台专属选项，
// 再创建具体后端，避免平台层重复接受不同配置语义。
Result<std::unique_ptr<NativeAsyncIoService>> NativeAsyncIoService::Create(
    NativeAsyncIoOptions options) {
    constexpr auto maximum = static_cast<std::size_t>(
        (std::numeric_limits<std::uint32_t>::max)());
    if (options.queue_depth < 2 || options.queue_depth > maximum)
        return Fail(Errc::invalid_argument,
                    "native async queue_depth must be in [2, UINT32_MAX]");
    if (options.completion_threads == 0 ||
        options.completion_threads > maximum)
        return Fail(Errc::invalid_argument,
                    "native async completion_threads must be in [1, UINT32_MAX]");
    if (options.completion_batch_size == 0 ||
        options.completion_batch_size > 1024)
        return Fail(Errc::invalid_argument,
                    "native async completion_batch_size must be in [1, 1024]");
    if ((options.registered_buffer_count == 0) !=
        (options.registered_buffer_size == 0))
        return Fail(Errc::invalid_argument,
                    "registered buffer count and size must both be zero or non-zero");
    constexpr std::size_t max_registered_buffers = 4096;
    constexpr std::size_t max_registered_files = 4096;
    constexpr std::size_t max_registered_buffer_size = 16u * 1024u * 1024u;
    // 对注册页锁定内存设置总预算上限；通过除法比较避免 count * size 本身溢出。
    constexpr std::size_t max_registered_memory = 256u * 1024u * 1024u;
    if (options.registered_buffer_count > max_registered_buffers ||
        options.registered_buffer_size > max_registered_buffer_size ||
        options.registered_file_count > max_registered_files ||
        (options.registered_buffer_count != 0 &&
         options.registered_buffer_size >
             max_registered_memory / options.registered_buffer_count))
        return Fail(Errc::invalid_argument,
                    "registered resource limits exceed safe bounds");
    if (options.sqpoll &&
        (options.sqpoll_idle_ms == 0 || options.sqpoll_idle_ms > 60000))
        return Fail(Errc::invalid_argument,
                    "sqpoll_idle_ms must be in [1, 60000]");

#if defined(_WIN32)
    if (options.registered_buffer_count != 0 ||
        options.registered_file_count != 0 || options.sqpoll)
        return Fail(Errc::not_supported,
                    "registered buffers, fixed files and SQPOLL are Linux io_uring features");
#endif

    // Service wrapper 也必须先于后端初始化分配：后端初始化可能创建 ring、注册内存/文件并启动线程，
    // 成功后只能执行 shared_ptr 移动赋值，不能再引入一个可能因 OOM 失败的公共对象分配。
    std::unique_ptr<NativeAsyncIoService> staged_service;
    if (detail::ConsumeOpenAllocationFailure(
            detail::OpenAllocationPoint::native_async_service_wrapper))
        return Fail(Errc::out_of_memory,
                    "injected native async service wrapper allocation failure");
    try {
        staged_service.reset(new NativeAsyncIoService(
            std::shared_ptr<detail::NativeAsyncIoBackend>{}));
    } catch (const std::bad_alloc&) {
        return Fail(Errc::out_of_memory,
                    "native async service allocation failed");
    }

    // 后端工厂负责创建 ring/IOCP worker 并在内部完成部分初始化回滚。
    // 若后端创建失败，staged_service 尚未绑定资源，析构不会触发平台清理。
    auto backend_result = detail::CreateNativeAsyncIoBackend(options);
    if (!backend_result) return std::unexpected(backend_result.error());

    // shared_ptr 移动赋值与 unique_ptr 返回不分配内存；成功初始化的后端不会因 wrapper OOM 而被丢弃。
    staged_service->backend_ = std::move(*backend_result);
    return staged_service;
}

// 服务是后端 admission、dispatcher 和 worker 的最终拥有者。析构必须排空所有已接受操作；
// 若 Shutdown 报错仍继续析构会使内核可能访问的资源被释放，因此选择 terminate 而不是静默冒险。
NativeAsyncIoService::~NativeAsyncIoService() {
    if (backend_) {
        const Status status = backend_->Shutdown();
        if (!status) std::terminate();
    }
}

Result<std::shared_ptr<NativeAsyncFile>> NativeAsyncIoService::OpenRead(
    const std::filesystem::path& path) {
    if(path.empty()) return Fail(Errc::invalid_argument,"native async read path is empty");
    std::shared_ptr<NativeAsyncFile> staged;
    try {
        staged=std::shared_ptr<NativeAsyncFile>(new NativeAsyncFile(
            std::shared_ptr<detail::NativeAsyncFileState>{},backend_));
    } catch(const std::bad_alloc&) {
        return Fail(Errc::out_of_memory,"native async file wrapper allocation failed");
    }
    auto state=backend_->OpenRead(path);
    if(!state) return std::unexpected(state.error());
    staged->state_=std::move(*state);
    return staged;
}

Result<std::shared_ptr<NativeAsyncFile>> NativeAsyncIoService::OpenWrite(
    const std::filesystem::path& path, WriteMode mode) {
    if(path.empty()) return Fail(Errc::invalid_argument,"native async write path is empty");
    if(mode!=WriteMode::truncate&&mode!=WriteMode::append)
        return Fail(Errc::invalid_argument,"native async write mode is invalid");

    // The public wrapper/control block must exist before the backend can create or truncate the file.
    std::shared_ptr<NativeAsyncFile> staged;
    if(detail::ConsumeOpenAllocationFailure(detail::OpenAllocationPoint::native_async_file_wrapper))
        return Fail(Errc::out_of_memory,"injected native async file wrapper allocation failure");
    try {
        staged=std::shared_ptr<NativeAsyncFile>(new NativeAsyncFile(
            std::shared_ptr<detail::NativeAsyncFileState>{},backend_));
    } catch(const std::bad_alloc&) {
        return Fail(Errc::out_of_memory,"native async file wrapper allocation failed");
    }
    auto state=backend_->OpenWrite(path,mode);
    if(!state) return std::unexpected(state.error());
    staged->state_=std::move(*state);
    return staged;
}

// 比较共享后端对象身份，而不是比较路径/文件描述符数值：不同服务可能复用相同 fd/HANDLE 数值，
// 但它们不共享 ring/IOCP pending registry。weak_ptr 过期也说明资源已脱离创建服务。
Status NativeAsyncIoService::ValidateFile(
    const std::shared_ptr<NativeAsyncFile>& file) const {
    if (!file || !file->state_)
        return Fail(Errc::invalid_argument, "native async file handle is null");
    const auto owner = file->owner_.lock();
    if (!owner || owner.get() != backend_.get())
        return Fail(Errc::invalid_argument,
                    "native async file belongs to a different or expired service");
    return {};
}

#if defined(__linux__)
// Socket 与文件采用相同的服务身份约束；只有创建它的后端能管理该 socket 的注册槽和操作生命周期。
Status NativeAsyncIoService::ValidateSocket(
    const std::shared_ptr<NativeAsyncSocket>& socket) const {
    if (!socket || !socket->state_)
        return Fail(Errc::invalid_argument, "native async socket handle is null");
    const auto owner = socket->owner_.lock();
    if (!owner || owner.get() != backend_.get())
        return Fail(Errc::invalid_argument,
                    "native async socket belongs to a different or expired service");
    return {};
}

// 平台后端负责复制 native socket 并记录副本所有权；公共包装对象只承载后端状态与服务身份。
Result<std::shared_ptr<NativeAsyncSocket>> NativeAsyncIoService::AdoptSocket(
    std::uintptr_t native_socket) {
    auto state = backend_->AdoptSocket(native_socket);
    if (!state) return std::unexpected(state.error());
    try {
        return std::shared_ptr<NativeAsyncSocket>(
            new NativeAsyncSocket(std::move(*state), backend_));
    } catch (const std::bad_alloc&) {
        return Fail(Errc::out_of_memory, "native async socket allocation failed");
    }
}

Result<NativeAsyncReadStream> NativeAsyncIoService::ReceiveMultishot(
    const std::shared_ptr<NativeAsyncSocket>& socket,
    std::size_t buffer_size,
    std::size_t buffer_count) {
    const Status valid = ValidateSocket(socket);
    if (!valid) return std::unexpected(valid.error());
    auto state = backend_->ReceiveMultishot(
        socket->state_, buffer_size, buffer_count);
    if (!state) return std::unexpected(state.error());
    return NativeAsyncReadStream(std::move(*state));
}

Result<NativeAsyncIoRequest<std::size_t>> NativeAsyncIoService::SendZeroCopy(
    const std::shared_ptr<NativeAsyncSocket>& socket, Buffer data) {
    const Status valid = ValidateSocket(socket);
    if (!valid) return std::unexpected(valid.error());
    return backend_->SendZeroCopy(socket->state_, std::move(data));
}
#endif

// 公共门面只做 service identity 与访问权限检查；范围、队列容量及资源槽位检查由具体后端负责。
// shared_ptr<State> 传给后端，使在飞请求可独立延长文件状态生命周期。
Result<NativeAsyncIoRequest<Buffer>> NativeAsyncIoService::ReadAt(
    const std::shared_ptr<NativeAsyncFile>& file,
    std::uint64_t offset, std::size_t length) {
    const Status valid = ValidateFile(file);
    if (!valid) return std::unexpected(valid.error());
    if (!file->state_->CanRead())
        return Fail(Errc::permission_denied,
                    "native async file was not opened for reading");
    return backend_->ReadAt(file->state_, offset, length);
}

Result<std::vector<NativeAsyncIoRequest<Buffer>>> NativeAsyncIoService::ReadAtBatch(
    const std::shared_ptr<NativeAsyncFile>& file,
    std::span<const NativeAsyncReadSlice> slices) {
    const Status valid = ValidateFile(file);
    if (!valid) return std::unexpected(valid.error());
    if (!file->state_->CanRead())
        return Fail(Errc::permission_denied,
                    "native async file was not opened for reading");
    if (slices.empty()) return std::vector<NativeAsyncIoRequest<Buffer>>{};

    backend_->BeginDeferredSubmit();
    struct FlushGuard {
        detail::NativeAsyncIoBackend* backend;
        ~FlushGuard() {
            if (backend != nullptr) (void)backend->FlushSubmissions();
        }
    } flush{backend_.get()};

    std::vector<NativeAsyncIoRequest<Buffer>> requests;
    try {
        requests.reserve(slices.size());
    } catch (const std::bad_alloc&) {
        return Fail(Errc::out_of_memory, "native async batch request allocation failed");
    }
    for (const NativeAsyncReadSlice& slice : slices) {
        auto read = backend_->ReadAt(file->state_, slice.offset, slice.length);
        if (!read) return std::unexpected(read.error());
        requests.push_back(std::move(*read));
    }
    auto flushed = backend_->FlushSubmissions();
    flush.backend = nullptr;
    if (!flushed) return std::unexpected(flushed.error());
    return requests;
}

// Buffer 按值传入，随后 move 到后端；从成功提交开始，调用方不得再依赖其原始存储。
Result<NativeAsyncIoRequest<std::size_t>> NativeAsyncIoService::WriteAt(
    const std::shared_ptr<NativeAsyncFile>& file,
    std::uint64_t offset, Buffer data) {
    const Status valid = ValidateFile(file);
    if (!valid) return std::unexpected(valid.error());
    if (!file->state_->CanWrite())
        return Fail(Errc::permission_denied,
                    "native async file was not opened for writing");
    return backend_->WriteAt(file->state_, offset, std::move(data));
}

Result<NativeAsyncIoRequest<std::size_t>> NativeAsyncIoService::Append(
    const std::shared_ptr<NativeAsyncFile>& file, Buffer data) {
    const Status valid = ValidateFile(file);
    if (!valid) return std::unexpected(valid.error());
    if (!file->state_->CanWrite())
        return Fail(Errc::permission_denied,
                    "native async file was not opened for writing");
    return backend_->Append(file->state_, std::move(data));
}

Result<NativeAsyncIoRequest<void>> NativeAsyncIoService::Flush(
    const std::shared_ptr<NativeAsyncFile>& file) {
    const Status valid = ValidateFile(file);
    if (!valid) return std::unexpected(valid.error());
    if (!file->state_->CanWrite())
        return Fail(Errc::permission_denied,
                    "native async file was not opened for writing");
    return backend_->Flush(file->state_);
}

Result<NativeAsyncIoRequest<void>> NativeAsyncIoService::Sync(
    const std::shared_ptr<NativeAsyncFile>& file) {
    const Status valid = ValidateFile(file);
    if (!valid) return std::unexpected(valid.error());
    if (!file->state_->CanWrite())
        return Fail(Errc::permission_denied,
                    "native async file was not opened for writing");
    return backend_->Sync(file->state_);
}

// 具体 drain 顺序由后端实现，但公共语义要求关闭入口、等待在途请求和终态通知完成后才返回。
Status NativeAsyncIoService::Shutdown() {
    if (!backend_) return {};
    return backend_->Shutdown();
}

std::size_t NativeAsyncIoService::InFlight() const noexcept {
    return backend_ ? backend_->InFlight() : 0;
}

std::size_t NativeAsyncIoService::Capacity() const noexcept {
    return backend_ ? backend_->Capacity() : 0;
}

} // namespace infra::io
