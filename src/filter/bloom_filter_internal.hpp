#pragma once

#include <cstdint>

namespace infra::filter::detail {

[[nodiscard]] inline constexpr std::uint32_t BloomProbeDelta(
    std::uint64_t hash) noexcept {
    const auto high = static_cast<std::uint32_t>(hash >> 32);
    const auto rotated = static_cast<std::uint32_t>((high >> 17) | (high << 15));
    return rotated == 0 ? 0x9e3779b9u : rotated;
}

}  // namespace infra::filter::detail
