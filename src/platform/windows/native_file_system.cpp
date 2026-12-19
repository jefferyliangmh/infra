#define NOMINMAX
#include "infra/io/native_file_system.hpp"

#include <Windows.h>

#ifdef CreateHardLink
#undef CreateHardLink
#endif

#include <algorithm>
#include <cstdint>
#include <cwchar>
#include <limits>
#include <mutex>
#include <string>
#include <vector>

namespace infra::io {
namespace {

Errc MapWindowsError(DWORD value) noexcept {
    if (value == ERROR_FILE_NOT_FOUND || value == ERROR_PATH_NOT_FOUND) return Errc::not_found;
    if (value == ERROR_ALREADY_EXISTS || value == ERROR_FILE_EXISTS) return Errc::already_exists;
    if (value == ERROR_ACCESS_DENIED) return Errc::permission_denied;
    if (value == ERROR_LOCK_VIOLATION || value == ERROR_SHARING_VIOLATION) return Errc::busy;
    if (value == ERROR_NOT_SUPPORTED || value == ERROR_INVALID_FUNCTION) return Errc::not_supported;
    if (value == ERROR_INVALID_PARAMETER || value == ERROR_ARITHMETIC_OVERFLOW) return Errc::out_of_range;
    return Errc::io_error;
}

std::unexpected<Error> WindowsError(const char* operation, DWORD value) {
    return Fail(MapWindowsError(value), operation,
                std::error_code(static_cast<int>(value), std::system_category()));
}

std::unexpected<Error> WindowsError(
    const char* operation, const std::filesystem::path& path, DWORD value) {
    (void)path; // Keep diagnostics encoding-independent; system_error carries the OS detail.
    return Fail(MapWindowsError(value), operation,
                std::error_code(static_cast<int>(value), std::system_category()));
}

bool ValidRange(std::uint64_t offset, std::size_t length) noexcept {
    const auto maximum = static_cast<std::uint64_t>(
        (std::numeric_limits<LONGLONG>::max)());
    return offset <= maximum && length <= maximum - offset;
}

class WindowsReadableFile final : public IReadableFile {
public:
    WindowsReadableFile(HANDLE handle, std::uint64_t size) noexcept
        : handle_(handle), size_(size) {}
    ~WindowsReadableFile() override {
        if (handle_ != INVALID_HANDLE_VALUE) (void)::CloseHandle(handle_);
    }

    Result<std::size_t> ReadAt(
        std::uint64_t offset, MutableByteView destination) const override {
        if (destination.empty() || offset >= size_) return std::size_t{0};
        if (!ValidRange(offset, destination.size())) {
            return Fail(Errc::out_of_range, "read offset exceeds Windows file-offset range");
        }

        const std::uint64_t remaining = size_ - offset;
        const std::size_t wanted = static_cast<std::size_t>(
            std::min<std::uint64_t>(remaining, destination.size()));
        std::lock_guard lock(mutex_);

        LARGE_INTEGER position{};
        position.QuadPart = static_cast<LONGLONG>(offset);
        if (!::SetFilePointerEx(handle_, position, nullptr, FILE_BEGIN)) {
            const DWORD saved = ::GetLastError();
            return WindowsError("SetFilePointerEx read", saved);
        }

        std::size_t completed = 0;
        while (completed < wanted) {
            const DWORD chunk = static_cast<DWORD>(
                std::min<std::size_t>(wanted - completed, MAXDWORD));
            DWORD count = 0;
            if (!::ReadFile(handle_, destination.data() + completed, chunk, &count, nullptr)) {
                const DWORD saved = ::GetLastError();
                return WindowsError("ReadFile", saved);
            }
            if (count == 0) break;
            completed += count;
        }
        return completed;
    }

    std::uint64_t Size() const noexcept override { return size_; }

private:
    HANDLE handle_{INVALID_HANDLE_VALUE};
    const std::uint64_t size_;
    mutable std::mutex mutex_;
};

class WindowsWritableFile final : public IWritableFile {
public:
    WindowsWritableFile(HANDLE handle, std::uint64_t size) noexcept
        : handle_(handle), size_(size), append_offset_(size) {}
    ~WindowsWritableFile() override {
        if (handle_ != INVALID_HANDLE_VALUE) (void)::CloseHandle(handle_);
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
        // Native backend writes directly through synchronous Win32 calls.
        return {};
    }

    Status Sync() override {
        std::lock_guard lock(mutex_);
        if (::FlushFileBuffers(handle_)) return {};
        const DWORD saved = ::GetLastError();
        return WindowsError("FlushFileBuffers", saved);
    }

