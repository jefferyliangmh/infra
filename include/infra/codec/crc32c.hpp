#pragma once

#include "infra/core/byte_view.hpp"

#include <cstdint>

namespace infra::codec {

enum class Crc32cBackend {
    software,
    hardware_sse42
};

// CRC-32C / Castagnoli. The reflected polynomial, initial/final XOR, and output
// value are fixed by the algorithm; Compute/Extend are safe for concurrent calls.
// The hardware path is selected once at first use after a runtime CPU feature check.
class CRC32C final {
public:
    using Value = std::uint32_t;

    CRC32C() = delete;

    [[nodiscard]] static Value Compute(ByteView input) noexcept;
    [[nodiscard]] static Value Extend(Value previous_crc, ByteView input) noexcept;

    // Portable table-driven implementation, exposed for diagnostics and A/B tests.
    [[nodiscard]] static Value ComputeSoftware(ByteView input) noexcept;
    [[nodiscard]] static Value ExtendSoftware(Value previous_crc, ByteView input) noexcept;

    [[nodiscard]] static bool HardwareAvailable() noexcept;
    [[nodiscard]] static Crc32cBackend EffectiveBackend() noexcept;

private:
    using ImplFn = Value (*)(Value, ByteView) noexcept;

    [[nodiscard]] static ImplFn Resolve() noexcept;
    [[nodiscard]] static Value ComputeSoftwareImpl(Value previous_crc, ByteView input) noexcept;
    [[nodiscard]] static Value ComputeHardware(Value previous_crc, ByteView input) noexcept;
};

} // namespace infra::codec
