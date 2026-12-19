#include "infra/encoding/byte_codec.hpp"
#include "infra/encoding/prefix_block.hpp"
#include "test_support.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <limits>
#include <random>
#include <string_view>
#include <utility>
#include <vector>

namespace {
using infra::encoding::ByteReader;
using infra::encoding::ByteWriter;

void TestFixedWidthGoldenBytes() {
    ByteWriter writer;
    writer.WriteU16LE(0x1234u);
    writer.WriteU32LE(0x89abcdefu);
    writer.WriteU64LE(0x0123456789abcdefull);
    const std::array<std::uint8_t, 14> expected{
        0x34, 0x12, 0xef, 0xcd, 0xab, 0x89,
        0xef, 0xcd, 0xab, 0x89, 0x67, 0x45, 0x23, 0x01
    };
    INFRA_CHECK(writer.Size() == expected.size());
    for (std::size_t i = 0; i < expected.size(); ++i)
        INFRA_CHECK(std::to_integer<std::uint8_t>(writer.View()[i]) == expected[i]);

    ByteReader reader(writer.View());
    std::uint16_t a = 0;
    std::uint32_t b = 0;
    std::uint64_t c = 0;
    INFRA_CHECK(reader.ReadU16LE(&a) && a == 0x1234u);
    INFRA_CHECK(reader.ReadU32LE(&b) && b == 0x89abcdefu);
    INFRA_CHECK(reader.ReadU64LE(&c) && c == 0x0123456789abcdefull);
    INFRA_CHECK(reader.Empty());
}

void TestVarintGoldenAndBoundaries() {
    const std::array<std::pair<std::uint64_t, std::array<std::uint8_t, 10>>, 6> cases{{
        {0, {0}},
        {1, {1}},
        {127, {127}},
        {128, {0x80, 1}},
        {16384, {0x80, 0x80, 1}},
        {std::numeric_limits<std::uint64_t>::max(),
         {0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,1}}
    }};
    for (const auto& [value, bytes] : cases) {
        ByteWriter writer;
        writer.WriteVarint64(value);
        ByteReader reader(writer.View());
        std::uint64_t decoded = 42;
        INFRA_CHECK(reader.ReadVarint64(&decoded));
        INFRA_CHECK(decoded == value && reader.Empty());
    }

    const std::array<std::uint32_t, 8> values{
        0u, 1u, 127u, 128u, 16383u, 16384u,
        0x0fffffffu, std::numeric_limits<std::uint32_t>::max()
    };
    for (auto value : values) {
        ByteWriter writer;
        writer.WriteVarint32(value);
        ByteReader reader(writer.View());
        std::uint32_t decoded = 0;
        INFRA_CHECK(reader.ReadVarint32(&decoded));
        INFRA_CHECK(decoded == value && reader.Empty());
    }
}

void TestRandomRoundTrips() {
    std::mt19937_64 random{0xB17EC0DEu};
    ByteWriter writer;
    std::vector<std::uint64_t> values;
    for (int i = 0; i < 10000; ++i) {
        const auto value = random();
        values.push_back(value);
        writer.WriteVarint64(value);
    }
    ByteReader reader(writer.View());
    for (auto expected : values) {
        std::uint64_t actual = 0;
        INFRA_CHECK(reader.ReadVarint64(&actual));
        INFRA_CHECK(actual == expected);
    }
    INFRA_CHECK(reader.Empty());
}

void TestFailureDoesNotAdvanceOrModifyOutput() {
    const std::array<std::byte, 2> truncated{std::byte{0x80}, std::byte{0x80}};
    ByteReader reader(truncated);
    std::uint32_t value = 0xdeadbeefu;
    INFRA_CHECK(!reader.ReadVarint32(&value));
    INFRA_CHECK(reader.Position() == 0 && value == 0xdeadbeefu);
    INFRA_CHECK(!reader.ReadU32LE(&value));
    INFRA_CHECK(reader.Position() == 0 && value == 0xdeadbeefu);

    const std::array<std::byte, 2> overlong{std::byte{0x80}, std::byte{0}};
    ByteReader overlong_reader(overlong);
    INFRA_CHECK(!overlong_reader.ReadVarint32(&value));
    INFRA_CHECK(overlong_reader.Position() == 0);

    const std::array<std::byte, 5> overflow32{
        std::byte{0xff},std::byte{0xff},std::byte{0xff},std::byte{0xff},std::byte{0x10}
    };
    ByteReader overflow_reader(overflow32);
    INFRA_CHECK(!overflow_reader.ReadVarint32(&value));
    INFRA_CHECK(overflow_reader.Position() == 0);

    std::span<const std::byte> output;
    INFRA_CHECK(!reader.ReadBytes(3, &output));
    INFRA_CHECK(reader.Position() == 0);
    INFRA_CHECK(!reader.ReadBytes(0, nullptr));
}


void TestLengthPrefixedFields() {
    ByteWriter writer;
    const std::array<std::byte, 4> first{
        std::byte{0x10}, std::byte{0x20}, std::byte{0x30}, std::byte{0x40}
    };
    const std::array<std::byte, 0> empty{};
    INFRA_CHECK(writer.WriteLengthPrefixedBytes(first));
    INFRA_CHECK(writer.WriteLengthPrefixedBytes(empty));
    INFRA_CHECK(writer.WriteLengthPrefixedBytes(first));

    ByteReader reader(writer.View());
    std::span<const std::byte> field;
    INFRA_CHECK(reader.ReadLengthPrefixedBytes(4, &field));
    INFRA_CHECK(field.size() == first.size() && field[2] == std::byte{0x30});
    INFRA_CHECK(reader.ReadLengthPrefixedBytes(0, &field));
    INFRA_CHECK(field.empty());
    INFRA_CHECK(reader.ReadLengthPrefixedBytes(4, &field));
    INFRA_CHECK(field.size() == 4 && reader.Empty());

    const std::array<std::byte, 3> truncated{
        std::byte{0x03}, std::byte{0xaa}, std::byte{0xbb}
    };
    ByteReader truncated_reader(truncated);
    field = std::span<const std::byte>{first};
    INFRA_CHECK(!truncated_reader.ReadLengthPrefixedBytes(8, &field));
    INFRA_CHECK(truncated_reader.Position() == 0 && field.data() == first.data());

    const std::array<std::byte, 2> too_large{std::byte{0x04}, std::byte{0xaa}};
    ByteReader limited_reader(too_large);
    INFRA_CHECK(!limited_reader.ReadLengthPrefixedBytes(3, &field));
    INFRA_CHECK(limited_reader.Position() == 0);

    const std::array<std::byte, 2> malformed{
        std::byte{0x80}, std::byte{0x00}
    };
    ByteReader malformed_reader(malformed);
    INFRA_CHECK(!malformed_reader.ReadLengthPrefixedBytes(100, &field));
    INFRA_CHECK(malformed_reader.Position() == 0);
    INFRA_CHECK(!malformed_reader.ReadLengthPrefixedBytes(100, nullptr));
}


void TestPrefixCompressedBlocks() {
    const auto bytes = [](std::string_view value) {
        return std::span<const std::byte>(
            reinterpret_cast<const std::byte*>(value.data()), value.size());
    };

    infra::encoding::PrefixBlockBuilder builder(2);
    INFRA_CHECK(builder.Add(bytes("apple"), bytes("one")));
    INFRA_CHECK(builder.Add(bytes("apply"), bytes("two")));
    INFRA_CHECK(builder.Add(bytes("banana"), bytes("three")));
    INFRA_CHECK(builder.Add(bytes("band"), bytes("four")));
    INFRA_CHECK(builder.Add(bytes("cat"), bytes("five")));
    INFRA_CHECK(!builder.Add(bytes("band"), bytes("duplicate")));
    INFRA_CHECK(!builder.Add(bytes("aardvark"), bytes("out-of-order")));

    auto block = builder.Finish();
    INFRA_CHECK(block.size() == builder.Size());
    infra::encoding::PrefixBlockReader reader(block);
    INFRA_CHECK(reader.IsValid() && reader.EntryCount() == 5);

    std::vector<std::byte> found_key;
    std::span<const std::byte> found_value;
    const std::array<std::pair<std::string_view, std::string_view>, 5> cases{{
        {"apple", "one"}, {"apply", "two"}, {"banana", "three"},
        {"band", "four"}, {"cat", "five"}
    }};
    for (const auto& [key, expected] : cases) {
        INFRA_CHECK(reader.Find(bytes(key), &found_key, &found_value));
        INFRA_CHECK(std::string_view(
            reinterpret_cast<const char*>(found_key.data()), found_key.size()) == key);
        INFRA_CHECK(std::string_view(
            reinterpret_cast<const char*>(found_value.data()), found_value.size()) == expected);
    }
    INFRA_CHECK(!reader.Find(bytes("apricot"), &found_key, &found_value));

    infra::encoding::PrefixBlockBuilder empty_builder;
    const auto empty_block = empty_builder.Finish();
    infra::encoding::PrefixBlockReader empty_reader(empty_block);
    INFRA_CHECK(empty_reader.IsValid() && empty_reader.EntryCount() == 0);

    auto corrupted = block;
    const std::uint32_t restart_count = 3;
    const std::size_t restart_array = corrupted.size() - 4 - restart_count * 4;
    corrupted[restart_array] = std::byte{0xff};
    infra::encoding::PrefixBlockReader invalid_reader(corrupted);
    INFRA_CHECK(!invalid_reader.IsValid());
}

void TestWriterSelfAppendIsSafe() {
    ByteWriter writer;
    const std::array<std::byte, 4> initial{
        std::byte{0x11}, std::byte{0x22}, std::byte{0x33}, std::byte{0x44}
    };
    writer.WriteBytes(initial);
    const std::vector<std::byte> original(writer.Data().begin(), writer.Data().end());
    writer.WriteBytes(writer.View().subspan(1, 2));
    INFRA_CHECK(writer.Size() == original.size() + 2);
    INFRA_CHECK(writer.Data()[4] == original[1]);
    INFRA_CHECK(writer.Data()[5] == original[2]);

    ByteWriter fields;
    INFRA_CHECK(fields.WriteLengthPrefixedBytes(initial));
    const auto encoded_first = fields.Data();
    INFRA_CHECK(fields.WriteLengthPrefixedBytes(fields.View()));
    ByteReader reader(fields.View());
    std::span<const std::byte> first;
    std::span<const std::byte> second;
    INFRA_CHECK(reader.ReadLengthPrefixedBytes(4, &first));
    INFRA_CHECK(first.size() == initial.size());
    INFRA_CHECK(reader.ReadLengthPrefixedBytes(32, &second));
    INFRA_CHECK(second.size() == encoded_first.size());
    INFRA_CHECK(std::equal(second.begin(), second.end(),
                           encoded_first.begin(), encoded_first.end()));
    INFRA_CHECK(reader.Empty());
}

void TestByteSlicesAndRelease() {
    ByteWriter writer;
    const std::array<std::byte, 3> input{std::byte{1},std::byte{2},std::byte{3}};
    writer.WriteBytes(input);
    ByteReader reader(writer.View());
    std::span<const std::byte> view;
    INFRA_CHECK(reader.ReadBytes(2, &view));
    INFRA_CHECK(view.size() == 2 && view[1] == std::byte{2});
    INFRA_CHECK(reader.Remaining() == 1);

    auto storage = std::move(writer).Release();
    INFRA_CHECK(storage.size() == 3);

    // Reinitialize a moved-from writer before using it again.
    writer = ByteWriter{};
    writer.WriteBytes(input);
    INFRA_CHECK(writer.Size() == input.size());
}
} // namespace

int main() {
    try {
        TestFixedWidthGoldenBytes();
        TestVarintGoldenAndBoundaries();
        TestRandomRoundTrips();
        TestFailureDoesNotAdvanceOrModifyOutput();
        TestLengthPrefixedFields();
        TestPrefixCompressedBlocks();
        TestWriterSelfAppendIsSafe();
        TestByteSlicesAndRelease();
        std::cout << "infra_encoding_tests: PASS\n";
        return 0;
    } catch (const std::exception& exception) {
        std::cerr << "infra_encoding_tests: FAIL: " << exception.what() << '\n';
        return 1;
    }
}
