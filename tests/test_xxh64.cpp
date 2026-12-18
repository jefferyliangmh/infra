#include "infra/hash/xxh64.hpp"
#include "infra/core/byte_view.hpp"
#include "test_support.hpp"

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
    INFRA_CHECK(XXH64::Compute(infra::AsBytes("a")) == 0xD24EC4F1A98C6E5BULL);
    INFRA_CHECK(XXH64::Compute(infra::AsBytes("abc")) == 0x44BC2CF5AD770999ULL);
    INFRA_CHECK(XXH64::Compute(infra::AsBytes("message digest")) == 0x066ED728FCEEB3BEULL);
    INFRA_CHECK(XXH64::Compute(infra::AsBytes("123456789")) == 0x8CB841DB40E6AE83ULL);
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
