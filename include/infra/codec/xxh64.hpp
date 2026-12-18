#pragma once

#include "infra/core/byte_view.hpp"

#include <cstdint>

namespace infra::codec {

// XXH64 is a fast, non-cryptographic 64-bit hash. It is not suitable for
// authentication or adversarial integrity checks.
class XXH64 final {
public:
    using Value = std::uint64_t;

    XXH64() = delete;

    // Computes the standard XXH64 digest. seed is part of the stable algorithm
    // contract; the same bytes and seed produce the same result on all platforms.
    [[nodiscard]] static Value Compute(ByteView input, Value seed = 0) noexcept;
};

} // namespace infra::codec
