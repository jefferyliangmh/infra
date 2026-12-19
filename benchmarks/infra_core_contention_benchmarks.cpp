#include "infra/cache/sharded_lru_cache.hpp"
#include "infra/containers/skip_list.hpp"
#include "infra/filter/bloom_filter.hpp"

#include <algorithm>
#include <atomic>
#include <barrier>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <functional>
#include <iomanip>
#include <iostream>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;
using Cache = infra::cache::ShardedLRUCache<std::string, std::uint64_t>;
using SkipList = infra::containers::SkipList<std::string, std::uint64_t>;

constexpr std::size_t kShardCount = 16;
constexpr std::size_t kInitialSkipListItems = 4096;
constexpr std::uint64_t kBloomSeed = 0x9e3779b9ULL;
constexpr std::size_t kCacheCharge = sizeof(std::uint64_t);

std::size_t g_rounds = 9;
std::size_t g_operations_per_thread = 5000;
std::ofstream g_raw_samples;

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

std::string MakeKey(std::string_view prefix, std::size_t index) {
    std::string result(prefix);
    result.push_back('-');
    result += std::to_string(index);
    return result;
}

std::vector<std::string> MakeKeys(std::string_view prefix, std::size_t count) {
    std::vector<std::string> keys;
    keys.reserve(count);
    for (std::size_t i = 0; i < count; ++i)
        keys.push_back(MakeKey(prefix, i));
    return keys;
}

std::vector<std::shared_ptr<const std::uint64_t>> MakeValues(std::size_t count) {
    std::vector<std::shared_ptr<const std::uint64_t>> values;
    values.reserve(count);
    for (std::size_t i = 0; i < count; ++i)
        values.push_back(std::make_shared<const std::uint64_t>(i + 1));
    return values;
}

void PopulateCache(
    Cache& cache, const std::vector<std::string>& keys,
    const std::vector<std::shared_ptr<const std::uint64_t>>& values,
    std::size_t value_offset = 0) {
    if (value_offset > values.size() || keys.size() > values.size() - value_offset)
        throw std::runtime_error("cache benchmark setup value range is invalid");
    for (std::size_t i = 0; i < keys.size(); ++i) {
        if (!cache.Insert(keys[i], values[value_offset + i], kCacheCharge))
            throw std::runtime_error("cache benchmark setup insert failed");
    }
}

double Median(const std::vector<double>& sorted_samples) {
    const auto middle = sorted_samples.size() / 2;
    if (sorted_samples.size() % 2 == 0)
        return (sorted_samples[middle - 1] + sorted_samples[middle]) / 2.0;
    return sorted_samples[middle];
}

double NearestRankP95(const std::vector<double>& sorted_samples) {
    const auto rank = static_cast<std::size_t>(
        std::ceil(0.95 * static_cast<double>(sorted_samples.size())));
    return sorted_samples[std::max<std::size_t>(1, rank) - 1];
}

void PrintResult(std::string_view workload, std::size_t threads,
                 std::size_t operations, const std::vector<double>& samples,
                 std::uint64_t checksum) {
    auto sorted = samples;
    std::sort(sorted.begin(), sorted.end());
    const double median = Median(sorted);
    const double p95 = NearestRankP95(sorted);
    const double throughput = median > 0.0 ? 1.0e9 / median : 0.0;

    std::cout << workload << ',' << threads << ',' << operations << ','
              << samples.size() << ',' << std::fixed << std::setprecision(2)
              << median << ',' << p95 << ',' << std::setprecision(0)
              << throughput << ',' << checksum << '\n';

    if (g_raw_samples) {
        for (std::size_t round = 0; round < samples.size(); ++round) {
            g_raw_samples << workload << ',' << threads << ',' << round << ','
                          << std::fixed << std::setprecision(2)
                          << samples[round] << '\n';
        }
    }
}

