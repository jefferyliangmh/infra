#include "infra/cache/sharded_lru_cache.hpp"
#include "infra/codec/crc32c.hpp"
#include "infra/containers/skip_list.hpp"
#include "infra/encoding/byte_codec.hpp"
#include "infra/encoding/prefix_block.hpp"
#include "infra/filter/bloom_filter.hpp"
#include "infra/hash/xxh64.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <barrier>
#include <chrono>
#include <cmath>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <iomanip>
#include <fstream>
#include <iostream>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;
constexpr std::size_t kItems = 4096;
std::size_t kRounds = 21;
std::size_t kSerialIterations = 30000;
std::size_t kParallelIterationsPerThread = 20000;
std::ofstream g_raw_samples;

std::atomic<std::uint64_t> g_sink{0};

infra::ByteView Bytes(std::string_view value) {
    return {reinterpret_cast<const std::byte*>(value.data()), value.size()};
}

std::string Key(std::size_t i) {
    auto number = std::to_string(i);
    return "key-" + std::string(6 - number.size(), '0') + number;
}

std::vector<std::string> MakeKeys() {
    std::vector<std::string> keys;
    keys.reserve(kItems);
    for (std::size_t i = 0; i < kItems; ++i) keys.push_back(Key(i));
    return keys;
}

double Median(const std::vector<double>& sorted_samples) {
    const auto middle = sorted_samples.size() / 2;
    if (sorted_samples.size() % 2 == 0) {
        return (sorted_samples[middle - 1] + sorted_samples[middle]) / 2.0;
    }
    return sorted_samples[middle];
}

double NearestRankPercentile(const std::vector<double>& sorted_samples,
                             double percentile) {
    const auto rank = static_cast<std::size_t>(
        std::ceil(percentile * static_cast<double>(sorted_samples.size())));
    return sorted_samples[std::max<std::size_t>(1, rank) - 1];
}

void PrintResult(std::string_view name, std::size_t threads,
                 std::size_t iterations, const std::vector<double>& samples) {
    auto sorted_samples = samples;
    std::sort(sorted_samples.begin(), sorted_samples.end());
    const double median = Median(sorted_samples);
    const double p95 = NearestRankPercentile(sorted_samples, 0.95);
    std::cout << name << ',' << threads << ',' << kItems << ',' << kRounds << ','
              << iterations << ',' << std::fixed << std::setprecision(2)
              << median << ',' << p95 << ',' << std::setprecision(0)
              << (1.0e9 / median) << '\n';
    if (g_raw_samples) {
        for (std::size_t round = 0; round < samples.size(); ++round)
            g_raw_samples << name << ',' << threads << ',' << round << ','
                          << std::fixed << std::setprecision(2) << samples[round] << '\n';
    }
}

template <class Function>
void RunSerial(std::string_view name, Function&& function,
               std::size_t iteration_count = kSerialIterations) {
    std::vector<double> samples;
    samples.reserve(kRounds);
    std::uint64_t local_sink = 0;

    const auto warmup_iterations = (std::min)(iteration_count, std::size_t{2048});
    for (std::size_t i = 0; i < warmup_iterations; ++i)
        local_sink += static_cast<std::uint64_t>(function(i % kItems));

    for (std::size_t round = 0; round < kRounds; ++round) {
        const auto start = Clock::now();
        for (std::size_t i = 0; i < iteration_count; ++i)
            local_sink += static_cast<std::uint64_t>(function(i % kItems));
        const auto stop = Clock::now();
        const auto elapsed =
            std::chrono::duration<double, std::nano>(stop - start).count();
        samples.push_back(elapsed / static_cast<double>(iteration_count));
    }

    g_sink.fetch_xor(local_sink, std::memory_order_relaxed);
    PrintResult(name, 1, iteration_count, samples);
}

