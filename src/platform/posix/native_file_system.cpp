// ============================================================================
// 文件: src/platform/posix/native_file_system.cpp
// 模块: I/O 平台实现：POSIX 文件系统
// 职责: 使用 open/pread/pwrite/fsync/rename/flock 等 POSIX API 实现通用文件、目录和进程锁接口。
// 设计要点:
//   - Reader 使用 pread 按偏移读取，不共享文件游标；Writer 用实例互斥量串行化 pwrite、Append、Flush、Sync。
//   - Read/Write 循环处理 EINTR 和短读/短写；写入失败时保留已成功前缀对应的逻辑文件长度更新。
//   - OpenRead 使用 O_NONBLOCK 后 fstat 检查 regular file，避免 FIFO 在类型校验前阻塞。
//   - AtomicReplace 使用同文件系统 rename，只提供原子可见性；目录项耐久性由 SyncDirectory 单独处理。
// 错误处理: 每次系统调用失败立即保存 errno；只把明确“不支持目录 fsync”的错误映射为 not_supported。
// ============================================================================

#include "infra/io/native_file_system.hpp"
#include "open_failure_injection.hpp"

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstdint>
#include <cstring>
#include <limits>
#include <mutex>
#include <memory>
#include <new>
#include <string>
#include <sys/file.h>
#include <sys/stat.h>
#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>
#include <vector>

namespace infra::io {
namespace {

struct DirectoryCloser final {
    void operator()(DIR* directory) const noexcept {
        if (directory != nullptr) (void)::closedir(directory);
    }
};

// 将 POSIX errno 映射为库内稳定错误类别。system_error 仍保留原始 errno，便于诊断和平台特定处理。
Errc MapErrno(int value) noexcept {
    if (value == ENOENT || value == ENOTDIR) return Errc::not_found;
    if (value == EEXIST) return Errc::already_exists;
    if (value == EACCES || value == EPERM) return Errc::permission_denied;
    if (value == EAGAIN
#if EWOULDBLOCK != EAGAIN
        || value == EWOULDBLOCK
#endif
    ) return Errc::busy;
#ifdef ENOTSUP
    if (value == ENOTSUP) return Errc::not_supported;
#endif
#ifdef EOPNOTSUPP
    if (value == EOPNOTSUPP) return Errc::not_supported;
#endif
    if (value == EINVAL || value == EOVERFLOW) return Errc::out_of_range;
    return Errc::io_error;
}

std::unexpected<Error> PosixError(
    const char* operation, const std::filesystem::path& path, int value) {
    return Fail(MapErrno(value), std::string(operation) + ": " + path.string(),
                std::error_code(value, std::generic_category()));
}

std::unexpected<Error> PosixError(
    const char* operation, int value) {
    return Fail(MapErrno(value), operation,
                std::error_code(value, std::generic_category()));
}

// off_t 是当前平台的文件偏移类型；先用减法检查长度，避免 offset + length 本身溢出。
bool ValidRange(std::uint64_t offset, std::size_t length) noexcept {
    const auto maximum = static_cast<std::uint64_t>(
        (std::numeric_limits<off_t>::max)());
    return offset <= maximum && length <= maximum - offset;
}

Status CloseChecked(int fd, const char* operation) {
    if (::close(fd) == 0) return {};
    const int saved = errno;
    return PosixError(operation, saved);
}

// POSIX 只读句柄。打开时保存长度快照；pread 不修改共享文件偏移，因此无需用互斥量串行化并发读。
class PosixReadableFile final : public IReadableFile {
public:
    PosixReadableFile(int descriptor, std::uint64_t size) noexcept
        : descriptor_(descriptor), size_(size) {}
    void AdoptDescriptor(int descriptor, std::uint64_t size) noexcept {
        descriptor_ = descriptor; size_ = size;
    }
    ~PosixReadableFile() override {
        if (descriptor_ >= 0) (void)::close(descriptor_);
    }