    std::uint64_t Size() const override {
        std::lock_guard lock(mutex_);
        return size_;
    }

private:
    Status WriteAtLocked(std::uint64_t offset, ByteView source) {
        if (source.empty()) return {};
        if (!ValidRange(offset, source.size())) {
            return Fail(Errc::out_of_range, "write offset exceeds Windows file-offset range");
        }

        std::size_t completed = 0;
        while (completed < source.size()) {
            LARGE_INTEGER position{};
            position.QuadPart = static_cast<LONGLONG>(offset + completed);
            if (!::SetFilePointerEx(handle_, position, nullptr, FILE_BEGIN)) {
                const DWORD saved = ::GetLastError();
                UpdateSize(offset, completed);
                return WindowsError("SetFilePointerEx write", saved);
            }

            const DWORD chunk = static_cast<DWORD>(
                std::min<std::size_t>(source.size() - completed, MAXDWORD));
            DWORD count = 0;
            if (!::WriteFile(handle_, source.data() + completed, chunk, &count, nullptr)) {
                const DWORD saved = ::GetLastError();
                UpdateSize(offset, completed);
                return WindowsError("WriteFile", saved);
            }
            if (count == 0) {
                UpdateSize(offset, completed);
                return Fail(Errc::io_error, "WriteFile made no forward progress");
            }
            completed += count;
        }

        UpdateSize(offset, completed);
        return {};
    }

    void UpdateSize(std::uint64_t offset, std::size_t written) noexcept {
        const std::uint64_t end = offset + written;
        size_ = std::max(size_, end);
        append_offset_ = std::max(append_offset_, end);
    }

    HANDLE handle_{INVALID_HANDLE_VALUE};
    mutable std::mutex mutex_;
    std::uint64_t size_;
    std::uint64_t append_offset_;
};

class WindowsFileLock final : public IFileLock {
public:
    explicit WindowsFileLock(HANDLE handle) noexcept : handle_(handle) {}
    ~WindowsFileLock() override { try { (void)Release(); } catch (...) {} }

    Status Lock() {
        if (handle_ == INVALID_HANDLE_VALUE) return Fail(Errc::internal_error, "invalid lock handle");
        if (::LockFileEx(handle_, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY,
                         0, MAXDWORD, MAXDWORD, &overlapped_)) {
            locked_ = true;
            return {};
        }
        const DWORD saved = ::GetLastError();
        return WindowsError("LockFileEx", saved);
    }

    Status Release() override {
        if (handle_ == INVALID_HANDLE_VALUE) return {};
        Status result{};
        if (locked_ && !::UnlockFileEx(handle_, 0, MAXDWORD, MAXDWORD, &overlapped_)) {
            const DWORD saved = ::GetLastError();
            result = WindowsError("UnlockFileEx", saved);
        }
        locked_ = false;
        const HANDLE handle = handle_;
        handle_ = INVALID_HANDLE_VALUE;
        if (!::CloseHandle(handle) && result.has_value()) {
            const DWORD saved = ::GetLastError();
            result = WindowsError("CloseHandle lock", saved);
        }
        return result;
    }

private:
    HANDLE handle_{INVALID_HANDLE_VALUE};
    OVERLAPPED overlapped_{};
    bool locked_{false};
};

std::wstring WildcardPath(const std::filesystem::path& directory) {
    return (directory / L"*").native();
}

} // namespace

Result<std::unique_ptr<IReadableFile>> NativeFileSystem::OpenRead(
    const std::filesystem::path& path) {
    if (path.empty()) return Fail(Errc::invalid_argument, "OpenRead path is empty");
    HANDLE handle = ::CreateFileW(path.c_str(), GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        const DWORD saved = ::GetLastError();
        return WindowsError("CreateFileW read", path, saved);
    }

    LARGE_INTEGER size{};
    if (!::GetFileSizeEx(handle, &size)) {
        const DWORD saved = ::GetLastError();
        (void)::CloseHandle(handle);
        return WindowsError("GetFileSizeEx", path, saved);
    }
    if (size.QuadPart < 0) {
        (void)::CloseHandle(handle);
        return Fail(Errc::io_error, "Windows returned a negative file size");
    }
    try {
        return std::unique_ptr<IReadableFile>{
            std::make_unique<WindowsReadableFile>(handle, static_cast<std::uint64_t>(size.QuadPart))};
    } catch (...) {
        (void)::CloseHandle(handle);
        throw;
    }
}

Result<std::unique_ptr<IWritableFile>> NativeFileSystem::OpenWrite(
    const std::filesystem::path& path, WriteMode mode) {
    if (path.empty()) return Fail(Errc::invalid_argument, "OpenWrite path is empty");
    if (mode != WriteMode::truncate && mode != WriteMode::append) {
        return Fail(Errc::invalid_argument, "OpenWrite mode is invalid");
    }
    const DWORD creation = mode == WriteMode::truncate ? CREATE_ALWAYS : OPEN_ALWAYS;
    HANDLE handle = ::CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
        creation, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        const DWORD saved = ::GetLastError();
        return WindowsError("CreateFileW write", path, saved);
    }