template <class Function>
void RunParallel(std::string_view name, std::size_t thread_count,
                 Function&& function) {
    const std::size_t per_thread = kParallelIterationsPerThread;
    const std::size_t total_iterations = per_thread * thread_count;
    std::vector<double> samples;
    samples.reserve(kRounds);
    std::uint64_t combined_sink = 0;

    for (std::size_t round = 0; round < kRounds; ++round) {
        std::barrier gate(static_cast<std::ptrdiff_t>(thread_count + 1));
        std::vector<std::uint64_t> thread_sinks(thread_count, 0);
        std::vector<std::jthread> workers;
        workers.reserve(thread_count);

        for (std::size_t thread_id = 0; thread_id < thread_count; ++thread_id) {
            workers.emplace_back([&, thread_id] {
                gate.arrive_and_wait();
                std::uint64_t local = 0;
                for (std::size_t i = 0; i < per_thread; ++i) {
                    const auto index = (i + thread_id * 131u) % kItems;
                    local += static_cast<std::uint64_t>(function(thread_id, index));
                }
                thread_sinks[thread_id] = local;
                gate.arrive_and_wait();
            });
        }

        const auto start = Clock::now();
        gate.arrive_and_wait();
        gate.arrive_and_wait();
        const auto stop = Clock::now();
        workers.clear();

        for (const auto value : thread_sinks) combined_sink ^= value;
        const auto elapsed =
            std::chrono::duration<double, std::nano>(stop - start).count();
        samples.push_back(elapsed / static_cast<double>(total_iterations));
    }

    g_sink.fetch_xor(combined_sink, std::memory_order_relaxed);
    PrintResult(name, thread_count, total_iterations, samples);
}

} // namespace

bool ParsePositiveSize(std::string_view text, std::size_t& value) {
    std::size_t parsed = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), parsed);
    if (error != std::errc{} || end != text.data() + text.size() || parsed == 0)
        return false;
    value = parsed;
    return true;
}

