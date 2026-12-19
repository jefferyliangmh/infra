#include "infra/io/native_file_system.hpp"

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstdint>
#include <cstring>
#include <limits>
#include <mutex>
#include <memory>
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

class PosixReadableFile final : public IReadableFile {
public:
    PosixReadableFile(int descriptor, std::uint64_t size) noexcept
        : descriptor_(descriptor), size_(size) {}
    ~PosixReadableFile() override {
        if (descriptor_ >= 0) (void)::close(descriptor_);
    }

    Result<std::size_t> ReadAt(
        std::uint64_t offset, MutableByteView destination) const override {
        if (destination.empty() || offset >= size_) return std::size_t{0};
        if (!ValidRange(offset, destination.size())) {
            return Fail(Errc::out_of_range, "read offset exceeds platform file-offset range");
        }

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
            if (count == 0) break;
            completed += static_cast<std::size_t>(count);
        }
        return completed;
    }

    std::uint64_t Size() const noexcept override { return size_; }

private:
    int descriptor_;
    const std::uint64_t size_;
};

class PosixWritableFile final : public IWritableFile {
public:
    PosixWritableFile(int descriptor, std::uint64_t size) noexcept
        : descriptor_(descriptor), size_(size), append_offset_(size) {}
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

    Status Flush() override {
        std::lock_guard lock(mutex_);
        // Native backend does not buffer writes in userspace.
        return {};
    }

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
        const std::uint64_t end = offset + written;
        size_ = std::max(size_, end);
        append_offset_ = std::max(append_offset_, end);
    }

    int descriptor_;
    mutable std::mutex mutex_;
    std::uint64_t size_;
    std::uint64_t append_offset_;
};

class PosixFileLock final : public IFileLock {
public:
    explicit PosixFileLock(int descriptor) noexcept : descriptor_(descriptor) {}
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
    int descriptor_;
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

Result<std::unique_ptr<IReadableFile>> NativeFileSystem::OpenRead(
    const std::filesystem::path& path) {
    if (path.empty()) return Fail(Errc::invalid_argument, "OpenRead path is empty");
    // O_NONBLOCK prevents FIFO opens from hanging before fstat rejects non-regular files.
    const int descriptor = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (descriptor < 0) {
        const int saved = errno;
        return PosixError("open read", path, saved);
    }

    struct stat info {};
    if (::fstat(descriptor, &info) != 0) {
        const int saved = errno;
        (void)::close(descriptor);
        return PosixError("fstat", path, saved);
    }
    if (!S_ISREG(info.st_mode) || info.st_size < 0) {
        (void)::close(descriptor);
        return Fail(Errc::invalid_argument, "OpenRead requires a regular file");
    }
    try {
        return std::unique_ptr<IReadableFile>{
            std::make_unique<PosixReadableFile>(
                descriptor, static_cast<std::uint64_t>(info.st_size))};
    } catch (...) {
        (void)::close(descriptor);
        throw;
    }
}

Result<std::unique_ptr<IWritableFile>> NativeFileSystem::OpenWrite(
    const std::filesystem::path& path, WriteMode mode) {
    if (path.empty()) return Fail(Errc::invalid_argument, "OpenWrite path is empty");
    if (mode != WriteMode::truncate && mode != WriteMode::append) {
        return Fail(Errc::invalid_argument, "OpenWrite mode is invalid");
    }
    int flags = O_CREAT | O_RDWR | O_CLOEXEC;
    if (mode == WriteMode::truncate) flags |= O_TRUNC;
    const int descriptor = ::open(path.c_str(), flags, 0644);
    if (descriptor < 0) {
        const int saved = errno;
        return PosixError("open write", path, saved);
    }

    struct stat info {};
    if (::fstat(descriptor, &info) != 0) {
        const int saved = errno;
        (void)::close(descriptor);
        return PosixError("fstat writable file", path, saved);
    }
    if (!S_ISREG(info.st_mode) || info.st_size < 0) {
        (void)::close(descriptor);
        return Fail(Errc::invalid_argument, "OpenWrite requires a regular file");
    }
    try {
        return std::unique_ptr<IWritableFile>{
            std::make_unique<PosixWritableFile>(
                descriptor, static_cast<std::uint64_t>(info.st_size))};
    } catch (...) {
        (void)::close(descriptor);
        throw;
    }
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
    const int descriptor = ::open(path.c_str(), O_WRONLY | O_CLOEXEC);
    if (descriptor < 0) {
        const int saved = errno;
        return PosixError("open truncate", path, saved);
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

Result<std::unique_ptr<IFileLock>> NativeFileSystem::AcquireExclusive(
    const std::filesystem::path& lock_path) {
    if (lock_path.empty()) return Fail(Errc::invalid_argument, "lock path is empty");
    const int descriptor = ::open(lock_path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0644);
    if (descriptor < 0) {
        const int saved = errno;
        return PosixError("open lock file", lock_path, saved);
    }
    if (::flock(descriptor, LOCK_EX | LOCK_NB) != 0) {
        const int saved = errno;
        (void)::close(descriptor);
        return PosixError("flock acquire", lock_path, saved);
    }
    try {
        return std::unique_ptr<IFileLock>{std::make_unique<PosixFileLock>(descriptor)};
    } catch (...) {
        (void)::close(descriptor);
        throw;
    }
}

} // namespace infra::io