    LARGE_INTEGER size{};
    if (!::GetFileSizeEx(handle, &size)) {
        const DWORD saved = ::GetLastError();
        (void)::CloseHandle(handle);
        return WindowsError("GetFileSizeEx writable", path, saved);
    }
    if (size.QuadPart < 0) {
        (void)::CloseHandle(handle);
        return Fail(Errc::io_error, "Windows returned a negative file size");
    }
    try {
        return std::unique_ptr<IWritableFile>{
            std::make_unique<WindowsWritableFile>(handle, static_cast<std::uint64_t>(size.QuadPart))};
    } catch (...) {
        (void)::CloseHandle(handle);
        throw;
    }
}

Result<bool> NativeFileSystem::Exists(const std::filesystem::path& path) const {
    if (path.empty()) return Fail(Errc::invalid_argument, "Exists path is empty");
    const DWORD attributes = ::GetFileAttributesW(path.c_str());
    if (attributes != INVALID_FILE_ATTRIBUTES) return true;
    const DWORD saved = ::GetLastError();
    if (saved == ERROR_FILE_NOT_FOUND || saved == ERROR_PATH_NOT_FOUND) return false;
    return WindowsError("GetFileAttributesW exists", path, saved);
}

Result<std::uint64_t> NativeFileSystem::FileSize(
    const std::filesystem::path& path) const {
    if (path.empty()) return Fail(Errc::invalid_argument, "FileSize path is empty");
    WIN32_FILE_ATTRIBUTE_DATA attributes{};
    if (!::GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &attributes)) {
        const DWORD saved = ::GetLastError();
        return WindowsError("GetFileAttributesExW", path, saved);
    }
    if ((attributes.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        return Fail(Errc::invalid_argument, "path is a directory, not a regular file");
    }
    const std::uint64_t size =
        (static_cast<std::uint64_t>(attributes.nFileSizeHigh) << 32) |
        static_cast<std::uint64_t>(attributes.nFileSizeLow);
    return size;
}

Status NativeFileSystem::RemoveFile(const std::filesystem::path& path) {
    if (path.empty()) return Fail(Errc::invalid_argument, "RemoveFile path is empty");
    if (::DeleteFileW(path.c_str())) return {};
    const DWORD saved = ::GetLastError();
    return WindowsError("DeleteFileW", path, saved);
}

Status NativeFileSystem::TruncateFile(
    const std::filesystem::path& path, std::uint64_t size) {
    if (path.empty()) return Fail(Errc::invalid_argument, "TruncateFile path is empty");
    if (size > static_cast<std::uint64_t>((std::numeric_limits<LONGLONG>::max)())) {
        return Fail(Errc::out_of_range, "truncate size exceeds Windows file-offset range");
    }
    HANDLE handle = ::CreateFileW(path.c_str(), GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        const DWORD saved = ::GetLastError();
        return WindowsError("CreateFileW truncate", path, saved);
    }

    LARGE_INTEGER position{};
    position.QuadPart = static_cast<LONGLONG>(size);
    if (!::SetFilePointerEx(handle, position, nullptr, FILE_BEGIN) ||
        !::SetEndOfFile(handle) || !::FlushFileBuffers(handle)) {
        const DWORD saved = ::GetLastError();
        (void)::CloseHandle(handle);
        return WindowsError("truncate and flush", path, saved);
    }
    if (!::CloseHandle(handle)) {
        const DWORD saved = ::GetLastError();
        return WindowsError("CloseHandle truncate", path, saved);
    }
    return {};
}

