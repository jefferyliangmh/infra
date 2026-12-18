#include "infra/core/byte_view.hpp"
#include "infra/containers/skip_list.hpp"
#include "infra/filter/bloom_filter.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace {
using Clock = std::chrono::steady_clock;

struct Options final {
    std::size_t rounds{21};
    std::size_t iterations{30000};
    std::string raw_samples;
};

bool ParsePositive(std::string_view text, std::size_t& output) {
    std::size_t parsed = 0;
    const auto [end, error] = std::from_chars(
        text.data(), text.data() + text.size(), parsed);
    if (error != std::errc{} || end != text.data() + text.size() || parsed == 0) {
        return false;
    }
    output = parsed;
    return true;
}

double Median(const std::vector<double>& sorted) {
    const auto middle = sorted.size() / 2;
    if (sorted.size() % 2 == 0) {
        return (sorted[middle - 1] + sorted[middle]) / 2.0;
    }
    return sorted[middle];
}

double P95(const std::vector<double>& sorted) {
    const auto rank = static_cast<std::size_t>(
        std::ceil(0.95 * static_cast<double>(sorted.size())));
    return sorted[std::max<std::size_t>(1, rank) - 1];
}

std::string Key(std::size_t index) {
    return "workload-key-" + std::to_string(index);
}

struct ReadPath final {
    explicit ReadPath(std::size_t count)
        : keys(count), misses(count), index(),
          filter(std::move(infra::filter::BloomFilterBuilder(1, 1)).Finish()) {
        infra::filter::BloomFilterBuilder builder(count, 0x5a17u);
        for (std::size_t i = 0; i < count; ++i) {
            keys[i] = Key(i);
            misses[i] = "absent-" + std::to_string(i);
            builder.Add(infra::ByteView(
                reinterpret_cast<const std::byte*>(keys[i].data()), keys[i].size()));
            if (!index.Insert(keys[i], static_cast<std::uint64_t>(i))) {
                throw std::runtime_error("failed to build workload SkipList");
            }
        }
        filter = std::move(builder).Finish();
    }

    bool Find(const std::string& key) const {
        const infra::ByteView bytes(
            reinterpret_cast<const std::byte*>(key.data()), key.size());
        if (!filter.MightContain(bytes)) return false;
        return index.Find(key).has_value();
    }

    std::vector<std::string> keys;
    std::vector<std::string> misses;
    infra::containers::SkipList<std::string, std::uint64_t> index;
    infra::filter::BloomFilter filter;
};

void RunWorkload(
    const ReadPath& path, std::size_t miss_every, std::string_view label,
    const Options& options, std::ofstream& raw) {
    std::vector<double> samples;
    samples.reserve(options.rounds);
    std::uint64_t sink = 0;
    for (std::size_t round = 0; round < options.rounds; ++round) {
        const auto start = Clock::now();
        for (std::size_t i = 0; i < options.iterations; ++i) {
            const auto key_index = (i * 131u + round * 17u) % path.keys.size();
            const bool miss = miss_every != 0 && (i % miss_every == 0);
            sink += path.Find(miss ? path.misses[key_index] : path.keys[key_index]);
        }
        const auto elapsed = std::chrono::duration<double, std::nano>(
            Clock::now() - start).count();
        samples.push_back(elapsed / static_cast<double>(options.iterations));
    }
    auto sorted = samples;
    std::sort(sorted.begin(), sorted.end());
    const double median = Median(sorted);
    const double p95 = P95(sorted);
    const double hit_ratio = miss_every == 0 ? 1.0 :
        1.0 - 1.0 / static_cast<double>(miss_every);
    std::cout << label << ',' << path.keys.size() << ','
              << std::fixed << std::setprecision(2) << hit_ratio << ','
              << options.rounds << ',' << options.iterations << ','
              << median << ',' << p95 << ',' << std::setprecision(0)
              << (1.0e9 / median) << ',' << sink << '\n';
    if (raw) {
        for (std::size_t i = 0; i < samples.size(); ++i) {
            raw << label << ',' << path.keys.size() << ',' << hit_ratio << ','
                << i << ',' << std::fixed << std::setprecision(2)
                << samples[i] << '\n';
        }
    }
}
} // namespace

int main(int argc, char** argv) {
    Options options;
    for (int i = 1; i < argc; ++i) {
        const std::string_view option(argv[i]);
        if (option != "--rounds" && option != "--iterations" &&
            option != "--raw-samples") {
            std::cerr << "usage: infra_workload_benchmarks [--rounds N] "
                         "[--iterations N] [--raw-samples FILE]\n";
            return 2;
        }
        if (++i >= argc) {
            std::cerr << "missing value for " << option << '\n';
            return 2;
        }
        const std::string_view value(argv[i]);
        if (option == "--raw-samples") {
            options.raw_samples.assign(value);
            if (options.raw_samples.empty()) return 2;
        } else {
            std::size_t parsed = 0;
            if (!ParsePositive(value, parsed) || parsed > 1000000000u ||
                (option == "--rounds" && parsed > 1000u)) {
                std::cerr << "invalid value for " << option << '\n';
                return 2;
            }
            if (option == "--rounds") options.rounds = parsed;
            else options.iterations = parsed;
        }
    }

    std::ofstream raw;
    if (!options.raw_samples.empty()) {
        raw.open(options.raw_samples);
        if (!raw) {
            std::cerr << "failed to open raw sample file\n";
            return 2;
        }
        raw << "workload,items,hit_ratio,round,ns_op\n";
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
              << ",cxx=23,clock=steady_clock,seed=0x5a17\n";
    std::cout << "workload,items,hit_ratio,rounds,iterations,median_ns_op,"
                 "p95_ns_op,median_ops_second,checksum\n";

    for (const auto count : {256u, 4096u, 16384u}) {
        const ReadPath path(count);
        RunWorkload(path, 0, "bloom_skiplist_read_100pct_hit", options, raw);
        RunWorkload(path, 10, "bloom_skiplist_read_90pct_hit", options, raw);
        RunWorkload(path, 2, "bloom_skiplist_read_50pct_hit", options, raw);
    }
    return 0;
}
