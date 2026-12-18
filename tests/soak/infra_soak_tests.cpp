#include "infra/cache/sharded_lru_cache.hpp"
#include "infra/concurrency/thread_pool.hpp"
#include "infra/containers/skip_list.hpp"
#include "infra/execution/rate_limiter.hpp"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <thread>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;

struct Config final {
    std::chrono::seconds duration{5};
};

bool ParseConfig(int argc, char** argv, Config* config) {
    if (config == nullptr || argc > 2) return false;
    if (argc == 1) return true;
    unsigned seconds = 0;
    const std::string_view input(argv[1]);
    const auto [end, error] =
        std::from_chars(input.data(), input.data() + input.size(), seconds);
    if (error != std::errc{} || end != input.data() + input.size() ||
        seconds == 0 || seconds > 300) return false;
    config->duration = std::chrono::seconds{seconds};
    return true;
}

void Check(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

void SoakThreadPool(std::chrono::seconds duration) {
    std::atomic<std::uint64_t> accepted{0};
    std::atomic<std::uint64_t> unexpected_errors{0};
    std::atomic<std::uint64_t> reported_failures{0};

    infra::ThreadPoolOptions options;
    options.worker_count = 4;
    options.queue_capacity = 128;
    options.error_handler = [&](std::exception_ptr) {
        reported_failures.fetch_add(1, std::memory_order_relaxed);
    };
    infra::ThreadPool pool(std::move(options));

    std::stop_source stop;
    std::atomic<std::uint64_t> sequence{0};
    const auto deadline = Clock::now() + duration;
    std::vector<std::jthread> producers;
    producers.reserve(4);

    for (std::size_t producer = 0; producer < 4; ++producer) {
        producers.emplace_back([&] {
            while (!stop.stop_requested() && Clock::now() < deadline) {
                const auto id = sequence.fetch_add(1, std::memory_order_relaxed);
                auto result = pool.Submit([id] {
                    if (id % 997u == 0u)
                        throw std::runtime_error("intentional soak task failure");
                }, stop.get_token());
                if (result) {
                    accepted.fetch_add(1, std::memory_order_relaxed);
                } else if (result.error().code == infra::Errc::cancelled ||
                           result.error().code == infra::Errc::closed) {
                    break;
                } else {
                    unexpected_errors.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    }

    std::this_thread::sleep_until(deadline);
    stop.request_stop();
    producers.clear();
    Check(pool.Shutdown(infra::ShutdownMode::drain).has_value(),
          "ThreadPool drain shutdown failed");

    const auto completed = pool.Completed();
    const auto failed = pool.Failed();
    Check(pool.Queued() == 0, "ThreadPool queue did not drain");
    Check(unexpected_errors.load(std::memory_order_relaxed) == 0,
          "ThreadPool producer saw an unexpected submission error");
    Check(accepted.load(std::memory_order_relaxed) == completed + failed,
          "ThreadPool accepted/completed accounting mismatch");
    Check(reported_failures.load(std::memory_order_relaxed) == failed,
          "ThreadPool error-handler accounting mismatch");

    std::cout << "thread_pool,accepted=" << accepted.load()
              << ",completed=" << completed << ",failed=" << failed << '\n';
}

void SoakRateLimiter(std::chrono::seconds duration) {
    infra::execution::RateLimiter limiter(250000);
    std::stop_source stop;
    std::atomic<std::uint64_t> acquired{0};
    std::atomic<std::uint64_t> cancelled{0};
    std::atomic<std::uint64_t> unexpected_errors{0};
    std::vector<std::jthread> clients;
    clients.reserve(4);

    for (std::size_t client = 0; client < 4; ++client) {
        clients.emplace_back([&, client] {
            std::uint64_t iteration = client;
            while (!stop.stop_requested()) {
                const auto bytes = 64u + ((iteration++ * 131u) % 2048u);
                auto result = limiter.Acquire(bytes, stop.get_token());
                if (result) {
                    acquired.fetch_add(1, std::memory_order_relaxed);
                } else if (result.error().code == infra::Errc::cancelled) {
                    cancelled.fetch_add(1, std::memory_order_relaxed);
                    break;
                } else {
                    unexpected_errors.fetch_add(1, std::memory_order_relaxed);
                    break;
                }
            }
        });
    }

    const auto deadline = Clock::now() + duration;
    bool high_rate = false;
    while (Clock::now() < deadline) {
        limiter.SetRate(high_rate ? 250000u : 1000000u);
        high_rate = !high_rate;
        std::this_thread::sleep_for(std::chrono::milliseconds{50});
    }

    stop.request_stop();
    limiter.SetRate(0);
    clients.clear();

    Check(limiter.PendingRequests() == 0,
          "RateLimiter retained waiters after cancellation");
    Check(unexpected_errors.load(std::memory_order_relaxed) == 0,
          "RateLimiter returned an unexpected error");
    std::cout << "rate_limiter,acquired=" << acquired.load()
              << ",cancelled=" << cancelled.load()
              << ",pending=" << limiter.PendingRequests() << '\n';
}

void SoakCache(std::chrono::seconds duration) {
    constexpr std::size_t kCapacity = 16u * 1024;
    constexpr std::size_t kEntryCharge = 128;
    constexpr std::uint64_t kKeys = 4096;
    infra::cache::ShardedLRUCache<std::uint64_t, std::uint64_t> cache(kCapacity, 16);

    // Deterministically force eviction in a single shard and prove that an
    // externally held value remains alive after its cache entry is removed.
    infra::cache::ShardedLRUCache<std::uint64_t, std::uint64_t> eviction_cache(
        32u * kEntryCharge, 1);
    constexpr std::uint64_t kPinnedKey = 0;
    auto pinned = std::make_shared<const std::uint64_t>(0xfeedu);
    Check(eviction_cache.Insert(kPinnedKey, pinned, kEntryCharge),
          "Cache failed to insert pinned value");
    for (std::uint64_t key = 1; key <= 64; ++key) {
        Check(eviction_cache.Insert(key,
                  std::make_shared<const std::uint64_t>(key), kEntryCharge),
              "Cache failed during deterministic eviction sequence");
    }
    Check(!eviction_cache.Lookup(kPinnedKey),
          "Cache did not evict the least-recently-used pinned key");
    Check(*pinned == 0xfeedu,
          "Cache eviction invalidated an externally held value");
    std::atomic<std::uint64_t> operations{0};
    std::atomic<bool> failed{false};
    const auto deadline = Clock::now() + duration;
    std::vector<std::jthread> workers;
    workers.reserve(8);

    for (std::uint64_t worker = 0; worker < 8; ++worker) {
        workers.emplace_back([&, worker] {
            std::uint64_t state = 0x9e3779b97f4a7c15ull ^ (worker + 1);
            while (Clock::now() < deadline) {
                state ^= state << 13;
                state ^= state >> 7;
                state ^= state << 17;
                const auto key = state % kKeys;
                const auto operation = state % 16u;
                if (operation < 7u) {
                    auto value = std::make_shared<const std::uint64_t>(key ^ state);
                    if (!cache.Insert(key, std::move(value), kEntryCharge))
                        failed.store(true, std::memory_order_relaxed);
                } else if (operation < 14u) {
                    const auto value = cache.Lookup(key);
                    if (value && *value == 0) {
                        // Zero is a valid payload; this branch exercises handle access.
                        (void)value.use_count();
                    }
                } else if (operation == 14u) {
                    (void)cache.Erase(key);
                } else {
                    (void)cache.Size();
                }
                operations.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }
    workers.clear();

    Check(!failed.load(std::memory_order_relaxed),
          "Cache rejected a valid in-capacity insert");
    Check(cache.TotalCharge() <= kCapacity,
          "Cache exceeded configured total capacity");
    Check(cache.Size() < kKeys,
          "Cache workload did not exceed capacity and trigger eviction");
    Check(cache.Size() <= kKeys, "Cache contains duplicate or unexpected keys");
    std::cout << "sharded_lru,operations=" << operations.load()
              << ",items=" << cache.Size()
              << ",charge=" << cache.TotalCharge() << '\n';
}

void SoakSkipList(std::chrono::seconds duration) {
    constexpr std::uint64_t kKeys = 4096;
    infra::containers::SkipList<std::uint64_t, std::uint64_t> list;
    std::atomic<std::uint64_t> operations{0};
    std::atomic<bool> failed{false};
    const auto deadline = Clock::now() + duration;
    std::vector<std::jthread> workers;
    workers.reserve(8);

    for (std::uint64_t worker = 0; worker < 8; ++worker) {
        workers.emplace_back([&, worker] {
            std::uint64_t state = 0xd1b54a32d192ed03ull ^ (worker + 1);
            while (Clock::now() < deadline) {
                state ^= state << 13;
                state ^= state >> 7;
                state ^= state << 17;
                const auto key = state % kKeys;
                switch (state % 10u) {
                    case 0:
                    case 1:
                    case 2:
                    case 3:
                        (void)list.Insert(key, key + 0x10000u);
                        break;
                    case 4:
                    case 5:
                    case 6:
                    case 7: {
                        const auto value = list.Find(key);
                        if (value && *value != key + 0x10000u)
                            failed.store(true, std::memory_order_relaxed);
                        break;
                    }
                    default:
                        (void)list.Erase(key);
                        break;
                }
                operations.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }
    workers.clear();

    const auto snapshot = list.Snapshot();
    for (std::size_t i = 0; i < snapshot.size(); ++i) {
        if (snapshot[i].second != snapshot[i].first + 0x10000u)
            failed.store(true, std::memory_order_relaxed);
        if (i != 0 && snapshot[i - 1].first >= snapshot[i].first)
            failed.store(true, std::memory_order_relaxed);
    }
    Check(!failed.load(std::memory_order_relaxed),
          "SkipList concurrent operation or snapshot invariant failed");
    Check(list.Size() == snapshot.size(),
          "SkipList size disagrees with ordered snapshot");
    std::cout << "skip_list,operations=" << operations.load()
              << ",items=" << snapshot.size() << '\n';
}

} // namespace

int main(int argc, char** argv) {
    Config config;
    if (!ParseConfig(argc, argv, &config)) {
        std::cerr << "usage: infra_soak_tests [duration-seconds:1..300]\n";
        return 2;
    }

    try {
        std::cout << "infra_soak_tests,duration_seconds="
                  << config.duration.count() << '\n';
        SoakThreadPool(config.duration);
        SoakRateLimiter(config.duration);
        SoakCache(config.duration);
        SoakSkipList(config.duration);
        std::cout << "infra_soak_tests: PASS\n";
        return 0;
    } catch (const std::exception& exception) {
        std::cerr << "infra_soak_tests: FAIL: " << exception.what() << '\n';
        return 1;
    }
}
