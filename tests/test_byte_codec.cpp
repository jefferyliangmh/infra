#include "infra/codec/byte_codec.hpp"
#include "infra/core/byte_view.hpp"
#include "test_support.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <limits>
#include <string_view>

namespace {
using infra::ByteView;
using infra::MutableByteView;
using infra::codec::ByteReader;
using infra::codec::ByteWriter;

void TestFixedWidthRoundTripAndLittleEndianBytes() {
    std::array<std::byte, 32> storage{};
    ByteWriter writer{MutableByteView{storage}};

    INFRA_CHECK(writer.WriteU8(0xA5));
    INFRA_CHECK(writer.WriteFixed16(0x1234));
    INFRA_CHECK(writer.WriteFixed32(0x89ABCDEFu));
    INFRA_CHECK(writer.WriteFixed64(0x0123456789ABCDEFULL));

    const auto written = writer.Written();
    INFRA_CHECK(writer.Position() == 15);
    INFRA_CHECK(written.size() == 15);

    constexpr std::array<std::uint8_t, 15> expected{
        0xA5,
        0x34, 0x12,
        0xEF, 0xCD, 0xAB, 0x89,
        0xEF, 0xCD, 0xAB, 0x89, 0x67, 0x45, 0x23, 0x01
    };
    for (std::size_t index = 0; index < expected.size(); ++index) {
        INFRA_CHECK(std::to_integer<std::uint8_t>(written[index]) == expected[index]);
    }

    ByteReader reader{written};
    auto u8 = reader.ReadU8();
    auto u16 = reader.ReadFixed16();
    auto u32 = reader.ReadFixed32();
    auto u64 = reader.ReadFixed64();

    INFRA_CHECK(u8 && *u8 == 0xA5);
    INFRA_CHECK(u16 && *u16 == 0x1234);
    INFRA_CHECK(u32 && *u32 == 0x89ABCDEFu);
    INFRA_CHECK(u64 && *u64 == 0x0123456789ABCDEFULL);
    INFRA_CHECK(reader.AtEnd());
    INFRA_CHECK(reader.Remaining() == 0);
}

void TestVarint32And64RoundTrip() {
    constexpr std::array<std::uint32_t, 8> values32{
        0u, 1u, 127u, 128u, 16383u, 16384u, 0x0FFFFFFFu,
        (std::numeric_limits<std::uint32_t>::max)()
    };
    constexpr std::array<std::uint64_t, 9> values64{
        0ULL, 1ULL, 127ULL, 128ULL, 16383ULL, 16384ULL,
        (1ULL << 56), (1ULL << 63),
        (std::numeric_limits<std::uint64_t>::max)()
    };

    std::array<std::byte, 128> storage{};
    ByteWriter writer{MutableByteView{storage}};

    for (const auto value : values32) {
        INFRA_CHECK(writer.WriteVarint32(value));
    }
    for (const auto value : values64) {
        INFRA_CHECK(writer.WriteVarint64(value));
    }

    ByteReader reader{writer.Written()};
    for (const auto expected : values32) {
        auto actual = reader.ReadVarint32();
        INFRA_CHECK(actual && *actual == expected);
    }
    for (const auto expected : values64) {
        auto actual = reader.ReadVarint64();
        INFRA_CHECK(actual && *actual == expected);
    }

    INFRA_CHECK(reader.AtEnd());
}

void TestLengthPrefixedBorrowedBytes() {
    constexpr std::string_view message{"A\0BC", 4};
    std::array<std::byte, 16> storage{};
    ByteWriter writer{MutableByteView{storage}};

    INFRA_CHECK(writer.WriteLengthPrefixedBytes(infra::AsBytes(message)));
    INFRA_CHECK(writer.Position() == 5);
    INFRA_CHECK(writer.Written()[0] == std::byte{0x04});

    ByteReader reader{writer.Written()};
    auto payload = reader.ReadLengthPrefixedBytes(4);
    INFRA_CHECK(payload);
    INFRA_CHECK(infra::AsStringView(*payload) == message);
    INFRA_CHECK(reader.AtEnd());
}

void TestReaderFailureIsTransactional() {
    const std::array<std::byte, 3> short_fixed{
        std::byte{0x11}, std::byte{0x22}, std::byte{0x33}
    };
    ByteReader fixed_reader{ByteView{short_fixed}};
    auto fixed = fixed_reader.ReadFixed32();
    INFRA_CHECK(!fixed);
    INFRA_CHECK(fixed.error().code == infra::Errc::out_of_range);
    INFRA_CHECK(fixed_reader.Position() == 0);

    auto bytes = fixed_reader.ReadBytes(4);
    INFRA_CHECK(!bytes);
    INFRA_CHECK(fixed_reader.Position() == 0);

    auto skipped = fixed_reader.Skip(4);
    INFRA_CHECK(!skipped);
    INFRA_CHECK(fixed_reader.Position() == 0);

    const std::array<std::byte, 3> short_length_payload{
        std::byte{0x03}, std::byte{'a'}, std::byte{'b'}
    };
    ByteReader length_reader{ByteView{short_length_payload}};
    auto truncated_payload = length_reader.ReadLengthPrefixedBytes();
    INFRA_CHECK(!truncated_payload);
    INFRA_CHECK(truncated_payload.error().code == infra::Errc::out_of_range);
    INFRA_CHECK(length_reader.Position() == 0);

    const std::array<std::byte, 6> oversized_payload{
        std::byte{0x05}, std::byte{'a'}, std::byte{'b'},
        std::byte{'c'}, std::byte{'d'}, std::byte{'e'}
    };
    ByteReader limited_reader{ByteView{oversized_payload}};
    auto limited = limited_reader.ReadLengthPrefixedBytes(4);
    INFRA_CHECK(!limited);
    INFRA_CHECK(limited.error().code == infra::Errc::out_of_range);
    INFRA_CHECK(limited_reader.Position() == 0);
}

void TestMalformedVarintsAreRejectedWithoutAdvancing() {
    const std::array<std::byte, 2> truncated32{
        std::byte{0x80}, std::byte{0x80}
    };
    ByteReader truncated32_reader{ByteView{truncated32}};
    auto result32 = truncated32_reader.ReadVarint32();
    INFRA_CHECK(!result32);
    INFRA_CHECK(result32.error().code == infra::Errc::out_of_range);
    INFRA_CHECK(truncated32_reader.Position() == 0);

    const std::array<std::byte, 2> non_canonical32{
        std::byte{0x80}, std::byte{0x00}
    };
    ByteReader non_canonical32_reader{ByteView{non_canonical32}};
    auto non_canonical32_result = non_canonical32_reader.ReadVarint32();
    INFRA_CHECK(!non_canonical32_result);
    INFRA_CHECK(non_canonical32_result.error().code == infra::Errc::invalid_argument);
    INFRA_CHECK(non_canonical32_reader.Position() == 0);

    const std::array<std::byte, 5> overflow32{
        std::byte{0xFF}, std::byte{0xFF}, std::byte{0xFF},
        std::byte{0xFF}, std::byte{0x10}
    };
    ByteReader overflow32_reader{ByteView{overflow32}};
    auto overflow32_result = overflow32_reader.ReadVarint32();
    INFRA_CHECK(!overflow32_result);
    INFRA_CHECK(overflow32_result.error().code == infra::Errc::invalid_argument);
    INFRA_CHECK(overflow32_reader.Position() == 0);

    const std::array<std::byte, 5> too_long32{
        std::byte{0x80}, std::byte{0x80}, std::byte{0x80},
        std::byte{0x80}, std::byte{0x80}
    };
    ByteReader too_long32_reader{ByteView{too_long32}};
    auto too_long32_result = too_long32_reader.ReadVarint32();
    INFRA_CHECK(!too_long32_result);
    INFRA_CHECK(too_long32_result.error().code == infra::Errc::invalid_argument);
    INFRA_CHECK(too_long32_reader.Position() == 0);

    std::array<std::byte, 10> overflow64{};
    overflow64.fill(std::byte{0xFF});
    overflow64.back() = std::byte{0x02};
    ByteReader overflow64_reader{ByteView{overflow64}};
    auto overflow64_result = overflow64_reader.ReadVarint64();
    INFRA_CHECK(!overflow64_result);
    INFRA_CHECK(overflow64_result.error().code == infra::Errc::invalid_argument);
    INFRA_CHECK(overflow64_reader.Position() == 0);

    std::array<std::byte, 10> too_long64{};
    too_long64.fill(std::byte{0x80});
    ByteReader too_long64_reader{ByteView{too_long64}};
    auto too_long64_result = too_long64_reader.ReadVarint64();
    INFRA_CHECK(!too_long64_result);
    INFRA_CHECK(too_long64_result.error().code == infra::Errc::invalid_argument);
    INFRA_CHECK(too_long64_reader.Position() == 0);
}

void TestWriterFailureIsTransactionalAndAliasingSafe() {
    std::array<std::byte, 4> small{};
    small.fill(std::byte{0xCC});
    ByteWriter writer{MutableByteView{small}};

    auto fixed = writer.WriteFixed64(0x0123456789ABCDEFULL);
    INFRA_CHECK(!fixed);
    INFRA_CHECK(fixed.error().code == infra::Errc::resource_exhausted);
    INFRA_CHECK(writer.Position() == 0);
    INFRA_CHECK(writer.Written().empty());
    for (const auto value : small) INFRA_CHECK(value == std::byte{0xCC});

    auto length_prefixed = writer.WriteLengthPrefixedBytes(infra::AsBytes("abcd"));
    INFRA_CHECK(!length_prefixed);
    INFRA_CHECK(length_prefixed.error().code == infra::Errc::resource_exhausted);
    INFRA_CHECK(writer.Position() == 0);
    for (const auto value : small) INFRA_CHECK(value == std::byte{0xCC});

    std::array<std::byte, 8> overlapping{
        std::byte{0xAA}, std::byte{0x11}, std::byte{0x22}, std::byte{0x33},
        std::byte{0x44}, std::byte{0x55}, std::byte{0x66}, std::byte{0x77}
    };
    ByteWriter overlap_writer{MutableByteView{overlapping}};
    INFRA_CHECK(overlap_writer.WriteU8(0xEE));
    const ByteView overlapping_source{overlapping.data() + 2, 3};
    INFRA_CHECK(overlap_writer.WriteBytes(overlapping_source));
    INFRA_CHECK(overlapping[1] == std::byte{0x22});
    INFRA_CHECK(overlapping[2] == std::byte{0x33});
    INFRA_CHECK(overlapping[3] == std::byte{0x44});

    std::array<std::byte, 8> length_overlap{
        std::byte{0xA5}, std::byte{0x11}, std::byte{0x22}, std::byte{0x33},
        std::byte{0x44}, std::byte{0x55}, std::byte{0x66}, std::byte{0x77}
    };
    ByteWriter length_overlap_writer{MutableByteView{length_overlap}};
    INFRA_CHECK(length_overlap_writer.WriteU8(0x99));
    const ByteView length_source{length_overlap.data() + 1, 3};
    INFRA_CHECK(length_overlap_writer.WriteLengthPrefixedBytes(length_source));
    INFRA_CHECK(length_overlap[1] == std::byte{0x03});
    INFRA_CHECK(length_overlap[2] == std::byte{0x11});
    INFRA_CHECK(length_overlap[3] == std::byte{0x22});
    INFRA_CHECK(length_overlap[4] == std::byte{0x33});
}

void TestResetAndZeroLengthOperations() {
    std::array<std::byte, 8> storage{};
    ByteWriter writer{MutableByteView{storage}};
    INFRA_CHECK(writer.WriteBytes(ByteView{}));
    INFRA_CHECK(writer.Position() == 0);
    INFRA_CHECK(writer.WriteU8(0x01));
    writer.Reset();
    INFRA_CHECK(writer.Position() == 0);
    INFRA_CHECK(writer.WriteU8(0x02));

    ByteReader reader{writer.Written()};
    auto byte = reader.ReadBytes(1);
    INFRA_CHECK(byte && byte->size() == 1);
    INFRA_CHECK(std::to_integer<std::uint8_t>((*byte)[0]) == 0x02);
    INFRA_CHECK(reader.ReadBytes(0));
    INFRA_CHECK(reader.AtEnd());
}
} // namespace

int main() {
    try {
        TestFixedWidthRoundTripAndLittleEndianBytes();
        TestVarint32And64RoundTrip();
        TestLengthPrefixedBorrowedBytes();
        TestReaderFailureIsTransactional();
        TestMalformedVarintsAreRejectedWithoutAdvancing();
        TestWriterFailureIsTransactionalAndAliasingSafe();
        TestResetAndZeroLengthOperations();
        std::cout << "infra_bytecodec_tests: PASS\n";
        return 0;
    } catch (const std::exception& exception) {
        std::cerr << "infra_bytecodec_tests: FAIL: " << exception.what() << '\n';
        return 1;
    }
}
