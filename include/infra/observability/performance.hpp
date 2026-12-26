#pragma once
// ============================================================================
// 文件: include/infra/observability/performance.hpp
// 模块: 通用低扰动性能测量
// 职责: 提供分片计数、采样延迟直方图、阶段计时、队列状态与弱一致快照。
// 设计约束:
//   - 纯观测数据，不得参与业务同步、事务提交、资源生命周期或正确性决策。
//   - 每个 Producer 句柄同一时刻只能由一个线程调用；不同 Producer 使用独立缓存行。
//   - RegisterProducer 由单一初始化线程串行调用，且必须先于所有 Producer 更新；
//     正常热路径不分配内存、不获取互斥锁；无碰撞 Overflow 槽不执行 CAS。
//   - Snapshot 是弱一致观测；SnapshotQuiescent 仅在调用方已停止并 join 全部生产者后使用。
//   - 采样间隔为 0 时只增加 eligible，不读取时钟、不记录直方图样本。
// ============================================================================

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <utility>
#include "infra/observability/sharded_metrics.hpp"
#include "infra/observability/stopwatch.hpp"

namespace infra::observability {

inline constexpr std::size_t kPerformanceProducerSlots = 64;
inline constexpr std::size_t kPerformanceOverflowSlots = 8;
inline constexpr std::size_t kPerformanceHistogramBuckets = 64;
inline constexpr std::size_t kPerformanceStageSlots = 16;

struct PerformanceSnapshot final {
    std::uint64_t operations{0}, bytes{0}, failures{0};
    std::uint64_t submitted{0}, started{0}, completed{0};
    std::uint64_t queue_depth{0}, in_flight{0}, oldest_queue_age_ns{0};
    std::uint64_t latency_eligible{0}, latency_samples{0};
    std::uint64_t latency_total_ns{0}, latency_max_ns{0};
    std::array<std::uint64_t, kPerformanceHistogramBuckets> latency_buckets{};
    // 通用阶段统计；stage_id 的业务名称由调用方在配置/文档中维护。
    std::array<std::uint64_t, kPerformanceStageSlots> stage_calls{};
    std::array<std::uint64_t, kPerformanceStageSlots> stage_total_ns{};
    std::array<std::uint64_t, kPerformanceStageSlots> stage_max_ns{};
    std::uint32_t sampling_interval{0};
    bool weakly_consistent{true};
    bool quiescent_snapshot{false};
    bool counter_overflow{false};
    bool overflow_slot_used{false};

    [[nodiscard]] bool SamplingRatioAvailable() const noexcept {
        return !counter_overflow && latency_eligible != 0 &&
               latency_samples <= latency_eligible;
    }
    [[nodiscard]] double SamplingRatio() const noexcept {
        return SamplingRatioAvailable()
            ? static_cast<double>(latency_samples) /
                  static_cast<double>(latency_eligible) : 0.0;
    }
    // 最近秩百分位。返回指数桶上界，是近似值而非精确样本值。
    // 弱一致快照、计数不匹配或无样本时一律不可用。
    [[nodiscard]] bool PercentileUpperBoundNs(
        unsigned percentile, std::uint64_t& value) const noexcept {
        if (!quiescent_snapshot || counter_overflow || percentile > 100 ||
            latency_samples == 0) return false;
        std::uint64_t bucket_total = 0;
        for (const auto count : latency_buckets) {
            if (count > std::numeric_limits<std::uint64_t>::max() - bucket_total)
                return false;
            bucket_total += count;
        }
        if (bucket_total != latency_samples) return false;
        const auto quotient = latency_samples / 100;
        const auto remainder = latency_samples % 100;
        const auto rank = (std::max<std::uint64_t>)(1,
            quotient * percentile + (remainder * percentile + 99) / 100);
        std::uint64_t cumulative = 0;
        for (std::size_t i = 0; i < latency_buckets.size(); ++i) {
            cumulative += latency_buckets[i];
            if (cumulative >= rank) {
                value = i == 63 ? std::numeric_limits<std::uint64_t>::max()
                    : ((std::uint64_t{1} << (i + 1)) - 1);
                return true;
            }
        }
        return false;
    }
};

class PerformanceRecorder final {
private:
    struct alignas(64) Shard final {
        std::atomic<std::uint64_t> queue_depth{0}, in_flight{0};
        std::atomic<std::uint64_t> oldest_queue_age_ns{0};
        std::atomic<std::uint64_t> latency_eligible{0};
        std::atomic<std::uint64_t> latency_max_ns{0};
        std::array<std::atomic<std::uint64_t>, kPerformanceStageSlots> stage_calls{};
        std::array<std::atomic<std::uint64_t>, kPerformanceStageSlots> stage_total_ns{};
        std::array<std::atomic<std::uint64_t>, kPerformanceStageSlots> stage_max_ns{};
        std::atomic<bool> overflow{false};
        // Overflow 分片的注册写者计数；同片多写者才需要 CAS。
        std::atomic<std::uint32_t> overflow_producers{0};
        std::atomic<bool> shared_overflow{false};
    };

