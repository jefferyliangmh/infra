#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <stdexcept>
#include <utility>
#include <vector>

namespace infra::encoding {

// Append-only byte encoder for protocol-neutral integer and byte fields.
// The format is explicit: fixed-width integers are little-endian; varints
// use the unsigned base-128 representation. No host-layout serialization.
class ByteWriter final {
public:
    using Storage = std::vector<std::byte>;

    // Supports appending spans borrowed from this writer, including View().
    // Staging copies and capacity reservations complete before logical mutation.
    void WriteBytes(std::span<const std::byte> bytes) {
        if (bytes.empty()) return;
        Storage staged;
        if (AliasesStorage(bytes)) {
            staged.assign(bytes.begin(), bytes.end());
            bytes = staged;
        }
        EnsureAdditionalCapacity(bytes.size());
        AppendBytesUnchecked(bytes);
    }

    // Writes a canonical varint32 byte count followed by the bytes. Returns
    // false without modifying the writer if the field cannot be represented.
    // The complete field is reserved before either prefix or payload is written.
    // Self-referential input spans are supported.
    bool WriteLengthPrefixedBytes(std::span<const std::byte> bytes) {
        if (bytes.size() > (std::numeric_limits<std::uint32_t>::max)()) return false;
        Storage staged;
        if (AliasesStorage(bytes)) {
            staged.assign(bytes.begin(), bytes.end());
            bytes = staged;
        }

        const auto prefix_size = Varint32Size(static_cast<std::uint32_t>(bytes.size()));
        const auto remaining = bytes_.max_size() - bytes_.size();
        if (prefix_size > remaining || bytes.size() > remaining - prefix_size)
            throw std::length_error("length-prefixed byte field exceeds writer max_size");
        bytes_.reserve(bytes_.size() + prefix_size + bytes.size());
        AppendVarint32Unchecked(static_cast<std::uint32_t>(bytes.size()));
        AppendBytesUnchecked(bytes);
        return true;
    }

    void WriteU16LE(std::uint16_t value) {
        EnsureAdditionalCapacity(2);
        for (unsigned i = 0; i < 2; ++i)
            bytes_.push_back(static_cast<std::byte>((value >> (8 * i)) & 0xffu));
    }

    void WriteU32LE(std::uint32_t value) {
        EnsureAdditionalCapacity(4);
        for (unsigned i = 0; i < 4; ++i)
            bytes_.push_back(static_cast<std::byte>((value >> (8 * i)) & 0xffu));
    }

    void WriteU64LE(std::uint64_t value) {
        EnsureAdditionalCapacity(8);
        for (unsigned i = 0; i < 8; ++i)
            bytes_.push_back(static_cast<std::byte>((value >> (8 * i)) & 0xffu));
    }

    void WriteVarint32(std::uint32_t value) {
        EnsureAdditionalCapacity(Varint32Size(value));
        AppendVarint32Unchecked(value);
    }

    void WriteVarint64(std::uint64_t value) {
        EnsureAdditionalCapacity(Varint64Size(value));
        AppendVarint64Unchecked(value);
    }

    [[nodiscard]] std::span<const std::byte> View() const noexcept { return bytes_; }
    [[nodiscard]] const Storage& Data() const noexcept { return bytes_; }
    [[nodiscard]] std::size_t Size() const noexcept { return bytes_.size(); }
    [[nodiscard]] bool Empty() const noexcept { return bytes_.empty(); }
    void Clear() noexcept { bytes_.clear(); }
    [[nodiscard]] Storage Release() && noexcept { return std::move(bytes_); }

private:
    void EnsureAdditionalCapacity(std::size_t additional) {
        if (additional > bytes_.max_size() - bytes_.size())
            throw std::length_error("byte writer exceeds max_size");
        bytes_.reserve(bytes_.size() + additional);
    }

    [[nodiscard]] bool AliasesStorage(std::span<const std::byte> input) const noexcept {
        if (input.empty() || bytes_.empty()) return false;
        const auto input_begin = reinterpret_cast<std::uintptr_t>(input.data());
        const auto storage_begin = reinterpret_cast<std::uintptr_t>(bytes_.data());
        const auto storage_end = storage_begin + bytes_.size();
        return input_begin >= storage_begin && input_begin < storage_end;
    }

    void AppendBytesUnchecked(std::span<const std::byte> bytes) {
        bytes_.insert(bytes_.end(), bytes.begin(), bytes.end());
    }

    static std::size_t Varint32Size(std::uint32_t value) noexcept {
        std::size_t size = 1;
        while (value >= 0x80u) { value >>= 7; ++size; }
        return size;
    }

    static std::size_t Varint64Size(std::uint64_t value) noexcept {
        std::size_t size = 1;
        while (value >= 0x80u) { value >>= 7; ++size; }
        return size;
    }

    void AppendVarint32Unchecked(std::uint32_t value) {
        while (value >= 0x80u) {
            bytes_.push_back(static_cast<std::byte>((value & 0x7fu) | 0x80u));
            value >>= 7;
        }
        bytes_.push_back(static_cast<std::byte>(value));
    }

    void AppendVarint64Unchecked(std::uint64_t value) {
        while (value >= 0x80u) {
            bytes_.push_back(static_cast<std::byte>((value & 0x7fu) | 0x80u));
            value >>= 7;
        }
        bytes_.push_back(static_cast<std::byte>(value));
    }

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
