#include "infra/hash/xxh64.hpp"
#include "infra/core/byte_view.hpp"
#include "test_support.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <random>
#include <string_view>
#include <thread>
#include <vector>

namespace {

void TestKnownVectors() {
    using infra::hash::XXH64;
    INFRA_CHECK(XXH64::Compute(infra::AsBytes("")) == 0xEF46DB3751D8E999ULL);
    INFRA_CHECK(XXH64::Compute(infra::ByteView{}) == 0xEF46DB3751D8E999ULL);
    INFRA_CHECK(XXH64::Compute(infra::AsBytes("a")) == 0xD24EC4F1A98C6E5BULL);
    INFRA_CHECK(XXH64::Compute(infra::AsBytes("abc")) == 0x44BC2CF5AD770999ULL);
    INFRA_CHECK(XXH64::Compute(infra::AsBytes("message digest")) == 0x066ED728FCEEB3BEULL);
    INFRA_CHECK(XXH64::Compute(infra::AsBytes("123456789")) == 0x8CB841DB40E6AE83ULL);
}

void TestOfficialReferenceVectorsAndUnalignedInputs() {
    using infra::hash::XXH64;
    // Official XXH64 sanity vectors and deterministic input generator from
    // Cyan4973/xxHash tests/sanity_test_vectors.h + tests/sanity_test.c.
    // The upstream generator starts at PRIME32 and multiplies by PRIME64
    // after emitting each high byte.
    struct Vector final {
        std::size_t length;
        std::uint64_t seed;
        std::uint64_t expected;
    };
    constexpr std::array<Vector, 21> vectors{{
        {0, 0ULL, 0xEF46DB3751D8E999ULL},
        {1, 0ULL, 0xE934A84ADB052768ULL},
        {7, 0ULL, 0x6C83909A9F01ED25ULL},
        {31, 0ULL, 0x299B39A290E6D783ULL},
        {32, 0ULL, 0x18B216492BB44B70ULL},
        {33, 0ULL, 0x55C8DC3E578F5B59ULL},
        {63, 0ULL, 0xA9EFBE0FA0F3F4E7ULL},
        {64, 0ULL, 0xEF558F8ACAC2B5CDULL},
        {65, 0ULL, 0xDE0F20DC2631AF7AULL},
        {127, 0ULL, 0x3C7A21119AA662B0ULL},
        {255, 0ULL, 0xA80F35BB0DC8E3A7ULL},
        {256, 0ULL, 0x5E3F5BF94D574981ULL},
        {1024, 0ULL, 0x4775BF7CACE4D177ULL},
        {4096, 0ULL, 0xAB77F4AF85F4E70BULL},
        {31, 0x9E3779B1ULL, 0xDA673D5FEB5C1D79ULL},
        {32, 0x9E3779B1ULL, 0xB3F33BDF93ADE409ULL},
        {33, 0x9E3779B1ULL, 0xE92C292F64BC3071ULL},
        {64, 0x9E3779B1ULL, 0xB5EEBA99264CC44FULL},
        {65, 0x9E3779B1ULL, 0xD3F6FF3941E310CAULL},
        {255, 0x9E3779B1ULL, 0x8E7A59762640754FULL},
        {256, 0x9E3779B1ULL, 0x34733CBD9CC1B0D5ULL},
    }};

    std::vector<std::byte> reference(4096);
    std::uint64_t byte_generator = 2654435761ULL;
    for (auto& byte : reference) {
        byte = static_cast<std::byte>(byte_generator >> 56);
        byte_generator *= 11400714785074694797ULL;
    }

    std::vector<std::byte> unaligned(reference.size() + 8);
    for (const auto& vector : vectors) {
        for (std::size_t offset = 0; offset < 8; ++offset) {
            std::copy_n(reference.begin(), vector.length, unaligned.begin() +
                        static_cast<std::ptrdiff_t>(offset));
            const infra::ByteView input{
                unaligned.data() + offset, vector.length};
            INFRA_CHECK(XXH64::Compute(input, vector.seed) == vector.expected);
        }
    }
}

void TestSeedChangesHash() {
    using infra::hash::XXH64;
    const auto input = infra::AsBytes("seeded xxhash");
    INFRA_CHECK(XXH64::Compute(input, 0) != XXH64::Compute(input, 1));
    INFRA_CHECK(XXH64::Compute(input, 42) == XXH64::Compute(input, 42));
}

void TestBoundaryLengthsAndOffsets() {
    using infra::hash::XXH64;
    std::mt19937_64 random{0x5848583634ULL};
    const std::array<std::size_t, 27> lengths{
        0, 1, 2, 3, 4, 7, 8, 9, 15, 16, 17, 23, 24, 31,
        32, 33, 39, 40, 47, 48, 63, 64, 65, 127, 255, 1024, 4096
    };

    for (const auto length : lengths) {
        std::vector<std::byte> bytes(length + 16);
        for (auto& byte : bytes) {
            byte = static_cast<std::byte>(random() & 0xFFu);
        }

        for (std::size_t offset = 0; offset < 8; ++offset) {
            const infra::ByteView view{bytes.data() + offset, length};
            INFRA_CHECK(XXH64::Compute(view) == XXH64::Compute(view, 0));
            INFRA_CHECK(XXH64::Compute(view, 17) == XXH64::Compute(view, 17));
        }
    }
}

void TestBatchMatchesSingle() {
    using infra::hash::XXH64;
    std::vector<std::string_view> strings{
        "", "a", "abc", "a longer key for the hash batch",
        "01234567890123456789012345678901",
        "0123456789012345678901234567890123456789"
    };

    std::vector<infra::ByteView> inputs;
    inputs.reserve(strings.size());
    for (const auto value : strings) inputs.push_back(infra::AsBytes(value));

    std::vector<XXH64::Value> output(inputs.size() + 2, 0xDEADBEEF);
    XXH64::ComputeBatch(inputs, output, 99);
    for (std::size_t i = 0; i < inputs.size(); ++i) {
        INFRA_CHECK(output[i] == XXH64::Compute(inputs[i], 99));
    }
    INFRA_CHECK(output[inputs.size()] == 0xDEADBEEF);
    INFRA_CHECK(output[inputs.size() + 1] == 0xDEADBEEF);

    std::array<XXH64::Value, 2> short_output{0, 0};
    XXH64::ComputeBatch(inputs, short_output);
    INFRA_CHECK(short_output[0] == XXH64::Compute(inputs[0]));
    INFRA_CHECK(short_output[1] == XXH64::Compute(inputs[1]));
}

void TestConcurrentCalls() {
    using infra::hash::XXH64;
    const auto input = infra::AsBytes("concurrent stateless xxh64 input");
    const auto expected = XXH64::Compute(input, 1234);
    std::array<std::thread, 8> workers;
    std::atomic<int> mismatches{0};

    for (auto& worker : workers) {
        worker = std::thread([&] {
            for (int i = 0; i < 10000; ++i) {
                if (XXH64::Compute(input, 1234) != expected) {
                    mismatches.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    }
    for (auto& worker : workers) worker.join();
    INFRA_CHECK(mismatches.load(std::memory_order_relaxed) == 0);
}

} // namespace

int main() {
    try {
        TestKnownVectors();
        TestOfficialReferenceVectorsAndUnalignedInputs();
        TestSeedChangesHash();
        TestBoundaryLengthsAndOffsets();
        TestBatchMatchesSingle();
        TestConcurrentCalls();
        std::cout << "infra_hash_tests: PASS\n";
        return 0;
    } catch (const std::exception& exception) {
        std::cerr << "infra_hash_tests: FAIL: " << exception.what() << '\n';
        return 1;
    }
}
