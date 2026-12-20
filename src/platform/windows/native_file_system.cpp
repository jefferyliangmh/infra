#define NOMINMAX
// ============================================================================
// 文件: src/platform/windows/native_file_system.cpp
// 模块: I/O 平台实现：Windows 文件系统
// 职责: 使用 CreateFileW/ReadFile/WriteFile/FlushFileBuffers/MoveFileExW 等 Win32 API 实现通用文件接口。
// 设计要点:
//   - Reader/Writer 通过 SetFilePointerEx + ReadFile/WriteFile 操作共享 HANDLE；互斥量保护“定位+读写”整个序列。
//   - 循环处理部分读写；写入错误时保留已成功前缀的逻辑长度更新，不承诺回滚。
//   - WriteMode 在打开文件前验证；句柄打开后再读取文件大小，避免依赖路径预检查。
//   - AtomicReplace 使用 MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH；目录 FlushFileBuffers 另行尝试。
// 错误处理: 立即保存 GetLastError；仅对明确的目录 Flush 不支持错误返回 not_supported，其余错误正常传播。
// ============================================================================

#include "infra/io/native_file_system.hpp"
#include "open_failure_injection.hpp"

#include <Windows.h>

#ifdef CreateHardLink
#undef CreateHardLink
#endif

#include <algorithm>
#include <cstdint>
#include <cwchar>
#include <limits>
#include <mutex>
#include <new>
#include <string>
#include <vector>

namespace infra::io {
namespace {

// 将 Win32 错误码映射为库内稳定 Errc；原始 DWORD 通过 system_category error_code 保留。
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

// 只允许 regular disk file。GetFileType 先排除 pipe/character handle，再用 FileStandardInfo 排除目录。
// 所有检查都在 OPEN_ALWAYS 打开后、任何可能截断内容的操作之前完成。
Status ValidateRegularFileHandle(HANDLE handle, const char* operation) {
    ::SetLastError(ERROR_SUCCESS);
    const DWORD type = ::GetFileType(handle);
    if (type == FILE_TYPE_UNKNOWN) {
        const DWORD saved = ::GetLastError();
        if (saved != ERROR_SUCCESS)
            return WindowsError(operation, saved);
        return Fail(Errc::invalid_argument, "path is not a regular disk file");
    }
    if (type != FILE_TYPE_DISK)
        return Fail(Errc::invalid_argument, "path is not a regular disk file");

    FILE_STANDARD_INFO info{};
    if (!::GetFileInformationByHandleEx(
            handle, FileStandardInfo, &info, sizeof(info))) {
        const DWORD saved = ::GetLastError();
        return WindowsError(operation, saved);
    }
    if (info.Directory)
        return Fail(Errc::invalid_argument, "path is a directory, not a regular file");
    return {};
}

// Windows 文件 API 使用有符号 64 位 LONGLONG 表示偏移；用减法检查长度避免加法溢出。
bool ValidRange(std::uint64_t offset, std::size_t length) noexcept {
    const auto maximum = static_cast<std::uint64_t>(
        (std::numeric_limits<LONGLONG>::max)());
    return offset <= maximum && length <= maximum - offset;
}

// Windows 同步句柄 Reader。ReadFile 通过共享 HANDLE 当前指针进行读取，所以 mutex_ 必须覆盖
// SetFilePointerEx + 整个 ReadFile 循环，不能只保护单个 API 调用。
class WindowsReadableFile final : public IReadableFile {
public:
    WindowsReadableFile(HANDLE handle, std::uint64_t size) noexcept
        : handle_(handle), size_(size) {}
    void AdoptHandle(HANDLE handle, std::uint64_t size) noexcept { handle_=handle; size_=size; }
    ~WindowsReadableFile() override {
        if (handle_ != INVALID_HANDLE_VALUE) (void)::CloseHandle(handle_);
    }

    // 先把 HANDLE 文件指针移动到 offset，再循环读取目标范围；互斥量保证两步不会被另一个读线程插入。
    // 打开时记录的 size_ 是长度快照；如果文件随后变短，ReadFile 可能提前返回 0/短读。
    Result<std::size_t> ReadAt(
        std::uint64_t offset, MutableByteView destination) const override {
        if (destination.empty()) return std::size_t{0};
        if (!ValidRange(offset, destination.size())) {
            return Fail(Errc::out_of_range, "read offset exceeds Windows file-offset range");
        }
        if (offset >= size_) return std::size_t{0};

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
    std::uint64_t size_{0};
    mutable std::mutex mutex_;
};

// Windows 同步写句柄。由于 SetFilePointerEx 修改 HANDLE 共享游标，WriteAt/Append/Sync/Size
// 均由一个互斥量串行化，以保护游标、size_ 和 append_offset_ 的一致性。
class WindowsWritableFile final : public IWritableFile {
public:
    WindowsWritableFile(HANDLE handle, std::uint64_t size) noexcept
        : handle_(handle), size_(size), append_offset_(size) {}
    void AdoptHandle(HANDLE handle,std::uint64_t size) noexcept { handle_=handle;size_=size;append_offset_=size; }
    void SetLogicalSize(std::uint64_t size) noexcept { size_=size;append_offset_=size; }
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

