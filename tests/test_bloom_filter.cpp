#include "infra/filter/bloom_filter.hpp"
#include "infra/codec/crc32c.hpp"
#include "../src/filter/bloom_filter_internal.hpp"
#include "infra/hash/xxh64.hpp"
#include "test_support.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <numeric>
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

std::uint64_t GetLE(const std::vector<std::byte>& bytes,
                    std::size_t offset, std::size_t width) {
    std::uint64_t value = 0;
    for (std::size_t i = 0; i < width; ++i) {
        value |= static_cast<std::uint64_t>(
            std::to_integer<std::uint8_t>(bytes[offset + i])) << (8 * i);
    }
    return value;
}

// 构造历史 v2/hash id 1 的真实编码样本：其 Bloom 位图使用旧版偶数步长语义。
std::vector<std::byte> MakeLegacyV2BloomBlob(
    const std::vector<std::string>& keys, std::size_t bit_count,
    std::size_t probes, std::uint64_t seed) {
    std::vector<std::uint64_t> words(bit_count / 64, 0);
    for (const auto& key : keys) {
        const auto hash = infra::hash::XXH64::Compute(infra::AsBytes(key), seed);
        std::uint64_t pos = static_cast<std::uint32_t>(hash);
        const auto delta = infra::filter::detail::BloomProbeDelta(hash);
        for (std::size_t i = 0; i < probes; ++i) {
            const auto bit = static_cast<std::size_t>(pos % bit_count);
            words[bit / 64] |= std::uint64_t{1} << (bit % 64);
            pos += delta;
        }
    }

    constexpr std::size_t header_size = 36;
    const auto payload_size = header_size + words.size() * sizeof(std::uint64_t);
    std::vector<std::byte> encoded(payload_size + sizeof(std::uint32_t));
    constexpr char magic[8] = {'I', 'N', 'F', 'R', 'A', 'B', 'F', '\0'};
    for (std::size_t i = 0; i < 8; ++i)
        encoded[i] = static_cast<std::byte>(magic[i]);
    SetLE(encoded, 8, 2, 2);
    SetLE(encoded, 10, header_size, 2);
    SetLE(encoded, 12, 1, 4);
    SetLE(encoded, 16, probes, 4);
    SetLE(encoded, 20, bit_count, 8);
    SetLE(encoded, 28, seed, 8);
    for (std::size_t i = 0; i < words.size(); ++i)
        SetLE(encoded, header_size + i * 8, words[i], 8);
    const auto checksum = infra::codec::CRC32C::Compute(
        infra::ByteView{encoded.data(), payload_size});
    SetLE(encoded, payload_size, checksum, 4);
    return encoded;
}

void TestProbeCycleProperties() {
    using infra::filter::detail::BloomProbeDelta;
    using infra::filter::detail::BloomProbeDeltaOdd;

    // 旧映射确实可能产生偶数步长：64 位 bitset 配 delta=64 时周期只有 1。
    const auto even_delta_hash = std::uint64_t{0x00800000} << 32;
    const auto legacy_even_delta = BloomProbeDelta(even_delta_hash);
    INFRA_CHECK(legacy_even_delta == 64u);
    INFRA_CHECK(64 / std::gcd(std::size_t{64},
              static_cast<std::size_t>(legacy_even_delta) % 64) == 1);
    const auto odd_delta = BloomProbeDeltaOdd(even_delta_hash);
    INFRA_CHECK(odd_delta == 65u);
    INFRA_CHECK(64 / std::gcd(std::size_t{64},
              static_cast<std::size_t>(odd_delta) % 64) == 64);

    // 奇数步长不必与 bit_count 互质：此例周期为 64 而不是 192，
    // 但仍大于等于最大探测次数 30，因此探测位置不会重复。
    const auto odd_non_coprime_hash = std::uint64_t{0x00060000} << 32;
    const auto odd_non_coprime_delta = BloomProbeDeltaOdd(odd_non_coprime_hash);
    INFRA_CHECK(odd_non_coprime_delta == 3u);
    const auto partial_cycle = 192 / std::gcd(
        std::size_t{192}, static_cast<std::size_t>(odd_non_coprime_delta));
    INFRA_CHECK(partial_cycle == 64);
    INFRA_CHECK(partial_cycle < 192);
    INFRA_CHECK(partial_cycle >= 30);

    constexpr std::array<std::size_t, 7> bit_counts{
        64, 128, 192, 320, 576, 960, 4096
    };
    for (const auto bit_count : bit_counts) {
        std::vector<std::uint8_t> seen(bit_count, 0);
        for (std::uint32_t high = 0; high < 256; ++high) {
            const auto hash = (static_cast<std::uint64_t>(high) << 32) |
                              0x12345678u;
            const auto delta = BloomProbeDeltaOdd(hash);
            INFRA_CHECK(delta != 0 && (delta & 1u) != 0);
            const auto reduced_delta = static_cast<std::size_t>(delta) % bit_count;
            const auto period = bit_count / std::gcd(bit_count, reduced_delta);
            INFRA_CHECK(period >= 64);

            std::fill(seen.begin(), seen.end(), 0);
            std::uint64_t pos = static_cast<std::uint32_t>(hash);
            for (std::size_t probe = 0; probe < 30; ++probe) {
                const auto bit = static_cast<std::size_t>(pos % bit_count);
                INFRA_CHECK(seen[bit] == 0);
                seen[bit] = 1;
                pos += delta;
            }
        }
    }
}

