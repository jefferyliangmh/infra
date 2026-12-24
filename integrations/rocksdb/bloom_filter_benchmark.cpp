#include "infra_bloom_filter_policy.hpp"

#include <rocksdb/table.h>
#include <table/block_based/filter_policy_internal.h>

#include <chrono>
#include <iomanip>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
using namespace ROCKSDB_NAMESPACE;
using Clock = std::chrono::steady_clock;

struct Result {
    double build_ms{};
    double negative_query_ms{};
    double positive_query_ms{};
    std::size_t bytes{};
    std::size_t false_positives{};
    std::size_t positive_matches{};
    std::size_t false_negatives{};
};

Result Run(const FilterPolicy& policy, const FilterBuildingContext& context,
           const std::vector<std::string>& keys,
           const std::vector<std::string>& absent_keys) {
    Result result;
    std::unique_ptr<FilterBitsBuilder> builder(policy.GetBuilderWithContext(context));

    const auto build_start = Clock::now();
    for (const auto& key : keys) {
        builder->AddKey(Slice(key));
    }
    std::unique_ptr<const char[]> storage;
    const auto encoded = builder->Finish(&storage);
    const auto build_end = Clock::now();

    result.build_ms =
        std::chrono::duration<double, std::milli>(build_end - build_start).count();
    result.bytes = encoded.size();

    std::unique_ptr<FilterBitsReader> reader(policy.GetFilterBitsReader(encoded));

    const auto negative_start = Clock::now();
    for (const auto& key : absent_keys) {
        result.false_positives += reader->MayMatch(Slice(key));
    }
    const auto negative_end = Clock::now();
    result.negative_query_ms =
        std::chrono::duration<double, std::milli>(negative_end - negative_start).count();

    const auto positive_start = Clock::now();
    for (const auto& key : keys) {
        const bool matched = reader->MayMatch(Slice(key));
        result.positive_matches += matched;
        result.false_negatives += !matched;
    }
    const auto positive_end = Clock::now();
    result.positive_query_ms =
        std::chrono::duration<double, std::milli>(positive_end - positive_start).count();

    if (result.false_negatives != 0) {
        throw std::runtime_error("Bloom filter produced false negatives");
    }
    return result;
}

std::size_t Arg(char* value, std::size_t fallback) {
    if (value == nullptr) {
        return fallback;
    }
    const auto parsed = std::stoull(value);
    if (parsed == 0) {
        throw std::invalid_argument("benchmark arguments must be positive");
    }
    return parsed;
}

void Print(const char* name, std::size_t round, std::size_t key_count,
           std::size_t negative_queries, const Result& result) {
    const double false_positive_rate = negative_queries == 0
        ? 0.0
        : static_cast<double>(result.false_positives) /
              static_cast<double>(negative_queries);
    std::cout << name << ',' << round << ',' << key_count << ','
              << negative_queries << ',' << key_count << ','
              << std::fixed << std::setprecision(3)
              << result.build_ms << ',' << result.negative_query_ms << ','
              << result.positive_query_ms << ',' << result.bytes << ','
              << result.false_positives << ',' << false_positive_rate << ','
              << result.positive_matches << ',' << result.false_negatives << '\n';
}
}  // namespace

int main(int argc, char** argv) {
    try {
        const auto rounds = Arg(argc > 1 ? argv[1] : nullptr, 21);
        const auto key_count = Arg(argc > 2 ? argv[2] : nullptr, 100000);
        const auto negative_query_count = Arg(argc > 3 ? argv[3] : nullptr, 100000);

        std::vector<std::string> keys;
        keys.reserve(key_count);
        for (std::size_t i = 0; i < key_count; ++i) {
            keys.push_back("present-" + std::to_string(i));
        }

        // 查询键在计时区间外生成，避免把字符串分配和格式化开销算入过滤器查询时间。
        std::vector<std::string> absent_keys;
        absent_keys.reserve(negative_query_count);
        for (std::size_t i = 0; i < negative_query_count; ++i) {
            absent_keys.push_back("absent-" + std::to_string(i));
        }

        BlockBasedTableOptions options;
        FilterBuildingContext context(options);
        std::unique_ptr<const FilterPolicy> rocks(NewBloomFilterPolicy(9.9));
        InfraBloomFilterPolicy infra(9.9, 0);

        std::cout
            << "policy,round,keys,negative_queries,positive_queries,build_ms,"
               "negative_query_ms,positive_query_ms,filter_bytes,false_positives,"
               "false_positive_rate,positive_matches,false_negatives\n";

        // 两种实现各执行一次不计入结果的预热，降低首次运行和冷代码路径偏差。
        (void)Run(*rocks, context, keys, absent_keys);
        (void)Run(infra, context, keys, absent_keys);

        for (std::size_t round = 0; round < rounds; ++round) {
            if ((round & 1u) == 0) {
                Print("rocksdb_builtin", round, key_count, negative_query_count,
                      Run(*rocks, context, keys, absent_keys));
                Print("infra_adapter", round, key_count, negative_query_count,
                      Run(infra, context, keys, absent_keys));
            } else {
                Print("infra_adapter", round, key_count, negative_query_count,
                      Run(infra, context, keys, absent_keys));
                Print("rocksdb_builtin", round, key_count, negative_query_count,
                      Run(*rocks, context, keys, absent_keys));
            }
        }
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "benchmark failed: " << error.what() << '\n';
        return 1;
    }
}
