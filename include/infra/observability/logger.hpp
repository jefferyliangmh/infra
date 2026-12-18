#pragma once

#include "infra/core/error.hpp"

#include <atomic>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string_view>
#include <vector>

namespace infra::observability {

// Values increase with severity. Logger drops records below its configured level.
enum class LogLevel : int {
    info = 0,
    warning = 1,
    error = 2
};

[[nodiscard]] inline constexpr std::string_view LogLevelName(LogLevel level) noexcept {
    switch (level) {
    case LogLevel::info: return "INFO";
    case LogLevel::warning: return "WARN";
    case LogLevel::error: return "ERROR";
    }
    return "UNKNOWN";
}

// A sink receives a borrowed message view. It must not retain the view after Write
// returns. Calls to one sink may overlap; each implementation defines its own
// synchronization contract. Flush is an OS/library flush, not a durability guarantee.
class ILogSink {
public:
    virtual ~ILogSink() = default;
    [[nodiscard]] virtual Status Write(LogLevel level, std::string_view message) = 0;
    [[nodiscard]] virtual Status Flush() { return {}; }
};

// Writes records to stderr. All instances share one process-wide output mutex.
class StderrLogSink final : public ILogSink {
public:
    [[nodiscard]] Status Write(LogLevel level, std::string_view message) override;
    [[nodiscard]] Status Flush() override;

private:
    inline static std::mutex output_mutex_;
};

// Writes append-only log records to a file. Open failures are returned explicitly;
// this class never silently falls back to stderr. Per-instance writes are serialized.
class FileLogSink final : public ILogSink {
public:
    [[nodiscard]] static Result<std::shared_ptr<FileLogSink>> Open(
        const std::filesystem::path& path);

    ~FileLogSink() override;
    FileLogSink(const FileLogSink&) = delete;
    FileLogSink& operator=(const FileLogSink&) = delete;

    [[nodiscard]] Status Write(LogLevel level, std::string_view message) override;
    [[nodiscard]] Status Flush() override;

private:
    explicit FileLogSink(std::FILE* file) noexcept : file_(file) {}

    std::FILE* file_{nullptr};
    std::mutex mutex_;
};

// Callback calls can be concurrent. The callback must be thread-safe and must
// not retain the borrowed message view. Exceptions are converted to Error.
class CallbackLogSink final : public ILogSink {
public:
    using Callback = std::function<void(LogLevel, std::string_view)>;

    explicit CallbackLogSink(Callback callback);
    [[nodiscard]] Status Write(LogLevel level, std::string_view message) override;

private:
    Callback callback_;
};

// Lightweight fan-out logger. The sink list is immutable after construction.
// Dispatch occurs without a logger-wide lock; every sink is responsible for
// its own thread safety. Failures are reported after all sinks have been called.
class Logger final {
public:
    explicit Logger(
        std::vector<std::shared_ptr<ILogSink>> sinks,
        LogLevel minimum_level = LogLevel::info);

    Logger(const Logger&) = delete;
    Logger& operator=(const Logger&) = delete;

    void SetMinimumLevel(LogLevel level) noexcept {
        minimum_level_.store(level, std::memory_order_relaxed);
    }
    [[nodiscard]] LogLevel MinimumLevel() const noexcept {
        return minimum_level_.load(std::memory_order_relaxed);
    }

    [[nodiscard]] Status Log(LogLevel level, std::string_view message) const;
    [[nodiscard]] Status Flush() const;

private:
    std::vector<std::shared_ptr<ILogSink>> sinks_;
    std::atomic<LogLevel> minimum_level_;
};

} // namespace infra::observability
