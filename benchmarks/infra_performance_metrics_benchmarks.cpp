#include "infra/observability/performance.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <barrier>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <memory>
#include <numeric>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {
using Clock = std::chrono::steady_clock;
constexpr std::uint64_t kOperationsPerThread = 1000000;
constexpr std::size_t kThreadCount = 4;
constexpr std::size_t kRepeats = 7;
std::atomic<std::uint64_t> g_sink{0};

struct Mode final {
    std::string_view name;
    std::uint32_t sampling_interval;
    bool enabled;
};

double Median(std::vector<double> values) {
    std::sort(values.begin(), values.end());
    const auto middle = values.size() / 2;
    return values.size() % 2 ? values[middle]
        : (values[middle - 1] + values[middle]) / 2.0;
}

double Mad(const std::vector<double>& values) {
    const auto median = Median(values);
    std::vector<double> deviations;
    deviations.reserve(values.size());
    for (const auto value : values)
        deviations.push_back(std::abs(value - median));
    return Median(std::move(deviations));
}

double CoefficientOfVariationPct(const std::vector<double>& values) {
    const auto mean = std::accumulate(values.begin(), values.end(), 0.0) /
        static_cast<double>(values.size());
    if (mean == 0) return 0;
    double squared_deviation = 0;
    for (const auto value : values) {
        const auto delta = value - mean;
        squared_deviation += delta * delta;
    }
    return std::sqrt(squared_deviation / static_cast<double>(values.size())) /
        mean * 100.0;
}

// 所有模式执行完全相同的确定性业务工作量。计时只覆盖 worker 工作窗口；
// recorder/producer 注册、线程创建、join、结果消费和静止快照均在窗口外。
double RunOne(const Mode& mode) {
    infra::observability::PerformanceRecorder recorder(mode.sampling_interval);
    std::vector<infra::observability::PerformanceRecorder::Producer> producers;
    producers.reserve(kThreadCount);
    for (std::size_t i = 0; i < kThreadCount; ++i)
        producers.push_back(recorder.RegisterProducer());

    std::array<std::uint64_t, kThreadCount> results{};
    std::barrier gate(static_cast<std::ptrdiff_t>(kThreadCount + 1));
    std::vector<std::thread> workers;
    workers.reserve(kThreadCount);
    for (std::size_t thread_id = 0; thread_id < kThreadCount; ++thread_id) {
        workers.emplace_back(
            [p = std::move(producers[thread_id]), &gate, &results,
             thread_id, mode]() mutable {
                gate.arrive_and_wait();
                std::uint64_t local = thread_id + 1;
                for (std::uint64_t i = 0; i < kOperationsPerThread; ++i) {
                    if (mode.enabled) {
                        auto timer = p.Measure();
                        local = local * 6364136223846793005ULL + i + 1;
                        p.RecordOperation(64);
                    } else {
                        local = local * 6364136223846793005ULL + i + 1;
                    }
                }
                results[thread_id] = local;
                gate.arrive_and_wait();
            });
    }

    const auto start = Clock::now();
    gate.arrive_and_wait();
    gate.arrive_and_wait();
    const auto stop = Clock::now();
    for (auto& worker : workers) worker.join();

    std::uint64_t combined = 0;
    for (const auto value : results) combined ^= value;
    g_sink.fetch_xor(combined, std::memory_order_relaxed);
    (void)recorder.SnapshotQuiescent();

    const auto elapsed_ns =
        std::chrono::duration<double, std::nano>(stop - start).count();
    return elapsed_ns /
        static_cast<double>(kOperationsPerThread * kThreadCount);
}


// 补充测量：扩展性、注册和快照。初始化/线程创建均排除在热路径计时之外。
constexpr std::uint64_t kScalingOperationsPerThread = 250000;
constexpr std::size_t kAuxRepeats = 5;

void PrintDistribution(std::string_view name, std::size_t threads,
                       const std::vector<double>& samples) {
    std::cerr << name << ',' << threads << ',' << samples.size() << ','
              << std::fixed << std::setprecision(2) << Median(samples) << ','
              << Mad(samples) << ',' << CoefficientOfVariationPct(samples)
              << '\n';
}

