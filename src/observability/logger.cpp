#include "infra/observability/logger.hpp"

#include <cerrno>
#include <cstring>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>

namespace infra::observability {
namespace {

Status FileWriteError(const char* operation) {
    const int saved = errno;
    return Fail(
        Errc::io_error,
        operation,
        std::error_code(saved, std::generic_category()));
}

Status WriteRecord(std::FILE* file, LogLevel level, std::string_view message) {
    const std::string_view prefix = "[infra][";
    const std::string_view level_name = LogLevelName(level);
    constexpr std::string_view separator = "] ";
    constexpr std::string_view newline = "\n";

    auto write = [file](std::string_view part) {
        return part.empty() || std::fwrite(part.data(), 1, part.size(), file) == part.size();
    };

    errno = 0;
    if (!write(prefix) || !write(level_name) || !write(separator) ||
        !write(message) || !write(newline)) {
        return FileWriteError("failed to write log record");
    }
    if (std::fflush(file) != 0) {
        return FileWriteError("failed to flush log stream");
    }
    return {};
}

} // namespace

Status StderrLogSink::Write(LogLevel level, std::string_view message) {
    std::lock_guard lock(output_mutex_);
    return WriteRecord(stderr, level, message);
}

Status StderrLogSink::Flush() {
    std::lock_guard lock(output_mutex_);
    if (std::fflush(stderr) == 0) return {};
    return FileWriteError("failed to flush stderr");
}

Result<std::shared_ptr<FileLogSink>> FileLogSink::Open(
    const std::filesystem::path& path) {
    if (path.empty()) return Fail(Errc::invalid_argument, "log file path is empty");

#ifdef _WIN32
    std::FILE* file = nullptr;
    if (_wfopen_s(&file, path.c_str(), L"ab") != 0 || file == nullptr) {
        const int saved = errno;
        return Fail(
            Errc::io_error,
            "failed to open log file",
            std::error_code(saved, std::generic_category()));
    }
#else
    std::FILE* file = std::fopen(path.c_str(), "ab");
    if (file == nullptr) {
        const int saved = errno;
        return Fail(
            Errc::io_error,
            "failed to open log file",
            std::error_code(saved, std::generic_category()));
    }
#endif

    try {
        return std::shared_ptr<FileLogSink>(new FileLogSink(file));
    } catch (...) {
        (void)std::fclose(file);
        return Fail(Errc::out_of_memory, "failed to allocate FileLogSink");
    }
}

FileLogSink::~FileLogSink() {
    if (file_ != nullptr) {
        std::lock_guard lock(mutex_);
        (void)std::fflush(file_);
        (void)std::fclose(file_);
        file_ = nullptr;
    }
}

Status FileLogSink::Write(LogLevel level, std::string_view message) {
    std::lock_guard lock(mutex_);
    if (file_ == nullptr) return Fail(Errc::closed, "log file is closed");
    return WriteRecord(file_, level, message);
}

Status FileLogSink::Flush() {
    std::lock_guard lock(mutex_);
    if (file_ == nullptr) return Fail(Errc::closed, "log file is closed");
    if (std::fflush(file_) == 0) return {};
    return FileWriteError("failed to flush log file");
}

CallbackLogSink::CallbackLogSink(Callback callback)
    : callback_(std::move(callback)) {
    if (!callback_) throw std::invalid_argument("log callback must not be empty");
}

Status CallbackLogSink::Write(LogLevel level, std::string_view message) {
    try {
        callback_(level, message);
        return {};
    } catch (const std::exception& exception) {
        return Fail(Errc::internal_error, exception.what());
    } catch (...) {
        return Fail(Errc::internal_error, "log callback raised a non-standard exception");
    }
}

Logger::Logger(
    std::vector<std::shared_ptr<ILogSink>> sinks,
    LogLevel minimum_level)
    : sinks_(std::move(sinks)), minimum_level_(minimum_level) {
    for (const auto& sink : sinks_) {
        if (!sink) throw std::invalid_argument("Logger sink list must not contain null");
    }
}

Status Logger::Log(LogLevel level, std::string_view message) const {
    if (static_cast<int>(level) <
        static_cast<int>(minimum_level_.load(std::memory_order_relaxed))) {
        return {};
    }

    Error first_error;
    bool has_error = false;
    for (const auto& sink : sinks_) {
        Status result;
        try {
            result = sink->Write(level, message);
        } catch (const std::exception& exception) {
            result = Fail(Errc::internal_error, exception.what());
        } catch (...) {
            result = Fail(Errc::internal_error, "log sink raised a non-standard exception");
        }

        if (!result && !has_error) {
            first_error = result.error();
            has_error = true;
        }
    }

    if (has_error) return std::unexpected<Error>{std::move(first_error)};
    return {};
}

Status Logger::Flush() const {
    Error first_error;
    bool has_error = false;
    for (const auto& sink : sinks_) {
        Status result;
        try {
            result = sink->Flush();
        } catch (const std::exception& exception) {
            result = Fail(Errc::internal_error, exception.what());
        } catch (...) {
            result = Fail(Errc::internal_error, "log sink flush raised a non-standard exception");
        }

        if (!result && !has_error) {
            first_error = result.error();
            has_error = true;
        }
    }

    if (has_error) return std::unexpected<Error>{std::move(first_error)};
    return {};
}

} // namespace infra::observability
