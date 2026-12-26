#pragma once
// ============================================================================
// 文件: include/infra/observability/metrics.hpp
// 模块: 可观测性组件：原子计数器、Gauge 与固定边界 Histogram
// 职责: 提供低开销运行指标采集原语，不引入 telemetry SDK、后台导出线程或网络依赖。
// 设计要点:
//   - Counter/Gauge/Histogram 使用 relaxed 原子；它们用于观测统计，不用于发布对象或同步业务状态。
//   - Histogram 边界固定在构造时确定；Observe 仅做二分定位与原子计数，热路径不分配内存。
//   - Snapshot 是逐项读取的观测副本，多个字段可能来自略有不同的时刻。
// 注意事项: Reset 仅可在采集线程已静止/测量窗口切换时调用，否则并发计数可能被清零覆盖。
// 线程安全: Increment/Set/Add/Observe 可并发；upper_bounds 不可变；Reset 需要外部静默边界。
// ============================================================================


#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <stdexcept>
#include <vector>
#include <utility>

namespace infra::observability {

// relaxed 原子计数器。只用于统计观测，不具备跨变量同步或对象发布语义。
// Reset 必须发生在采集方静止的测量边界，不能与 Increment 并发执行。
class Counter final {
public:
    explicit Counter(std::uint64_t initial = 0) noexcept : value_(initial) {}

    void Increment(std::uint64_t amount = 1) noexcept {
        value_.fetch_add(amount, std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t Value() const noexcept {
        return value_.load(std::memory_order_relaxed);
    }
    // 清零当前计数。必须确保没有并发 Increment，否则与 Reset 交错的增量可能被清零覆盖。
    void Reset() noexcept {
        value_.store(0, std::memory_order_relaxed);
    }

private:
    std::atomic<std::uint64_t> value_;
};

// relaxed 原子有符号 Gauge，具体含义和单位由调用方定义（例如队列深度、活动连接数）。
// Gauge 的原子性只保护该数值，不与其他状态建立 happens-before 关系。
class Gauge final {
public:
    explicit Gauge(std::int64_t initial = 0) noexcept : value_(initial) {}

    void Set(std::int64_t value) noexcept {
        value_.store(value, std::memory_order_relaxed);
    }
    void Add(std::int64_t delta) noexcept {
        value_.fetch_add(delta, std::memory_order_relaxed);
    }
    [[nodiscard]] std::int64_t Value() const noexcept {
        return value_.load(std::memory_order_relaxed);
    }

private:
    std::atomic<std::int64_t> value_;
};

struct HistogramSnapshot final {
    // upper_bounds[i] 是 bucket_counts[i] 的闭区间上界；最后一个桶没有上界，表示大于最后边界的样本。
    // 桶计数是非累积值：第 i 桶覆盖 (前一边界, 当前上界]；另有一个 overflow 桶。
    std::vector<std::uint64_t> upper_bounds;
    std::vector<std::uint64_t> bucket_counts;
    std::uint64_t count{0};
    std::uint64_t sum{0};

    // 返回覆盖该分位的桶上界，而不是插值后的样本估计。
    // quantile 取 (0, 1]；空快照、非法分位，或该分位落在没有有限上界的 overflow 桶时返回空。
    // 阈值使用 ceil(quantile * count)，因此这是桶边界上的观测估计，不是精确样本分位数。
    [[nodiscard]] std::optional<std::uint64_t> UpperBoundAtQuantile(
        double quantile) const {
        if (!(quantile > 0.0) || quantile > 1.0 || count == 0 ||
            bucket_counts.size() != upper_bounds.size() + 1) {
            return std::nullopt;
        }
        const auto needed = static_cast<std::uint64_t>(
            std::ceil(quantile * static_cast<double>(count)));
        const auto rank = needed == 0 ? std::uint64_t{1} : needed;
        std::uint64_t cumulative = 0;
        for (std::size_t index = 0; index < bucket_counts.size(); ++index) {
            cumulative += bucket_counts[index];
            if (cumulative >= rank) {
                if (index >= upper_bounds.size()) return std::nullopt;
                return upper_bounds[index];
            }
        }
        return std::nullopt;
    }
};

// 固定边界直方图。构造时一次性分配桶原子；Observe 在构造后不分配内存，可被多个线程并发调用。
// Snapshot 逐个读取桶、count 和 sum，不提供跨字段原子快照，值可能对应略有差异的采样时刻。
// Reset 与 Observe 不可并发；应在测量窗口切换或所有采集线程暂停时使用。
class Histogram final {
public:
    // upper_bounds 必须严格递增；相等或逆序边界会抛 invalid_argument。
    // 额外创建一个 overflow 桶，负责统计所有大于最后边界的样本。
    explicit Histogram(std::vector<std::uint64_t> upper_bounds)
        : upper_bounds_(std::move(upper_bounds)),
          bucket_counts_(std::make_unique<std::atomic<std::uint64_t>[]>(
              upper_bounds_.size() + 1)),
          bucket_count_(upper_bounds_.size() + 1) {
        if (!std::is_sorted(upper_bounds_.begin(), upper_bounds_.end()) ||
            std::adjacent_find(upper_bounds_.begin(), upper_bounds_.end()) != upper_bounds_.end()) {
            throw std::invalid_argument("histogram upper bounds must be strictly increasing");
        }
        for (std::size_t i = 0; i < bucket_count_; ++i) {
            bucket_counts_[i].store(0, std::memory_order_relaxed);
        }
    }

    Histogram(const Histogram&) = delete;
    Histogram& operator=(const Histogram&) = delete;
    Histogram(Histogram&&) = delete;
    Histogram& operator=(Histogram&&) = delete;

    // 把一个样本放入第一个满足 sample <= upper_bound 的桶；没有匹配边界则进入最后的 overflow 桶。
    // 每桶、总数和总和分别原子递增，因此并发采集安全，但 Snapshot 不是一致性事务。
    void Observe(std::uint64_t sample) noexcept {
        const auto iterator = std::lower_bound(
            upper_bounds_.begin(), upper_bounds_.end(), sample);
        const auto bucket = static_cast<std::size_t>(
            iterator - upper_bounds_.begin());
        bucket_counts_[bucket].fetch_add(1, std::memory_order_relaxed);
        count_.fetch_add(1, std::memory_order_relaxed);
        sum_.fetch_add(sample, std::memory_order_relaxed);
    }

    // 复制当前边界、每桶计数、样本数和总和。导出逻辑应接受这是近似同时刻的观测值。
    [[nodiscard]] HistogramSnapshot Snapshot() const {
        HistogramSnapshot result;
        result.upper_bounds = upper_bounds_;
        result.bucket_counts.resize(bucket_count_);
        for (std::size_t i = 0; i < bucket_count_; ++i) {
            result.bucket_counts[i] =
                bucket_counts_[i].load(std::memory_order_relaxed);
        }
        result.count = count_.load(std::memory_order_relaxed);
        result.sum = sum_.load(std::memory_order_relaxed);
        return result;
    }

    void Reset() noexcept {
        for (std::size_t i = 0; i < bucket_count_; ++i) {
            bucket_counts_[i].store(0, std::memory_order_relaxed);
        }
        count_.store(0, std::memory_order_relaxed);
        sum_.store(0, std::memory_order_relaxed);
    }

private:
    const std::vector<std::uint64_t> upper_bounds_;
    std::unique_ptr<std::atomic<std::uint64_t>[]> bucket_counts_;
    const std::size_t bucket_count_;
    std::atomic<std::uint64_t> count_{0};
    std::atomic<std::uint64_t> sum_{0};
};

} // namespace infra::observability
