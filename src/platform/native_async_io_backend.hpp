#pragma once

#include "infra/io/native_async_io_service.hpp"

namespace infra::io::detail {

class NativeAsyncFileState {
public:
    virtual ~NativeAsyncFileState() = default;
    [[nodiscard]] virtual std::uint64_t Size() const noexcept = 0;
    [[nodiscard]] virtual bool CanRead() const noexcept = 0;
    [[nodiscard]] virtual bool CanWrite() const noexcept = 0;
};

#if defined(__linux__)
class NativeAsyncSocketState {
public:
    virtual ~NativeAsyncSocketState() = default;
};

class NativeAsyncReadStreamState {
public:
    virtual ~NativeAsyncReadStreamState() = default;
    [[nodiscard]] virtual Result<std::optional<Buffer>> Next() = 0;
    virtual void Cancel() noexcept = 0;
};
#endif

class NativeAsyncIoBackend {
public:
    virtual ~NativeAsyncIoBackend() = default;

    [[nodiscard]] virtual Result<std::shared_ptr<NativeAsyncFileState>> OpenRead(
        const std::filesystem::path& path) = 0;
    [[nodiscard]] virtual Result<std::shared_ptr<NativeAsyncFileState>> OpenWrite(
        const std::filesystem::path& path, WriteMode mode) = 0;

    [[nodiscard]] virtual Result<NativeAsyncIoRequest<Buffer>> ReadAt(
        std::shared_ptr<NativeAsyncFileState> file,
        std::uint64_t offset, std::size_t length) = 0;
    [[nodiscard]] virtual Result<NativeAsyncIoRequest<std::size_t>> WriteAt(
        std::shared_ptr<NativeAsyncFileState> file,
        std::uint64_t offset, Buffer data) = 0;
    [[nodiscard]] virtual Result<NativeAsyncIoRequest<std::size_t>> Append(
        std::shared_ptr<NativeAsyncFileState> file, Buffer data) = 0;
    [[nodiscard]] virtual Result<NativeAsyncIoRequest<void>> Flush(
        std::shared_ptr<NativeAsyncFileState> file) = 0;
    [[nodiscard]] virtual Result<NativeAsyncIoRequest<void>> Sync(
        std::shared_ptr<NativeAsyncFileState> file) = 0;
#if defined(__linux__)
    [[nodiscard]] virtual Result<std::shared_ptr<NativeAsyncSocketState>>
    AdoptSocket(std::uintptr_t native_socket) = 0;
    [[nodiscard]] virtual Result<std::shared_ptr<NativeAsyncReadStreamState>>
    ReceiveMultishot(std::shared_ptr<NativeAsyncSocketState> socket,
                     std::size_t buffer_size,
                     std::size_t buffer_count) = 0;
    [[nodiscard]] virtual Result<NativeAsyncIoRequest<std::size_t>> SendZeroCopy(
        std::shared_ptr<NativeAsyncSocketState> socket, Buffer data) = 0;
#endif

    [[nodiscard]] virtual Status Shutdown() = 0;
    [[nodiscard]] virtual std::size_t InFlight() const noexcept = 0;
    [[nodiscard]] virtual std::size_t Capacity() const noexcept = 0;
};

[[nodiscard]] Result<std::shared_ptr<NativeAsyncIoBackend>>
CreateNativeAsyncIoBackend(NativeAsyncIoOptions options);

} // namespace infra::io::detail
