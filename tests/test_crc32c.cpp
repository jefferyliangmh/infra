#include "infra/codec/crc32c.hpp"
#include "infra/core/byte_view.hpp"
#include "test_support.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <random>
#include <string>
#include <thread>
#include <vector>

namespace {
using infra::ByteView;
using infra::codec::CRC32C;

// Bit-at-a-time reference oracle. This deliberately does not use the production
// lookup table or hardware instructions.
std::uint32_t ReferenceExtend(std::uint32_t previous_crc, ByteView input) {
    std::uint32_t crc = previous_crc ^ 0xFFFFFFFFu;
    for (const std::byte byte : input) {
        crc ^= std::to_integer<std::uint8_t>(byte);
        for (int bit = 0; bit < 8; ++bit) {
            crc = (crc & 1u) != 0
                ? (0x82F63B78u ^ (crc >> 1))
                : (crc >> 1);
        }
    }
    return crc ^ 0xFFFFFFFFu;
}

std::uint32_t ReferenceCompute(ByteView input) {
    return ReferenceExtend(0, input);
}

void TestKnownVectors() {
    INFRA_CHECK(CRC32C::Compute({}) == 0x00000000u);
    INFRA_CHECK(CRC32C::Compute(infra::AsBytes("123456789")) == 0xE3069283u);

    const std::array<std::byte, 1> zero{std::byte{0}};
    INFRA_CHECK(CRC32C::Compute(zero) == 0x527D5351u);
    INFRA_CHECK(CRC32C::Compute(zero) == ReferenceCompute(zero));
}

void TestSoftwareAgainstIndependentOracle() {
    std::mt19937_64 random{0xC32C5EEDu};
    const std::array<std::size_t, 32> lengths{
        0, 1, 2, 3, 4, 5, 7, 8, 9, 15, 16, 17, 23, 24, 31, 32,
        33, 47, 48, 63, 64, 65, 127, 128, 255, 256, 511, 512,
        1023, 1024, 4095, 4096
    };

    for (const std::size_t length : lengths) {
        std::vector<std::byte> storage(length + 64);
        for (auto& value : storage) {
            value = static_cast<std::byte>(random() & 0xFFu);
        }

        for (std::size_t offset = 0; offset < 32; ++offset) {
            const ByteView input{storage.data() + offset, length};
            const auto expected = ReferenceCompute(input);
            INFRA_CHECK(CRC32C::ComputeSoftware(input) == expected);
            INFRA_CHECK(CRC32C::Compute(input) == expected);
        }
    }
}

void TestIncrementalExtension() {
    std::mt19937_64 random{42};
    std::vector<std::byte> data(256 * 1024 + 19);
    for (auto& value : data) {
        value = static_cast<std::byte>(random() & 0xFFu);
    }

    const ByteView full{data};
    const auto expected = ReferenceCompute(full);
    INFRA_CHECK(CRC32C::ComputeSoftware(full) == expected);
    INFRA_CHECK(CRC32C::Compute(full) == expected);

    std::uint32_t software_crc = 0;
    std::uint32_t selected_crc = 0;
    std::size_t offset = 0;
    const std::array<std::size_t, 8> chunk_sizes{
        0, 1, 13, 4097, 8192, 3, 16381, 65537
    };
    std::size_t chunk_index = 0;

    while (offset < full.size()) {
        const auto requested = chunk_sizes[chunk_index % chunk_sizes.size()];
        ++chunk_index;
        const auto amount = (std::min)(requested, full.size() - offset);
        const auto chunk = full.subspan(offset, amount);

        software_crc = CRC32C::ExtendSoftware(software_crc, chunk);
        selected_crc = CRC32C::Extend(selected_crc, chunk);
        offset += amount;
    }

    INFRA_CHECK(software_crc == expected);
    INFRA_CHECK(selected_crc == expected);
    INFRA_CHECK(CRC32C::ExtendSoftware(expected, {}) == expected);
    INFRA_CHECK(CRC32C::Extend(expected, {}) == expected);
}

void TestBackendSelection() {
    const auto backend = CRC32C::EffectiveBackend();
    if (CRC32C::HardwareAvailable()) {
        INFRA_CHECK(backend == infra::codec::Crc32cBackend::hardware_sse42);
    } else {
        INFRA_CHECK(backend == infra::codec::Crc32cBackend::software);
    }

    const auto message = infra::AsBytes("backend fallback and dispatch");
    INFRA_CHECK(CRC32C::Compute(message) == CRC32C::ComputeSoftware(message));
}

void TestConcurrentComputations() {
    std::vector<std::byte> data(64 * 1024);
    for (std::size_t i = 0; i < data.size(); ++i) {
        data[i] = static_cast<std::byte>((i * 31 + 7) & 0xFFu);
    }

    const ByteView input{data};
    const auto expected = ReferenceCompute(input);
    std::atomic<int> mismatches{0};
    std::vector<std::thread> workers;

    for (int worker = 0; worker < 8; ++worker) {
        workers.emplace_back([&] {
            for (int iteration = 0; iteration < 1000; ++iteration) {
                if (CRC32C::Compute(input) != expected) {
                    mismatches.fetch_add(1, std::memory_order_relaxed);
                }
                if (CRC32C::ComputeSoftware(input) != expected) {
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

void TestLargePayloadAndSubranges() {
    std::vector<std::byte> storage(4 * 1024 * 1024 + 32);
    std::mt19937_64 random{7};
    for (auto& value : storage) {
        value = static_cast<std::byte>(random() & 0xFFu);
    }

    const ByteView input{storage.data() + 3, storage.size() - 19};
    const auto expected = ReferenceCompute(input);
    INFRA_CHECK(CRC32C::ComputeSoftware(input) == expected);
    INFRA_CHECK(CRC32C::Compute(input) == expected);

    const auto first = input.first(input.size() / 3);
    const auto second = input.subspan(input.size() / 3);
    const auto crc = CRC32C::Extend(CRC32C::Compute(first), second);
    INFRA_CHECK(crc == expected);
}
} // namespace

int main() {
    try {
        TestKnownVectors();
        TestSoftwareAgainstIndependentOracle();
        TestIncrementalExtension();
        TestBackendSelection();
        TestConcurrentComputations();
        TestLargePayloadAndSubranges();
        std::cout << "infra_codec_tests: PASS\n";
        return 0;
    } catch (const std::exception& exception) {
        std::cerr << "infra_codec_tests: FAIL: " << exception.what() << '\n';
        return 1;
    }
}