    // 当前写入通过同步 Win32 API 直接进入 OS，不存在库内缓存；Flush 因此不执行额外操作。
    // 需要持久性请求时调用 Sync/FlushFileBuffers。
    Status Flush() override {
        std::lock_guard lock(mutex_);
        // 原生后端通过同步 Win32 调用直接写入。
        return {};
    }

    // FlushFileBuffers 请求刷新该文件句柄的数据与相关元数据；失败必须返回真实 GetLastError。
    // 成功仍不构成对所有设备写缓存/虚拟化层的绝对掉电保证。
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
    // 调用方必须持有 mutex_。每轮重新定位到 offset + completed，再 WriteFile 当前剩余部分，
    // 以应对部分写入；失败时 UpdateSize 记录已写入前缀，不把错误误解为完全未修改文件。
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
        // A failed first WriteFile has no committed prefix; do not treat its offset as file growth.
        if (written == 0) return;
        const std::uint64_t end = offset + written;
        size_ = std::max(size_, end);
        append_offset_ = std::max(append_offset_, end);
    }

    HANDLE handle_{INVALID_HANDLE_VALUE};
    mutable std::mutex mutex_;
    std::uint64_t size_{0};
    std::uint64_t append_offset_{0};
};

// 基于 LockFileEx 的跨进程锁。OVERLAPPED 是锁请求/释放所使用的稳定状态，需与句柄一起保留。
class WindowsFileLock final : public IFileLock {
public:
    WindowsFileLock() noexcept = default;
    explicit WindowsFileLock(HANDLE handle) noexcept : handle_(handle) {}
    void AdoptHandle(HANDLE handle) noexcept { handle_ = handle; }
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

// 用宽字符 CreateFileW 直接接收 std::filesystem::path 的原生 Windows 路径，避免窄字符编码转换。
// 共享标志允许其他句柄同时读/写/删除；具体读写一致性由文件系统及接口快照语义定义。
Result<std::unique_ptr<IReadableFile>> NativeFileSystem::OpenRead(
    const std::filesystem::path& path) {
    if(path.empty()) return Fail(Errc::invalid_argument,"OpenRead path is empty");
    std::unique_ptr<WindowsReadableFile> staged;
    try { staged=std::make_unique<WindowsReadableFile>(INVALID_HANDLE_VALUE,0); }
    catch(const std::bad_alloc&) { return Fail(Errc::out_of_memory,"readable file wrapper allocation failed"); }
    HANDLE handle=::CreateFileW(path.c_str(),GENERIC_READ,
        FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,nullptr,
        OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,nullptr);
    if(handle==INVALID_HANDLE_VALUE) { const DWORD e=::GetLastError(); return WindowsError("CreateFileW read",path,e); }
    staged->AdoptHandle(handle,0);
    const Status regular=ValidateRegularFileHandle(handle,"validate native read handle");
    if(!regular) return std::unexpected(regular.error());
    LARGE_INTEGER size{};
    if(!::GetFileSizeEx(handle,&size)) { const DWORD e=::GetLastError(); return WindowsError("GetFileSizeEx",path,e); }
    if(size.QuadPart<0) return Fail(Errc::io_error,"Windows returned a negative file size");
    staged->AdoptHandle(handle,static_cast<std::uint64_t>(size.QuadPart));
    return std::unique_ptr<IReadableFile>{std::move(staged)};
}

Result<std::unique_ptr<IWritableFile>> NativeFileSystem::OpenWrite(
    const std::filesystem::path& path, WriteMode mode) {
    if(path.empty()) return Fail(Errc::invalid_argument,"OpenWrite path is empty");
    if(mode!=WriteMode::truncate&&mode!=WriteMode::append)
        return Fail(Errc::invalid_argument,"OpenWrite mode is invalid");

    std::unique_ptr<WindowsWritableFile> staged;
    if(detail::ConsumeOpenAllocationFailure(detail::OpenAllocationPoint::writable_file_wrapper))
        return Fail(Errc::out_of_memory,"injected writable file wrapper allocation failure");
    try { staged=std::make_unique<WindowsWritableFile>(INVALID_HANDLE_VALUE,0); }
    catch(const std::bad_alloc&) { return Fail(Errc::out_of_memory,"writable file wrapper allocation failed"); }

    HANDLE handle=::CreateFileW(path.c_str(),GENERIC_READ|GENERIC_WRITE,
        FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,nullptr,
        OPEN_ALWAYS,FILE_ATTRIBUTE_NORMAL,nullptr);
    if(handle==INVALID_HANDLE_VALUE) { const DWORD e=::GetLastError(); return WindowsError("CreateFileW write",path,e); }
    staged->AdoptHandle(handle,0);
    const Status regular=ValidateRegularFileHandle(handle,"validate native writable handle");
    if(!regular) return std::unexpected(regular.error());
    LARGE_INTEGER size{};
    if(!::GetFileSizeEx(handle,&size)) { const DWORD e=::GetLastError(); return WindowsError("GetFileSizeEx writable",path,e); }
    if(size.QuadPart<0) return Fail(Errc::io_error,"Windows returned a negative file size");
    staged->SetLogicalSize(static_cast<std::uint64_t>(size.QuadPart));
    if(mode==WriteMode::truncate) {
        LARGE_INTEGER beginning{};
        if(!::SetFilePointerEx(handle,beginning,nullptr,FILE_BEGIN)) {
            const DWORD e=::GetLastError(); return WindowsError("SetFilePointerEx truncate",path,e);
        }
        if(!::SetEndOfFile(handle)) {
            const DWORD e=::GetLastError(); return WindowsError("SetEndOfFile truncate",path,e);
        }
        staged->SetLogicalSize(0);
    }
    return std::unique_ptr<IWritableFile>{std::move(staged)};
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

    // 先验证打开后的 HANDLE 是普通磁盘文件，拒绝字符设备/管道/目录，
    // 再执行任何可能改变文件长度的操作。
    const Status regular_file =
        ValidateRegularFileHandle(handle, "validate truncate handle");
    if (!regular_file) {
        (void)::CloseHandle(handle);
        return std::unexpected(regular_file.error());
    }

    LARGE_INTEGER position{};
    position.QuadPart = static_cast<LONGLONG>(size);
    if (!::SetFilePointerEx(handle, position, nullptr, FILE_BEGIN)) {
        const DWORD saved = ::GetLastError();
        (void)::CloseHandle(handle);
        return WindowsError("SetFilePointerEx truncate", path, saved);
    }
    if (!::SetEndOfFile(handle)) {
        const DWORD saved = ::GetLastError();
        (void)::CloseHandle(handle);
        return WindowsError("SetEndOfFile truncate", path, saved);
    }
    // SetEndOfFile 已改变文件长度；FlushFileBuffers 失败只代表耐久性请求失败，不回滚长度。
    if (!::FlushFileBuffers(handle)) {
        const DWORD saved = ::GetLastError();
        (void)::CloseHandle(handle);
        return WindowsError("FlushFileBuffers after truncate", path, saved);
    }
    if (!::CloseHandle(handle)) {
        const DWORD saved = ::GetLastError();
        return WindowsError("CloseHandle truncate", path, saved);
    }
    return {};
}

// MOVEFILE_REPLACE_EXISTING 请求替换目标，MOVEFILE_WRITE_THROUGH 请求等待移动操作写穿。
// 这是平台命名空间替换语义，不替代调用方对目录/卷掉电行为的部署验证。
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

// FindFirst/FindNext 枚举直接子项；使用 guard 确保所有错误返回路径都会 FindClose。
// 遇到非 ERROR_NO_MORE_FILES 的枚举错误时丢弃局部结果，不返回部分列表。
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

// FILE_FLAG_BACKUP_SEMANTICS 允许 CreateFileW 打开目录句柄，再尝试 FlushFileBuffers。
// 只有 ERROR_INVALID_FUNCTION/ERROR_NOT_SUPPORTED 表示能力不支持；ACL/设备等错误不得吞掉。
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

// 创建锁文件并申请 LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY；冲突立即返回错误，不隐式等待。
// 成功后 WindowsFileLock 持有 HANDLE 和 OVERLAPPED，直到显式 Release 或析构。
Result<std::unique_ptr<IFileLock>> NativeFileSystem::AcquireExclusive(
    const std::filesystem::path& lock_path) {
    if (lock_path.empty()) return Fail(Errc::invalid_argument, "lock path is empty");
    // 先分配 RAII 所有者，再创建锁文件/申请 LockFileEx，避免 OOM 时留下新锁文件。
    std::unique_ptr<WindowsFileLock> staged_lock;
    if (detail::ConsumeOpenAllocationFailure(
            detail::OpenAllocationPoint::file_lock_wrapper))
        return Fail(Errc::out_of_memory, "injected file lock wrapper allocation failure");
    try {
        staged_lock = std::make_unique<WindowsFileLock>();
    } catch (const std::bad_alloc&) {
        return Fail(Errc::out_of_memory, "file lock wrapper allocation failed");
    }

    HANDLE handle = ::CreateFileW(lock_path.c_str(), GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
        OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        const DWORD saved = ::GetLastError();
        return WindowsError("CreateFileW lock", lock_path, saved);
    }
    staged_lock->AdoptHandle(handle);

    const Status status = staged_lock->Lock();
    if (!status) return std::unexpected(status.error());
    return std::unique_ptr<IFileLock>{std::move(staged_lock)};
}

} // namespace infra::io
