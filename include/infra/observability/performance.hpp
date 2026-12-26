#pragma once
// ============================================================================
// 文件: include/infra/observability/performance.hpp
// 模块: 通用低扰动性能测量
// 职责: 提供分片计数、采样延迟直方图、阶段计时、队列状态与弱一致快照。
// 设计约束:
//   - 纯观测数据，不得参与业务同步、事务提交、资源生命周期或正确性决策。
//   - 每个 Producer 句柄同一时刻只能由一个线程调用；不同 Producer 使用独立缓存行。
//   - 注册生产者在初始化阶段完成；正常热路径不分配内存、不获取互斥锁。
//   - Snapshot 是弱一致观测；SnapshotQuiescent 仅在调用方已停止并 join 全部生产者后使用。
//   - 采样间隔为 0 时只增加 eligible，不读取时钟、不记录直方图样本。
// ============================================================================

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <utility>

namespace infra::observability {

inline constexpr std::size_t kPerformanceProducerSlots = 64;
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
        std::atomic<std::uint64_t> operations{0}, bytes{0}, failures{0};
        std::atomic<std::uint64_t> submitted{0}, started{0}, completed{0};
        std::atomic<std::uint64_t> queue_depth{0}, in_flight{0};
        std::atomic<std::uint64_t> oldest_queue_age_ns{0};
        std::atomic<std::uint64_t> latency_eligible{0}, latency_samples{0};
        std::atomic<std::uint64_t> latency_total_ns{0}, latency_max_ns{0};
        std::array<std::atomic<std::uint64_t>, kPerformanceHistogramBuckets>
            latency_buckets{};
        std::array<std::atomic<std::uint64_t>, kPerformanceStageSlots> stage_calls{};
        std::array<std::atomic<std::uint64_t>, kPerformanceStageSlots> stage_total_ns{};
        std::array<std::atomic<std::uint64_t>, kPerformanceStageSlots> stage_max_ns{};
        std::atomic<bool> overflow{false};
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
    static std::size_t BucketFor(std::uint64_t value) noexcept {
        return value <= 1 ? 0 : static_cast<std::size_t>(std::bit_width(value) - 1);
    }

public:
    class Producer final {
    public:
        Producer() noexcept = default;
        Producer(const Producer&) = delete;
        Producer& operator=(const Producer&) = delete;
        Producer(Producer&& other) noexcept
            : owner_(std::exchange(other.owner_, nullptr)),
              slot_(other.slot_), sequence_(other.sequence_) {}
        Producer& operator=(Producer&& other) noexcept {
            if (this != &other) {
                owner_ = std::exchange(other.owner_, nullptr);
                slot_ = other.slot_;
                sequence_ = other.sequence_;
            }
            return *this;
        }
        [[nodiscard]] explicit operator bool() const noexcept { return owner_ != nullptr; }

        void RecordOperation(std::uint64_t byte_count = 0,
                             bool success = true) noexcept {
            if (!owner_) return;
            auto& shard = owner_->shards_[slot_];
            owner_->Add(shard, shard.operations, 1);
            owner_->Add(shard, shard.bytes, byte_count);
            if (!success) owner_->Add(shard, shard.failures, 1);
        }
        void RecordSubmitted(std::uint64_t count = 1) noexcept {
            if (owner_) owner_->Add(owner_->shards_[slot_],
                                    owner_->shards_[slot_].submitted, count);
        }
        void RecordStarted(std::uint64_t count = 1) noexcept {
            if (owner_) owner_->Add(owner_->shards_[slot_],
                                    owner_->shards_[slot_].started, count);
        }
        void RecordCompleted(std::uint64_t count = 1) noexcept {
            if (owner_) owner_->Add(owner_->shards_[slot_],
                                    owner_->shards_[slot_].completed, count);
        }

        // 记录调用方自定义阶段耗时。stage_id 范围为 [0, kPerformanceStageSlots)；
        // 每个阶段汇总调用次数、累计耗时和最大耗时，不在热路径维护动态名称。
        [[nodiscard]] bool RecordStageDuration(std::size_t stage_id,
                                               std::uint64_t elapsed_ns) noexcept {
            if (!owner_ || stage_id >= kPerformanceStageSlots) return false;
            auto& shard = owner_->shards_[slot_];
            owner_->Add(shard, shard.stage_calls[stage_id], 1);
            owner_->Add(shard, shard.stage_total_ns[stage_id], elapsed_ns);
            owner_->UpdateMaximumForSlot(shard.stage_max_ns[stage_id], elapsed_ns, slot_);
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
                  start_(sampled_ ? Clock::now() : Clock::time_point{}) {}
            ScopedLatency(const ScopedLatency&) = delete;
            ScopedLatency& operator=(const ScopedLatency&) = delete;
            ScopedLatency(ScopedLatency&& other) noexcept
                : producer_(std::exchange(other.producer_, nullptr)),
                  sampled_(std::exchange(other.sampled_, false)), start_(other.start_) {}
            ~ScopedLatency() {
                if (producer_ && sampled_) {
                    const auto elapsed = std::chrono::duration_cast<
                        std::chrono::nanoseconds>(Clock::now() - start_).count();
                    producer_->RecordSample(elapsed < 0 ? 0 :
                        static_cast<std::uint64_t>(elapsed));
                }
            }
        private:
            using Clock = std::chrono::steady_clock;
            Producer* producer_;
            bool sampled_;
            Clock::time_point start_;
        };
        [[nodiscard]] ScopedLatency Measure() noexcept { return ScopedLatency(*this); }

