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

    [[nodiscard]] virtual Status Shutdown() = 0;
    [[nodiscard]] virtual std::size_t InFlight() const noexcept = 0;
    [[nodiscard]] virtual std::size_t Capacity() const noexcept = 0;
};

[[nodiscard]] Result<std::shared_ptr<NativeAsyncIoBackend>>
CreateNativeAsyncIoBackend(NativeAsyncIoOptions options);

} // namespace infra::io::detail
