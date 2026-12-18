#include "infra/hash/xxh64.hpp"

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace infra::hash {
namespace {

constexpr std::uint64_t kPrime1 = 0x9E3779B185EBCA87ULL;
constexpr std::uint64_t kPrime2 = 0xC2B2AE3D27D4EB4FULL;
constexpr std::uint64_t kPrime3 = 0x165667B19E3779F9ULL;
constexpr std::uint64_t kPrime4 = 0x85EBCA77C2B2AE63ULL;
constexpr std::uint64_t kPrime5 = 0x27D4EB2F165667C5ULL;

[[nodiscard]] std::uint32_t Read32LE(const std::byte* p) noexcept {
    return std::to_integer<std::uint32_t>(p[0])
        | (std::to_integer<std::uint32_t>(p[1]) << 8)
        | (std::to_integer<std::uint32_t>(p[2]) << 16)
        | (std::to_integer<std::uint32_t>(p[3]) << 24);
}

[[nodiscard]] std::uint64_t Read64LE(const std::byte* p) noexcept {
    return std::to_integer<std::uint64_t>(p[0])
        | (std::to_integer<std::uint64_t>(p[1]) << 8)
        | (std::to_integer<std::uint64_t>(p[2]) << 16)
        | (std::to_integer<std::uint64_t>(p[3]) << 24)
        | (std::to_integer<std::uint64_t>(p[4]) << 32)
        | (std::to_integer<std::uint64_t>(p[5]) << 40)
        | (std::to_integer<std::uint64_t>(p[6]) << 48)
        | (std::to_integer<std::uint64_t>(p[7]) << 56);
}

[[nodiscard]] std::uint64_t Round(
    std::uint64_t accumulator, std::uint64_t lane) noexcept {
    accumulator += lane * kPrime2;
    accumulator = std::rotl(accumulator, 31);
    return accumulator * kPrime1;
}

[[nodiscard]] std::uint64_t MergeRound(
    std::uint64_t accumulator, std::uint64_t value) noexcept {
    accumulator ^= Round(0, value);
    return accumulator * kPrime1 + kPrime4;
}

} // namespace

XXH64::Value XXH64::Compute(ByteView input, Value seed) noexcept {
    const std::byte* p = input.data();
    const std::byte* const end = p == nullptr ? nullptr : p + input.size();
    std::uint64_t hash = 0;

    if (input.size() >= 32) {
        const std::byte* const limit = end - 32;
        std::uint64_t v1 = seed + kPrime1 + kPrime2;
        std::uint64_t v2 = seed + kPrime2;
        std::uint64_t v3 = seed;
        std::uint64_t v4 = seed - kPrime1;

        do {
            v1 = Round(v1, Read64LE(p)); p += 8;
            v2 = Round(v2, Read64LE(p)); p += 8;
            v3 = Round(v3, Read64LE(p)); p += 8;
            v4 = Round(v4, Read64LE(p)); p += 8;
        } while (p <= limit);

        hash = std::rotl(v1, 1) + std::rotl(v2, 7)
             + std::rotl(v3, 12) + std::rotl(v4, 18);
        hash = MergeRound(hash, v1);
        hash = MergeRound(hash, v2);
        hash = MergeRound(hash, v3);
        hash = MergeRound(hash, v4);
    } else {
        hash = seed + kPrime5;
    }

    hash += static_cast<std::uint64_t>(input.size());

    while (p != end && static_cast<std::size_t>(end - p) >= 8) {
        const std::uint64_t lane = Round(0, Read64LE(p));
        hash ^= lane;
        hash = std::rotl(hash, 27) * kPrime1 + kPrime4;
        p += 8;
    }

    if (p != end && static_cast<std::size_t>(end - p) >= 4) {
        hash ^= static_cast<std::uint64_t>(Read32LE(p)) * kPrime1;
        hash = std::rotl(hash, 23) * kPrime2 + kPrime3;
        p += 4;
    }

    while (p != end) {
        hash ^= std::to_integer<std::uint64_t>(*p) * kPrime5;
        hash = std::rotl(hash, 11) * kPrime1;
        ++p;
    }

    hash ^= hash >> 33;
    hash *= kPrime2;
    hash ^= hash >> 29;
    hash *= kPrime3;
    hash ^= hash >> 32;
    return hash;
}

void XXH64::ComputeBatch(
    std::span<const ByteView> inputs,
    std::span<Value> output,
    Value seed) noexcept {
    const std::size_t count = (inputs.size() < output.size())
        ? inputs.size() : output.size();
    for (std::size_t i = 0; i < count; ++i) {
        output[i] = Compute(inputs[i], seed);
    }
}

} // namespace infra::hash