template <class Prepare, class Function, class Verify>
void RunParallel(std::string_view workload, std::size_t thread_count,
                 std::size_t operations_per_thread, Prepare&& prepare,
                 Function&& function, Verify&& verify) {
    if (thread_count == 0 || operations_per_thread == 0)
        throw std::invalid_argument("parallel benchmark dimensions must be positive");

    const std::size_t total_operations = thread_count * operations_per_thread;
    std::vector<double> samples;
    samples.reserve(g_rounds);
    std::uint64_t checksum = 0;

    for (std::size_t round = 0; round < g_rounds; ++round) {
        prepare(round);
        std::barrier gate(static_cast<std::ptrdiff_t>(thread_count + 1));
        std::vector<std::uint64_t> thread_checksums(thread_count, 0);
        std::vector<std::jthread> workers;
        workers.reserve(thread_count);
        std::atomic<bool> failed{false};

        for (std::size_t thread_id = 0; thread_id < thread_count; ++thread_id) {
            workers.emplace_back([&, thread_id] {
                gate.arrive_and_wait();
                std::uint64_t local_checksum = 0;
                try {
                    for (std::size_t i = 0; i < operations_per_thread; ++i)
                        local_checksum += static_cast<std::uint64_t>(
                            function(thread_id, i));
                } catch (...) {
                    failed.store(true, std::memory_order_relaxed);
                }
                thread_checksums[thread_id] = local_checksum;
                gate.arrive_and_wait();
            });
        }

        const auto start = Clock::now();
        gate.arrive_and_wait();
        gate.arrive_and_wait();
        const auto stop = Clock::now();
        workers.clear();

        if (failed.load(std::memory_order_relaxed))
            throw std::runtime_error("parallel benchmark worker failed");
        for (const auto value : thread_checksums) checksum += value;
        verify(round);

        const auto elapsed =
            std::chrono::duration<double, std::nano>(stop - start).count();
        samples.push_back(elapsed / static_cast<double>(total_operations));
    }

    PrintResult(workload, thread_count, total_operations, samples, checksum);
}

template <class Build>
void RunBloomBuild(std::string_view workload,
                   const std::vector<infra::ByteView>& views,
                   Build&& build) {
    std::vector<double> samples;
    samples.reserve(g_rounds);
    std::uint64_t checksum = 0;

    for (std::size_t round = 0; round < g_rounds; ++round) {
        const auto start = Clock::now();
        auto filter = build();
        const auto stop = Clock::now();

        if (filter.Empty() || filter.BitCount() == 0 || filter.ProbeCount() == 0)
            throw std::runtime_error("Bloom build produced an empty filter");
        for (const auto view : views) {
            if (!filter.MightContain(view))
                throw std::runtime_error("Bloom build introduced a false negative");
        }

        checksum += static_cast<std::uint64_t>(filter.BitCount()) +
                    static_cast<std::uint64_t>(filter.ProbeCount()) +
                    static_cast<std::uint64_t>(round);
        const auto elapsed =
            std::chrono::duration<double, std::nano>(stop - start).count();
        samples.push_back(elapsed / static_cast<double>(views.size()));
    }

    PrintResult(workload, 1, views.size(), samples, checksum);
}

} // namespace

