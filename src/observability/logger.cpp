// ============================================================================
// 文件: src/observability/logger.cpp
// 模块: 可观测性组件：日志记录的具体 Sink 实现
// 职责: 将日志记录格式化并输出到 stderr、追加日志文件或用户回调。
// 设计要点:
//   - WriteRecord 使用分段 fwrite，避免为每条日志构造完整临时字符串；每条记录末尾追加换行。
//   - StderrLogSink 通过共享输出互斥量串行化所有实例；FileLogSink 通过实例互斥量保护 FILE* 生命周期。
//   - Logger 对每个 Sink 独立分发并捕获异常，保证单个输出目标失败不阻断其他目标。
// 错误处理: 每次系统调用失败时立即保存 errno，避免后续库调用覆盖原始诊断码。
// 注意事项: fflush 仅刷新 C stdio 缓冲，不等价于 fsync，也不表示日志已经写入稳定存储。
// ============================================================================

#include "infra/observability/logger.hpp"

#include <cerrno>
#include <cstring>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>

namespace infra::observability {
namespace {

// errno 是线程局部但可能被后续库调用改写，因此必须在构造 Error 前立即保存。
Status FileWriteError(const char* operation) {
    const int saved = errno;
    return Fail(
        Errc::io_error,
        operation,
        std::error_code(saved, std::generic_category()));
}

// 将一条记录拆成若干段写出，减少临时字符串分配。调用方必须持有对应 Sink 的互斥锁，
// 否则多个线程可能在 level/message/newline 之间交错，导致记录内容混杂。
Status WriteRecord(std::FILE* file, LogLevel level, std::string_view message) {
    const std::string_view prefix = "[infra][";
    const std::string_view level_name = LogLevelName(level);
    constexpr std::string_view separator = "] ";
    constexpr std::string_view newline = "\n";

    // fwrite 返回已写入字节数；这里要求每一段完整写出，失败时不把部分记录伪装成成功。
    auto write = [file](std::string_view part) {
        return part.empty() || std::fwrite(part.data(), 1, part.size(), file) == part.size();
    };

    errno = 0;
    if (!write(prefix) || !write(level_name) || !write(separator) ||
        !write(message) || !write(newline)) {
        return FileWriteError("failed to write log record");
    }
    // 每条记录结束后刷新 stdio 用户态缓冲，降低进程异常退出时的缓冲丢失窗口。
    // 这不是稳定存储屏障；需要耐久性时必须使用文件系统 Sync API。
    if (std::fflush(file) != 0) {
        return FileWriteError("failed to flush log stream");
    }
    return {};
}

} // namespace

// 所有实例共享 output_mutex_，保证同一进程内一条记录不会和另一条记录按片段交错。
Status StderrLogSink::Write(LogLevel level, std::string_view message) {
    std::lock_guard lock(output_mutex_);
    return WriteRecord(stderr, level, message);
}

Status StderrLogSink::Flush() {
    std::lock_guard lock(output_mutex_);
    if (std::fflush(stderr) == 0) return {};
    return FileWriteError("failed to flush stderr");
}

// 使用二进制追加模式，避免 Windows 文本模式对换行符进行转换；平台分支仅负责路径编码差异。
// 对象分配失败时由工厂关闭 FILE*；对象构造成功后由 FileLogSink 负责关闭；若 shared_ptr 控制块分配失败，shared_ptr 构造函数会 delete raw_sink 并由对象析构关闭文件。
Result<std::shared_ptr<FileLogSink>> FileLogSink::Open(
    const std::filesystem::path& path) {
    if (path.empty()) return Fail(Errc::invalid_argument, "log file path is empty");

#ifdef _WIN32
    std::FILE* file = nullptr;
    const auto open_error = _wfopen_s(&file, path.c_str(), L"ab");
    if (open_error != 0 || file == nullptr) {
        // _wfopen_s 已返回 errno_t；优先使用该返回值，避免依赖 errno 是否被运行库同步更新。
        const int saved = open_error != 0 ? static_cast<int>(open_error) : errno;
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

    // 先单独分配 Sink 对象。若对象本身分配失败，FILE* 仍由本函数负责关闭。
    FileLogSink* raw_sink = nullptr;
    try {
        raw_sink = new FileLogSink(file);
    } catch (...) {
        (void)std::fclose(file);
        return Fail(Errc::out_of_memory, "failed to allocate FileLogSink object");
    }

    // shared_ptr 控制块分配若失败，构造函数会按标准自动 delete raw_sink，
    // Sink 析构随之关闭 FILE*；此异常路径不能再次 fclose，否则会二次关闭同一流。
    try {
        return std::shared_ptr<FileLogSink>(raw_sink);
    } catch (...) {
        return Fail(Errc::out_of_memory, "failed to allocate FileLogSink shared ownership");
    }
}

// 析构时先在实例锁内刷新并关闭 FILE*，与并发 Write/Flush 互斥。
// 析构不能向外报告错误，因此这里 best-effort；需要观察刷新错误时调用方应显式 Flush。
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

// 不在此处加锁：用户回调可并发执行，Sink 契约要求回调自行保护其共享状态。
// 回调异常转换为 Error，避免用户代码异常越过日志抽象传播到业务热路径。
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

// 级别检查使用 relaxed：minimum_level_ 只是一项独立配置，不承担其他对象的可见性同步。
// Sink 列表在构造后不可变，因此遍历时无需 Logger 级锁；每个 Sink 自行处理并发写入。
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
            first_error = std::move(result.error());
            has_error = true;
        }
    }

    if (has_error) return std::unexpected<Error>{std::move(first_error)};
    return {};
}

// 向所有 Sink 扇出 Flush；即使某一 Sink 失败仍继续刷新剩余 Sink，最后返回首个错误。
// 多 Sink 刷新不是事务：前几个 Sink 成功后，后续 Sink 仍可能失败。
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
            first_error = std::move(result.error());
            has_error = true;
        }
    }

    if (has_error) return std::unexpected<Error>{std::move(first_error)};
    return {};
}

} // namespace infra::observability
