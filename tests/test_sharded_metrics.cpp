#include "infra/observability/sharded_metrics.hpp"

#include <cstdint>
#include <iostream>
#include <limits>
#include <thread>
#include <vector>
#include <utility>

#define CHECK_SHARDED(...) do { \
    if (!(__VA_ARGS__)) { \
        std::cerr << "check failed: " #__VA_ARGS__ " at " << __LINE__ << '\n'; \
        return 1; \
    } \
} while (false)

int main() {
    using infra::observability::ShardedCounter;
    using infra::observability::ShardedExponentialHistogram;
    constexpr auto kMax = std::numeric_limits<std::uint64_t>::max();

    // 每个 Producer 独占普通槽时，快照应汇总各槽计数。
    {
        ShardedCounter<2> counter;
        auto first = counter.RegisterProducer();
        auto second = counter.RegisterProducer();
        auto moved = std::move(first);
        CHECK_SHARDED(static_cast<bool>(moved));
        moved.Increment(4);
        second.Increment(7);
        const auto snapshot = counter.Snapshot();
        CHECK_SHARDED(snapshot.value == 11);
        CHECK_SHARDED(!snapshot.overflow);
        CHECK_SHARDED(!snapshot.shared_overflow_slot_used);
    }

    // 超额 Producer 进入共享 CAS 槽；并发更新不能丢失。
    {
        ShardedCounter<1, 1> counter;
        auto first = counter.RegisterProducer();
        auto second = counter.RegisterProducer();
        std::thread a([producer = std::move(first)]() mutable {
            for (int i = 0; i < 10000; ++i) producer.Increment();
        });
        std::thread b([producer = std::move(second)]() mutable {
            for (int i = 0; i < 10000; ++i) producer.Increment();
        });
        a.join();
        b.join();
        const auto snapshot = counter.Snapshot();
        CHECK_SHARDED(snapshot.value == 20000);
        CHECK_SHARDED(snapshot.shared_overflow_slot_used);
        CHECK_SHARDED(!snapshot.overflow);
    }

    // 超额 Producer 轮转到多个有界溢出分片；超过分片数后才发生同片竞争。
    {
        ShardedCounter<1, 4> counter;
        constexpr int kWorkers = 12;
        std::vector<std::thread> workers;
        workers.reserve(kWorkers);
        for (int worker = 0; worker < kWorkers; ++worker) {
            auto producer = counter.RegisterProducer();
            workers.emplace_back([producer = std::move(producer)]() mutable {
                for (int i = 0; i < 10000; ++i) producer.Increment();
            });
        }
        for (auto& worker : workers) worker.join();
        const auto snapshot = counter.Snapshot();
        CHECK_SHARDED(snapshot.value == 120000);
        CHECK_SHARDED(snapshot.shared_overflow_slot_used);
        CHECK_SHARDED(!snapshot.overflow);
    }

    // Histogram 的超额 Producer 同样轮转到多个 Overflow 分片。
    {
        ShardedExponentialHistogram<1, 4, 4> histogram;
        constexpr int kWorkers = 12;
        std::vector<std::thread> workers;
        workers.reserve(kWorkers);
        for (int worker = 0; worker < kWorkers; ++worker) {
            auto producer = histogram.RegisterProducer();
            workers.emplace_back([producer = std::move(producer)]() mutable {
                for (int i = 0; i < 1000; ++i) producer.Observe(7);
            });
        }
        for (auto& worker : workers) worker.join();
        const auto snapshot = histogram.Snapshot();
        CHECK_SHARDED(snapshot.count == 12000);
        CHECK_SHARDED(snapshot.sum == 84000);
        CHECK_SHARDED(snapshot.buckets[2] == 12000);
        CHECK_SHARDED(snapshot.shared_overflow_slot_used);
        CHECK_SHARDED(!snapshot.overflow);
    }

    // 第二个模板参数才是桶数；两个桶时所有 >= 2 的样本进入末桶。
    {
        ShardedExponentialHistogram<2, 2> histogram;
        auto producer = histogram.RegisterProducer();
        producer.Observe(0);
        producer.Observe(1);
        producer.Observe(2);
        producer.Observe(7);
        producer.Observe(kMax);
        const auto snapshot = histogram.Snapshot();
        CHECK_SHARDED(snapshot.count == 5);
        CHECK_SHARDED(snapshot.sum == kMax);
        CHECK_SHARDED(snapshot.buckets[0] == 2);
        CHECK_SHARDED(snapshot.buckets[1] == 3);
        CHECK_SHARDED(snapshot.overflow); // 总和饱和必须显式标记。
    }

    // BucketCount=1 时所有样本归入唯一桶，边界上界为 UINT64_MAX。
    {
        ShardedExponentialHistogram<1, 1> histogram;
        auto producer = histogram.RegisterProducer();
        producer.Observe(0);
        producer.Observe(1);
        producer.Observe(2);
        producer.Observe(kMax);
        const auto snapshot = histogram.Snapshot();
        CHECK_SHARDED(snapshot.count == 4);
        CHECK_SHARDED(snapshot.buckets[0] == 4);
        CHECK_SHARDED((ShardedExponentialHistogram<1, 1>::BucketUpperBound(0) == kMax));
    }

    // 64 桶的指数边界：0/1、2/3、4..7、8..15，最高桶覆盖高位区间。
    {
        using Histogram = ShardedExponentialHistogram<1, 64>;
        Histogram histogram;
        auto producer = histogram.RegisterProducer();
        producer.Observe(0);
        producer.Observe(1);
        producer.Observe(2);
        producer.Observe(3);
        producer.Observe(4);
        producer.Observe(7);
        producer.Observe(8);
        producer.Observe(kMax);
        const auto snapshot = histogram.Snapshot();
        CHECK_SHARDED(snapshot.count == 8);
        CHECK_SHARDED(snapshot.buckets[0] == 2);
        CHECK_SHARDED(snapshot.buckets[1] == 2);
        CHECK_SHARDED(snapshot.buckets[2] == 2);
        CHECK_SHARDED(snapshot.buckets[3] == 1);
        CHECK_SHARDED(snapshot.buckets[63] == 1);
        CHECK_SHARDED(Histogram::BucketUpperBound(0) == 1);
        CHECK_SHARDED(Histogram::BucketUpperBound(1) == 3);
        CHECK_SHARDED(Histogram::BucketUpperBound(62) == (std::uint64_t{1} << 63) - 1);
        CHECK_SHARDED(Histogram::BucketUpperBound(63) == kMax);
    }

    // 直方图超额 Producer 共用 CAS 槽，桶计数、样本数与总和均应准确。
    {
        ShardedExponentialHistogram<1, 2, 1> histogram;
        auto first = histogram.RegisterProducer();
        auto second = histogram.RegisterProducer();
        std::thread a([producer = std::move(first)]() mutable {
            for (int i = 0; i < 5000; ++i) producer.Observe(2);
        });
        std::thread b([producer = std::move(second)]() mutable {
            for (int i = 0; i < 5000; ++i) producer.Observe(2);
        });
        a.join();
        b.join();
        const auto snapshot = histogram.Snapshot();
        CHECK_SHARDED(snapshot.count == 10000);
        CHECK_SHARDED(snapshot.sum == 20000);
        CHECK_SHARDED(snapshot.buckets[0] == 0);
        CHECK_SHARDED(snapshot.buckets[1] == 10000);
        CHECK_SHARDED(snapshot.shared_overflow_slot_used);
        CHECK_SHARDED(!snapshot.overflow);
    }

    std::cout << "infra_sharded_metrics_tests: PASS\n";
    return 0;
}
