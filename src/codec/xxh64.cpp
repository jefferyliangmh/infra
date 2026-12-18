#include "infra/codec/xxh64.hpp"

#include <bit>
#include <cstddef>
#include <cstdint>

namespace infra::codec {
namespace {

constexpr std::uint64_t kPrime1 = 0x9E3779B185EBCA87ULL;
constexpr std::uint64_t kPrime2 = 0xC2B2AE3D27D4EB4FULL;
constexpr std::uint64_t kPrime3 = 0x165667B19E3779F9ULL;
constexpr std::uint64_t kPrime4 = 0x85EBCA77C2B2AE63ULL;
constexpr std::uint64_t kPrime5 = 0x27D4EB2F165667C5ULL;

// Decode little-endian words explicitly. This makes the digest portable rather
// than relying on host-native memcpy loads or alignment assumptions.
[[nodiscard]] std::uint32_t ReadLE32(
    infra::ByteView input, std::size_t offset) noexcept {
    std::uint32_t value = 0;
    for (unsigned int index = 0; index < 4; ++index) {
        value |= static_cast<std::uint32_t>(
            std::to_integer<std::uint8_t>(input[offset + index])) << (index * 8);
    }
    return value;
}

[[nodiscard]] std::uint64_t ReadLE64(
    infra::ByteView input, std::size_t offset) noexcept {
    std::uint64_t value = 0;
    for (unsigned int index = 0; index < 8; ++index) {
        value |= static_cast<std::uint64_t>(
            std::to_integer<std::uint8_t>(input[offset + index])) << (index * 8);
    }
    return value;
}

[[nodiscard]] std::uint64_t Round(
    std::uint64_t accumulator, std::uint64_t lane) noexcept {
    accumulator += lane * kPrime2;
    accumulator = std::rotl(accumulator, 31);
    accumulator *= kPrime1;
    return accumulator;
}

[[nodiscard]] std::uint64_t MergeRound(
    std::uint64_t accumulator, std::uint64_t lane) noexcept {
    accumulator ^= Round(0, lane);
    accumulator = accumulator * kPrime1 + kPrime4;
    return accumulator;
}

[[nodiscard]] std::uint64_t Avalanche(std::uint64_t hash) noexcept {
    hash ^= hash >> 33;
    hash *= kPrime2;
    hash ^= hash >> 29;
    hash *= kPrime3;
    hash ^= hash >> 32;
    return hash;
}

} // namespace

XXH64::Value XXH64::Compute(ByteView input, Value seed) noexcept {
    const std::size_t length = input.size();
    std::size_t offset = 0;
    std::uint64_t hash = 0;

    if (length >= 32) {
        std::uint64_t lane1 = seed + kPrime1 + kPrime2;
        std::uint64_t lane2 = seed + kPrime2;
        std::uint64_t lane3 = seed;
        std::uint64_t lane4 = seed - kPrime1;

        do {
            lane1 = Round(lane1, ReadLE64(input, offset));
            offset += 8;
            lane2 = Round(lane2, ReadLE64(input, offset));
            offset += 8;
            lane3 = Round(lane3, ReadLE64(input, offset));
            offset += 8;
            lane4 = Round(lane4, ReadLE64(input, offset));
            offset += 8;
        } while (length - offset >= 32);

        hash = std::rotl(lane1, 1)
             + std::rotl(lane2, 7)
             + std::rotl(lane3, 12)
             + std::rotl(lane4, 18);
        hash = MergeRound(hash, lane1);
        hash = MergeRound(hash, lane2);
        hash = MergeRound(hash, lane3);
        hash = MergeRound(hash, lane4);
    } else {
        hash = seed + kPrime5;
    }

    hash += static_cast<std::uint64_t>(length);

    while (length - offset >= 8) {
        const std::uint64_t lane = Round(0, ReadLE64(input, offset));
        hash ^= lane;
        hash = std::rotl(hash, 27) * kPrime1 + kPrime4;
        offset += 8;
    }

    if (length - offset >= 4) {
        hash ^= static_cast<std::uint64_t>(ReadLE32(input, offset)) * kPrime1;
        hash = std::rotl(hash, 23) * kPrime2 + kPrime3;
        offset += 4;
    }

    while (offset < length) {
        const auto byte = std::to_integer<std::uint8_t>(input[offset]);
        hash ^= static_cast<std::uint64_t>(byte) * kPrime5;
        hash = std::rotl(hash, 11) * kPrime1;
        ++offset;
    }

    return Avalanche(hash);
}

} // namespace infra::codec
