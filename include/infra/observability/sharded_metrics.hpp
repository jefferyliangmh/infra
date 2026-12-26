#pragma once
// ============================================================================
// 文件: include/infra/observability/sharded_metrics.hpp
// 模块: 通用分片指标基础原语
// 设计: 预注册 Producer；普通槽与无碰撞 Overflow 槽单写者 relaxed 更新；
//       只有多个 Producer 映射到同一 Overflow 槽时才使用 CAS。
// 约束: 句柄不可并发共享；所有注册必须在 Producer 开始更新前完成；
//       Reset 不提供；Snapshot 为弱一致逐项观测，不用于业务同步。
// ============================================================================
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <utility>

namespace infra::observability {

template <std::size_t ProducerSlots = 64, std::size_t OverflowSlots = 8>
class ShardedCounter final {
    static_assert(ProducerSlots > 0);
    static_assert(OverflowSlots > 0);
    struct alignas(64) Shard final {
        std::atomic<std::uint64_t> value{0};
        std::atomic<bool> overflow{false};
        // 仅 Overflow 槽使用：注册阶段统计写者数，注册完成后决定是否需要 CAS。
        std::atomic<std::uint32_t> overflow_producers{0};
        std::atomic<bool> shared_overflow{false};
    };
    static void AddSaturating(std::atomic<std::uint64_t>& target,
                              std::uint64_t amount,
                              std::atomic<bool>& overflow) noexcept {
        auto current = target.load(std::memory_order_relaxed);
        for (;;) {
            const bool saturated = amount > UINT64_MAX - current;
            const auto next = saturated ? UINT64_MAX : current + amount;
            if (target.compare_exchange_weak(current, next,
                    std::memory_order_relaxed, std::memory_order_relaxed)) {
                if (saturated) overflow.store(true, std::memory_order_relaxed);
                return;
            }
        }
    }
public:
    struct SnapshotType final {
        std::uint64_t value{0};
        bool overflow{false};
        bool weakly_consistent{true};
        bool shared_overflow_slot_used{false};
    };
    class Producer final {
    public:
        Producer() noexcept = default;
        Producer(const Producer&) = delete;
        Producer& operator=(const Producer&) = delete;
        Producer(Producer&& other) noexcept
            : owner_(std::exchange(other.owner_, nullptr)), slot_(other.slot_) {}
        Producer& operator=(Producer&& other) noexcept {
            if (this != &other) {
                owner_ = std::exchange(other.owner_, nullptr);
                slot_ = other.slot_;
            }
            return *this;
        }
        void Increment(std::uint64_t amount = 1) noexcept {
            if (!owner_ || amount == 0) return;
            auto& shard = owner_->shards_[slot_];
            if (slot_ >= ProducerSlots &&
                shard.shared_overflow.load(std::memory_order_relaxed)) {
                AddSaturating(shard.value, amount, shard.overflow);
            } else {
                const auto current = shard.value.load(std::memory_order_relaxed);
                const bool saturated = amount > UINT64_MAX - current;
                shard.value.store(saturated ? UINT64_MAX : current + amount,
                                  std::memory_order_relaxed);
                if (saturated) shard.overflow.store(true, std::memory_order_relaxed);
            }
        }
        [[nodiscard]] explicit operator bool() const noexcept { return owner_ != nullptr; }
    private:
        friend class ShardedCounter;
        Producer(ShardedCounter* owner, std::size_t slot) noexcept
            : owner_(owner), slot_(slot) {}
        ShardedCounter* owner_{nullptr};
        std::size_t slot_{0};
    };

