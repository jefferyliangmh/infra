#include "infra/time/timer_service.hpp"
#include "infra/time/timing_wheel.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <functional>
#include <iostream>
#include <queue>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {
using Clock = std::chrono::steady_clock;

struct ManualClock {
    using duration = std::chrono::nanoseconds;
    using rep = duration::rep;
    using period = duration::period;
    using time_point = std::chrono::time_point<ManualClock, duration>;
    static constexpr bool is_steady = true;
    static time_point now() noexcept { return time_point{}; }
};

bool ParsePositive(std::string_view input, std::size_t* value) {
    if (value == nullptr || input.empty()) return false;
    std::size_t parsed = 0;
    const auto [end, error] =
        std::from_chars(input.data(), input.data() + input.size(), parsed);
    if (error != std::errc{} || end != input.data() + input.size() || parsed == 0)
        return false;
    *value = parsed;
    return true;
}

std::uint64_t Mix(std::uint64_t value) {
    value ^= value >> 30;
    value *= 0xbf58476d1ce4e5b9ull;
    value ^= value >> 27;
    value *= 0x94d049bb133111ebull;
    value ^= value >> 31;
    return value;
}

void BenchmarkWheel(std::size_t operations) {
    using Wheel = infra::time::TimingWheel<ManualClock>;
    Wheel::Options options;
    options.tick = std::chrono::microseconds(1);
    Wheel wheel(std::move(options), ManualClock::time_point{});
    std::vector<Wheel::Timer> timers(operations);
    std::vector<std::uint64_t> deadlines(operations);
    for (std::size_t i = 0; i < operations; ++i) {
        timers[i] = wheel.CreateTimer();
        deadlines[i] = Mix(i + 1) % (operations * 4 + 1);
    }

    const auto arm_begin = Clock::now();
    for (std::size_t i = 0; i < operations; ++i) {
        const auto deadline = deadlines[i];
        auto status = timers[i].ArmAt(
            ManualClock::time_point{std::chrono::microseconds(deadline)}, [] {});
        if (!status) throw std::runtime_error(status.error().ToString());
    }
    const auto arm_elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                 Clock::now() - arm_begin)
                                 .count();

    std::size_t cancelled = 0;
    const auto cancel_begin = Clock::now();
    for (std::size_t i = 0; i < operations; i += 2) {
        timers[i].Cancel();
        ++cancelled;
    }
    const auto cancel_elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                    Clock::now() - cancel_begin)
                                    .count();

    std::uint64_t checksum = 0;
    std::size_t fired = 0;
    for (std::size_t i = 1; i < operations; i += 2) {
        const auto deadline = deadlines[i];
        auto status = timers[i].ArmAt(
            ManualClock::time_point{std::chrono::microseconds(deadline)},
            [&, deadline] {
                checksum += deadline;
                ++fired;
            });
        if (!status) throw std::runtime_error(status.error().ToString());
    }
    const auto fire_begin = Clock::now();
    wheel.AdvanceTo(ManualClock::time_point{std::chrono::microseconds(operations * 4 + 1)});
    const auto fire_elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                  Clock::now() - fire_begin)
                                  .count();
    if (fired != operations / 2 || wheel.Size() != 0)
        throw std::runtime_error("timing wheel benchmark invariant failed");

    const auto arm_rate = arm_elapsed == 0 ? 0.0
                                           : static_cast<double>(operations) * 1.0e9 /
                                                 static_cast<double>(arm_elapsed);
    const auto cancel_rate = cancel_elapsed == 0 ? 0.0
                                                 : static_cast<double>(cancelled) * 1.0e9 /
                                                       static_cast<double>(cancel_elapsed);
    const auto fire_rate = fire_elapsed == 0 ? 0.0
                                             : static_cast<double>(fired) * 1.0e9 /
                                                   static_cast<double>(fire_elapsed);
    std::cout << "wheel_arm,1," << operations << ',' << arm_elapsed << ',' << arm_rate
              << ',' << wheel.FailureCount() << ",hierarchical\n";
    std::cout << "wheel_cancel,1," << cancelled << ',' << cancel_elapsed << ','
              << cancel_rate << ',' << cancelled << ",hierarchical\n";
    std::cout << "wheel_expire,1," << fired << ',' << fire_elapsed << ',' << fire_rate
              << ',' << checksum << ",hierarchical\n";
}

