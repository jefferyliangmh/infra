#include "infra/concurrency/mpsc_queue.hpp"
#include "infra/concurrency/snapshot_store.hpp"
#include "infra/concurrency/epoch_domain.hpp"

#include <atomic>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <vector>

namespace {
using Clock = std::chrono::steady_clock;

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

void BenchmarkMpsc(std::size_t operations_per_producer) {
    constexpr std::size_t producers_count = 4;
    const std::size_t total = producers_count * operations_per_producer;
    infra::concurrency::BoundedMpscQueue<std::uint64_t> queue(1024);
    std::atomic<bool> failed{false};
    std::vector<std::thread> producers;
    producers.reserve(producers_count);

    const auto begin = Clock::now();
    for (std::size_t producer = 0; producer < producers_count; ++producer) {
        producers.emplace_back([&, producer] {
            for (std::size_t i = 0; i < operations_per_producer; ++i) {
                const auto value = static_cast<std::uint64_t>(
                    producer * operations_per_producer + i);
                for (;;) {
                    auto result = queue.TryPush(value);
                    if (result) break;
                    if (result.error().code != infra::Errc::queue_full) {
                        failed.store(true, std::memory_order_relaxed);
                        return;
                    }
                    std::this_thread::yield();
                }
            }
        });
    }

    std::size_t consumed = 0;
    std::uint64_t checksum = 0;
    while (consumed < total) {
        auto value = queue.TryPop();
        if (!value) {
            std::this_thread::yield();
            continue;
        }
        checksum += *value;
        ++consumed;
    }
    for (auto& producer : producers) producer.join();
    const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
        Clock::now() - begin).count();
    if (failed.load(std::memory_order_relaxed) || consumed != total ||
        queue.ApproximateSize() != 0)
        throw std::runtime_error("MPSC benchmark invariant failed");

    const double throughput = elapsed == 0 ? 0.0 :
        static_cast<double>(total) * 1.0e9 / static_cast<double>(elapsed);
    std::cout << "mpsc,4," << total << ',' << elapsed << ','
              << throughput << ',' << checksum << ','
              << (queue.AtomicsAreLockFree() ? "true" : "false") << '\n';
}

void BenchmarkSnapshots(std::size_t operations) {
    infra::concurrency::SnapshotStore<std::uint64_t> store(0);
    std::uint64_t checksum = 0;

    auto begin = Clock::now();
    for (std::size_t i = 1; i <= operations; ++i) {
        auto published = store.Publish(static_cast<std::uint64_t>(i));
        if (!published) throw std::runtime_error("snapshot publication failed");
    }
    auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
        Clock::now() - begin).count();
    double throughput = elapsed == 0 ? 0.0 :
        static_cast<double>(operations) * 1.0e9 / static_cast<double>(elapsed);
    std::cout << "snapshot_publish,1," << operations << ',' << elapsed << ','
              << throughput << ',' << store.CurrentVersion() << ",shared_ptr\n";

    const auto snapshot = store.Read();
    begin = Clock::now();
    for (std::size_t i = 0; i < operations; ++i)
        checksum += store.Read().Value();
    elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
        Clock::now() - begin).count();
    throughput = elapsed == 0 ? 0.0 :
        static_cast<double>(operations) * 1.0e9 / static_cast<double>(elapsed);
    if (snapshot.Version() != operations + 1)
        throw std::runtime_error("snapshot version mismatch");
    std::cout << "snapshot_read,1," << operations << ',' << elapsed << ','
              << throughput << ',' << checksum << ",shared_ptr\n";
}

void BenchmarkEpoch(std::size_t operations) {
    infra::concurrency::EpochDomain domain;
    auto registered = domain.RegisterParticipant();
    if (!registered) throw std::runtime_error("epoch registration failed");
    auto participant = std::move(*registered);

    auto begin = Clock::now();
    for (std::size_t i = 0; i < operations; ++i) {
        auto guard = participant.Enter();
        if (!guard) throw std::runtime_error("epoch enter failed");
    }
    auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
        Clock::now() - begin).count();
    double throughput = elapsed == 0 ? 0.0 :
        static_cast<double>(operations) * 1.0e9 / static_cast<double>(elapsed);
    std::cout << "epoch_guard,1," << operations << ',' << elapsed << ','
              << throughput << ",0,seq_cst\n";

    std::atomic<std::uint64_t> reclaimed{0};
    begin = Clock::now();
    for (std::size_t i = 0; i < operations; ++i) {
        auto retired = domain.Retire([&reclaimed]() noexcept {
            reclaimed.fetch_add(1, std::memory_order_relaxed);
        });
        if (!retired) throw std::runtime_error("epoch retirement failed");
    }
    elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
        Clock::now() - begin).count();
    throughput = elapsed == 0 ? 0.0 :
        static_cast<double>(operations) * 1.0e9 / static_cast<double>(elapsed);
    if (reclaimed.load(std::memory_order_relaxed) != operations ||
        domain.PendingRetirements() != 0)
        throw std::runtime_error("epoch reclamation benchmark invariant failed");
    std::cout << "epoch_retire_collect,1," << operations << ',' << elapsed << ','
              << throughput << ',' << reclaimed.load() << ",shared_domain\n";
}

} // namespace

int main(int argc, char** argv) {
    std::size_t operations = 100000;
    if (argc == 3 && std::string_view(argv[1]) == "--operations") {
        if (!ParsePositive(argv[2], &operations) || operations > 10000000u)
            return 2;
    } else if (argc != 1) {
        std::cerr << "usage: infra_concurrency_benchmarks [--operations N]\n";
        return 2;
    }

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
              << ",cxx=23,clock=steady_clock,queue=bounded_mpsc_ring\n";
    std::cout << "workload,threads,operations,elapsed_ns,throughput_ops_second,"
                 "checksum,atomic_primitives_lock_free\n";
    try {
        BenchmarkMpsc(operations);
        BenchmarkSnapshots(operations);
        BenchmarkEpoch(operations);
        return 0;
    } catch (const std::exception& exception) {
        std::cerr << "infra_concurrency_benchmarks: " << exception.what() << '\n';
        return 1;
    }
}