    [[nodiscard]] Producer RegisterProducer() noexcept {
        const auto slot = next_slot_.fetch_add(1, std::memory_order_relaxed);
        if (slot < ProducerSlots) return Producer(this, static_cast<std::size_t>(slot));
        overflow_used_.store(true, std::memory_order_relaxed);
        const auto overflow_slot = ProducerSlots +
            static_cast<std::size_t>((slot - ProducerSlots) % OverflowSlots);
        auto& shard = shards_[overflow_slot];
        if (shard.overflow_producers.fetch_add(1, std::memory_order_relaxed) != 0)
            shard.shared_overflow.store(true, std::memory_order_relaxed);
        return Producer(this, overflow_slot);
    }
    [[nodiscard]] SnapshotType Snapshot() const noexcept {
        SnapshotType result;
        const auto registered = next_slot_.load(std::memory_order_relaxed);
        const auto normal_used = (std::min<std::uint64_t>)(registered, ProducerSlots);
        const auto overflow_used = registered > ProducerSlots
            ? (std::min<std::uint64_t>)(registered - ProducerSlots, OverflowSlots) : 0;
        const auto used = normal_used + overflow_used;
        for (std::uint64_t i = 0; i < used; ++i) {
            const auto& shard = shards_[static_cast<std::size_t>(i)];
            const auto value = shard.value.load(std::memory_order_relaxed);
            if (value > UINT64_MAX - result.value) {
                result.value = UINT64_MAX;
                result.overflow = true;
            } else result.value += value;
            result.overflow = result.overflow ||
                shard.overflow.load(std::memory_order_relaxed);
        }
        result.shared_overflow_slot_used = overflow_used_.load(std::memory_order_relaxed);
        return result;
    }
private:
    std::array<Shard, ProducerSlots + OverflowSlots> shards_{};
    std::atomic<std::uint64_t> next_slot_{0};
    std::atomic<bool> overflow_used_{false};
};

template <std::size_t ProducerSlots = 64, std::size_t BucketCount = 64,
          std::size_t OverflowSlots = 8>
class ShardedExponentialHistogram final {
    static_assert(ProducerSlots > 0);
    static_assert(BucketCount > 0 && BucketCount <= 64);
    static_assert(OverflowSlots > 0);
    struct alignas(64) Shard final {
        std::array<std::atomic<std::uint64_t>, BucketCount> buckets{};
        std::atomic<std::uint64_t> count{0};
        std::atomic<std::uint64_t> sum{0};
        std::atomic<bool> overflow{false};
        // 仅 Overflow 槽使用；同一分片有多个 Producer 时必须走 CAS。
        std::atomic<std::uint32_t> overflow_producers{0};
        std::atomic<bool> shared_overflow{false};
    };
    static void AddSaturating(std::atomic<std::uint64_t>& target,
                              std::uint64_t amount,
                              std::atomic<bool>& overflow) noexcept {
        auto current = target.load(std::memory_order_relaxed);
        for (;;) {
            const bool saturated = amount > UINT64_MAX - current;
            const auto next = saturated ? UINT64_MAX : current + amount;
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
        const bool saturated = amount > UINT64_MAX - current;
        target.store(saturated ? UINT64_MAX : current + amount,
                     std::memory_order_relaxed);
        if (saturated) overflow.store(true, std::memory_order_relaxed);
    }
    static constexpr std::size_t BucketFor(std::uint64_t value) noexcept {
        const auto index = value <= 1 ? 0U : std::bit_width(value) - 1U;
        return index < BucketCount ? index : BucketCount - 1;
    }
public:
    struct SnapshotType final {
        std::array<std::uint64_t, BucketCount> buckets{};
        std::uint64_t count{0};
        std::uint64_t sum{0};
        bool overflow{false};
        bool weakly_consistent{true};
        bool shared_overflow_slot_used{false};
    };
    class Producer final {
    public:
        Producer() noexcept = default;
        Producer(const Producer&) = delete;
        Producer& operator=(const Producer&) = delete;
        Producer(Producer&& other) noexcept
            : owner_(std::exchange(other.owner_, nullptr)), slot_(other.slot_) {}
        Producer& operator=(Producer&& other) noexcept {
            if (this != &other) {
                owner_ = std::exchange(other.owner_, nullptr);
                slot_ = other.slot_;
            }
            return *this;
        }
        void Observe(std::uint64_t value) noexcept {
            if (!owner_) return;
            auto& shard = owner_->shards_[slot_];
            const auto bucket = BucketFor(value);
            if (slot_ >= ProducerSlots &&
                shard.shared_overflow.load(std::memory_order_relaxed)) {
                AddSaturating(shard.buckets[bucket], 1, shard.overflow);
                AddSaturating(shard.count, 1, shard.overflow);
                AddSaturating(shard.sum, value, shard.overflow);
            } else {
                AddSingleWriter(shard.buckets[bucket], 1, shard.overflow);
                AddSingleWriter(shard.count, 1, shard.overflow);
                AddSingleWriter(shard.sum, value, shard.overflow);
            }
        }
        [[nodiscard]] explicit operator bool() const noexcept { return owner_ != nullptr; }
    private:
        friend class ShardedExponentialHistogram;
        Producer(ShardedExponentialHistogram* owner, std::size_t slot) noexcept
            : owner_(owner), slot_(slot) {}
        ShardedExponentialHistogram* owner_{nullptr};
        std::size_t slot_{0};
    };
    [[nodiscard]] Producer RegisterProducer() noexcept {
        const auto slot = next_slot_.fetch_add(1, std::memory_order_relaxed);
        if (slot < ProducerSlots) return Producer(this, static_cast<std::size_t>(slot));
        overflow_used_.store(true, std::memory_order_relaxed);
        const auto overflow_slot = ProducerSlots +
            static_cast<std::size_t>((slot - ProducerSlots) % OverflowSlots);
        auto& shard = shards_[overflow_slot];
        if (shard.overflow_producers.fetch_add(1, std::memory_order_relaxed) != 0)
            shard.shared_overflow.store(true, std::memory_order_relaxed);
        return Producer(this, overflow_slot);
    }
    [[nodiscard]] SnapshotType Snapshot() const noexcept {
        SnapshotType result;
        const auto registered = next_slot_.load(std::memory_order_relaxed);
        const auto normal_used = (std::min<std::uint64_t>)(registered, ProducerSlots);
        const auto overflow_used = registered > ProducerSlots
            ? (std::min<std::uint64_t>)(registered - ProducerSlots, OverflowSlots) : 0;
        const auto used = normal_used + overflow_used;
        auto merge = [&result](std::uint64_t& dst, std::uint64_t value) {
            if (value > UINT64_MAX - dst) {
                dst = UINT64_MAX;
                result.overflow = true;
            } else dst += value;
        };
        for (std::uint64_t i = 0; i < used; ++i) {
            const auto& shard = shards_[static_cast<std::size_t>(i)];
            for (std::size_t b = 0; b < BucketCount; ++b)
                merge(result.buckets[b], shard.buckets[b].load(std::memory_order_relaxed));
            merge(result.count, shard.count.load(std::memory_order_relaxed));
            merge(result.sum, shard.sum.load(std::memory_order_relaxed));
            result.overflow = result.overflow ||
                shard.overflow.load(std::memory_order_relaxed);
        }
        result.shared_overflow_slot_used = overflow_used_.load(std::memory_order_relaxed);
        return result;
    }
    [[nodiscard]] static constexpr std::uint64_t BucketUpperBound(
        std::size_t bucket) noexcept {
        if (bucket >= BucketCount || bucket + 1 == BucketCount) return UINT64_MAX;
        if (bucket == 63) return UINT64_MAX;
        return (std::uint64_t{1} << (bucket + 1)) - 1;
    }
private:
    std::array<Shard, ProducerSlots + OverflowSlots> shards_{};
    std::atomic<std::uint64_t> next_slot_{0};
    std::atomic<bool> overflow_used_{false};
};

} // namespace infra::observability