    // 读取上限受打开时长度快照限制；若文件后来被截断，pread 仍可能提前返回短读/EOF。
    // EINTR 表示系统调用被信号中断且尚未完成，此时用相同 offset/缓冲区重试。
    Result<std::size_t> ReadAt(
        std::uint64_t offset, MutableByteView destination) const override {
        if (destination.empty()) return std::size_t{0};
        if (!ValidRange(offset, destination.size())) {
            return Fail(Errc::out_of_range, "read offset exceeds platform file-offset range");
        }
        if (offset >= size_) return std::size_t{0};

        const std::uint64_t remaining = size_ - offset;
        const std::size_t wanted = static_cast<std::size_t>(
            std::min<std::uint64_t>(remaining, destination.size()));
        std::size_t completed = 0;
        while (completed < wanted) {
            const std::size_t chunk = std::min<std::size_t>(
                wanted - completed, static_cast<std::size_t>(SSIZE_MAX));
            const ssize_t count = ::pread(
                descriptor_, destination.data() + completed, chunk,
                static_cast<off_t>(offset + completed));
            if (count < 0) {
                if (errno == EINTR) continue;
                const int saved = errno;
                return PosixError("pread", saved);
            }
            // 读到 0 表示此时到达 EOF（可能文件已被其他句柄截短）；保留已读前缀并返回实际长度。
            if (count == 0) break;
            completed += static_cast<std::size_t>(count);
        }
        return completed;
    }

    std::uint64_t Size() const noexcept override { return size_; }

private:
    int descriptor_{-1};
    std::uint64_t size_{0};
};

// POSIX 可写句柄。pwrite 避免共享 OS 文件游标竞争，但逻辑 size_/append_offset_ 仍是普通字段，
// 因此本实现用一个互斥量串行化同一句柄的全部写入、追加、Flush、Sync 和 Size 查询。
class PosixWritableFile final : public IWritableFile {
public:
    PosixWritableFile(int descriptor, std::uint64_t size) noexcept
        : descriptor_(descriptor), size_(size), append_offset_(size) {}
    void AdoptDescriptor(int descriptor, std::uint64_t size) noexcept {
        descriptor_ = descriptor; size_ = size; append_offset_ = size;
    }
    void SetLogicalSize(std::uint64_t size) noexcept {
        size_ = size; append_offset_ = size;
    }
    ~PosixWritableFile() override {
        if (descriptor_ >= 0) (void)::close(descriptor_);
    }

    Status WriteAt(std::uint64_t offset, ByteView source) override {
        std::lock_guard lock(mutex_);
        return WriteAtLocked(offset, source);
    }

    Status Append(ByteView source) override {
        std::lock_guard lock(mutex_);
        return WriteAtLocked(append_offset_, source);
    }

    // NativeFileSystem 没有用户态写缓冲，Flush 是 no-op；真正请求稳定存储同步使用 Sync/fsync。
    Status Flush() override {
        std::lock_guard lock(mutex_);
        // 原生后端不提供用户态写缓冲。
        return {};
    }

    // 锁内 fsync，确保同一句柄此前已完成的写入不会与 Sync 的文件状态更新并发交错。
    // fsync 成功是操作系统返回的同步结果，不保证设备固件/控制器一定遵守掉电持久性。
    Status Sync() override {
        std::lock_guard lock(mutex_);
        if (::fsync(descriptor_) == 0) return {};
        const int saved = errno;
        return PosixError("fsync writable file", saved);
    }

    std::uint64_t Size() const override {
        std::lock_guard lock(mutex_);
        return size_;
    }

private:
    // 调用方必须持有 mutex_。循环处理 EINTR 与短写；若失败，UpdateSize 记录已经写成功的前缀，
    // 因此错误返回不代表文件完全未变更，接口不提供写入回滚。
    Status WriteAtLocked(std::uint64_t offset, ByteView source) {
        if (source.empty()) return {};
        if (!ValidRange(offset, source.size())) {
            return Fail(Errc::out_of_range, "write offset exceeds platform file-offset range");
        }

        std::size_t completed = 0;
        while (completed < source.size()) {
            const std::size_t chunk = std::min<std::size_t>(
                source.size() - completed, static_cast<std::size_t>(SSIZE_MAX));
            const ssize_t count = ::pwrite(
                descriptor_, source.data() + completed, chunk,
                static_cast<off_t>(offset + completed));
            if (count < 0) {
                if (errno == EINTR) continue;
                const int saved = errno;
                UpdateSize(offset, completed);
                return PosixError("pwrite", saved);
            }
            // 非空写入却返回 0 表示没有向前推进；继续循环会无限自旋，因此转为 io_error。
            if (count == 0) {
                UpdateSize(offset, completed);
                return Fail(Errc::io_error, "pwrite made no forward progress");
            }
            completed += static_cast<std::size_t>(count);
        }
        UpdateSize(offset, completed);
        return {};
    }

    void UpdateSize(std::uint64_t offset, std::size_t written) noexcept {
        // A failed first pwrite has no committed prefix; offset alone must not enlarge the logical size.
        if (written == 0) return;
        const std::uint64_t end = offset + written;
        size_ = std::max(size_, end);
        append_offset_ = std::max(append_offset_, end);
    }

