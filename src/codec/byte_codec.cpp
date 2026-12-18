#include "infra/codec/byte_codec.hpp"

#include <array>
#include <cstring>
#include <limits>
#include <type_traits>

namespace infra::codec {
namespace {

template <class UInt>
[[nodiscard]] UInt ReadLittleEndian(ByteView input, std::size_t offset) noexcept {
    UInt value = 0;
    for (std::size_t index = 0; index < sizeof(UInt); ++index) {
        value |= static_cast<UInt>(
            std::to_integer<std::uint8_t>(input[offset + index])) << (index * 8);
    }
    return value;
}

template <class UInt, std::size_t ByteCount>
[[nodiscard]] std::array<std::byte, ByteCount> EncodeLittleEndian(
    UInt value) noexcept {
    std::array<std::byte, ByteCount> encoded{};
    for (std::size_t index = 0; index < ByteCount; ++index) {
        encoded[index] = static_cast<std::byte>(
            static_cast<std::uint8_t>(value >> (index * 8)));
    }
    return encoded;
}

template <class UInt, std::size_t MaximumBytes>
struct DecodedVarint final {
    UInt value;
    std::size_t next_offset;
};

template <class UInt, std::size_t MaximumBytes>
[[nodiscard]] Result<DecodedVarint<UInt, MaximumBytes>> DecodeVarintAt(
    ByteView input, std::size_t start_offset) {
    static_assert(std::is_unsigned_v<UInt>);
    static_assert(MaximumBytes == (std::numeric_limits<UInt>::digits + 6) / 7);

    UInt value = 0;
    std::size_t cursor = start_offset;

    for (std::size_t index = 0; index < MaximumBytes; ++index) {
        if (cursor >= input.size()) {
            return Fail(Errc::out_of_range, "truncated varint");
        }

        const std::uint8_t byte =
            std::to_integer<std::uint8_t>(input[cursor]);
        ++cursor;

        const std::uint8_t payload = static_cast<std::uint8_t>(byte & 0x7Fu);
        const unsigned int remaining_bits =
            static_cast<unsigned int>(std::numeric_limits<UInt>::digits) -
            static_cast<unsigned int>(index * 7);
        const unsigned int payload_bits =
            remaining_bits < 7u ? remaining_bits : 7u;
        const UInt maximum_payload =
            (static_cast<UInt>(1) << payload_bits) - static_cast<UInt>(1);

        if (static_cast<UInt>(payload) > maximum_payload) {
            return Fail(Errc::invalid_argument, "varint integer overflow");
        }

        value |= static_cast<UInt>(payload) << (index * 7);

        if ((byte & 0x80u) == 0) {
            if (index != 0 && payload == 0) {
                return Fail(Errc::invalid_argument, "non-canonical varint encoding");
            }
            return DecodedVarint<UInt, MaximumBytes>{value, cursor};
        }
    }

    return Fail(Errc::invalid_argument, "varint exceeds maximum encoded length");
}

template <class UInt, std::size_t MaximumBytes>
[[nodiscard]] std::array<std::byte, MaximumBytes> EncodeVarint(
    UInt value, std::size_t& encoded_length) noexcept {
    std::array<std::byte, MaximumBytes> encoded{};
    encoded_length = 0;

    while (value >= static_cast<UInt>(0x80u)) {
        const auto byte = static_cast<std::uint8_t>(
            static_cast<std::uint8_t>(value & static_cast<UInt>(0x7Fu)) | 0x80u);
        encoded[encoded_length++] = static_cast<std::byte>(byte);
        value >>= 7;
    }

    encoded[encoded_length++] = static_cast<std::byte>(
        static_cast<std::uint8_t>(value));
    return encoded;
}

} // namespace

Result<std::uint8_t> ByteReader::ReadU8() {
    if (Remaining() < 1) {
        return Fail(Errc::out_of_range, "truncated uint8 field");
    }

    const auto value = std::to_integer<std::uint8_t>(input_[position_]);
    ++position_;
    return value;
}

Result<std::uint16_t> ByteReader::ReadFixed16() {
    if (Remaining() < sizeof(std::uint16_t)) {
        return Fail(Errc::out_of_range, "truncated fixed16 field");
    }

    const auto value = ReadLittleEndian<std::uint16_t>(input_, position_);
    position_ += sizeof(std::uint16_t);
    return value;
}

Result<std::uint32_t> ByteReader::ReadFixed32() {
    if (Remaining() < sizeof(std::uint32_t)) {
        return Fail(Errc::out_of_range, "truncated fixed32 field");
    }

    const auto value = ReadLittleEndian<std::uint32_t>(input_, position_);
    position_ += sizeof(std::uint32_t);
    return value;
}

Result<std::uint64_t> ByteReader::ReadFixed64() {
    if (Remaining() < sizeof(std::uint64_t)) {
        return Fail(Errc::out_of_range, "truncated fixed64 field");
    }

    const auto value = ReadLittleEndian<std::uint64_t>(input_, position_);
    position_ += sizeof(std::uint64_t);
    return value;
}

Result<std::uint32_t> ByteReader::ReadVarint32() {
    auto decoded = DecodeVarintAt<std::uint32_t, 5>(input_, position_);
    if (!decoded) {
        return std::unexpected<Error>{decoded.error()};
    }

    position_ = decoded->next_offset;
    return decoded->value;
}

Result<std::uint64_t> ByteReader::ReadVarint64() {
    auto decoded = DecodeVarintAt<std::uint64_t, 10>(input_, position_);
    if (!decoded) {
        return std::unexpected<Error>{decoded.error()};
    }

    position_ = decoded->next_offset;
    return decoded->value;
}

Result<ByteView> ByteReader::ReadBytes(std::size_t count) {
    if (count > Remaining()) {
        return Fail(Errc::out_of_range, "byte field exceeds remaining input");
    }

    const ByteView result = input_.subspan(position_, count);
    position_ += count;
    return result;
}

Result<ByteView> ByteReader::ReadLengthPrefixedBytes(
    std::size_t maximum_length) {
    auto decoded = DecodeVarintAt<std::uint32_t, 5>(input_, position_);
    if (!decoded) {
        return std::unexpected<Error>{decoded.error()};
    }

    const std::size_t length = static_cast<std::size_t>(decoded->value);
    if (length > maximum_length) {
        return Fail(Errc::out_of_range, "length-prefixed byte field exceeds configured limit");
    }

    const std::size_t payload_offset = decoded->next_offset;
    if (length > input_.size() - payload_offset) {
        return Fail(Errc::out_of_range, "truncated length-prefixed byte field");
    }

    const ByteView result = input_.subspan(payload_offset, length);
    position_ = payload_offset + length;
    return result;
}

Status ByteReader::Skip(std::size_t count) {
    if (count > Remaining()) {
        return Fail(Errc::out_of_range, "skip exceeds remaining input");
    }

    position_ += count;
    return {};
}

Status ByteWriter::WriteU8(std::uint8_t value) {
    const std::array encoded{static_cast<std::byte>(value)};
    return WriteBytes(encoded);
}

Status ByteWriter::WriteFixed16(std::uint16_t value) {
    const auto encoded = EncodeLittleEndian<std::uint16_t, 2>(value);
    return WriteBytes(encoded);
}

Status ByteWriter::WriteFixed32(std::uint32_t value) {
    const auto encoded = EncodeLittleEndian<std::uint32_t, 4>(value);
    return WriteBytes(encoded);
}

Status ByteWriter::WriteFixed64(std::uint64_t value) {
    const auto encoded = EncodeLittleEndian<std::uint64_t, 8>(value);
    return WriteBytes(encoded);
}

Status ByteWriter::WriteVarint32(std::uint32_t value) {
    std::size_t length = 0;
    const auto encoded = EncodeVarint<std::uint32_t, 5>(value, length);
    return WriteBytes(ByteView{encoded.data(), length});
}

Status ByteWriter::WriteVarint64(std::uint64_t value) {
    std::size_t length = 0;
    const auto encoded = EncodeVarint<std::uint64_t, 10>(value, length);
    return WriteBytes(ByteView{encoded.data(), length});
}

Status ByteWriter::WriteBytes(ByteView bytes) {
    if (bytes.size() > Remaining()) {
        return Fail(Errc::resource_exhausted, "byte writer capacity exceeded");
    }

    if (!bytes.empty()) {
        std::memmove(output_.data() + position_, bytes.data(), bytes.size());
    }
    position_ += bytes.size();
    return {};
}

Status ByteWriter::WriteLengthPrefixedBytes(ByteView bytes) {
    if (bytes.size() > (std::numeric_limits<std::uint32_t>::max)()) {
        return Fail(Errc::out_of_range, "length-prefixed byte field exceeds uint32 range");
    }

    std::size_t prefix_length = 0;
    const auto prefix = EncodeVarint<std::uint32_t, 5>(
        static_cast<std::uint32_t>(bytes.size()), prefix_length);

    if (prefix_length > Remaining() ||
        bytes.size() > Remaining() - prefix_length) {
        return Fail(Errc::resource_exhausted, "length-prefixed byte field exceeds writer capacity");
    }

    // Copy payload first so input may alias the destination prefix area. The
    // final prefix and payload ranges are disjoint.
    if (!bytes.empty()) {
        std::memmove(
            output_.data() + position_ + prefix_length,
            bytes.data(),
            bytes.size());
    }
    std::memcpy(output_.data() + position_, prefix.data(), prefix_length);
    position_ += prefix_length + bytes.size();
    return {};
}

} // namespace infra::codec
