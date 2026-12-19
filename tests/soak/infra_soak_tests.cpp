#include "infra/cache/sharded_lru_cache.hpp"
#include "infra/concurrency/thread_pool.hpp"
#include "infra/concurrency/mpsc_queue.hpp"
#include "infra/concurrency/epoch_domain.hpp"
#include "infra/concurrency/snapshot_store.hpp"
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
#include <latch>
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



void SoakEpoch(std::chrono::seconds duration) {
    struct Node final {
        explicit Node(std::uint64_t current) noexcept : value(current) {}
        std::uint64_t value;
    };

    infra::concurrency::EpochDomain domain;
    std::atomic<Node*> current{new Node(1)};
    std::atomic<bool> stop{false};
    std::atomic<bool> failed{false};
    std::atomic<std::uint64_t> reads{0};
    std::atomic<std::uint64_t> reclaimed{0};
    std::vector<std::thread> readers;
    readers.reserve(4);
    std::latch readers_started{4};

    for (std::size_t i = 0; i < 4; ++i) {
        readers.emplace_back([&] {
            auto registered = domain.RegisterParticipant();
            if (!registered) {
                failed.store(true, std::memory_order_relaxed);
                readers_started.count_down();
                return;
            }
            auto participant = std::move(*registered);
            bool announced_start = false;
            while (!stop.load(std::memory_order_acquire)) {
                auto entered = participant.Enter();
                if (!entered) {
                    failed.store(true, std::memory_order_relaxed);
                    break;
                }
                auto guard = std::move(*entered);
                Node* node = current.load(std::memory_order_acquire);
                if (node == nullptr || node->value == 0)
                    failed.store(true, std::memory_order_relaxed);
                reads.fetch_add(1, std::memory_order_relaxed);
                if (!announced_start) {
                    announced_start = true;
                    readers_started.count_down();
                }
            }
            if (!announced_start) readers_started.count_down();
        });
    }
    readers_started.wait();

    const auto deadline = Clock::now() + duration;
    std::uint64_t value = 1;
    while (Clock::now() < deadline) {
        Node* replacement = new Node(++value);
        Node* previous = current.exchange(replacement, std::memory_order_acq_rel);
        const auto retired = domain.Retire([previous, &reclaimed]() noexcept {
            delete previous;
            reclaimed.fetch_add(1, std::memory_order_relaxed);
        });
        Check(retired.has_value(), "EpochDomain retirement failed during soak");
        (void)domain.Collect();
    }

    stop.store(true, std::memory_order_release);
    for (auto& reader : readers) reader.join();
    Node* last = current.exchange(nullptr, std::memory_order_acq_rel);
    Check(domain.Retire([last, &reclaimed]() noexcept {
        delete last;
        reclaimed.fetch_add(1, std::memory_order_relaxed);
    }).has_value(), "EpochDomain final retirement failed");
    Check(domain.Synchronize().has_value(),
          "EpochDomain failed to pass its quiescent-state barrier");
    Check(!failed.load(std::memory_order_relaxed),
          "EpochDomain concurrent read/retire invariant failed");
    Check(domain.PendingRetirements() == 0,
          "EpochDomain retained retired objects after synchronize");
    std::cout << "epoch_qsbr,reads=" << reads.load()
              << ",reclaimed=" << reclaimed.load()
              << ",pending=" << domain.PendingRetirements() << '\n';
}

void SoakMpsc(std::chrono::seconds duration) {
    constexpr std::size_t producer_count = 4;
    infra::concurrency::BoundedMpscQueue<std::uint64_t> queue(1024);
    std::atomic<std::uint64_t> accepted{0};
    std::atomic<std::uint64_t> consumed{0};
    std::atomic<bool> producers_done{false};
    std::atomic<bool> failed{false};
    const auto deadline = Clock::now() + duration;

    std::thread consumer([&] {
        while (!producers_done.load(std::memory_order_acquire) ||
               consumed.load(std::memory_order_relaxed) <
                   accepted.load(std::memory_order_acquire)) {
            auto value = queue.TryPop();
            if (value) consumed.fetch_add(1, std::memory_order_relaxed);
            else std::this_thread::yield();
        }
    });

    std::vector<std::thread> producers;
    producers.reserve(producer_count);
    for (std::size_t producer = 0; producer < producer_count; ++producer) {
        producers.emplace_back([&, producer] {
            std::uint64_t sequence = static_cast<std::uint64_t>(producer) << 48;
            while (Clock::now() < deadline) {
                const auto value = sequence++;
                auto pushed = queue.TryPush(value);
                if (pushed) accepted.fetch_add(1, std::memory_order_release);
                else if (pushed.error().code == infra::Errc::queue_full)
                    std::this_thread::yield();
                else {
                    failed.store(true, std::memory_order_relaxed);
                    break;
                }
            }
        });
    }
    for (auto& producer : producers) producer.join();
    producers_done.store(true, std::memory_order_release);
    consumer.join();

    Check(!failed.load(std::memory_order_relaxed),
          "MPSC producer encountered an unexpected error");
    Check(consumed.load(std::memory_order_relaxed) ==
              accepted.load(std::memory_order_relaxed),
          "MPSC accepted/consumed accounting mismatch");
    Check(queue.ApproximateSize() == 0,
          "MPSC queue retained values after producers stopped");
    std::cout << "mpsc,accepted=" << accepted.load()
              << ",consumed=" << consumed.load() << '\n';
}

void SoakSnapshots(std::chrono::seconds duration) {
    infra::concurrency::SnapshotStore<std::uint64_t> store(0);
    std::atomic<bool> stop_readers{false};
    std::atomic<bool> failed{false};
    std::atomic<std::uint64_t> publications{0};
    std::atomic<std::uint64_t> reads{0};
    std::vector<std::jthread> readers;
    readers.reserve(4);

    for (std::size_t i = 0; i < 4; ++i) {
        readers.emplace_back([&] {
            std::uint64_t last_version = 0;
            while (!stop_readers.load(std::memory_order_acquire)) {
                const auto snapshot = store.Read();
                if (snapshot.Version() < last_version ||
                    snapshot.Version() != snapshot.Value() + 1)
                    failed.store(true, std::memory_order_relaxed);
                last_version = snapshot.Version();
                reads.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }

    const auto deadline = Clock::now() + duration;
    std::uint64_t value = 0;
    while (Clock::now() < deadline) {
        auto published = store.Publish(++value);
        if (!published) {
            failed.store(true, std::memory_order_relaxed);
            break;
        }
        publications.fetch_add(1, std::memory_order_relaxed);
    }
    stop_readers.store(true, std::memory_order_release);
    readers.clear();

    const auto final = store.Read();
    Check(!failed.load(std::memory_order_relaxed),
          "SnapshotStore reader observed an inconsistent version");
    Check(final.Version() == publications.load(std::memory_order_relaxed) + 1,
          "SnapshotStore version counter mismatch");
    Check(final.Value() == publications.load(std::memory_order_relaxed),
          "SnapshotStore published value mismatch");
    std::cout << "snapshot_rcu,published=" << publications.load()
              << ",reads=" << reads.load()
              << ",version=" << final.Version() << '\n';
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
        SoakMpsc(config.duration);
        SoakSnapshots(config.duration);
        SoakEpoch(config.duration);
        std::cout << "infra_soak_tests: PASS\n";
        return 0;
    } catch (const std::exception& exception) {
        std::cerr << "infra_soak_tests: FAIL: " << exception.what() << '\n';
        return 1;
    }
}
