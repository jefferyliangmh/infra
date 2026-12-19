#include "infra/codec/crc32c.hpp"

#include <array>
#include <cstddef>
#include <cstring>

#if defined(__aarch64__) || defined(_M_ARM64)
#define INFRA_CRC32C_HAS_SSE42 0
#elif (defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)) && \
    (defined(__GNUC__) || defined(__clang__) || defined(_MSC_VER))
#define INFRA_CRC32C_HAS_SSE42 1
#include <nmmintrin.h>
#if defined(_MSC_VER)
#include <intrin.h>
#else
#include <cpuid.h>
#endif
#else
#define INFRA_CRC32C_HAS_SSE42 0
#endif

namespace infra::codec {
namespace {

constexpr std::uint32_t kReflectedCastagnoliPolynomial = 0x82F63B78u;

[[nodiscard]] const std::array<std::uint32_t, 256>& CrcTable() noexcept {
    static const std::array<std::uint32_t, 256> table = [] {
        std::array<std::uint32_t, 256> result{};
        for (std::uint32_t i = 0; i < result.size(); ++i) {
            std::uint32_t value = i;
            for (int bit = 0; bit < 8; ++bit) {
                value = (value & 1u) != 0
                    ? (kReflectedCastagnoliPolynomial ^ (value >> 1))
                    : (value >> 1);
            }
            result[i] = value;
        }
        return result;
    }();
    return table;
}

} // namespace

CRC32C::Value CRC32C::Compute(ByteView input) noexcept {
    return Resolve()(0, input);
}

CRC32C::Value CRC32C::Extend(Value previous_crc, ByteView input) noexcept {
    return Resolve()(previous_crc, input);
}

CRC32C::Value CRC32C::ComputeSoftware(ByteView input) noexcept {
    return ExtendSoftware(0, input);
}

CRC32C::Value CRC32C::ExtendSoftware(
    Value previous_crc, ByteView input) noexcept {
    std::uint32_t crc = previous_crc ^ 0xFFFFFFFFu;
    const auto& table = CrcTable();

    for (const std::byte byte : input) {
        const auto value = std::to_integer<std::uint8_t>(byte);
        const auto index = static_cast<std::uint8_t>(crc ^ value);
        crc = table[index] ^ (crc >> 8);
    }

    return crc ^ 0xFFFFFFFFu;
}

bool CRC32C::HardwareAvailable() noexcept {
#if INFRA_CRC32C_HAS_SSE42
    static const bool available = []() noexcept {
#if defined(_MSC_VER)
        int registers[4]{};
        __cpuid(registers, 1);
        return (registers[2] & (1 << 20)) != 0;
#else
        unsigned int eax = 0;
        unsigned int ebx = 0;
        unsigned int ecx = 0;
        unsigned int edx = 0;
        if (__get_cpuid(1, &eax, &ebx, &ecx, &edx) == 0) {
            return false;
        }
        return (ecx & (1u << 20)) != 0;
#endif
    }();
    return available;
#else
    return false;
#endif
}

CRC32C::ImplFn CRC32C::Resolve() noexcept {
    // C++ guarantees thread-safe initialization of a function-local static.
    // No mutable process-wide configuration is exposed to race with Compute.
    static const ImplFn implementation =
        HardwareAvailable() ? &ComputeHardware : &ComputeSoftwareImpl;
    return implementation;
}

Crc32cBackend CRC32C::EffectiveBackend() noexcept {
    // Do not infer the selected backend from function-pointer identity:
    // link-time identical-code folding can merge the software-only stubs
    // on architectures where SSE4.2 is not compiled in.
    return HardwareAvailable()
        ? Crc32cBackend::hardware_sse42
        : Crc32cBackend::software;
}

CRC32C::Value CRC32C::ComputeSoftwareImpl(
    Value previous_crc, ByteView input) noexcept {
    return ExtendSoftware(previous_crc, input);
}

#if INFRA_CRC32C_HAS_SSE42 && (defined(__GNUC__) || defined(__clang__))
__attribute__((target("sse4.2")))
#endif
CRC32C::Value CRC32C::ComputeHardware(
    Value previous_crc, ByteView input) noexcept {
#if INFRA_CRC32C_HAS_SSE42
    std::uint32_t crc = previous_crc ^ 0xFFFFFFFFu;
    const auto* data = reinterpret_cast<const unsigned char*>(input.data());
    std::size_t remaining = input.size();

#if defined(__x86_64__) || defined(_M_X64)
    while (remaining >= sizeof(std::uint64_t)) {
        std::uint64_t word = 0;
        std::memcpy(&word, data, sizeof(word));
        crc = static_cast<std::uint32_t>(_mm_crc32_u64(crc, word));
        data += sizeof(word);
        remaining -= sizeof(word);
    }
#endif

    while (remaining >= sizeof(std::uint32_t)) {
        std::uint32_t word = 0;
        std::memcpy(&word, data, sizeof(word));
        crc = _mm_crc32_u32(crc, word);
        data += sizeof(word);
        remaining -= sizeof(word);
    }

    while (remaining > 0) {
        crc = _mm_crc32_u8(crc, *data);
        ++data;
        --remaining;
    }

    return crc ^ 0xFFFFFFFFu;
#else
    return ExtendSoftware(previous_crc, input);
#endif
}

} // namespace infra::codec
