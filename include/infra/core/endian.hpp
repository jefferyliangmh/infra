#pragma once

// ============================================================================
// File: include/infra/core/endian.hpp
// Module: core primitives for little-endian fixed-width integers and
//         unsigned Base-128 varint encoding.
// Purpose: Shared, host-layout-independent binary encoding primitives reused
//          by the encoding, hash and filter components so each module no
//          longer hand-rolls the same byte assembly.
// Design notes:
//   - Fixed-width integers are always little-endian (least-significant byte
//     first); no CPU-endianness assumption and no serialization of C++ object
//     memory layout.
//   - Append* only appends bytes; the caller is responsible for capacity
//     reservation and bounds checking. Load* performs no bounds check and the
//     caller must guarantee enough readable input.
//   - These are internal shared primitives, not a public serialization
//     protocol API.
// Thread safety / lifetime: all are stateless free functions; Append* may
// throw on allocation.
// ============================================================================

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace infra::endian {

// Append value in little-endian order. No capacity check; may throw on resize.
inline void AppendU16LE(std::vector<std::byte>& out, std::uint16_t value) {
    for (unsigned i = 0; i < 2; ++i)
        out.push_back(static_cast<std::byte>((value >> (8 * i)) & 0xffu));
}

inline void AppendU32LE(std::vector<std::byte>& out, std::uint32_t value) {
    for (unsigned i = 0; i < 4; ++i)
        out.push_back(static_cast<std::byte>((value >> (8 * i)) & 0xffu));
}

inline void AppendU64LE(std::vector<std::byte>& out, std::uint64_t value) {
    for (unsigned i = 0; i < 8; ++i)
        out.push_back(static_cast<std::byte>((value >> (8 * i)) & 0xffu));
}

// Read little-endian integers from a pointer. No alignment assumption and no
// bounds check; the caller must guarantee 2/4/8 readable bytes.
[[nodiscard]] constexpr std::uint16_t LoadU16LE(const std::byte* p) noexcept {
    return static_cast<std::uint16_t>(std::to_integer<std::uint8_t>(p[0])) |
           (static_cast<std::uint16_t>(std::to_integer<std::uint8_t>(p[1])) << 8);
}

[[nodiscard]] constexpr std::uint32_t LoadU32LE(const std::byte* p) noexcept {
    return static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(p[0])) |
           (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(p[1])) << 8) |
           (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(p[2])) << 16) |
           (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(p[3])) << 24);
}

[[nodiscard]] constexpr std::uint64_t LoadU64LE(const std::byte* p) noexcept {
    return static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(p[0])) |
           (static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(p[1])) << 8) |
           (static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(p[2])) << 16) |
           (static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(p[3])) << 24) |
           (static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(p[4])) << 32) |
           (static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(p[5])) << 40) |
           (static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(p[6])) << 48) |
           (static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(p[7])) << 56);
}

// Read a little-endian 32-bit integer at offset; equivalent to
// LoadU32LE(bytes.data() + offset).
[[nodiscard]] inline std::uint32_t LoadU32LE(std::span<const std::byte> bytes,
                                             std::size_t offset) noexcept {
    return LoadU32LE(bytes.data() + offset);
}

} // namespace infra::endian

namespace infra::varint {

// Number of bytes required by the canonical unsigned Base-128 form.
[[nodiscard]] constexpr std::size_t Varint32Size(std::uint32_t value) noexcept {
    std::size_t size = 1;
    while (value >= 0x80u) { value >>= 7; ++size; }
    return size;
}

[[nodiscard]] constexpr std::size_t Varint64Size(std::uint64_t value) noexcept {
    std::size_t size = 1;
    while (value >= 0x80u) { value >>= 7; ++size; }
    return size;
}

// Append value using 7 bits per byte; the high bit marks continuation bytes.
// No capacity check; may throw on resize.
inline void AppendVarint32(std::vector<std::byte>& out, std::uint32_t value) {
    while (value >= 0x80u) {
        out.push_back(static_cast<std::byte>((value & 0x7fu) | 0x80u));
        value >>= 7;
    }
    out.push_back(static_cast<std::byte>(value));
}

inline void AppendVarint64(std::vector<std::byte>& out, std::uint64_t value) {
    while (value >= 0x80u) {
        out.push_back(static_cast<std::byte>((value & 0x7fu) | 0x80u));
        value >>= 7;
    }
    out.push_back(static_cast<std::byte>(value));
}

} // namespace infra::varint