    static void AddSaturating(std::atomic<std::uint64_t>& target,
                              std::uint64_t amount,
                              std::atomic<bool>& overflow) noexcept {
        auto current = target.load(std::memory_order_relaxed);
        for (;;) {
            const bool saturated =
                amount > std::numeric_limits<std::uint64_t>::max() - current;
            const auto next = saturated ? std::numeric_limits<std::uint64_t>::max()
                                        : current + amount;
            if (target.compare_exchange_weak(current, next,
                    std::memory_order_relaxed, std::memory_order_relaxed)) {
                if (saturated) overflow.store(true, std::memory_order_relaxed);
                return;
            }
        }
    }
    static void AddSingleWriter(std::atomic<std::uint64_t>& target,
                                std::uint64_t amount,
                                std::atomic<bool>& overflow) noexcept {
        const auto current = target.load(std::memory_order_relaxed);
        const bool saturated =
            amount > std::numeric_limits<std::uint64_t>::max() - current;
        target.store(saturated ? std::numeric_limits<std::uint64_t>::max()
                               : current + amount, std::memory_order_relaxed);
        if (saturated) overflow.store(true, std::memory_order_relaxed);
    }
    static void UpdateMaximum(std::atomic<std::uint64_t>& target,
                              std::uint64_t value) noexcept {
        auto current = target.load(std::memory_order_relaxed);
        while (current < value && !target.compare_exchange_weak(
            current, value, std::memory_order_relaxed, std::memory_order_relaxed)) {}
    }
public:
    class Producer final {
    public:
        Producer() noexcept = default;
        Producer(const Producer&) = delete;
        Producer& operator=(const Producer&) = delete;
        Producer(Producer&& other) noexcept
            : owner_(std::exchange(other.owner_, nullptr)),
              slot_(other.slot_), sequence_(other.sequence_),
              histogram_producer_(std::move(other.histogram_producer_)),
              operations_producer_(std::move(other.operations_producer_)),
              bytes_producer_(std::move(other.bytes_producer_)),
              failures_producer_(std::move(other.failures_producer_)),
              submitted_producer_(std::move(other.submitted_producer_)),
              started_producer_(std::move(other.started_producer_)),
              completed_producer_(std::move(other.completed_producer_)) {}
        Producer& operator=(Producer&& other) noexcept {
            if (this != &other) {
                owner_ = std::exchange(other.owner_, nullptr);
                slot_ = other.slot_;
                sequence_ = other.sequence_;
                histogram_producer_ = std::move(other.histogram_producer_);
                operations_producer_ = std::move(other.operations_producer_);
                bytes_producer_ = std::move(other.bytes_producer_);
                failures_producer_ = std::move(other.failures_producer_);
                submitted_producer_ = std::move(other.submitted_producer_);
                started_producer_ = std::move(other.started_producer_);
                completed_producer_ = std::move(other.completed_producer_);
            }
            return *this;
        }
        [[nodiscard]] explicit operator bool() const noexcept { return owner_ != nullptr; }

