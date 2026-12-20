#include "infra/filter/bloom_filter.hpp"
#include "../src/filter/bloom_filter_internal.hpp"
#include "infra/hash/xxh64.hpp"
#include "infra/core/byte_view.hpp"
#include "test_support.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

void TestEmptyFilterIsConservative() {
    infra::filter::BloomFilter empty;
    INFRA_CHECK(empty.Empty());
    INFRA_CHECK(empty.MightContain(infra::AsBytes("anything")));
}

void TestNoFalseNegatives() {
    infra::filter::BloomFilterBuilder builder(10, 123);
    std::vector<std::string> keys;
    keys.reserve(5000);
    for (int i = 0; i < 5000; ++i) {
        keys.push_back("key-" + std::to_string(i));
        builder.Add(infra::AsBytes(keys.back()));
    }
    INFRA_CHECK(builder.NumKeys() == keys.size());

    auto filter = std::move(builder).Finish();
    INFRA_CHECK(builder.NumKeys() == 0);
    INFRA_CHECK(!filter.Empty());
    INFRA_CHECK(filter.BitCount() >= keys.size() * 10);
    INFRA_CHECK(filter.ProbeCount() >= 1 && filter.ProbeCount() <= 30);
    for (const auto& key : keys) {
        INFRA_CHECK(filter.MightContain(infra::AsBytes(key)));
    }
}

void TestBatchAndRawHash() {
    std::vector<std::string> keys{"alpha", "beta", "gamma", "delta"};
    std::vector<infra::ByteView> views;
    for (const auto& key : keys) views.push_back(infra::AsBytes(key));

    infra::filter::BloomFilterBuilder batch(8, 77);
    batch.AddBatch(views);
    auto batch_filter = std::move(batch).Finish();

    infra::filter::BloomFilterBuilder singles(8, 77);
    for (const auto view : views) singles.Add(view);
    auto single_filter = std::move(singles).Finish();

    for (const auto view : views) {
        INFRA_CHECK(batch_filter.MightContain(view));
        INFRA_CHECK(batch_filter.MightContain(view) == single_filter.MightContain(view));
    }

    infra::filter::BloomFilterBuilder raw(8, 77);
    for (const auto view : views) raw.AddHash(infra::hash::XXH64::Compute(view, 77));
    auto raw_filter = std::move(raw).Finish();
    for (const auto view : views) INFRA_CHECK(raw_filter.MightContain(view));
}

void TestFalsePositiveRateIsBounded() {
    infra::filter::BloomFilterBuilder builder(10, 987654321);
    constexpr int kInserted = 10000;
    for (int i = 0; i < kInserted; ++i) {
        const auto key = "present-" + std::to_string(i);
        builder.Add(infra::AsBytes(key));
    }
    auto filter = std::move(builder).Finish();

    int false_positives = 0;
    constexpr int kQueries = 50000;
    for (int i = 0; i < kQueries; ++i) {
        const auto key = "absent-" + std::to_string(i);
        if (filter.MightContain(infra::AsBytes(key))) ++false_positives;
    }
    INFRA_CHECK(false_positives < kQueries / 20); // deterministic <5% guard
}

void TestProbeDeltaNeverStalls() {
    INFRA_CHECK(infra::filter::detail::BloomProbeDelta(0) == 0x9e3779b9u);
    INFRA_CHECK(infra::filter::detail::BloomProbeDelta(0x00000000ffffffffULL) ==
                0x9e3779b9u);
    INFRA_CHECK(infra::filter::detail::BloomProbeDelta(0x0000000100000000ULL) != 0);

    infra::filter::BloomFilterBuilder builder(10, 7);
    builder.AddHash(0);
    builder.AddHash(1);
    builder.AddHash(0xffffffffULL);
    const auto filter = std::move(builder).Finish();
    INFRA_CHECK(!filter.Empty());
    INFRA_CHECK(filter.BitCount() >= 64);
}

void TestConcurrentQueries() {
    infra::filter::BloomFilterBuilder builder(10, 456);
    std::vector<std::string> keys;
    for (int i = 0; i < 1000; ++i) {
        keys.push_back("concurrent-" + std::to_string(i));
        builder.Add(infra::AsBytes(keys.back()));
    }
    const auto filter = std::move(builder).Finish();

    std::atomic<int> failures{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < 8; ++t) {
        threads.emplace_back([&] {
            for (const auto& key : keys) {
                if (!filter.MightContain(infra::AsBytes(key))) {
                    failures.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    }
    for (auto& thread : threads) thread.join();
    INFRA_CHECK(failures.load(std::memory_order_relaxed) == 0);
}

} // namespace

int main() {
    try {
        TestEmptyFilterIsConservative();
        TestNoFalseNegatives();
        TestBatchAndRawHash();
        TestFalsePositiveRateIsBounded();
        TestProbeDeltaNeverStalls();
        TestConcurrentQueries();
        std::cout << "infra_filter_tests: PASS\n";
        return 0;
    } catch (const std::exception& exception) {
        std::cerr << "infra_filter_tests: FAIL: " << exception.what() << '\n';
        return 1;
    }
}
