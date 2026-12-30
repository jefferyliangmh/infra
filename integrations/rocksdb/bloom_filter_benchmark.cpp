#include "infra_bloom_filter_policy.hpp"

#include <algorithm>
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
           const std::vector<std::string>& absent_keys,
           bool negative_first) {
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

    // 先交错预热正/负两组 key 与 filter 位图，避免构建阶段刚访问过的正样本
    // 比负样本拥有更热的 CPU cache / 数据页；预热结果不计入 FP/FN 统计。
    const auto warm_count = std::max(keys.size(), absent_keys.size());
    for (std::size_t i = 0; i < warm_count; ++i) {
        // 每对 key 交替访问顺序，让正/负样本各有相同次数成为最后访问的一组。
        if ((i & 1u) == 0) {
            if (i < absent_keys.size()) (void)reader->MayMatch(Slice(absent_keys[i]));
            if (i < keys.size()) (void)reader->MayMatch(Slice(keys[i]));
        } else {
            if (i < keys.size()) (void)reader->MayMatch(Slice(keys[i]));
            if (i < absent_keys.size()) (void)reader->MayMatch(Slice(absent_keys[i]));
        }
    }

    const auto run_negative = [&] {
        const auto start = Clock::now();
        for (const auto& key : absent_keys) {
            result.false_positives += reader->MayMatch(Slice(key));
        }
        const auto end = Clock::now();
        result.negative_query_ms =
            std::chrono::duration<double, std::milli>(end - start).count();
    };
    const auto run_positive = [&] {
        const auto start = Clock::now();
        for (const auto& key : keys) {
            const bool matched = reader->MayMatch(Slice(key));
            result.positive_matches += matched;
            result.false_negatives += !matched;
        }
        const auto end = Clock::now();
        result.positive_query_ms =
            std::chrono::duration<double, std::milli>(end - start).count();
    };

    // 每轮反转正/负查询测量次序，消除固定先后顺序带来的 cache、温度和调度偏差。
    if (negative_first) {
        run_negative();
        run_positive();
    } else {
        run_positive();
        run_negative();
    }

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

void Print(const char* name, std::size_t round, bool negative_first,
           std::size_t key_count, std::size_t negative_queries,
           const Result& result) {
    const double false_positive_rate = negative_queries == 0
        ? 0.0
        : static_cast<double>(result.false_positives) /
              static_cast<double>(negative_queries);
    std::cout << name << ',' << round << ','
              << (negative_first ? "negative_first" : "positive_first") << ','
              << key_count << ',' << negative_queries << ',' << key_count << ','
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
            // 与 "present-" 前缀等长，避免不同 key 长度改变哈希工作量。
            absent_keys.push_back("missing-" + std::to_string(i));
        }

        BlockBasedTableOptions options;
        FilterBuildingContext context(options);
        std::unique_ptr<const FilterPolicy> rocks(NewBloomFilterPolicy(9.9));
        InfraBloomFilterPolicy infra(9.9, 0);

        std::cout
            << "policy,round,query_order,keys,negative_queries,positive_queries,build_ms,"
               "negative_query_ms,positive_query_ms,filter_bytes,false_positives,"
               "false_positive_rate,positive_matches,false_negatives\n";

        // 两种实现各执行一次不计入结果的预热，降低首次运行和冷代码路径偏差。
        (void)Run(*rocks, context, keys, absent_keys, true);
        (void)Run(infra, context, keys, absent_keys, false);

        for (std::size_t round = 0; round < rounds; ++round) {
            const auto phase = round % 4u;
            const bool rocks_first = phase == 0u || phase == 2u;
            const bool negative_first = phase == 0u || phase == 3u;
            if (rocks_first) {
                const auto rocks_result = Run(*rocks, context, keys, absent_keys, negative_first);
                Print("rocksdb_builtin", round, negative_first, key_count,
                      negative_query_count, rocks_result);
                const auto infra_result = Run(infra, context, keys, absent_keys, negative_first);
                Print("infra_adapter", round, negative_first, key_count,
                      negative_query_count, infra_result);
            } else {
                const auto infra_result = Run(infra, context, keys, absent_keys, negative_first);
                Print("infra_adapter", round, negative_first, key_count,
                      negative_query_count, infra_result);
                const auto rocks_result = Run(*rocks, context, keys, absent_keys, negative_first);
                Print("rocksdb_builtin", round, negative_first, key_count,
                      negative_query_count, rocks_result);
            }
        }
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "benchmark failed: " << error.what() << '\n';
        return 1;
    }
}
