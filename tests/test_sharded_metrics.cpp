#include "infra/observability/sharded_metrics.hpp"
#include <cstdint>
#include <iostream>
#include <limits>
#include <thread>
#include <vector>
#define CHECK_SHARDED(x) do { if (!(x)) { std::cerr << "check failed: " #x << " at " << __LINE__ << '\n'; return 1; } } while (false)
int main() {
    using infra::observability::ShardedCounter;
    using infra::observability::ShardedExponentialHistogram;
    {
        ShardedCounter<2> counter;
        auto a = counter.RegisterProducer();
        auto b = counter.RegisterProducer();
        a.Increment(4); b.Increment(7);
        CHECK_SHARDED(counter.Snapshot().value == 11);
    }
    {
        ShardedCounter<1> counter;
        auto a = counter.RegisterProducer();
        auto b = counter.RegisterProducer();
        std::thread x([p = std::move(a)]() mutable { for (int i=0;i<10000;++i) p.Increment(); });
        std::thread y([p = std::move(b)]() mutable { for (int i=0;i<10000;++i) p.Increment(); });
        x.join(); y.join();
        const auto s = counter.Snapshot();
        CHECK_SHARDED(s.value == 20000 && s.shared_overflow_slot_used && !s.overflow);
    }
    {
        ShardedExponentialHistogram<2> histogram;
        auto p = histogram.RegisterProducer();
        p.Observe(0); p.Observe(1); p.Observe(2); p.Observe(7); p.Observe(UINT64_MAX);
        const auto s = histogram.Snapshot();
        CHECK_SHARDED(s.count == 5 && s.sum == UINT64_MAX);
        CHECK_SHARDED(s.buckets[0] == 2 && s.buckets[1] == 3);
        CHECK_SHARDED(s.overflow); // sum 超过 uint64_t，必须饱和并显式标记
    }
    {
        ShardedExponentialHistogram<1,64> histogram;
        auto p = histogram.RegisterProducer();
        p.Observe(UINT64_MAX);
        const auto s = histogram.Snapshot();
        CHECK_SHARDED(s.count == 1 && s.buckets[63] == 1);
        constexpr auto last_bucket_upper =
            ShardedExponentialHistogram<1,64>::BucketUpperBound(63);
        CHECK_SHARDED(last_bucket_upper == UINT64_MAX);
    }
    std::cout << "infra_sharded_metrics_tests: PASS\n";
    return 0;
}