void BenchmarkHeap(std::size_t operations) {
    struct Item {
        std::uint64_t deadline;
        std::uint64_t index;
        bool operator>(const Item& other) const {
            if (deadline != other.deadline) return deadline > other.deadline;
            return index > other.index;
        }
    };
    std::vector<std::uint64_t> deadlines(operations);
    std::priority_queue<Item, std::vector<Item>, std::greater<>> heap;
    const auto arm_begin = Clock::now();
    for (std::size_t i = 0; i < operations; ++i) {
        deadlines[i] = Mix(i + 1) % (operations * 4 + 1);
        heap.push(Item{deadlines[i], i});
    }
    const auto arm_elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                 Clock::now() - arm_begin)
                                 .count();
    std::vector<char> dead(operations, 0);
    const auto cancel_begin = Clock::now();
    std::size_t cancelled = 0;
    for (std::size_t i = 0; i < operations; i += 2) {
        dead[i] = 1;
        ++cancelled;
    }
    const auto cancel_elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                    Clock::now() - cancel_begin)
                                    .count();
    std::uint64_t checksum = 0;
    std::size_t fired = 0;
    const auto fire_begin = Clock::now();
    while (!heap.empty()) {
        const auto item = heap.top();
        heap.pop();
        if (dead[item.index]) continue;
        checksum += item.deadline;
        ++fired;
    }
    const auto fire_elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                  Clock::now() - fire_begin)
                                  .count();
    if (fired != operations / 2)
        throw std::runtime_error("heap benchmark invariant failed");
    const auto arm_rate = arm_elapsed == 0 ? 0.0
                                           : static_cast<double>(operations) * 1.0e9 /
                                                 static_cast<double>(arm_elapsed);
    const auto cancel_rate = cancel_elapsed == 0 ? 0.0
                                                 : static_cast<double>(cancelled) * 1.0e9 /
                                                       static_cast<double>(cancel_elapsed);
    const auto fire_rate = fire_elapsed == 0 ? 0.0
                                             : static_cast<double>(fired) * 1.0e9 /
                                                   static_cast<double>(fire_elapsed);
    std::cout << "heap_arm,1," << operations << ',' << arm_elapsed << ',' << arm_rate
              << ',' << checksum << ",priority_queue\n";
    std::cout << "heap_cancel_mark,1," << cancelled << ',' << cancel_elapsed << ','
              << cancel_rate << ',' << cancelled << ",priority_queue\n";
    std::cout << "heap_expire,1," << fired << ',' << fire_elapsed << ',' << fire_rate
              << ',' << checksum << ",priority_queue\n";
}

void BenchmarkService(std::size_t operations) {
    constexpr int kProducers = 4;
    const std::size_t each = std::max<std::size_t>(1, operations / kProducers);
    const std::size_t total = each * kProducers;
    infra::time::TimerService::Options options;
    options.tick = std::chrono::microseconds(100);
    options.queue_capacity = 65536;
    infra::time::TimerService service(std::move(options));
    std::atomic<std::size_t> fired{0};
    std::atomic<bool> failed{false};
    std::vector<std::thread> producers;
    producers.reserve(kProducers);
    const auto begin = Clock::now();
    for (int producer = 0; producer < kProducers; ++producer) {
        producers.emplace_back([&, producer] {
            std::vector<infra::time::TimerService::Timer> timers;
            timers.reserve(each);
            for (std::size_t i = 0; i < each; ++i) {
                timers.push_back(service.CreateTimer());
                for (;;) {
                    auto status = timers.back().ArmAfter(std::chrono::microseconds(0), [&] {
                        fired.fetch_add(1, std::memory_order_relaxed);
                    });
                    if (status) break;
                    if (status.error().code != infra::Errc::queue_full) {
                        failed.store(true, std::memory_order_relaxed);
                        return;
                    }
                    std::this_thread::yield();
                }
            }
            (void)producer;
            while (fired.load(std::memory_order_relaxed) < total &&
                   !failed.load(std::memory_order_relaxed)) {
                std::this_thread::yield();
            }
        });
    }
    for (auto& producer : producers) producer.join();
    const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
                             Clock::now() - begin)
                             .count();
    if (failed.load(std::memory_order_relaxed) || fired.load(std::memory_order_relaxed) != total)
        throw std::runtime_error("timer service benchmark invariant failed");
    const double throughput = elapsed == 0 ? 0.0
                                           : static_cast<double>(total) * 1.0e9 /
                                                 static_cast<double>(elapsed);
    std::cout << "service_arm_fire,4," << total << ',' << elapsed << ',' << throughput
              << ',' << fired.load(std::memory_order_relaxed) << ",mpsc_wheel\n";
    if (!service.Shutdown()) throw std::runtime_error("timer service shutdown failed");
}