int main(int argc, char** argv) {
    static_assert(Clock::is_steady);

    std::string raw_samples_path;
    for (int i = 1; i < argc; ++i) {
        const std::string_view option(argv[i]);
        if (option == "--rounds" || option == "--operations" ||
            option == "--raw-samples") {
            if (++i >= argc) {
                std::cerr << "missing value for " << option << '\n';
                return 2;
            }
            const std::string_view value(argv[i]);
            if (option == "--raw-samples") {
                raw_samples_path.assign(value);
                if (raw_samples_path.empty()) {
                    std::cerr << "raw sample path must not be empty\n";
                    return 2;
                }
                continue;
            }

            std::size_t parsed = 0;
            if (!ParsePositive(value, &parsed) ||
                (option == "--rounds" && parsed > 101) ||
                (option == "--operations" && parsed > 500000)) {
                std::cerr << "invalid value for " << option << '\n';
                return 2;
            }
            if (option == "--rounds") g_rounds = parsed;
            else g_operations_per_thread = parsed;
        } else {
            std::cerr << "usage: infra_core_contention_benchmarks "
                         "[--rounds N] [--operations N] [--raw-samples FILE]\n";
            return 2;
        }
    }

    if (!raw_samples_path.empty()) {
        g_raw_samples.open(raw_samples_path);
        if (!g_raw_samples) {
            std::cerr << "failed to open raw sample file: " << raw_samples_path << '\n';
            return 2;
        }
        g_raw_samples << "workload,threads,round,ns_op\n";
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

#if defined(_M_X64) || defined(__x86_64__)
    constexpr std::string_view architecture = "x86_64";
#elif defined(_M_ARM64) || defined(__aarch64__)
    constexpr std::string_view architecture = "arm64";
#else
    constexpr std::string_view architecture = "unknown";
#endif

    std::cout << "# compiler=" << compiler
              << ",cxx=23,architecture=" << architecture
              << ",hardware_threads=" << std::thread::hardware_concurrency()
              << ",clock=steady_clock,cache_shards=" << kShardCount
              << ",bloom_seed=" << kBloomSeed << '\n';
    std::cout << "# parallel_timing_includes_start_and_completion_barriers=true\n";
    std::cout << "workload,threads,operations,rounds,median_ns_op,p95_ns_op,"
                 "median_ops_second,checksum\n";

    try {
        std::vector<std::string> cache_keys = MakeKeys("cache-uniform", 8192);
        std::vector<std::string> hot_shard_keys;
        hot_shard_keys.reserve(256);
        for (std::size_t candidate = 0; hot_shard_keys.size() < 256; ++candidate) {
            auto key = MakeKey("cache-hot-shard", candidate);
            if (std::hash<std::string>{}(key) % kShardCount == 0)
                hot_shard_keys.push_back(std::move(key));
        }

        auto shared_values = MakeValues(cache_keys.size() + hot_shard_keys.size());
        auto shared_cache = std::make_unique<Cache>(64u * 1024u * 1024u, kShardCount);
        PopulateCache(*shared_cache, cache_keys, shared_values);
        PopulateCache(*shared_cache, hot_shard_keys, shared_values, cache_keys.size());

        auto replacement_values = MakeValues(256);
        const std::string hot_key = cache_keys.front();
        auto inserted_keys = MakeKeys(
            "cache-unique-insert", 4 * g_operations_per_thread);
        auto inserted_values = MakeValues(inserted_keys.size());
        std::vector<std::size_t> shard_counts(kShardCount, 0);
        for (const auto& key : inserted_keys)
            ++shard_counts[std::hash<std::string>{}(key) % kShardCount];
        const auto max_shard_count =
            *std::max_element(shard_counts.begin(), shard_counts.end());
        const auto insert_capacity =
            max_shard_count * kCacheCharge * kShardCount;
        std::unique_ptr<Cache> insert_cache;

        for (const std::size_t threads : {1u, 2u, 4u, 8u}) {
            RunParallel("cache_lookup_hot_key", threads, g_operations_per_thread,
                [] (std::size_t) {},
                [&](std::size_t, std::size_t) {
                    const auto value = shared_cache->Lookup(hot_key);
                    return value ? *value : 0u;
                },
                [] (std::size_t) {});

            RunParallel("cache_lookup_hot_shard", threads, g_operations_per_thread,
                [] (std::size_t) {},
                [&](std::size_t thread_id, std::size_t i) {
                    const auto index =
                        (i + thread_id * 131u) % hot_shard_keys.size();
                    const auto value = shared_cache->Lookup(hot_shard_keys[index]);
                    return value ? *value : 0u;
                },
                [] (std::size_t) {});

            RunParallel("cache_lookup_uniform", threads, g_operations_per_thread,
                [] (std::size_t) {},
                [&](std::size_t thread_id, std::size_t i) {
                    const auto index =
                        (i * 17u + thread_id * 977u) % cache_keys.size();
                    const auto value = shared_cache->Lookup(cache_keys[index]);
                    return value ? *value : 0u;
                },
                [] (std::size_t) {});

            RunParallel("cache_replace_hot_key", threads, g_operations_per_thread,
                [] (std::size_t) {},
                [&](std::size_t thread_id, std::size_t i) {
                    const auto index =
                        (i + thread_id * 31u) % replacement_values.size();
                    return shared_cache->Insert(
                        hot_key, replacement_values[index], kCacheCharge) ? 1u : 0u;
                },
                [&](std::size_t) {
                    if (shared_cache->Size() != cache_keys.size() + hot_shard_keys.size() ||
                        shared_cache->TotalCharge() !=
                            (cache_keys.size() + hot_shard_keys.size()) * kCacheCharge)
                        throw std::runtime_error("cache replacement changed size or charge");
                });
        }

        RunParallel("cache_insert_unique", 4, g_operations_per_thread,
            [&](std::size_t) {
                insert_cache =
                    std::make_unique<Cache>(insert_capacity, kShardCount);
            },
            [&](std::size_t thread_id, std::size_t i) {
                const auto index = thread_id * g_operations_per_thread + i;
                return insert_cache->Insert(
                    inserted_keys[index], inserted_values[index], kCacheCharge) ? 1u : 0u;
            },
            [&](std::size_t) {
                const auto expected = inserted_keys.size();
                if (insert_cache->Size() != expected ||
                    insert_cache->TotalCharge() != expected * kCacheCharge)
                    throw std::runtime_error("cache unique-insert invariant failed");
            });

        const auto read_keys = MakeKeys("skiplist-read", kInitialSkipListItems);
        auto read_list = std::make_unique<SkipList>();
        for (std::size_t i = 0; i < read_keys.size(); ++i) {
            if (!read_list->Insert(read_keys[i], i + 1))
                throw std::runtime_error("SkipList read setup insert failed");
        }

        for (const std::size_t threads : {1u, 2u, 4u, 8u}) {
            RunParallel("skiplist_read_parallel", threads, g_operations_per_thread,
                [] (std::size_t) {},
                [&](std::size_t thread_id, std::size_t i) {
                    const auto index =
                        (i * 17u + thread_id * 131u) % read_keys.size();
                    const auto value = read_list->Find(read_keys[index]);
                    return value.value_or(0);
                },
                [] (std::size_t) {});
        }

        auto insert_skip_keys = MakeKeys(
            "skiplist-unique-insert", 4 * g_operations_per_thread);
        std::unique_ptr<SkipList> insert_list;
        RunParallel("skiplist_insert_parallel", 4, g_operations_per_thread,
            [&](std::size_t) { insert_list = std::make_unique<SkipList>(); },
            [&](std::size_t thread_id, std::size_t i) {
                const auto index = thread_id * g_operations_per_thread + i;
                return insert_list->Insert(insert_skip_keys[index], index + 1) ? 1u : 0u;
            },
            [&](std::size_t) {
                if (insert_list->Size() != insert_skip_keys.size())
                    throw std::runtime_error("SkipList concurrent insert invariant failed");
            });

        const auto mixed_read_keys = MakeKeys("skiplist-mixed-read", 2048);
        const auto mixed_write_keys =
            MakeKeys("skiplist-mixed-write", g_operations_per_thread);
        std::unique_ptr<SkipList> mixed_list;
        RunParallel("skiplist_mixed_3r1w", 4, g_operations_per_thread,
            [&](std::size_t) {
                mixed_list = std::make_unique<SkipList>();
                for (std::size_t i = 0; i < mixed_read_keys.size(); ++i) {
                    if (!mixed_list->Insert(mixed_read_keys[i], i + 1))
                        throw std::runtime_error("SkipList mixed setup insert failed");
                }
            },
            [&](std::size_t thread_id, std::size_t i) -> std::uint64_t {
                if (thread_id == 3)
                    return mixed_list->Insert(mixed_write_keys[i], i + 1) ? 1u : 0u;
                const auto index =
                    (i * 17u + thread_id * 131u) % mixed_read_keys.size();
                const auto value = mixed_list->Find(mixed_read_keys[index]);
                return value.value_or(0);
            },
            [&](std::size_t) {
                if (mixed_list->Size() != mixed_read_keys.size() + mixed_write_keys.size())
                    throw std::runtime_error("SkipList mixed workload invariant failed");
            });

        const auto bloom_keys = MakeKeys("bloom-build", g_operations_per_thread);
        std::vector<infra::ByteView> bloom_views;
        bloom_views.reserve(bloom_keys.size());
        for (const auto& key : bloom_keys) {
            bloom_views.push_back({
                reinterpret_cast<const std::byte*>(key.data()), key.size()});
        }

        RunBloomBuild("bloom_builder_add", bloom_views, [&] {
            infra::filter::BloomFilterBuilder builder(10, kBloomSeed);
            for (const auto view : bloom_views) builder.Add(view);
            return std::move(builder).Finish();
        });

        RunBloomBuild("bloom_builder_add_batch", bloom_views, [&] {
            infra::filter::BloomFilterBuilder builder(10, kBloomSeed);
            builder.AddBatch(std::span<const infra::ByteView>(
                bloom_views.data(), bloom_views.size()));
            return std::move(builder).Finish();
        });

        return 0;
    } catch (const std::exception& exception) {
        std::cerr << "infra_core_contention_benchmarks: "
                  << exception.what() << '\n';
        return 1;
    }
}