double RunCounterScaling(std::size_t thread_count, bool force_overflow) {
    infra::observability::PerformanceRecorder recorder(0);
    // 预先占满 64 个普通槽；随后注册的 worker Producer 必须全部使用共享溢出槽。
    // 预留句柄和 worker 注册均在计时窗口外，且不与 worker 并发注册。
    std::vector<infra::observability::PerformanceRecorder::Producer> reservations;
    if (force_overflow) {
        reservations.reserve(infra::observability::kPerformanceProducerSlots);
        for (std::size_t i = 0;
             i < infra::observability::kPerformanceProducerSlots; ++i)
            reservations.push_back(recorder.RegisterProducer());
    }

    std::vector<infra::observability::PerformanceRecorder::Producer> producers;
    producers.reserve(thread_count);
    for (std::size_t i = 0; i < thread_count; ++i)
        producers.push_back(recorder.RegisterProducer());

    std::barrier gate(static_cast<std::ptrdiff_t>(thread_count + 1));
    std::vector<std::thread> workers;
    workers.reserve(thread_count);
    for (std::size_t i = 0; i < thread_count; ++i) {
        workers.emplace_back([producer = std::move(producers[i]), &gate]() mutable {
            gate.arrive_and_wait();
            for (std::uint64_t n = 0; n < kScalingOperationsPerThread; ++n)
                producer.RecordOperation(64);
            gate.arrive_and_wait();
        });
    }
    const auto begin = Clock::now();
    gate.arrive_and_wait();
    gate.arrive_and_wait();
    const auto end = Clock::now();
    for (auto& worker : workers) worker.join();

    const auto snapshot = recorder.SnapshotQuiescent();
    const auto expected = thread_count * kScalingOperationsPerThread;
    const bool correct_count = snapshot.operations == expected;
    const bool correct_slot = snapshot.overflow_slot_used == force_overflow;
    g_sink.fetch_xor(snapshot.operations, std::memory_order_relaxed);
    if (!correct_count || !correct_slot) {
        std::cerr << "counter benchmark validation failed: expected_operations="
                  << expected << ",actual_operations=" << snapshot.operations
                  << ",expected_overflow=" << force_overflow
                  << ",actual_overflow=" << snapshot.overflow_slot_used << '\n';
        return 0.0;
    }
    return std::chrono::duration<double, std::nano>(end - begin).count() /
        static_cast<double>(expected);
}

void RunAuxiliaryBenchmarks() {
    std::cerr << "aux_metric,dimension_count,repeats,median_ns,mad_ns,cv_pct\n";

    // 正常路径与共享溢出路径成对比较；所有 Producer 在计时前注册完成。
    for (const auto thread_count : {1U, 2U, 4U, 8U, 16U, 32U}) {
        std::vector<double> dedicated_samples;
        std::vector<double> overflow_samples;
        dedicated_samples.reserve(kAuxRepeats);
        overflow_samples.reserve(kAuxRepeats);
        for (std::size_t repeat = 0; repeat < kAuxRepeats; ++repeat) {
            dedicated_samples.push_back(RunCounterScaling(thread_count, false));
            overflow_samples.push_back(RunCounterScaling(thread_count, true));
        }
        PrintDistribution("counter_dedicated_scaling", thread_count, dedicated_samples);
        PrintDistribution("counter_overflow_striped", thread_count, overflow_samples);
    }

    // 注册成本：计时仅覆盖 RegisterProducer；65 个句柄中的第 65 个进入共享溢出槽。
    for (const auto producer_count : {1U, 4U, 16U, 64U, 65U}) {
        std::vector<double> samples;
        samples.reserve(kAuxRepeats);
        for (std::size_t repeat = 0; repeat < kAuxRepeats; ++repeat) {
            auto recorder = std::make_unique<infra::observability::PerformanceRecorder>(0);
            const auto begin = Clock::now();
            for (std::size_t i = 0; i < producer_count; ++i) {
                auto producer = recorder->RegisterProducer();
                (void)producer;
            }
            const auto end = Clock::now();
            samples.push_back(std::chrono::duration<double, std::nano>(
                end - begin).count() / static_cast<double>(producer_count));
        }
        PrintDistribution("registration_per_producer", producer_count, samples);
    }

    // 快照成本：无并发写者；同时输出实时弱一致 Snapshot 与静止 Snapshot 的成本。
    for (const auto producer_count : {1U, 4U, 16U, 64U, 65U}) {
        auto recorder = std::make_unique<infra::observability::PerformanceRecorder>(0);
        std::vector<infra::observability::PerformanceRecorder::Producer> producers;
        producers.reserve(producer_count);
        for (std::size_t i = 0; i < producer_count; ++i) {
            producers.push_back(recorder->RegisterProducer());
            producers.back().RecordOperation(64);
        }
        constexpr std::size_t kSnapshotIterations = 500;
        std::vector<double> weak_samples;
        std::vector<double> quiet_samples;
        weak_samples.reserve(kAuxRepeats);
        quiet_samples.reserve(kAuxRepeats);
        for (std::size_t repeat = 0; repeat < kAuxRepeats; ++repeat) {
            std::uint64_t consumed = 0;
            auto begin = Clock::now();
            for (std::size_t i = 0; i < kSnapshotIterations; ++i) {
                const auto snapshot = recorder->Snapshot();
                consumed ^= snapshot.operations;
            }
            auto end = Clock::now();
            g_sink.fetch_xor(consumed, std::memory_order_relaxed);
            weak_samples.push_back(std::chrono::duration<double, std::nano>(
                end - begin).count() / kSnapshotIterations);

            consumed = 0;
            begin = Clock::now();
            for (std::size_t i = 0; i < kSnapshotIterations; ++i) {
                const auto snapshot = recorder->SnapshotQuiescent();
                consumed ^= snapshot.operations;
            }
            end = Clock::now();
            g_sink.fetch_xor(consumed, std::memory_order_relaxed);
            quiet_samples.push_back(std::chrono::duration<double, std::nano>(
                end - begin).count() / kSnapshotIterations);
        }
        PrintDistribution("snapshot_weak", producer_count, weak_samples);
        PrintDistribution("snapshot_quiescent", producer_count, quiet_samples);
    }
}

} // namespace

