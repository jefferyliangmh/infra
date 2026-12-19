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

#if defined(__linux__)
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
