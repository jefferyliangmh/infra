#include "infra/filter/bloom_filter.hpp"
#include "../src/filter/bloom_filter_internal.hpp"
#include "infra/hash/xxh64.hpp"
#include "test_support.hpp"
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {
using infra::filter::BloomFilter;
using infra::filter::BloomFilterBuilder;
using infra::filter::BloomFilterSerializationError;

void SetLE(std::vector<std::byte>& b, std::size_t off,
           std::uint64_t v, std::size_t n) {
    for (std::size_t i = 0; i < n; ++i) {
        b[off + i] = static_cast<std::byte>(v & 0xffu);
        v >>= 8;
    }
}

void TestEmptyAndFractional() {
    BloomFilter empty;
    INFRA_CHECK(empty.Empty());
    INFRA_CHECK(empty.MightContain(infra::AsBytes("x")));
    const auto empty_bytes = empty.Serialize();
    const auto empty_copy = BloomFilter::Deserialize(empty_bytes);
    INFRA_CHECK(empty_copy && empty_copy->Empty());
    INFRA_CHECK(empty_copy->Serialize() == empty_bytes);

    auto damaged_empty = empty_bytes;
    damaged_empty.back() ^= std::byte{0x01};
    INFRA_CHECK(BloomFilter::Deserialize(damaged_empty).error() ==
                BloomFilterSerializationError::checksum_mismatch);


    BloomFilterBuilder builder(9.9, 123);
    std::vector<std::string> keys;
    for (int i = 0; i < 5000; ++i) {
        keys.push_back("key-" + std::to_string(i));
        builder.Add(infra::AsBytes(keys.back()));
    }
    const auto filter = std::move(builder).Finish();
    INFRA_CHECK(filter.BitCount() >= keys.size() * 9);
    INFRA_CHECK(filter.ProbeCount() == 7);
    for (const auto& key : keys) INFRA_CHECK(filter.MightContain(infra::AsBytes(key)));
    BloomFilterBuilder six(6.0, 7), six5(6.5, 7);
    six.Add(infra::AsBytes("p")); six5.Add(infra::AsBytes("p"));
    INFRA_CHECK(std::move(six).Finish().ProbeCount() == 4);
    INFRA_CHECK(std::move(six5).Finish().ProbeCount() == 5);
}

void TestBatchRawAndFpRate() {
    std::vector<std::string> keys{"alpha", "beta", "gamma", "delta"};
    std::vector<infra::ByteView> views;
    for (const auto& key : keys) views.push_back(infra::AsBytes(key));
    BloomFilterBuilder batch(8, 77); batch.AddBatch(views);
    auto a = std::move(batch).Finish();
    BloomFilterBuilder single(8, 77);
    for (auto view : views) single.Add(view);
    auto b = std::move(single).Finish();
    for (auto view : views) INFRA_CHECK(a.MightContain(view) && a.MightContain(view) == b.MightContain(view));
    BloomFilterBuilder raw(8, 77);
    for (auto view : views) raw.AddHash(infra::hash::XXH64::Compute(view, 77));
    auto raw_filter = std::move(raw).Finish();
    for (auto view : views) INFRA_CHECK(raw_filter.MightContain(view));

    BloomFilterBuilder fp(10, 987654321);
    for (int i = 0; i < 10000; ++i) {
        const auto key = "present-" + std::to_string(i);
        fp.Add(infra::AsBytes(key));
    }
    const auto filter = std::move(fp).Finish();
    int false_positives = 0;
    for (int i = 0; i < 50000; ++i) {
        const auto key = "absent-" + std::to_string(i);
        false_positives += filter.MightContain(infra::AsBytes(key));
    }
    INFRA_CHECK(false_positives < 2500);
}

void TestSerializationRoundTrip() {
    BloomFilterBuilder builder(9.9, 0x123456789abcdef0ULL);
    std::vector<std::string> keys;
    for (int i = 0; i < 4096; ++i) {
        keys.push_back("persisted-" + std::to_string(i));
        builder.Add(infra::AsBytes(keys.back()));
    }
    const auto before = std::move(builder).Finish();
    const auto encoded = before.Serialize();
    const auto decoded = BloomFilter::Deserialize(encoded);
    INFRA_CHECK(decoded);
    INFRA_CHECK(decoded->BitCount() == before.BitCount());
    INFRA_CHECK(decoded->ProbeCount() == before.ProbeCount());
    for (const auto& key : keys) {
        const auto view = infra::AsBytes(key);
        INFRA_CHECK(before.MightContain(view) && decoded->MightContain(view));
    }
    for (int i = 0; i < 4096; ++i) {
        const auto absent = "not-present-" + std::to_string(i);
        const auto view = infra::AsBytes(absent);
        INFRA_CHECK(before.MightContain(view) == decoded->MightContain(view));
    }
    INFRA_CHECK(decoded->Serialize() == encoded);
}

void TestRejectsCorruption() {
    BloomFilterBuilder builder(10, 42);
    builder.Add(infra::AsBytes("entry"));
    const auto valid = std::move(builder).Finish().Serialize();
    INFRA_CHECK(BloomFilter::Deserialize({}).error() == BloomFilterSerializationError::input_too_small);
    auto bad = valid; bad[0] = std::byte{0};
    INFRA_CHECK(BloomFilter::Deserialize(bad).error() == BloomFilterSerializationError::invalid_magic);
    bad = valid; SetLE(bad, 8, 1, 2);
    INFRA_CHECK(BloomFilter::Deserialize(bad).error() == BloomFilterSerializationError::unsupported_version);
    bad = valid; SetLE(bad, 10, 35, 2);
    INFRA_CHECK(BloomFilter::Deserialize(bad).error() == BloomFilterSerializationError::invalid_header);
    bad = valid; SetLE(bad, 12, 9, 4);
    INFRA_CHECK(BloomFilter::Deserialize(bad).error() == BloomFilterSerializationError::unsupported_hash);
    bad = valid; SetLE(bad, 16, 0, 4);
    INFRA_CHECK(BloomFilter::Deserialize(bad).error() == BloomFilterSerializationError::invalid_parameters);
    bad = valid; SetLE(bad, 20, 63, 8);
    INFRA_CHECK(BloomFilter::Deserialize(bad).error() == BloomFilterSerializationError::invalid_parameters);
    bad = valid; bad.pop_back();
    INFRA_CHECK(BloomFilter::Deserialize(bad).error() == BloomFilterSerializationError::size_mismatch);
    bad = valid; bad.push_back(std::byte{0});
    INFRA_CHECK(BloomFilter::Deserialize(bad).error() == BloomFilterSerializationError::size_mismatch);

    // Structurally valid field corruption must be caught by the serialized CRC.
    bad = valid;
    bad[28] ^= std::byte{0x80}; // seed
    INFRA_CHECK(BloomFilter::Deserialize(bad).error() ==
                BloomFilterSerializationError::checksum_mismatch);
    bad = valid;
    bad[36] ^= std::byte{0x01}; // first Bloom word
    INFRA_CHECK(BloomFilter::Deserialize(bad).error() ==
                BloomFilterSerializationError::checksum_mismatch);
    bad = valid;
    bad.back() ^= std::byte{0x01}; // checksum trailer
    INFRA_CHECK(BloomFilter::Deserialize(bad).error() ==
                BloomFilterSerializationError::checksum_mismatch);
}

void TestConcurrentQueries() {
    BloomFilterBuilder builder(10, 456);
    std::vector<std::string> keys;
    for (int i = 0; i < 1000; ++i) {
        keys.push_back("concurrent-" + std::to_string(i));
        builder.Add(infra::AsBytes(keys.back()));
    }
    const auto filter = std::move(builder).Finish();
    std::atomic<int> failures{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < 8; ++t) threads.emplace_back([&] {
        for (const auto& key : keys)
            if (!filter.MightContain(infra::AsBytes(key))) failures.fetch_add(1);
    });
    for (auto& thread : threads) thread.join();
    INFRA_CHECK(failures.load() == 0);
}
} // namespace

int main() {
    try {
        TestEmptyAndFractional();
        TestBatchRawAndFpRate();
        TestSerializationRoundTrip();
        TestRejectsCorruption();
        TestConcurrentQueries();
        std::cout << "infra_filter_tests: PASS\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "infra_filter_tests: FAIL: " << e.what() << '\n';
        return 1;
    }
}
