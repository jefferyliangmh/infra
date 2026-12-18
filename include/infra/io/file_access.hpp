#pragma once

#include "infra/io/file.hpp"

#include <filesystem>
#include <memory>

namespace infra::io {

enum class WriteMode {
    truncate,
    append
};

// Cohesive file-handle factory. Path metadata and directory operations live in
// separate interfaces so readers/writers need not depend on unrelated methods.
class IFileAccess {
public:
    virtual ~IFileAccess() = default;

    [[nodiscard]] virtual Result<std::unique_ptr<IReadableFile>> OpenRead(
        const std::filesystem::path& path) = 0;
    [[nodiscard]] virtual Result<std::unique_ptr<IWritableFile>> OpenWrite(
        const std::filesystem::path& path, WriteMode mode) = 0;
};

} // namespace infra::io