int main(int argc, char** argv) {
    static_assert(Clock::is_steady);

    std::string raw_samples_path;
    for (int i = 1; i < argc; ++i) {
        const std::string_view option(argv[i]);
        if (option == "--long") {
            kRounds = 101;
            kSerialIterations = 150000;
            kParallelIterationsPerThread = 100000;
        } else if (option == "--rounds" || option == "--serial-iterations" ||
                   option == "--parallel-iterations" || option == "--raw-samples") {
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
            if (!ParsePositiveSize(value, parsed) || parsed > 1000000000u ||
                (option == "--rounds" && parsed > 1000u)) {
                std::cerr << "invalid value for " << option << '\n';
                return 2;
            }
            if (option == "--rounds") kRounds = parsed;
            else if (option == "--serial-iterations") kSerialIterations = parsed;
            else kParallelIterationsPerThread = parsed;
        } else {
            std::cerr << "usage: infra_benchmarks [--long] [--rounds N] "
                         "[--serial-iterations N] [--parallel-iterations N] "
                         "[--raw-samples FILE]\n";
            return 2;
        }
    }
    if (!raw_samples_path.empty()) {
        g_raw_samples.open(raw_samples_path);
        if (!g_raw_samples) {
            std::cerr << "failed to open raw sample file: " << raw_samples_path << '\n';
            return 2;
        }
        g_raw_samples << "benchmark,threads,round,ns_op\n";
    }

    std::array<std::byte, 4096> input{};
    for (std::size_t i = 0; i < input.size(); ++i)
        input[i] = static_cast<std::byte>((i * 131u + 17u) & 0xffu);

    const auto keys = MakeKeys();
    infra::encoding::PrefixBlockBuilder prefix_builder(16);
    infra::filter::BloomFilterBuilder bloom_builder(10, 0x51u);
    infra::containers::SkipList<std::string, std::uint64_t> skip_list;
    infra::cache::ShardedLRUCache<std::string, std::uint64_t> cache(1u << 20, 16);

    for (std::size_t i = 0; i < kItems; ++i) {
        const auto value = "value-" + std::to_string(i);
        if (!prefix_builder.Add(Bytes(keys[i]), Bytes(value))) {
            std::cerr << "prefix block setup failed\n";
            return 2;
        }
        bloom_builder.Add(Bytes(keys[i]));
        if (!skip_list.Insert(keys[i], i)) {
            std::cerr << "skip-list setup failed\n";
            return 2;
        }
        if (!cache.Insert(keys[i], std::make_shared<const std::uint64_t>(i),
                          sizeof(i))) {
            std::cerr << "cache setup failed\n";
            return 2;
        }
    }

    const auto prefix_bytes = prefix_builder.Finish();
    const infra::encoding::PrefixBlockReader prefix_reader(prefix_bytes);
    if (!prefix_reader.IsValid()) {
        std::cerr << "prefix block validation failed\n";
        return 2;
    }
    const auto bloom = std::move(bloom_builder).Finish();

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
              << ",cxx=23,hardware_threads=" << std::thread::hardware_concurrency()
              << ",clock=steady_clock\n";
    // Parallel timings include both start and completion barrier overhead.
    std::cout << "# parallel_timing_includes_start_and_completion_barriers=true\n";
    std::cout << "benchmark,threads,items,rounds,iterations,median_ns_op,"
                 "p95_ns_op,median_ops_second\n";

    RunSerial("crc32c_4k", [&](std::size_t) {
        return infra::codec::CRC32C::Compute(input);
    });
    RunSerial("xxh64_4k", [&](std::size_t i) {
        return infra::hash::XXH64::Compute(input, i & 7u);
    });
    RunSerial("varint32_encode_decode", [&](std::size_t i) {
        infra::encoding::ByteWriter writer;
        writer.WriteVarint32(static_cast<std::uint32_t>(i * 7919u));
        infra::encoding::ByteReader reader(writer.View());
        std::uint32_t value = 0;
        if (!reader.ReadVarint32(&value)) return 0u;
        return value;
    });
    std::vector<std::byte> prefix_found_key;
    prefix_found_key.reserve(64);
    RunSerial("prefix_block_validate_4096", [&](std::size_t) {
        const infra::encoding::PrefixBlockReader validated(prefix_bytes);
        return validated.IsValid() ? validated.EntryCount() : std::size_t{0};
    }, (std::min)(kSerialIterations, std::size_t{100}));
    RunSerial("prefix_block_find_4096", [&](std::size_t i) {
        std::span<const std::byte> found_value;
        return prefix_reader.Find(Bytes(keys[i]), &prefix_found_key, &found_value)
            ? found_value.size() + prefix_found_key.size() : 0u;
    });
    RunSerial("bloom_might_contain_4096", [&](std::size_t i) {
        return bloom.MightContain(Bytes(keys[i])) ? 1u : 0u;
    });
    RunSerial("skip_list_find_4096", [&](std::size_t i) {
        const auto found = skip_list.Find(keys[i]);
        return found.value_or(0);
    });
    RunSerial("sharded_lru_lookup_4096", [&](std::size_t i) {
        const auto found = cache.Lookup(keys[i]);
        return found ? *found : 0u;
    });

    const auto available = std::max(1u, std::thread::hardware_concurrency());
    std::vector<std::size_t> thread_counts{2, 4, 8};
    thread_counts.erase(
        std::remove_if(thread_counts.begin(), thread_counts.end(),
                       [available](std::size_t count) { return count > available; }),
        thread_counts.end());

    for (const auto thread_count : thread_counts) {
        RunParallel("bloom_might_contain_4096", thread_count,
                    [&](std::size_t, std::size_t i) {
                        return bloom.MightContain(Bytes(keys[i])) ? 1u : 0u;
                    });
        RunParallel("skip_list_find_4096", thread_count,
                    [&](std::size_t, std::size_t i) {
                        const auto found = skip_list.Find(keys[i]);
                        return found.value_or(0);
                    });
        RunParallel("sharded_lru_lookup_4096", thread_count,
                    [&](std::size_t, std::size_t i) {
                        const auto found = cache.Lookup(keys[i]);
                        return found ? *found : 0u;
                    });
    }

    std::cout << "# prefix_block_bytes=" << prefix_bytes.size()
              << ",bloom_bits=" << bloom.BitCount()
              << ",cache_items=" << cache.Size()
              << ",sink=" << g_sink.load(std::memory_order_relaxed) << '\n';
    return 0;
}
