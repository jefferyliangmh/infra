#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <utility>
#include <vector>

namespace infra::encoding {

// Append-only byte encoder for protocol-neutral integer and byte fields.
// The format is explicit: fixed-width integers are little-endian; varints
// use the unsigned base-128 representation. No host-layout serialization.
class ByteWriter final {
public:
    using Storage = std::vector<std::byte>;

    void WriteBytes(std::span<const std::byte> bytes) {
        bytes_.insert(bytes_.end(), bytes.begin(), bytes.end());
    }

    // Writes a canonical varint32 byte count followed by the bytes. Returns
    // false without modifying the writer if the field cannot be represented.
    bool WriteLengthPrefixedBytes(std::span<const std::byte> bytes) {
        if (bytes.size() > (std::numeric_limits<std::uint32_t>::max)()) return false;
        WriteVarint32(static_cast<std::uint32_t>(bytes.size()));
        WriteBytes(bytes);
        return true;
    }

    void WriteU16LE(std::uint16_t value) {
        for (unsigned i = 0; i < 2; ++i)
            bytes_.push_back(static_cast<std::byte>((value >> (8 * i)) & 0xffu));
    }

    void WriteU32LE(std::uint32_t value) {
        for (unsigned i = 0; i < 4; ++i)
            bytes_.push_back(static_cast<std::byte>((value >> (8 * i)) & 0xffu));
    }

    void WriteU64LE(std::uint64_t value) {
        for (unsigned i = 0; i < 8; ++i)
            bytes_.push_back(static_cast<std::byte>((value >> (8 * i)) & 0xffu));
    }

    void WriteVarint32(std::uint32_t value) {
        while (value >= 0x80u) {
            bytes_.push_back(static_cast<std::byte>((value & 0x7fu) | 0x80u));
            value >>= 7;
        }
        bytes_.push_back(static_cast<std::byte>(value));
    }

    void WriteVarint64(std::uint64_t value) {
        while (value >= 0x80u) {
            bytes_.push_back(static_cast<std::byte>((value & 0x7fu) | 0x80u));
            value >>= 7;
        }
        bytes_.push_back(static_cast<std::byte>(value));
    }

    [[nodiscard]] std::span<const std::byte> View() const noexcept { return bytes_; }
    [[nodiscard]] const Storage& Data() const noexcept { return bytes_; }
    [[nodiscard]] std::size_t Size() const noexcept { return bytes_.size(); }
    [[nodiscard]] bool Empty() const noexcept { return bytes_.empty(); }
    void Clear() noexcept { bytes_.clear(); }
    [[nodiscard]] Storage Release() && noexcept { return std::move(bytes_); }

private:
    Storage bytes_;
};

// Bounds-checked decoder. A failed read leaves both the cursor and output
// argument unchanged. Returned byte spans borrow the original input.
class ByteReader final {
public:
    explicit ByteReader(std::span<const std::byte> input) noexcept : input_(input) {}

    [[nodiscard]] std::size_t Position() const noexcept { return position_; }
    [[nodiscard]] std::size_t Remaining() const noexcept { return input_.size() - position_; }
    [[nodiscard]] bool Empty() const noexcept { return Remaining() == 0; }

    bool ReadBytes(std::size_t count, std::span<const std::byte>* value) noexcept {
        if (value == nullptr || count > Remaining()) return false;
        const auto result = input_.subspan(position_, count);
        *value = result;
        position_ += count;
        return true;
    }

    // Reads a varint32 length and its byte payload atomically. Oversized,
    // truncated, malformed, or non-canonical fields leave cursor and output
    // unchanged. The returned span borrows the reader's input.
    bool ReadLengthPrefixedBytes(std::size_t max_size,
                                 std::span<const std::byte>* value) noexcept {
        if (value == nullptr) return false;
        ByteReader probe(input_.subspan(position_));
        std::uint32_t length = 0;
        if (!probe.ReadVarint32(&length) ||
            static_cast<std::size_t>(length) > max_size ||
            static_cast<std::size_t>(length) > probe.Remaining()) {
            return false;
        }
        const auto payload_offset = probe.Position();
        const auto result = input_.subspan(position_ + payload_offset, length);
        *value = result;
        position_ += payload_offset + length;
        return true;
    }

    bool ReadU16LE(std::uint16_t* value) noexcept {
        if (value == nullptr || Remaining() < 2) return false;
        std::uint16_t result = 0;
        for (unsigned i = 0; i < 2; ++i)
            result |= static_cast<std::uint16_t>(std::to_integer<std::uint8_t>(input_[position_ + i])) << (8 * i);
        *value = result;
        position_ += 2;
        return true;
    }

    bool ReadU32LE(std::uint32_t* value) noexcept {
        if (value == nullptr || Remaining() < 4) return false;
        std::uint32_t result = 0;
        for (unsigned i = 0; i < 4; ++i)
            result |= static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(input_[position_ + i])) << (8 * i);
        *value = result;
        position_ += 4;
        return true;
    }

    bool ReadU64LE(std::uint64_t* value) noexcept {
        if (value == nullptr || Remaining() < 8) return false;
        std::uint64_t result = 0;
        for (unsigned i = 0; i < 8; ++i)
            result |= static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(input_[position_ + i])) << (8 * i);
        *value = result;
        position_ += 8;
        return true;
    }

    bool ReadVarint32(std::uint32_t* value) noexcept {
        if (value == nullptr) return false;
        std::uint32_t result = 0;
        std::size_t cursor = position_;
        for (unsigned i = 0; i < 5; ++i) {
            if (cursor >= input_.size()) return false;
            const auto byte = std::to_integer<std::uint8_t>(input_[cursor++]);
            if (i == 4 && (byte & 0xf0u) != 0) return false;
            result |= static_cast<std::uint32_t>(byte & 0x7fu) << (7 * i);
            if ((byte & 0x80u) == 0) {
                if (i > 0 && (byte == 0)) return false; // reject non-canonical overlong forms
                *value = result;
                position_ = cursor;
                return true;
            }
        }
        return false;
    }

    bool ReadVarint64(std::uint64_t* value) noexcept {
        if (value == nullptr) return false;
        std::uint64_t result = 0;
        std::size_t cursor = position_;
        for (unsigned i = 0; i < 10; ++i) {
            if (cursor >= input_.size()) return false;
            const auto byte = std::to_integer<std::uint8_t>(input_[cursor++]);
            if (i == 9 && (byte & 0xfeu) != 0) return false;
            result |= static_cast<std::uint64_t>(byte & 0x7fu) << (7 * i);
            if ((byte & 0x80u) == 0) {
                if (i > 0 && byte == 0) return false;
                *value = result;
                position_ = cursor;
                return true;
            }
        }
        return false;
    }

private:
    std::span<const std::byte> input_;
    std::size_t position_ = 0;
};

} // namespace infra::encoding