        void RecordOperation(std::uint64_t byte_count = 0,
                             bool success = true) noexcept {
            if (!owner_) return;
            operations_producer_.Increment();
            bytes_producer_.Increment(byte_count);
            if (!success) failures_producer_.Increment();
        }
        void RecordSubmitted(std::uint64_t count = 1) noexcept {
            if (owner_) submitted_producer_.Increment(count);
        }
        void RecordStarted(std::uint64_t count = 1) noexcept {
            if (owner_) started_producer_.Increment(count);
        }
        void RecordCompleted(std::uint64_t count = 1) noexcept {
            if (owner_) completed_producer_.Increment(count);
        }

        // 记录调用方自定义阶段耗时。stage_id 范围为 [0, kPerformanceStageSlots)；
        // 每个阶段汇总调用次数、累计耗时和最大耗时，不在热路径维护动态名称。
        [[nodiscard]] bool RecordStageDuration(std::size_t stage_id,
                                               std::uint64_t elapsed_ns) noexcept {
            if (!owner_ || stage_id >= kPerformanceStageSlots) return false;
            auto& shard = owner_->shards_[slot_];
            owner_->Add(shard, slot_, shard.stage_calls[stage_id], 1);
            owner_->Add(shard, slot_, shard.stage_total_ns[stage_id], elapsed_ns);
            owner_->UpdateMaximumForSlot(shard, shard.stage_max_ns[stage_id], elapsed_ns, slot_);
            return true;
        }

        // 瞬时状态覆盖值；建议每个逻辑队列指定唯一 owner，避免重复汇总。
        void SetQueueState(std::uint64_t queued, std::uint64_t in_flight,
                           std::uint64_t oldest_age_ns = 0) noexcept {
            if (!owner_) return;
            auto& shard = owner_->shards_[slot_];
            shard.queue_depth.store(queued, std::memory_order_relaxed);
            shard.in_flight.store(in_flight, std::memory_order_relaxed);
            shard.oldest_queue_age_ns.store(oldest_age_ns, std::memory_order_relaxed);
        }
        void RecordLatency(std::uint64_t elapsed_ns) noexcept {
            if (BeginSample()) RecordSample(elapsed_ns);
        }

        class ScopedLatency final {
        public:
            explicit ScopedLatency(Producer& producer) noexcept
                : producer_(producer.owner_ ? &producer : nullptr),
                  sampled_(producer_ && producer_->BeginSample()),
                  stopwatch_(sampled_) {}
            ScopedLatency(const ScopedLatency&) = delete;
            ScopedLatency& operator=(const ScopedLatency&) = delete;
            ScopedLatency(ScopedLatency&& other) noexcept
                : producer_(std::exchange(other.producer_, nullptr)),
                  sampled_(std::exchange(other.sampled_, false)),
                  stopwatch_(std::move(other.stopwatch_)) {}
            ~ScopedLatency() {
                if (producer_ && sampled_) {
                    producer_->RecordSample(stopwatch_.ElapsedNanoseconds());
                }
            }
        private:
            Producer* producer_;
            bool sampled_;
            SteadyStopwatch stopwatch_;
        };
        [[nodiscard]] ScopedLatency Measure() noexcept { return ScopedLatency(*this); }