void TestProbeCursorMatchesModuloReference() {
    using infra::filter::detail::BloomProbeCursor;
    using infra::filter::detail::BloomProbeDelta;
    using infra::filter::detail::BloomProbeDeltaOdd;

    constexpr std::array<std::size_t, 9> bit_counts{
        64, 128, 192, 320, 576, 960, 4096, 65536, 990016
    };
    constexpr std::array<std::uint32_t, 6> low_bits{
        0u, 1u, 63u, 64u, 0x12345678u, 0xffffffffu
    };
    for (const auto bit_count : bit_counts) {
        for (std::uint32_t high = 0; high < 256; ++high) {
            for (const auto low : low_bits) {
                const auto hash = (static_cast<std::uint64_t>(high) << 32) | low;
                const std::array<std::uint32_t, 2> deltas{
                    BloomProbeDelta(hash), BloomProbeDeltaOdd(hash)
                };
                for (const auto delta : deltas) {
                    BloomProbeCursor cursor(low, delta, bit_count);
                    std::uint64_t reference_position = low;
                    for (std::size_t probe = 0; probe < 30; ++probe) {
                        const auto expected = static_cast<std::size_t>(
                            reference_position % bit_count);
                        const auto actual = cursor.WordIndex() * 64 +
                                            cursor.BitOffset();
                        INFRA_CHECK(actual == expected);
                        INFRA_CHECK(cursor.Mask() ==
                                    (std::uint64_t{1} << (expected & 63u)));
                        cursor.Advance();
                        reference_position += delta;
                    }
                }
            }
        }
    }
}

void TestLegacyV2Compatibility() {
    constexpr std::uint64_t seed = 0x123456789abcdef0ULL;
    std::vector<std::string> keys;

    // 选择一个旧步长能被 64 整除的真实 key，使旧版 64-bit filter 的探测周期为 1。
    // 旧映射会反复检查同一个 bit；若错误地按 hash id 2 查询，第二次探测就会落到未设置的 bit。
    for (std::uint64_t i = 0; i < 10000; ++i) {
        auto key = "legacy-key-" + std::to_string(i);
        const auto hash = infra::hash::XXH64::Compute(infra::AsBytes(key), seed);
        if (infra::filter::detail::BloomProbeDelta(hash) % 64u == 0) {
            keys.push_back(std::move(key));
            break;
        }
    }
    INFRA_CHECK(keys.size() == 1);

    const auto legacy_hash = infra::hash::XXH64::Compute(infra::AsBytes(keys.front()), seed);
    const auto legacy_delta = infra::filter::detail::BloomProbeDelta(legacy_hash);
    INFRA_CHECK(legacy_delta % 64u == 0);
    INFRA_CHECK(infra::filter::detail::BloomProbeDeltaOdd(legacy_hash) % 64u == 1u);
    INFRA_CHECK(64 / std::gcd(std::size_t{64},
              static_cast<std::size_t>(legacy_delta) % 64) == 1);

    const auto encoded = MakeLegacyV2BloomBlob(keys, 64, 7, seed);
    INFRA_CHECK(GetLE(encoded, 8, 2) == 2);
    INFRA_CHECK(GetLE(encoded, 12, 4) == 1);
    const auto decoded = BloomFilter::Deserialize(encoded);
    INFRA_CHECK(decoded);
    INFRA_CHECK(decoded->MightContain(infra::AsBytes(keys.front())));
    INFRA_CHECK(decoded->Serialize() == encoded);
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
    INFRA_CHECK(GetLE(encoded, 12, 4) == 2);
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
        TestProbeCycleProperties();
        TestProbeCursorMatchesModuloReference();
        TestLegacyV2Compatibility();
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
