#pragma once

// ============================================================================
// 文件: include/infra/io/native_file_system.hpp
// 模块: I/O 平台实现：NativeFileSystem 装配器
// 职责: 将文件访问、路径操作、目录访问和文件锁四个窄能力面装配到同一个无状态平台对象。
// 设计要点:
//   - 业务模块应依赖最窄接口，而不是依赖 NativeFileSystem 具体类型。
//   - Linux/POSIX 与 Windows 的差异收敛在平台源文件；公共接口统一返回 infra::Result/Status。
//   - NativeFileSystem 不把原子可见性、文件 Sync、目录 Sync 混为一项隐式保证。
// 线程安全与生命周期: 对象无可变共享状态，实例方法可并发调用；具体句柄的线程安全等级由各接口契约规定。
// ============================================================================


#include "infra/io/directory_access.hpp"
#include "infra/io/file_access.hpp"
#include "infra/io/file_operations.hpp"
#include "infra/io/file_lock.hpp"

namespace infra::io {

// 无状态的本机文件系统装配器。业务模块应依赖自己实际需要的窄接口：IFileAccess、
// IFileOperations、IDirectoryAccess 或 IFileLockProvider；具体对象同时实现这些能力仅为装配方便。
// 平台差异集中在对应 POSIX/Windows 实现文件中，公共接口只暴露统一 Error/Status 语义。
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
    // 仅允许截断普通文件；实现必须在修改长度前验证实际打开的文件对象类型。
    [[nodiscard]] Status TruncateFile(
        const std::filesystem::path& path, std::uint64_t size) override;
    // 同卷原子替换仅提供命名空间可见性原子性；要获得目录项持久化，调用方须在成功后 SyncDirectory。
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
    // 尝试同步目录项；not_supported 必须由业务耐久性策略显式接受或拒绝。
    [[nodiscard]] Result<DirectorySyncResult> SyncDirectory(
        const std::filesystem::path& directory) override;

    [[nodiscard]] Result<std::unique_ptr<IFileLock>> AcquireExclusive(
        const std::filesystem::path& lock_path) override;
};

} // namespace infra::io
