#include "infra/encoding/byte_codec.hpp"

#include <cstddef>
#include <cstdint>
#include <span>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    const auto* bytes = reinterpret_cast<const std::byte*>(data);
    const std::span<const std::byte> input(bytes, size);

    infra::encoding::ByteReader reader(input);
    std::uint32_t value32 = 0;
    std::uint64_t value64 = 0;
    std::uint16_t value16 = 0;
    (void)reader.ReadVarint32(&value32);
    (void)reader.ReadVarint64(&value64);
    (void)reader.ReadU16LE(&value16);
    (void)reader.ReadU32LE(&value32);
    (void)reader.ReadU64LE(&value64);

    std::span<const std::byte> field;
    (void)reader.ReadLengthPrefixedBytes(1u << 16, &field);
    (void)reader.ReadBytes(reader.Remaining(), &field);

    infra::encoding::ByteWriter writer;
    writer.WriteVarint32(static_cast<std::uint32_t>(size));
    writer.WriteVarint64(static_cast<std::uint64_t>(size));
    infra::encoding::ByteReader round_trip(writer.View());
    std::uint32_t decoded32 = 0;
    std::uint64_t decoded64 = 0;
    (void)round_trip.ReadVarint32(&decoded32);
    (void)round_trip.ReadVarint64(&decoded64);
    return 0;
}