    int descriptor_{-1};
    mutable std::mutex mutex_;
    std::uint64_t size_{0};
    std::uint64_t append_offset_{0};
};

// flock 锁句柄 RAII。descriptor 本身也是锁对象生命周期的一部分，不能在 Unlock 前关闭或删除 lock file。
class PosixFileLock final : public IFileLock {
public:
    PosixFileLock() noexcept = default;
    explicit PosixFileLock(int descriptor) noexcept : descriptor_(descriptor) {}
    void AdoptDescriptor(int descriptor) noexcept { descriptor_ = descriptor; }
    ~PosixFileLock() override { try { (void)Release(); } catch (...) {} }

    Status Release() override {
        if (descriptor_ < 0) return {};
        const int descriptor = descriptor_;
        descriptor_ = -1;
        Status result{};
        if (::flock(descriptor, LOCK_UN) != 0) {
            const int saved = errno;
            result = PosixError("flock unlock", saved);
        }
        if (::close(descriptor) != 0 && result.has_value()) {
            const int saved = errno;
            result = PosixError("close lock file", saved);
        }
        return result;
    }

private:
    int descriptor_{-1};
};

Result<std::uint64_t> StatFileSize(const std::filesystem::path& path) {
    struct stat info {};
    if (::stat(path.c_str(), &info) != 0) {
        const int saved = errno;
        return PosixError("stat", path, saved);
    }
    if (!S_ISREG(info.st_mode)) return Fail(Errc::invalid_argument, "path is not a regular file");
    if (info.st_size < 0) return Fail(Errc::io_error, "filesystem returned a negative file size");
    return static_cast<std::uint64_t>(info.st_size);
}

} // namespace

// O_NONBLOCK 对普通文件没有影响，但可避免 FIFO open 在等待 writer 时阻塞；随后 fstat 拒绝非 regular file。
// fstat 使用打开后的 descriptor，避免“先 stat 路径再 open”带来的路径替换 TOCTOU 窗口。
Result<std::unique_ptr<IReadableFile>> NativeFileSystem::OpenRead(
    const std::filesystem::path& path) {
    if (path.empty()) return Fail(Errc::invalid_argument, "OpenRead path is empty");
    std::unique_ptr<PosixReadableFile> staged;
    try { staged=std::make_unique<PosixReadableFile>(-1,0); }
    catch(const std::bad_alloc&) { return Fail(Errc::out_of_memory,"readable file wrapper allocation failed"); }
    const int fd=::open(path.c_str(),O_RDONLY|O_CLOEXEC|O_NONBLOCK);
    if(fd<0) { const int e=errno; return PosixError("open read",path,e); }
    staged->AdoptDescriptor(fd,0);
    struct stat info{};
    if(::fstat(fd,&info)!=0) { const int e=errno; return PosixError("fstat",path,e); }
    if(!S_ISREG(info.st_mode)||info.st_size<0)
        return Fail(Errc::invalid_argument,"OpenRead requires a regular file");
    staged->AdoptDescriptor(fd,static_cast<std::uint64_t>(info.st_size));
    return std::unique_ptr<IReadableFile>{std::move(staged)};
}

// Allocate the writable owner before creating/opening the path; truncate occurs only after
// every C++ allocation required for a successful return has already completed.
Result<std::unique_ptr<IWritableFile>> NativeFileSystem::OpenWrite(
    const std::filesystem::path& path, WriteMode mode) {
    if(path.empty()) return Fail(Errc::invalid_argument,"OpenWrite path is empty");
    if(mode!=WriteMode::truncate&&mode!=WriteMode::append)
        return Fail(Errc::invalid_argument,"OpenWrite mode is invalid");
    std::unique_ptr<PosixWritableFile> staged;
    if(detail::ConsumeOpenAllocationFailure(detail::OpenAllocationPoint::writable_file_wrapper))
        return Fail(Errc::out_of_memory,"injected writable file wrapper allocation failure");
    try { staged=std::make_unique<PosixWritableFile>(-1,0); }
    catch(const std::bad_alloc&) { return Fail(Errc::out_of_memory,"writable file wrapper allocation failed"); }

    const int fd=::open(path.c_str(),O_CREAT|O_RDWR|O_CLOEXEC|O_NONBLOCK,0644);
    if(fd<0) { const int e=errno; return PosixError("open write",path,e); }
    staged->AdoptDescriptor(fd,0);
    struct stat info{};
    if(::fstat(fd,&info)!=0) { const int e=errno; return PosixError("fstat writable file",path,e); }
    if(!S_ISREG(info.st_mode)||info.st_size<0)
        return Fail(Errc::invalid_argument,"OpenWrite requires a regular file");
    staged->SetLogicalSize(static_cast<std::uint64_t>(info.st_size));
    if(mode==WriteMode::truncate) {
        if(::ftruncate(fd,0)!=0) { const int e=errno; return PosixError("ftruncate after writable open",path,e); }
        staged->SetLogicalSize(0);
    }
    return std::unique_ptr<IWritableFile>{std::move(staged)};
}

Result<bool> NativeFileSystem::Exists(const std::filesystem::path& path) const {
    if (path.empty()) return Fail(Errc::invalid_argument, "Exists path is empty");
    struct stat info {};
    if (::stat(path.c_str(), &info) == 0) return true;
    const int saved = errno;
    if (saved == ENOENT || saved == ENOTDIR) return false;
    return PosixError("stat exists", path, saved);
}

Result<std::uint64_t> NativeFileSystem::FileSize(
    const std::filesystem::path& path) const {
    return StatFileSize(path);
}

Status NativeFileSystem::RemoveFile(const std::filesystem::path& path) {
    if (path.empty()) return Fail(Errc::invalid_argument, "RemoveFile path is empty");
    if (::unlink(path.c_str()) == 0) return {};
    const int saved = errno;
    return PosixError("unlink", path, saved);
}

Status NativeFileSystem::TruncateFile(
    const std::filesystem::path& path, std::uint64_t size) {
    if (path.empty()) return Fail(Errc::invalid_argument, "TruncateFile path is empty");
    if (size > static_cast<std::uint64_t>((std::numeric_limits<off_t>::max)())) {
        return Fail(Errc::out_of_range, "truncate size exceeds platform file-offset range");
    }
    // 非阻塞打开，避免 FIFO 在等待 reader 时挂起；随后对实际 descriptor 做 fstat，
    // 必须确认是普通文件后才执行 ftruncate，不能仅凭路径预检查决定是否修改内容。
    const int descriptor = ::open(
        path.c_str(), O_WRONLY | O_CLOEXEC | O_NONBLOCK);
    if (descriptor < 0) {
        const int saved = errno;
        return PosixError("open truncate", path, saved);
    }
    struct stat info {};
    if (::fstat(descriptor, &info) != 0) {
        const int saved = errno;
        (void)::close(descriptor);
        return PosixError("fstat truncate target", path, saved);
    }
    if (!S_ISREG(info.st_mode) || info.st_size < 0) {
        (void)::close(descriptor);
        return Fail(Errc::invalid_argument,
                    "TruncateFile requires a regular file");
    }
    if (::ftruncate(descriptor, static_cast<off_t>(size)) != 0) {
        const int saved = errno;
        (void)::close(descriptor);
        return PosixError("ftruncate", path, saved);
    }
    if (::fsync(descriptor) != 0) {
        const int saved = errno;
        (void)::close(descriptor);
        return PosixError("fsync after truncate", path, saved);
    }
    return CloseChecked(descriptor, "close after truncate");
}

// rename 在同一挂载文件系统内提供原子命名空间替换；跨设备会返回 EXDEV，不执行复制回退。
// rename 成功不代表目录项已掉电持久化；调用方应另行同步目标父目录，跨目录场景还要同步源父目录。
Status NativeFileSystem::AtomicReplace(
    const std::filesystem::path& source,
    const std::filesystem::path& destination) {
    if (source.empty() || destination.empty()) {
        return Fail(Errc::invalid_argument, "AtomicReplace paths must not be empty");
    }
    if (::rename(source.c_str(), destination.c_str()) == 0) return {};
    const int saved = errno;
    return PosixError("rename atomic replace", source, saved);
}

Status NativeFileSystem::CreateHardLink(
    const std::filesystem::path& existing_file,
    const std::filesystem::path& new_link) {
    if (existing_file.empty() || new_link.empty()) {
        return Fail(Errc::invalid_argument, "CreateHardLink paths must not be empty");
    }
    if (::link(existing_file.c_str(), new_link.c_str()) == 0) return {};
    const int saved = errno;
    return PosixError("link", existing_file, saved);
}

Status NativeFileSystem::CreateDirectoryIfMissing(
    const std::filesystem::path& path) {
    if (path.empty()) return Fail(Errc::invalid_argument, "directory path is empty");
    if (::mkdir(path.c_str(), 0755) == 0) return {};
    const int saved = errno;
    if (saved != EEXIST) return PosixError("mkdir", path, saved);

    struct stat info {};
    if (::stat(path.c_str(), &info) != 0) {
        const int stat_error = errno;
        return PosixError("stat existing directory", path, stat_error);
    }
    if (!S_ISDIR(info.st_mode)) return Fail(Errc::already_exists, "path exists and is not a directory");
    return {};
}

// RAII 管理 DIR*；遍历失败或 closedir 失败时不返回部分列表，以免调用方把不完整目录视为完整结果。
// 返回前按字典序排序，使同一目录状态下的结果具备确定性，便于恢复逻辑与测试复现。
Result<std::vector<std::filesystem::path>> NativeFileSystem::ListChildren(
    const std::filesystem::path& directory) const {
    if (directory.empty()) return Fail(Errc::invalid_argument, "directory path is empty");
    std::unique_ptr<DIR, DirectoryCloser> stream(::opendir(directory.c_str()));
    if (!stream) {
        const int saved = errno;
        return PosixError("opendir", directory, saved);
    }

    std::vector<std::filesystem::path> children;
    Status status{};
    for (;;) {
        errno = 0;
        dirent* entry = ::readdir(stream.get());
        if (entry == nullptr) {
            if (errno != 0) {
                const int saved = errno;
                status = PosixError("readdir", directory, saved);
            }
            break;
        }
        const char* name = entry->d_name;
        if (std::strcmp(name, ".") == 0 || std::strcmp(name, "..") == 0) continue;
        children.emplace_back(name);
    }

    DIR* raw_stream = stream.release();
    if (::closedir(raw_stream) != 0 && status.has_value()) {
        const int saved = errno;
        status = PosixError("closedir", directory, saved);
    }
    if (!status) return std::unexpected(status.error());

    std::sort(children.begin(), children.end());
    return children;
}

// fsync 目录文件描述符以请求持久化目录项变化。只有明确代表目录 fsync 不受支持的 errno
// 才返回 not_supported；权限、设备和其他 I/O 错误必须保留为失败，不能伪装成能力缺失。
Result<DirectorySyncResult> NativeFileSystem::SyncDirectory(
    const std::filesystem::path& directory) {
    if (directory.empty()) return Fail(Errc::invalid_argument, "directory path is empty");
    const int descriptor = ::open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (descriptor < 0) {
        const int saved = errno;
        return PosixError("open directory for sync", directory, saved);
    }
    if (::fsync(descriptor) != 0) {
        const int saved = errno;
        (void)::close(descriptor);
if (saved == EINVAL) return DirectorySyncResult::not_supported;
#ifdef ENOTSUP
        if (saved == ENOTSUP) return DirectorySyncResult::not_supported;
#endif
#ifdef EOPNOTSUPP
        if (saved == EOPNOTSUPP) return DirectorySyncResult::not_supported;
#endif
        return PosixError("fsync directory", directory, saved);
    }
    if (::close(descriptor) != 0) {
        const int saved = errno;
        return PosixError("close synced directory", directory, saved);
    }
    return DirectorySyncResult::synced;
}

// 使用 LOCK_EX | LOCK_NB，锁冲突立即返回 busy，不在库内部无限等待。
// 成功后 PosixFileLock 持有 descriptor；失败时关闭 fd，避免无锁状态泄漏句柄。
Result<std::unique_ptr<IFileLock>> NativeFileSystem::AcquireExclusive(
    const std::filesystem::path& lock_path) {
    if (lock_path.empty()) return Fail(Errc::invalid_argument, "lock path is empty");
    // 先分配 RAII 所有者，再创建锁文件；OOM 不应遗留一个新锁文件。
    std::unique_ptr<PosixFileLock> staged_lock;
    if (detail::ConsumeOpenAllocationFailure(
            detail::OpenAllocationPoint::file_lock_wrapper))
        return Fail(Errc::out_of_memory, "injected file lock wrapper allocation failure");
    try {
        staged_lock = std::make_unique<PosixFileLock>();
    } catch (const std::bad_alloc&) {
        return Fail(Errc::out_of_memory, "file lock wrapper allocation failed");
    }

    const int descriptor = ::open(
        lock_path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0644);
    if (descriptor < 0) {
        const int saved = errno;
        return PosixError("open lock file", lock_path, saved);
    }
    staged_lock->AdoptDescriptor(descriptor);
    if (::flock(descriptor, LOCK_EX | LOCK_NB) != 0) {
        const int saved = errno;
        return PosixError("flock acquire", lock_path, saved);
    }
    return std::unique_ptr<IFileLock>{std::move(staged_lock)};
}

} // namespace infra::io
