#include "infra/io/native_async_io_service.hpp"
#include "native_async_io_backend.hpp"

#include <new>
#include <limits>
#include <exception>
#include <utility>

namespace infra::io {

std::uint64_t NativeAsyncFile::Size() const noexcept {
    return state_ ? state_->Size() : 0;
}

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

    auto backend_result = detail::CreateNativeAsyncIoBackend(options);
    if (!backend_result) return std::unexpected(backend_result.error());
    auto backend = std::move(*backend_result);

    try {
        return std::unique_ptr<NativeAsyncIoService>(
            new NativeAsyncIoService(backend));
    } catch (const std::bad_alloc&) {
        (void)backend->Shutdown();
        return Fail(Errc::out_of_memory,
                    "native async service allocation failed");
    }
}

NativeAsyncIoService::~NativeAsyncIoService() {
    if (backend_) {
        const Status status = backend_->Shutdown();
        if (!status) std::terminate();
    }
}

Result<std::shared_ptr<NativeAsyncFile>> NativeAsyncIoService::OpenRead(
    const std::filesystem::path& path) {
    if (path.empty())
        return Fail(Errc::invalid_argument, "native async read path is empty");
    auto state = backend_->OpenRead(path);
    if (!state) return std::unexpected(state.error());
    try {
        return std::shared_ptr<NativeAsyncFile>(
            new NativeAsyncFile(std::move(*state), backend_));
    } catch (const std::bad_alloc&) {
        return Fail(Errc::out_of_memory, "native async file allocation failed");
    }
}

Result<std::shared_ptr<NativeAsyncFile>> NativeAsyncIoService::OpenWrite(
    const std::filesystem::path& path, WriteMode mode) {
    if (path.empty())
        return Fail(Errc::invalid_argument, "native async write path is empty");
    auto state = backend_->OpenWrite(path, mode);
    if (!state) return std::unexpected(state.error());
    try {
        return std::shared_ptr<NativeAsyncFile>(
            new NativeAsyncFile(std::move(*state), backend_));
    } catch (const std::bad_alloc&) {
        return Fail(Errc::out_of_memory, "native async file allocation failed");
    }
}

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
