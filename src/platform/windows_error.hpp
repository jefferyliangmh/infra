#pragma once

// ============================================================================
// File: src/platform/windows_error.hpp
// Module: io platform layer: shared Win32 error -> Errc mapping.
// Purpose: Single mapping used by both the synchronous file system
//          (windows/native_file_system.cpp) and the native async backend
//          (windows/iocp_async_io.cpp) so the same OS error maps to the same
//          stable Errc regardless of the I/O path.
// ============================================================================

#include "infra/core/error.hpp"

#include <windows.h>

namespace infra::io::detail {

// Union of the Win32 cases both backends can observe. LOCK/SHARING_VIOLATION
// map to busy; OPERATION_ABORTED is async-only but harmless for sync path.
inline Errc MapWindowsErrorToErrc(DWORD value) noexcept {
    if (value == ERROR_FILE_NOT_FOUND || value == ERROR_PATH_NOT_FOUND)
        return Errc::not_found;
    if (value == ERROR_ALREADY_EXISTS || value == ERROR_FILE_EXISTS)
        return Errc::already_exists;
    if (value == ERROR_ACCESS_DENIED) return Errc::permission_denied;
    if (value == ERROR_LOCK_VIOLATION || value == ERROR_SHARING_VIOLATION)
        return Errc::busy;
    if (value == ERROR_OPERATION_ABORTED) return Errc::cancelled;
    if (value == ERROR_NOT_SUPPORTED || value == ERROR_INVALID_FUNCTION)
        return Errc::not_supported;
    if (value == ERROR_INVALID_PARAMETER || value == ERROR_ARITHMETIC_OVERFLOW)
        return Errc::out_of_range;
    return Errc::io_error;
}

} // namespace infra::io::detail
