#pragma once

#include "infra/core/error.hpp"

#include <filesystem>
#include <memory>

namespace infra::io {

// An exclusive inter-process lock. Release is idempotent; destruction performs
// best-effort release if the caller did not release explicitly.
class IFileLock {
public:
    virtual ~IFileLock() = default;
    [[nodiscard]] virtual Status Release() noexcept = 0;
};

class IFileLockProvider {
public:
    virtual ~IFileLockProvider() = default;

    // Non-blocking exclusive acquisition. Errc::busy means another owner holds it.
    [[nodiscard]] virtual Result<std::unique_ptr<IFileLock>> AcquireExclusive(
        const std::filesystem::path& lock_path) = 0;
};

} // namespace infra::io
