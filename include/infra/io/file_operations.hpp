#pragma once

#include "infra/core/error.hpp"

#include <cstdint>
#include <filesystem>

namespace infra::io {

// File namespace and metadata operations, separate from open-handle I/O.
class IFileOperations {
public:
    virtual ~IFileOperations() = default;

    // False means definitely absent; access/metadata errors remain errors.
    [[nodiscard]] virtual Result<bool> Exists(
        const std::filesystem::path& path) const = 0;
    [[nodiscard]] virtual Result<std::uint64_t> FileSize(
        const std::filesystem::path& path) const = 0;
    [[nodiscard]] virtual Status RemoveFile(
        const std::filesystem::path& path) = 0;

    // Truncation includes a durability sync before success is returned.
    [[nodiscard]] virtual Status TruncateFile(
        const std::filesystem::path& path, std::uint64_t size) = 0;

    // Same-volume file rename with replacement semantics. Atomic visibility
    // does not imply directory-entry durability; call SyncDirectory separately.
    [[nodiscard]] virtual Status AtomicReplace(
        const std::filesystem::path& source,
        const std::filesystem::path& destination) = 0;

    // Creates a second directory entry to the same underlying file data.
    [[nodiscard]] virtual Status CreateHardLink(
        const std::filesystem::path& existing_file,
        const std::filesystem::path& new_link) = 0;
};

} // namespace infra::io
