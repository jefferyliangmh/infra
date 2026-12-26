#include "infra/observability/performance.hpp"
#include "infra/observability/stopwatch.hpp"

#include <array>
#include <atomic>
#include <cstdint>
#include <iostream>
#include <limits>
#include <thread>
#include <utility>
#include <vector>

#define CHECK_PERF(expr) do { if (!(expr)) { \
    std::cerr << "performance metrics check failed: " #expr << " at " \
              << __FILE__ << ':' << __LINE__ << '\n'; return 1; } } while (false)

int main() {
    using infra::observability::PerformanceRecorder;
    {
        infra::observability::SteadyStopwatch timer(false);
        CHECK_PERF(!timer.Running() && timer.ElapsedNanoseconds() == 0);
        timer.Start();
        CHECK_PERF(timer.Running());
        auto moved_timer = std::move(timer);
        CHECK_PERF(!timer.Running() && moved_timer.Running());
        (void)moved_timer.Stop();
        CHECK_PERF(!moved_timer.Running());
    }
    {
        PerformanceRecorder recorder(1);
        auto abandoned = recorder.RegisterProducer();
        auto producer = recorder.RegisterProducer();
        producer = std::move(abandoned);
        CHECK_PERF(!abandoned && static_cast<bool>(producer));
        producer.RecordOperation(128);
        producer.RecordOperation(64, false);
        producer.RecordSubmitted();
        producer.RecordStarted();
        producer.RecordCompleted();
        producer.SetQueueState(3, 2, 900);
        CHECK_PERF(producer.RecordStageDuration(3, 10));
        CHECK_PERF(producer.RecordStageDuration(3, 20));
        CHECK_PERF(!producer.RecordStageDuration(infra::observability::kPerformanceStageSlots, 1));
        producer.RecordLatency(1);
        producer.RecordLatency(2);
        producer.RecordLatency(7);
        const auto weak = recorder.Snapshot();
        CHECK_PERF(weak.weakly_consistent);
        std::uint64_t percentile = 0;
        CHECK_PERF(!weak.PercentileUpperBoundNs(50, percentile));
        const auto final = recorder.SnapshotQuiescent();
        CHECK_PERF(!final.weakly_consistent && final.quiescent_snapshot);
        CHECK_PERF(final.operations == 2 && final.bytes == 192 && final.failures == 1);
        CHECK_PERF(final.submitted == 1 && final.started == 1 && final.completed == 1);
        CHECK_PERF(final.queue_depth == 3 && final.in_flight == 2);
        CHECK_PERF(final.oldest_queue_age_ns == 900);
        CHECK_PERF(final.stage_calls[3] == 2);
        CHECK_PERF(final.stage_total_ns[3] == 30 && final.stage_max_ns[3] == 20);
        CHECK_PERF(final.latency_eligible == 3 && final.latency_samples == 3);
        CHECK_PERF(final.SamplingRatioAvailable() && final.SamplingRatio() == 1.0);
        CHECK_PERF(final.PercentileUpperBoundNs(50, percentile));
        CHECK_PERF(percentile == 3);
    }
    {
        PerformanceRecorder recorder(1);
        auto producer = recorder.RegisterProducer();
        { auto timer = producer.Measure(); }
        const auto final = recorder.SnapshotQuiescent();
        CHECK_PERF(final.latency_eligible == 1 && final.latency_samples == 1);
        CHECK_PERF(final.latency_total_ns >= final.latency_max_ns);
    }
    {
        PerformanceRecorder recorder(64);
        auto producer = recorder.RegisterProducer();
        for (std::uint64_t i = 0; i < 128; ++i) producer.RecordLatency(i);
        const auto final = recorder.SnapshotQuiescent();
        CHECK_PERF(final.latency_eligible == 128 && final.latency_samples == 2);
        CHECK_PERF(final.sampling_interval == 64);
        CHECK_PERF(final.SamplingRatioAvailable());
    }
    {
        PerformanceRecorder recorder(0);
        auto producer = recorder.RegisterProducer();
        for (int i = 0; i < 100; ++i) {
            producer.RecordLatency(10);
            auto timer = producer.Measure();
        }
        const auto final = recorder.SnapshotQuiescent();
        CHECK_PERF(final.latency_eligible == 200);
        CHECK_PERF(final.latency_samples == 0);
        CHECK_PERF(final.SamplingRatioAvailable());
        CHECK_PERF(final.SamplingRatio() == 0.0);
        std::uint64_t percentile = 0;
        CHECK_PERF(!final.PercentileUpperBoundNs(99, percentile));
    }
    {
        constexpr std::uint64_t per_thread = 12000;
        PerformanceRecorder recorder(1);
        std::vector<PerformanceRecorder::Producer> producers;
        for (int i = 0; i < 4; ++i) producers.push_back(recorder.RegisterProducer());
        std::vector<std::thread> workers;
        for (auto& producer : producers) {
            workers.emplace_back([p = std::move(producer)]() mutable {
                for (std::uint64_t i = 0; i < per_thread; ++i) {
                    p.RecordOperation(8);
                    p.RecordLatency(i % 1000);
                }
            });
        }
        for (auto& worker : workers) worker.join();
        const auto final = recorder.SnapshotQuiescent();
        CHECK_PERF(final.operations == 4 * per_thread);
        CHECK_PERF(final.bytes == 4 * per_thread * 8);
        CHECK_PERF(final.latency_samples == 4 * per_thread);
        CHECK_PERF(final.latency_eligible == final.latency_samples);
    }
    {
        // 超过独立槽位后使用共享溢出槽；CAS 更新保证多个 overflow producer 不丢计数。
        PerformanceRecorder recorder(1);
        std::vector<PerformanceRecorder::Producer> producers;
        for (std::size_t i = 0; i < 66; ++i) producers.push_back(recorder.RegisterProducer());
        std::vector<std::thread> workers;
        for (std::size_t i = 64; i < producers.size(); ++i) {
            workers.emplace_back([p = std::move(producers[i])]() mutable {
                for (int n = 0; n < 5000; ++n) {
                    p.RecordOperation();
                    p.RecordLatency(100);
                    (void)p.RecordStageDuration(1, 100);
                }
            });
        }
        for (auto& worker : workers) worker.join();
        const auto final = recorder.SnapshotQuiescent();
        CHECK_PERF(final.operations == 10000);
        CHECK_PERF(final.latency_eligible == 10000 && final.latency_samples == 10000);
        CHECK_PERF(final.latency_total_ns == 1000000 && final.latency_buckets[6] == 10000);
        CHECK_PERF(final.stage_calls[1] == 10000);
        CHECK_PERF(final.stage_total_ns[1] == 1000000 && final.stage_max_ns[1] == 100);
        CHECK_PERF(final.overflow_slot_used);
        CHECK_PERF(!final.counter_overflow);
    }
    std::cout << "infra_performance_metrics_tests: PASS\n";
    return 0;
}