    private:
        friend class PerformanceRecorder;
        Producer(PerformanceRecorder* owner, std::size_t slot,
                 ShardedExponentialHistogram<>::Producer histogram_producer,
                 ShardedCounter<>::Producer operations,
                 ShardedCounter<>::Producer bytes,
                 ShardedCounter<>::Producer failures,
                 ShardedCounter<>::Producer submitted,
                 ShardedCounter<>::Producer started,
                 ShardedCounter<>::Producer completed) noexcept
            : owner_(owner), slot_(slot),
              histogram_producer_(std::move(histogram_producer)),
              operations_producer_(std::move(operations)),
              bytes_producer_(std::move(bytes)), failures_producer_(std::move(failures)),
              submitted_producer_(std::move(submitted)),
              started_producer_(std::move(started)),
              completed_producer_(std::move(completed)) {}
        [[nodiscard]] bool BeginSample() noexcept {
            if (!owner_) return false;
            auto& shard = owner_->shards_[slot_];
            owner_->Add(shard, slot_, shard.latency_eligible, 1);
            const auto interval = owner_->sampling_interval_;
            if (interval == 0) return false;
            // 使用比较与回绕代替每次调用的取模；interval 可为任意正整数。
            ++sequence_;
            if (sequence_ < interval) return false;
            sequence_ = 0;
            return true;
        }
        void RecordSample(std::uint64_t elapsed_ns) noexcept {
            auto& shard = owner_->shards_[slot_];
            histogram_producer_.Observe(elapsed_ns);
            owner_->UpdateMaximumForSlot(shard, shard.latency_max_ns, elapsed_ns, slot_);
        }
        PerformanceRecorder* owner_{nullptr};
        std::size_t slot_{0};
        std::uint64_t sequence_{0};
        ShardedExponentialHistogram<>::Producer histogram_producer_{};
        ShardedCounter<>::Producer operations_producer_{};
        ShardedCounter<>::Producer bytes_producer_{};
        ShardedCounter<>::Producer failures_producer_{};
        ShardedCounter<>::Producer submitted_producer_{};
        ShardedCounter<>::Producer started_producer_{};
        ShardedCounter<>::Producer completed_producer_{};
    };

    explicit PerformanceRecorder(std::uint32_t sampling_interval = 64) noexcept
        : sampling_interval_(sampling_interval) {}
    PerformanceRecorder(const PerformanceRecorder&) = delete;
    PerformanceRecorder& operator=(const PerformanceRecorder&) = delete;