void BenchmarkFaults(std::size_t operations) {
    using Wheel = infra::time::TimingWheel<ManualClock>;
    const std::size_t count = std::min(operations, std::size_t{20000});
    Wheel::Options options;
    options.tick = std::chrono::microseconds(1);
    Wheel wheel(std::move(options), ManualClock::time_point{});
    std::vector<Wheel::Timer> timers(count);
    std::size_t ran = 0;
    std::size_t thrown = 0;
    for (std::size_t i = 0; i < count; ++i) {
        timers[i] = wheel.CreateTimer();
        const auto deadline = Mix(i + 1) % (count + 1);
        const bool crash = i % 32 == 0;
        auto status = timers[i].ArmAt(
            ManualClock::time_point{std::chrono::microseconds(deadline)}, [&, crash] {
                ++ran;
                if (crash) {
                    ++thrown;
                    throw std::runtime_error("fault");
                }
            });
        if (!status) throw std::runtime_error(status.error().ToString());
    }
    const auto begin = Clock::now();
    wheel.AdvanceTo(ManualClock::time_point{std::chrono::microseconds(count + 1)});
    const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - begin).count();
    if (ran != count || thrown != (count / 32) || wheel.FailureCount() != thrown || wheel.Size() != 0)
        throw std::runtime_error("faulted wheel benchmark invariant failed");
    const double rate = elapsed == 0 ? 0.0 : static_cast<double>(count) * 1.0e9 / static_cast<double>(elapsed);
    std::cout << "wheel_expire_fault,1," << count << ',' << elapsed << ',' << rate << ','
              << thrown << ",hierarchical\n";
}
} // namespace

int main(int argc, char** argv) {
    std::size_t operations = 100000;
    if (argc == 3 && std::string_view(argv[1]) == "--operations") {
        if (!ParsePositive(argv[2], &operations) || operations > 2000000u) return 2;
    } else if (argc != 1) {
        std::cerr << "usage: infra_timing_wheel_benchmarks [--operations N]\n";
        return 2;
    }
    if (operations % 2 != 0) ++operations;

#if defined(__clang__)
    constexpr std::string_view compiler = "Clang " __clang_version__;
#elif defined(__GNUC__)
    constexpr std::string_view compiler = "GCC " __VERSION__;
#elif defined(_MSC_VER)
    constexpr std::string_view compiler = "MSVC";
#else
    constexpr std::string_view compiler = "unknown";
#endif
    std::cout << "# compiler=" << compiler
              << ",cxx=23,wheel=4x256,tick=1us,service_tick=100us\n";
    std::cout << "workload,threads,operations,elapsed_ns,throughput_ops_second,"
                 "checksum,structure\n";
    try {
        BenchmarkWheel(operations);
        BenchmarkHeap(operations);
        BenchmarkFaults(operations);
        BenchmarkService(std::min(operations, std::size_t{20000}));
        return 0;
    } catch (const std::exception& exception) {
        std::cerr << "infra_timing_wheel_benchmarks: " << exception.what() << '\n';
        return 1;
    }
}
