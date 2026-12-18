#pragma once

#include "infra/io/directory_access.hpp"
#include "infra/io/file_access.hpp"
#include "infra/io/file_operations.hpp"
#include "infra/io/file_lock.hpp"

namespace infra::io {

// Stateless native backend. Callers should depend on the narrow facet they use
// (IFileAccess, IFileOperations, IDirectoryAccess, or IFileLockProvider).
// The concrete object implements all facets for convenient application wiring.
class NativeFileSystem final : public IFileAccess,
                               public IFileOperations,
                               public IDirectoryAccess,
                               public IFileLockProvider {
public:
    NativeFileSystem() = default;
    ~NativeFileSystem() override = default;

    NativeFileSystem(const NativeFileSystem&) = delete;
    NativeFileSystem& operator=(const NativeFileSystem&) = delete;

    [[nodiscard]] Result<std::unique_ptr<IReadableFile>> OpenRead(
        const std::filesystem::path& path) override;
    [[nodiscard]] Result<std::unique_ptr<IWritableFile>> OpenWrite(
        const std::filesystem::path& path, WriteMode mode) override;

    [[nodiscard]] Result<bool> Exists(
        const std::filesystem::path& path) const override;
    [[nodiscard]] Result<std::uint64_t> FileSize(
        const std::filesystem::path& path) const override;
    [[nodiscard]] Status RemoveFile(
        const std::filesystem::path& path) override;
    [[nodiscard]] Status TruncateFile(
        const std::filesystem::path& path, std::uint64_t size) override;
    [[nodiscard]] Status AtomicReplace(
        const std::filesystem::path& source,
        const std::filesystem::path& destination) override;
    [[nodiscard]] Status CreateHardLink(
        const std::filesystem::path& existing_file,
        const std::filesystem::path& new_link) override;

    [[nodiscard]] Status CreateDirectoryIfMissing(
        const std::filesystem::path& path) override;
    [[nodiscard]] Result<std::vector<std::filesystem::path>> ListChildren(
        const std::filesystem::path& directory) const override;
    [[nodiscard]] Result<DirectorySyncResult> SyncDirectory(
        const std::filesystem::path& directory) override;

    [[nodiscard]] Result<std::unique_ptr<IFileLock>> AcquireExclusive(
        const std::filesystem::path& lock_path) override;
};

} // namespace infra::io
