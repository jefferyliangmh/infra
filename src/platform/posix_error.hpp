#pragma once

// ============================================================================
// File: src/platform/posix_error.hpp
// Module: io platform layer: shared POSIX errno -> Errc mapping.
// Purpose: Single mapping used by both the synchronous file system
//          (posix/native_file_system.cpp) and the native async backend
//          (linux/io_uring_async_io.cpp) so the same OS error maps to the
//          same stable Errc regardless of the I/O path.
// ============================================================================

#include "infra/core/error.hpp"

#include <cerrno>

namespace infra::io::detail {

// Union of the errno cases both backends can observe. EAGAIN/EWOULDBLOCK map
// to busy; ECANCELED is async-only but harmless for the synchronous path.
inline Errc MapErrnoToErrc(int value) noexcept {
    if (value == ENOENT || value == ENOTDIR) return Errc::not_found;
    if (value == EEXIST) return Errc::already_exists;
    if (value == EACCES || value == EPERM) return Errc::permission_denied;
    if (value == EAGAIN
#if EWOULDBLOCK != EAGAIN
        || value == EWOULDBLOCK
#endif
    ) return Errc::busy;
    if (value == ECANCELED) return Errc::cancelled;
#ifdef ENOTSUP
    if (value == ENOTSUP) return Errc::not_supported;
#endif
#ifdef EOPNOTSUPP
    if (value == EOPNOTSUPP) return Errc::not_supported;
#endif
    if (value == EINVAL || value == EOVERFLOW) return Errc::out_of_range;
    return Errc::io_error;
}

} // namespace infra::io::detail