Status NativeFileSystem::AtomicReplace(
    const std::filesystem::path& source,
    const std::filesystem::path& destination) {
    if (source.empty() || destination.empty()) {
        return Fail(Errc::invalid_argument, "AtomicReplace paths must not be empty");
    }
    if (::MoveFileExW(source.c_str(), destination.c_str(),
                      MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return {};
    const DWORD saved = ::GetLastError();
    return WindowsError("MoveFileExW atomic replace", source, saved);
}

Status NativeFileSystem::CreateHardLink(
    const std::filesystem::path& existing_file,
    const std::filesystem::path& new_link) {
    if (existing_file.empty() || new_link.empty()) {
        return Fail(Errc::invalid_argument, "CreateHardLink paths must not be empty");
    }
    if (::CreateHardLinkW(new_link.c_str(), existing_file.c_str(), nullptr)) return {};
    const DWORD saved = ::GetLastError();
    return WindowsError("CreateHardLinkW", existing_file, saved);
}

Status NativeFileSystem::CreateDirectoryIfMissing(
    const std::filesystem::path& path) {
    if (path.empty()) return Fail(Errc::invalid_argument, "directory path is empty");
    if (::CreateDirectoryW(path.c_str(), nullptr)) return {};
    const DWORD saved = ::GetLastError();
    if (saved != ERROR_ALREADY_EXISTS) return WindowsError("CreateDirectoryW", path, saved);

    const DWORD attributes = ::GetFileAttributesW(path.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES) {
        const DWORD stat_error = ::GetLastError();
        return WindowsError("GetFileAttributesW existing directory", path, stat_error);
    }
    if ((attributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
        return Fail(Errc::already_exists, "path exists and is not a directory");
    }
    return {};
}

Result<std::vector<std::filesystem::path>> NativeFileSystem::ListChildren(
    const std::filesystem::path& directory) const {
    if (directory.empty()) return Fail(Errc::invalid_argument, "directory path is empty");
    WIN32_FIND_DATAW data{};
    const std::wstring pattern = WildcardPath(directory);
    HANDLE search = ::FindFirstFileW(pattern.c_str(), &data);
    if (search == INVALID_HANDLE_VALUE) {
        const DWORD saved = ::GetLastError();
        if (saved == ERROR_FILE_NOT_FOUND) return std::vector<std::filesystem::path>{};
        return WindowsError("FindFirstFileW", directory, saved);
    }

    struct FindHandleGuard final {
        HANDLE handle;
        ~FindHandleGuard() {
            if (handle != INVALID_HANDLE_VALUE) (void)::FindClose(handle);
        }
    } guard{search};

    std::vector<std::filesystem::path> children;
    for (;;) {
        if (std::wcscmp(data.cFileName, L".") != 0 &&
            std::wcscmp(data.cFileName, L"..") != 0) {
            children.emplace_back(data.cFileName);
        }
        if (::FindNextFileW(guard.handle, &data)) continue;
        const DWORD saved = ::GetLastError();
        if (saved == ERROR_NO_MORE_FILES) break;
        return WindowsError("FindNextFileW", directory, saved);
    }
    std::sort(children.begin(), children.end());
    return children;
}

Result<DirectorySyncResult> NativeFileSystem::SyncDirectory(
    const std::filesystem::path& directory) {
    if (directory.empty()) return Fail(Errc::invalid_argument, "directory path is empty");
    HANDLE handle = ::CreateFileW(directory.c_str(), GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
        OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        const DWORD saved = ::GetLastError();
        return WindowsError("CreateFileW directory sync", directory, saved);
    }

    if (!::FlushFileBuffers(handle)) {
        const DWORD saved = ::GetLastError();
        (void)::CloseHandle(handle);
        if (saved == ERROR_INVALID_FUNCTION || saved == ERROR_NOT_SUPPORTED) {
            return DirectorySyncResult::not_supported;
        }
        return WindowsError("FlushFileBuffers directory", directory, saved);
    }
    if (!::CloseHandle(handle)) {
        const DWORD saved = ::GetLastError();
        return WindowsError("CloseHandle directory sync", directory, saved);
    }
    return DirectorySyncResult::synced;
}

Result<std::unique_ptr<IFileLock>> NativeFileSystem::AcquireExclusive(
    const std::filesystem::path& lock_path) {
    if (lock_path.empty()) return Fail(Errc::invalid_argument, "lock path is empty");
    HANDLE handle = ::CreateFileW(lock_path.c_str(), GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
        OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        const DWORD saved = ::GetLastError();
        return WindowsError("CreateFileW lock", lock_path, saved);
    }

    std::unique_ptr<WindowsFileLock> lock;
    try {
        lock = std::make_unique<WindowsFileLock>(handle);
    } catch (...) {
        (void)::CloseHandle(handle);
        throw;
    }
    const Status status = lock->Lock();
    if (!status) return std::unexpected(status.error());
    return std::unique_ptr<IFileLock>{std::move(lock)};
}

} // namespace infra::io
