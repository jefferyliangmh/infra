#pragma once

#include "infra/core/byte_view.hpp"
#include "infra/core/error.hpp"

#include <cstddef>
#include <cstdint>

namespace infra::io {

// A read handle snapshots the file length when opened. ReadAt returns the number
// of bytes actually read; zero means EOF. Concurrent ReadAt calls are supported.
class IReadableFile {
public:
    virtual ~IReadableFile() = default;
    [[nodiscard]] virtual Result<std::size_t> ReadAt(
        std::uint64_t offset, MutableByteView destination) const = 0;
    [[nodiscard]] virtual std::uint64_t Size() const noexcept = 0;
};

// A writable handle serializes its own operations. Append is atomic with respect
// to other operations on the same handle, not across separately opened handles.
// WriteAt/Append attempt to write all supplied bytes; on failure a prefix may
// already have been written and the caller must treat the destination as modified.
class IWritableFile {
public:
    virtual ~IWritableFile() = default;
    [[nodiscard]] virtual Status WriteAt(
        std::uint64_t offset, ByteView source) = 0;
    [[nodiscard]] virtual Status Append(ByteView source) = 0;

    // Flush drains any library-side buffering to the operating system. It does
    // not promise stable storage. Sync requests durable file-data/metadata sync.
    [[nodiscard]] virtual Status Flush() = 0;
    [[nodiscard]] virtual Status Sync() = 0;
    [[nodiscard]] virtual std::uint64_t Size() const noexcept = 0;
};

} // namespace infra::io
