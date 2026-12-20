#pragma once
// ============================================================================
// 文件: include/infra/observability/logger.hpp
// 模块: 可观测性组件：日志级别、Sink 抽象与多目标分发
// 职责: 将日志级别过滤、输出目标和业务调用解耦，提供终端、文件及回调三种 Sink。
// 设计要点:
//   - Logger 持有不可变 Sink 列表，分发时不持有全局日志锁，避免慢 Sink 阻塞其他目标。
//   - StderrLogSink 使用进程级互斥量防止不同实例输出交错；FileLogSink 按实例串行写入。
//   - CallbackLogSink 将用户回调异常转换为 Error；所有 Sink 必须遵守 message 借用生命周期。
// 注意事项: Flush 只表示 C/C++/OS 流缓冲刷新，不等于 fsync/FlushFileBuffers，不构成掉电耐久性保证。
// 线程安全: Logger 的配置级别原子更新；Sink 调用可能并发，具体同步由 Sink 实现负责。
// ============================================================================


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

// 日志严重级别从低到高递增；Logger 会丢弃低于 minimum_level 的记录。
enum class LogLevel : int {
    info = 0,
    warning = 1,
    error = 2
};

// 将级别转换成稳定的短标签，用于人类可读输出；未知枚举值返回 UNKNOWN。
[[nodiscard]] inline constexpr std::string_view LogLevelName(LogLevel level) noexcept {
    switch (level) {
    case LogLevel::info: return "INFO";
    case LogLevel::warning: return "WARN";
    case LogLevel::error: return "ERROR";
    }
    return "UNKNOWN";
}

// Sink 接收借用的 message 视图，只在 Write 调用期间有效，不能保存 string_view 供稍后使用。
// 同一个 Sink 的 Write/Flush 可能被多个线程并发调用，具体实现必须自行提供线程安全。
// Write 失败可能发生在部分输出之后；错误返回不代表零字节副作用，调用方不应盲目重试整条记录。
// Flush 仅刷新库/OS 流缓冲，不代表数据已进入稳定存储。
class ILogSink {
public:
    virtual ~ILogSink() = default;
    [[nodiscard]] virtual Status Write(LogLevel level, std::string_view message) = 0;
    [[nodiscard]] virtual Status Flush() { return {}; }
};

// 将日志写入标准错误流。所有 StderrLogSink 实例共享同一进程级互斥量，避免多实例并发输出交错。
class StderrLogSink final : public ILogSink {
public:
    // 追加一条完整记录并刷新 C stdio 缓冲；返回写入/刷新过程中捕获到的系统错误。
    [[nodiscard]] Status Write(LogLevel level, std::string_view message) override;
    [[nodiscard]] Status Flush() override;

private:
    inline static std::mutex output_mutex_;
};

// 以追加方式写入文件。Open 失败显式返回错误，不静默回退到 stderr；同一实例的写入/刷新串行化。
// 不同实例或不同进程之间是否互斥取决于底层文件系统，不提供跨进程日志记录原子性保证。
class FileLogSink final : public ILogSink {
public:
    // 打开追加日志文件并建立 Sink。返回 shared_ptr 便于多个 Logger 共享同一文件输出对象。
    // Sink 对象和 shared_ptr 控制块会在 fopen/_wfopen 前准备完成；其 OOM 不会新建或改变日志文件。
    // 打开失败不会构造半有效 Sink，错误由调用方决定是否终止启动或改用其他 Sink。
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

// 通过用户回调输出日志。Logger 不会串行化回调；同一 CallbackLogSink 的回调可能并发执行。
// 回调必须线程安全，且不得保留借用的 message 视图；抛出的异常会转换为 Error。
class CallbackLogSink final : public ILogSink {
public:
    using Callback = std::function<void(LogLevel, std::string_view)>;

    explicit CallbackLogSink(Callback callback);
    [[nodiscard]] Status Write(LogLevel level, std::string_view message) override;

private:
    Callback callback_;
};

// 轻量多目标日志分发器。构造后 Sink 列表不可变，因此 Log 无需持有 Logger 级互斥锁。
// 每个 Sink 独立调用，即使某个 Sink 失败，也继续通知后续 Sink；全部完成后返回首个错误。
// minimum_level 用 relaxed 原子仅表达过滤配置，不承担其他共享数据的发布/同步。
class Logger final {
public:
    explicit Logger(
        std::vector<std::shared_ptr<ILogSink>> sinks,
        LogLevel minimum_level = LogLevel::info);

    Logger(const Logger&) = delete;
    Logger& operator=(const Logger&) = delete;

    // 运行期调整最低输出级别；只影响后续 Log 调用，不回溯已经发出的记录。
    void SetMinimumLevel(LogLevel level) noexcept {
        minimum_level_.store(level, std::memory_order_relaxed);
    }
    [[nodiscard]] LogLevel MinimumLevel() const noexcept {
        return minimum_level_.load(std::memory_order_relaxed);
    }

    // 向所有 Sink 分发日志。message 为借用视图，在本次调用结束前保持有效即可。
    // 级别过滤后返回成功；未过滤时会遍历全部 Sink 并汇总第一个失败结果。
    [[nodiscard]] Status Log(LogLevel level, std::string_view message) const;
    // 依次调用全部 Sink 的 Flush，并在全部调用结束后返回首个错误；不提供跨 Sink 原子刷新。
    [[nodiscard]] Status Flush() const;

private:
    std::vector<std::shared_ptr<ILogSink>> sinks_;
    std::atomic<LogLevel> minimum_level_;
};

} // namespace infra::observability
