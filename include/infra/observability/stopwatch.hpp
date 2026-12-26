#pragma once
// ============================================================================
// 文件: include/infra/observability/stopwatch.hpp
// 模块: 通用单调时钟与低开销计时器
// 设计:
//   - 使用 steady_clock，避免系统时间校准导致测量值倒退。
//   - enabled=false 构造时不读取时钟，适合未采样的惰性计时路径。
//   - 固定状态存储，不分配内存、不加锁；仅用于观测，不用于业务同步。
// ============================================================================
#include <chrono>
#include <cstdint>
namespace infra::observability {
class SteadyStopwatch final {
public:
    using Clock = std::chrono::steady_clock;
    explicit SteadyStopwatch(bool enabled = true) noexcept { if (enabled) Start(); }
    void Start() noexcept { start_ = Clock::now(); running_ = true; }
    void Reset() noexcept { Start(); }
    [[nodiscard]] bool Running() const noexcept { return running_; }
    [[nodiscard]] std::uint64_t ElapsedNanoseconds() const noexcept {
        if (!running_) return 0;
        const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
            Clock::now() - start_).count();
        return elapsed < 0 ? 0 : static_cast<std::uint64_t>(elapsed);
    }
    [[nodiscard]] std::uint64_t Stop() noexcept {
        const auto elapsed = ElapsedNanoseconds();
        running_ = false;
        return elapsed;
    }
private:
    Clock::time_point start_{};
    bool running_{false};
};
} // namespace infra::observability