    private:
        friend class PerformanceRecorder;
        Producer(PerformanceRecorder* owner, std::size_t slot) noexcept
            : owner_(owner), slot_(slot) {}
        [[nodiscard]] bool BeginSample() noexcept {
            if (!owner_) return false;
            auto& shard = owner_->shards_[slot_];
            owner_->Add(shard, shard.latency_eligible, 1);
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
            owner_->Add(shard, shard.latency_samples, 1);
            owner_->Add(shard, shard.latency_total_ns, elapsed_ns);
            owner_->UpdateMaximumForSlot(shard.latency_max_ns, elapsed_ns, slot_);
            owner_->Add(shard, shard.latency_buckets[BucketFor(elapsed_ns)], 1);
        }
        PerformanceRecorder* owner_{nullptr};
        std::size_t slot_{0};
        std::uint64_t sequence_{0};
    };

    explicit PerformanceRecorder(std::uint32_t sampling_interval = 64) noexcept
        : sampling_interval_(sampling_interval) {}
    PerformanceRecorder(const PerformanceRecorder&) = delete;
    PerformanceRecorder& operator=(const PerformanceRecorder&) = delete;

    // 在工作线程启动前注册。超过 64 个生产者后共享溢出槽仍保留计数，
    // 但会增加竞争；注册本身只在初始化路径执行。
    [[nodiscard]] Producer RegisterProducer() noexcept {
        const auto index = next_slot_.fetch_add(1, std::memory_order_relaxed);
        if (index < kPerformanceProducerSlots)
            return Producer(this, static_cast<std::size_t>(index));
        overflow_slot_used_.store(true, std::memory_order_relaxed);
        return Producer(this, kPerformanceProducerSlots);
    }
    [[nodiscard]] PerformanceSnapshot Snapshot() const noexcept {
        return TakeSnapshot(false);
    }
    // 必须在停止并 join 所有 Producer 后调用；本函数不会主动暂停生产者。
    [[nodiscard]] PerformanceSnapshot SnapshotQuiescent() const noexcept {
        return TakeSnapshot(true);
    }

private:
    void Add(Shard& shard, std::atomic<std::uint64_t>& target,
             std::uint64_t amount) noexcept {
        if (amount == 0) return;
        if (&shard == &shards_[kPerformanceProducerSlots])
            AddSaturating(target, amount, shard.overflow);
        else
            AddSingleWriter(target, amount, shard.overflow);
    }
    void UpdateMaximumForSlot(std::atomic<std::uint64_t>& target,
                              std::uint64_t value, std::size_t slot) noexcept {
        if (slot == kPerformanceProducerSlots) {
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
        const auto count = (std::min<std::uint64_t>)(
            next_slot_.load(std::memory_order_relaxed), kPerformanceProducerSlots + 1);
        auto sum = [&result](std::uint64_t& destination, std::uint64_t value) {
            if (value > std::numeric_limits<std::uint64_t>::max() - destination) {
                destination = std::numeric_limits<std::uint64_t>::max();
                result.counter_overflow = true;
            } else destination += value;
        };
        for (std::uint64_t i = 0; i < count; ++i) {
            const auto& shard = shards_[static_cast<std::size_t>(i)];
            sum(result.operations, shard.operations.load(std::memory_order_relaxed));
            sum(result.bytes, shard.bytes.load(std::memory_order_relaxed));
            sum(result.failures, shard.failures.load(std::memory_order_relaxed));
            sum(result.submitted, shard.submitted.load(std::memory_order_relaxed));
            sum(result.started, shard.started.load(std::memory_order_relaxed));
            sum(result.completed, shard.completed.load(std::memory_order_relaxed));
            sum(result.queue_depth, shard.queue_depth.load(std::memory_order_relaxed));
            sum(result.in_flight, shard.in_flight.load(std::memory_order_relaxed));
            result.oldest_queue_age_ns = (std::max)(result.oldest_queue_age_ns,
                shard.oldest_queue_age_ns.load(std::memory_order_relaxed));
            sum(result.latency_eligible,
                shard.latency_eligible.load(std::memory_order_relaxed));
            sum(result.latency_samples,
                shard.latency_samples.load(std::memory_order_relaxed));
            sum(result.latency_total_ns,
                shard.latency_total_ns.load(std::memory_order_relaxed));
            result.latency_max_ns = (std::max)(result.latency_max_ns,
                shard.latency_max_ns.load(std::memory_order_relaxed));
            for (std::size_t b = 0; b < kPerformanceHistogramBuckets; ++b)
                sum(result.latency_buckets[b],
                    shard.latency_buckets[b].load(std::memory_order_relaxed));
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
        result.overflow_slot_used = overflow_slot_used_.load(std::memory_order_relaxed);
        return result;
    }

    std::array<Shard, kPerformanceProducerSlots + 1> shards_{};
    const std::uint32_t sampling_interval_;
    std::atomic<std::uint64_t> next_slot_{0};
    std::atomic<bool> overflow_slot_used_{false};
};

} // namespace infra::observability
