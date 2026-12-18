#include "infra/codec/xxh64.hpp"
#include "test_support.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

namespace {
using infra::ByteView;
using infra::codec::XXH64;

struct OfficialVector final {
    std::size_t length;
    std::uint64_t seed;
    std::uint64_t expected;
};

// Upstream xxHash sanity vectors. Input is the deterministic sanity buffer used
// by xxHash tests: byteGen starts at PRIME32 and advances by PRIME64 per byte.
constexpr std::array<OfficialVector, 30> kOfficialVectors{{
    {0,    0x0000000000000000ULL, 0xEF46DB3751D8E999ULL},
    {0,    0x000000009E3779B1ULL, 0xAC75FDA2929B17EFULL},
    {1,    0x0000000000000000ULL, 0xE934A84ADB052768ULL},
    {1,    0x000000009E3779B1ULL, 0x5014607643A9B4C3ULL},
    {2,    0x0000000000000000ULL, 0x5D48CD60A77E23FFULL},
    {2,    0x000000009E3779B1ULL, 0x9E93152232D54A39ULL},
    {3,    0x0000000000000000ULL, 0xFF7E1959CB50794AULL},
    {3,    0x000000009E3779B1ULL, 0xAA8584E83660F7D1ULL},
    {4,    0x0000000000000000ULL, 0x9136A0DCA57457EEULL},
    {4,    0x000000009E3779B1ULL, 0xCAAB286BD8E9FDB5ULL},
    {7,    0x0000000000000000ULL, 0x6C83909A9F01ED25ULL},
    {7,    0x000000009E3779B1ULL, 0xF98D03B1AD6F9293ULL},
    {8,    0x0000000000000000ULL, 0xCDBCF538E71D1348ULL},
    {8,    0x000000009E3779B1ULL, 0xFE0C047A5353CDACULL},
    {15,   0x0000000000000000ULL, 0x180719316D622D84ULL},
    {15,   0x000000009E3779B1ULL, 0xD61105C20E91F99FULL},
    {16,   0x0000000000000000ULL, 0x98C90B57FDFCB55CULL},
    {16,   0x000000009E3779B1ULL, 0xC900AD2D536B607EULL},
    {31,   0x0000000000000000ULL, 0x299B39A290E6D783ULL},
    {31,   0x000000009E3779B1ULL, 0xDA673D5FEB5C1D79ULL},
    {32,   0x0000000000000000ULL, 0x18B216492BB44B70ULL},
    {32,   0x000000009E3779B1ULL, 0xB3F33BDF93ADE409ULL},
    {33,   0x0000000000000000ULL, 0x55C8DC3E578F5B59ULL},
    {33,   0x000000009E3779B1ULL, 0xE92C292F64BC3071ULL},
    {63,   0x0000000000000000ULL, 0xA9EFBE0FA0F3F4E7ULL},
    {63,   0x000000009E3779B1ULL, 0x6C911FADB05B6FC2ULL},
    {64,   0x0000000000000000ULL, 0xEF558F8ACAC2B5CDULL},
    {64,   0x000000009E3779B1ULL, 0xB5EEBA99264CC44FULL},
    {255,  0x0000000000000000ULL, 0xA80F35BB0DC8E3A7ULL},
    {4096, 0x0000000000000000ULL, 0xAB77F4AF85F4E70BULL},
}};

std::vector<std::byte> MakeOfficialSanityBuffer(std::size_t length) {
    std::vector<std::byte> data(length);
    std::uint64_t byte_generator = 2654435761ULL;
    constexpr std::uint64_t prime64 = 11400714785074694797ULL;

    for (auto& value : data) {
        value = static_cast<std::byte>((byte_generator >> 56) & 0xFFu);
        byte_generator *= prime64;
    }
    return data;
}

void TestOfficialVectors() {
    const auto data = MakeOfficialSanityBuffer(4096);
    for (const auto& vector : kOfficialVectors) {
        const ByteView input{data.data(), vector.length};
        INFRA_CHECK(XXH64::Compute(input, vector.seed) == vector.expected);
    }
}

void TestByteViewOffsetAndSeedSemantics() {
    const auto source = MakeOfficialSanityBuffer(257);
    std::vector<std::byte> unaligned(source.size() + 7);
    std::copy(source.begin(), source.end(), unaligned.begin() + 3);

    const ByteView offset_view{unaligned.data() + 3, source.size()};
    const ByteView aligned_view{source.data(), source.size()};

    INFRA_CHECK(XXH64::Compute(offset_view) == XXH64::Compute(aligned_view));
    INFRA_CHECK(XXH64::Compute(aligned_view, 0) != XXH64::Compute(aligned_view, 1));
    INFRA_CHECK(XXH64::Compute({}, 0) == 0xEF46DB3751D8E999ULL);
    INFRA_CHECK(XXH64::Compute({}, 0x9E3779B1ULL) == 0xAC75FDA2929B17EFULL);
}

void TestLengthBoundaries() {
    const auto data = MakeOfficialSanityBuffer(4096);
    constexpr std::array<std::size_t, 29> lengths{
        0, 1, 2, 3, 4, 5, 6, 7, 8, 9,
        15, 16, 17, 23, 24, 31, 32, 33, 39, 40,
        47, 48, 63, 64, 65, 127, 128, 255, 256
    };

    for (const auto length : lengths) {
        const ByteView input{data.data(), length};
        const auto digest = XXH64::Compute(input);
        INFRA_CHECK(digest == XXH64::Compute(input, 0));
        INFRA_CHECK(digest == XXH64::Compute(ByteView{input.data(), input.size()}));
    }
}

void TestConcurrentComputations() {
    const auto data = MakeOfficialSanityBuffer(4096);
    const ByteView input{data};
    constexpr std::uint64_t seed = 0xD6E8FEB86659FD93ULL;
    const auto expected = XXH64::Compute(input, seed);
    std::atomic<int> mismatches{0};
    std::vector<std::thread> workers;

    for (int worker = 0; worker < 8; ++worker) {
        workers.emplace_back([&] {
            for (int iteration = 0; iteration < 2000; ++iteration) {
                if (XXH64::Compute(input, seed) != expected) {
                    mismatches.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    }

    for (auto& worker : workers) {
        worker.join();
    }
    INFRA_CHECK(mismatches.load(std::memory_order_relaxed) == 0);
}
} // namespace

int main() {
    try {
        TestOfficialVectors();
        TestByteViewOffsetAndSeedSemantics();
        TestLengthBoundaries();
        TestConcurrentComputations();
        std::cout << "infra_xxh64_tests: PASS\n";
        return 0;
    } catch (const std::exception& exception) {
        std::cerr << "infra_xxh64_tests: FAIL: " << exception.what() << '\n';
        return 1;
    }
}