int main() {
    RunAuxiliaryBenchmarks();
    // 报告当前编译器/ABI 的实际对象尺寸，不以字段估算代替实测。
    std::cerr << "sizeof_performance_recorder_bytes="
              << sizeof(infra::observability::PerformanceRecorder)
              << ",sizeof_performance_producer_bytes="
              << sizeof(infra::observability::PerformanceRecorder::Producer)
              << ",sizeof_steady_stopwatch_bytes="
              << sizeof(infra::observability::SteadyStopwatch) << '\n';

    const std::array<Mode, 4> modes{{
        {"disabled", 0, false},
        {"counters_only", 0, true},
        {"sample_1_64", 64, true},
        {"sample_1_1", 1, true}
    }};
    std::array<std::vector<double>, modes.size()> samples;

    // 每种模式先预热一次；预热结果不计入统计。
    for (const auto& mode : modes) (void)RunOne(mode);

    // 轮换模式执行顺序，降低固定顺序带来的 CPU 频率、温度和调度偏差。
    for (std::size_t repeat = 0; repeat < kRepeats; ++repeat) {
        for (std::size_t offset = 0; offset < modes.size(); ++offset) {
            const auto index = (repeat + offset) % modes.size();
            samples[index].push_back(RunOne(modes[index]));
        }
    }

    const auto disabled_median = Median(samples[0]);
    const auto counters_median = Median(samples[1]);
    std::cout << "mode,threads,ops_per_thread,repeats,median_ns_per_op,"
                 "mad_ns_per_op,cv_pct,overhead_vs_disabled_pct,"
                 "incremental_sampling_vs_counters_pct\n";
    for (std::size_t i = 0; i < modes.size(); ++i) {
        const auto median = Median(samples[i]);
        const auto overhead = disabled_median == 0 ? 0.0
            : (median / disabled_median - 1.0) * 100.0;
        const auto sampling_overhead = counters_median == 0 ? 0.0
            : (median / counters_median - 1.0) * 100.0;
        std::cout << modes[i].name << ',' << kThreadCount << ','
                  << kOperationsPerThread << ',' << kRepeats << ','
                  << std::fixed << std::setprecision(2) << median << ','
                  << Mad(samples[i]) << ','
                  << CoefficientOfVariationPct(samples[i]) << ','
                  << overhead << ',' << sampling_overhead << '\n';
    }
    return 0;
}