    // 必须由一个初始化线程串行注册，并在启动任何 Producer 更新前完成。
    // 六类计数器与直方图各自分配槽位；串行注册保证它们与本层 Shard 的
    // Producer 序号一致。超过 64 个后轮转到 8 个 Overflow 分片；只有同片
    // 存在多个 Producer 时才启用 CAS，单写者 Overflow 与普通槽使用相同快路径。
    [[nodiscard]] Producer RegisterProducer() noexcept {
        const auto index = next_slot_.fetch_add(1, std::memory_order_relaxed);
        if (index < kPerformanceProducerSlots)
            return MakeProducer(static_cast<std::size_t>(index));
        overflow_slot_used_.store(true, std::memory_order_relaxed);
        const auto overflow_slot = kPerformanceProducerSlots +
            static_cast<std::size_t>((index - kPerformanceProducerSlots) %
                                     kPerformanceOverflowSlots);
        auto& shard = shards_[overflow_slot];
        if (shard.overflow_producers.fetch_add(1, std::memory_order_relaxed) != 0)
            shard.shared_overflow.store(true, std::memory_order_relaxed);
        return MakeProducer(overflow_slot);
    }
    [[nodiscard]] PerformanceSnapshot Snapshot() const noexcept {
        return TakeSnapshot(false);
    }
    // 必须在停止并 join 所有 Producer 后调用；本函数不会主动暂停生产者。
    [[nodiscard]] PerformanceSnapshot SnapshotQuiescent() const noexcept {
        return TakeSnapshot(true);
    }

private:
    [[nodiscard]] Producer MakeProducer(std::size_t slot) noexcept {
        return Producer(this, slot, latency_histogram_.RegisterProducer(),
            operations_.RegisterProducer(), bytes_.RegisterProducer(),
            failures_.RegisterProducer(), submitted_.RegisterProducer(),
            started_.RegisterProducer(), completed_.RegisterProducer());
    }
    void Add(Shard& shard, std::size_t slot,
             std::atomic<std::uint64_t>& target, std::uint64_t amount) noexcept {
        if (amount == 0) return;
        if (slot >= kPerformanceProducerSlots &&
            shard.shared_overflow.load(std::memory_order_relaxed))
            AddSaturating(target, amount, shard.overflow);
        else
            AddSingleWriter(target, amount, shard.overflow);
    }
    void UpdateMaximumForSlot(Shard& shard, std::atomic<std::uint64_t>& target,
                              std::uint64_t value, std::size_t slot) noexcept {
        if (slot >= kPerformanceProducerSlots &&
            shard.shared_overflow.load(std::memory_order_relaxed)) {
            UpdateMaximum(target, value);
        } else {
            const auto current = target.load(std::memory_order_relaxed);
            if (current < value) target.store(value, std::memory_order_relaxed);
        }
    }
    [[nodiscard]] PerformanceSnapshot TakeSnapshot(bool quiescent) const noexcept {
        PerformanceSnapshot result;
        result.sampling_interval = sampling_interval_;
        result.weakly_consistent = !quiescent;
        result.quiescent_snapshot = quiescent;
        const auto registered = next_slot_.load(std::memory_order_relaxed);
        const auto normal_count = (std::min<std::uint64_t>)(
            registered, kPerformanceProducerSlots);
        const auto overflow_count = registered > kPerformanceProducerSlots
            ? (std::min<std::uint64_t>)(
                registered - kPerformanceProducerSlots, kPerformanceOverflowSlots) : 0;
        const auto count = normal_count + overflow_count;
        auto sum = [&result](std::uint64_t& destination, std::uint64_t value) {
            if (value > std::numeric_limits<std::uint64_t>::max() - destination) {
                destination = std::numeric_limits<std::uint64_t>::max();
                result.counter_overflow = true;
            } else destination += value;
        };
        for (std::uint64_t i = 0; i < count; ++i) {
            const auto& shard = shards_[static_cast<std::size_t>(i)];
            sum(result.queue_depth, shard.queue_depth.load(std::memory_order_relaxed));
            sum(result.in_flight, shard.in_flight.load(std::memory_order_relaxed));
            result.oldest_queue_age_ns = (std::max)(result.oldest_queue_age_ns,
                shard.oldest_queue_age_ns.load(std::memory_order_relaxed));
            sum(result.latency_eligible,
                shard.latency_eligible.load(std::memory_order_relaxed));
            result.latency_max_ns = (std::max)(result.latency_max_ns,
                shard.latency_max_ns.load(std::memory_order_relaxed));
            for (std::size_t stage = 0; stage < kPerformanceStageSlots; ++stage) {
                sum(result.stage_calls[stage],
                    shard.stage_calls[stage].load(std::memory_order_relaxed));
                sum(result.stage_total_ns[stage],
                    shard.stage_total_ns[stage].load(std::memory_order_relaxed));
                result.stage_max_ns[stage] = (std::max)(result.stage_max_ns[stage],
                    shard.stage_max_ns[stage].load(std::memory_order_relaxed));
            }
            result.counter_overflow = result.counter_overflow ||
                shard.overflow.load(std::memory_order_relaxed);
        }
        const auto operations = operations_.Snapshot();
        const auto bytes = bytes_.Snapshot();
        const auto failures = failures_.Snapshot();
        const auto submitted = submitted_.Snapshot();
        const auto started = started_.Snapshot();
        const auto completed = completed_.Snapshot();
        result.operations = operations.value;
        result.bytes = bytes.value;
        result.failures = failures.value;
        result.submitted = submitted.value;
        result.started = started.value;
        result.completed = completed.value;
        result.counter_overflow = result.counter_overflow || operations.overflow ||
            bytes.overflow || failures.overflow || submitted.overflow ||
            started.overflow || completed.overflow;
        const auto latency = latency_histogram_.Snapshot();
        result.latency_samples = latency.count;
        result.latency_total_ns = latency.sum;
        result.latency_buckets = latency.buckets;
        result.counter_overflow = result.counter_overflow || latency.overflow;
        result.overflow_slot_used = overflow_slot_used_.load(std::memory_order_relaxed);
        return result;
    }

    std::array<Shard, kPerformanceProducerSlots + kPerformanceOverflowSlots> shards_{};
    ShardedCounter<> operations_{};
    ShardedCounter<> bytes_{};
    ShardedCounter<> failures_{};
    ShardedCounter<> submitted_{};
    ShardedCounter<> started_{};
    ShardedCounter<> completed_{};
    ShardedExponentialHistogram<> latency_histogram_{};
    const std::uint32_t sampling_interval_;
    std::atomic<std::uint64_t> next_slot_{0};
    std::atomic<bool> overflow_slot_used_{false};
};

} // namespace infra::observability
