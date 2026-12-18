#pragma once

#include "infra/core/error.hpp"

#include <filesystem>
#include <vector>

namespace infra::io {

enum class DirectorySyncResult {
    synced,
    not_supported
};

// Directory namespace operations are deliberately independent of file handles.
class IDirectoryAccess {
public:
    virtual ~IDirectoryAccess() = default;

    [[nodiscard]] virtual Status CreateDirectoryIfMissing(
        const std::filesystem::path& path) = 0;

    // Returns direct child names only (not full paths), sorted for deterministic
    // consumers. On failure no partial result is returned.
    [[nodiscard]] virtual Result<std::vector<std::filesystem::path>> ListChildren(
        const std::filesystem::path& directory) const = 0;

    // POSIX normally fsyncs a directory handle. Some Windows filesystems do not
    // expose equivalent directory flush support; that condition is explicit.
    // Permission and genuine I/O failures must not be downgraded to not_supported.
    [[nodiscard]] virtual Result<DirectorySyncResult> SyncDirectory(
        const std::filesystem::path& directory) = 0;
};

} // namespace infra::io
