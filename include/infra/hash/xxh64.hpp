#pragma once

#include "infra/core/byte_view.hpp"

#include <cstddef>
#include <cstdint>
#include <span>

namespace infra::hash {

// Stateless XXH64 (xxHash version 0.6/0.8 compatible) with explicit
// little-endian input decoding. This is a non-cryptographic hash.
class XXH64 final {
public:
    using Value = std::uint64_t;

    XXH64() = delete;

    [[nodiscard]] static Value Compute(ByteView input, Value seed = 0) noexcept;

    // Hashes each borrowed input independently. Output must contain at least
    // inputs.size() elements. No input view is retained after this call.
    static void ComputeBatch(
        std::span<const ByteView> inputs,
        std::span<Value> output,
        Value seed = 0) noexcept;
};

} // namespace infra::hash
