#include "infra/codec/crc32c.hpp"
#include "infra/compression/registry.hpp"
#include "infra/containers/skip_list.hpp"
#include "infra/encoding/prefix_block.hpp"
#include "infra/filter/bloom_filter.hpp"
#include "infra/hash/xxh64.hpp"
#include "test_support.hpp"

#include <cstddef>
#include <cstdint>
#include <iostream>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace {

infra::ByteView Bytes(std::string_view value) {
    return {reinterpret_cast<const std::byte*>(value.data()), value.size()};
}

class RLECodec final : public infra::compression::Codec {
public:
    [[nodiscard]] std::string_view Id() const noexcept override { return "test-rle"; }

    [[nodiscard]] infra::compression::CodecResult Compress(
        std::span<const std::byte> input) const override {
        infra::compression::Bytes output;
        for (std::size_t offset = 0; offset < input.size();) {
            std::size_t run = 1;
            while (offset + run < input.size() && input[offset + run] == input[offset] &&
                   run < 255) ++run;
            output.push_back(static_cast<std::byte>(run));
            output.push_back(input[offset]);
            offset += run;
        }
        return output;
    }

    [[nodiscard]] infra::compression::CodecResult Decompress(
        std::span<const std::byte> input,
        std::optional<std::size_t> expected_size,
        std::size_t max_output_size) const override {
        if (input.size() % 2 != 0) {
            return std::unexpected(infra::compression::Error{
                infra::compression::ErrorCode::codec_failure, "truncated RLE input"});
        }
        infra::compression::Bytes output;
        for (std::size_t i = 0; i < input.size(); i += 2) {
            const auto run = std::to_integer<std::size_t>(input[i]);
            if (output.size() > max_output_size || run > max_output_size - output.size()) {
                return std::unexpected(infra::compression::Error{
                    infra::compression::ErrorCode::output_limit_exceeded, "RLE output limit"});
            }
            output.insert(output.end(), run, input[i + 1]);
        }
        if (expected_size && output.size() != *expected_size) {
            return std::unexpected(infra::compression::Error{
                infra::compression::ErrorCode::size_mismatch, "RLE size mismatch"});
        }
        return output;
    }
};

void TestEncodedCompressedAndVerifiedBlock() {
    infra::encoding::PrefixBlockBuilder builder(8);
    infra::filter::BloomFilterBuilder bloom_builder(12, 0x9a71u);
    infra::containers::SkipList<std::string, std::uint32_t> index;

    constexpr std::size_t kEntries = 96;
    const std::string payload(160, 'R');
    for (std::size_t i = 0; i < kEntries; ++i) {
        const auto key = "record/" + (i < 10 ? std::string("0") : std::string()) +
                         std::to_string(i);
        INFRA_CHECK(builder.Add(Bytes(key), Bytes(payload)));
        bloom_builder.Add(Bytes(key));
        INFRA_CHECK(index.Insert(key, static_cast<std::uint32_t>(i)));
    }

    auto block = builder.Finish();
    INFRA_CHECK(!block.empty());

    infra::compression::Registry registry;
    INFRA_CHECK(registry.Register(std::make_shared<RLECodec>()));
    auto encoded = registry.Compress("test-rle", block);
    INFRA_CHECK(encoded.has_value());
    INFRA_CHECK(encoded->compressed());
    INFRA_CHECK(encoded->bytes.size() < block.size());

    const auto expected_crc = infra::codec::CRC32C::Compute(block);
    const auto expected_hash = infra::hash::XXH64::Compute(block, 0x1234u);
    auto decoded = registry.Decompress(encoded->codec_id, encoded->bytes,
                                       block.size(), block.size());
    INFRA_CHECK(decoded.has_value());
    INFRA_CHECK(*decoded == block);
    INFRA_CHECK(infra::codec::CRC32C::Compute(*decoded) == expected_crc);
    INFRA_CHECK(infra::hash::XXH64::Compute(*decoded, 0x1234u) == expected_hash);

    infra::encoding::PrefixBlockReader reader(*decoded);
    INFRA_CHECK(reader.IsValid());
    INFRA_CHECK(reader.EntryCount() == kEntries);
    auto bloom = std::move(bloom_builder).Finish();

    std::vector<std::byte> found_key;
    std::span<const std::byte> found_value;
    for (std::size_t i = 0; i < kEntries; ++i) {
        const auto key = "record/" + (i < 10 ? std::string("0") : std::string()) +
                         std::to_string(i);
        INFRA_CHECK(bloom.MightContain(Bytes(key)));
        INFRA_CHECK(reader.Find(Bytes(key), &found_key, &found_value));
        INFRA_CHECK(found_value.size() == payload.size());
        INFRA_CHECK(index.Find(key) == i);
    }
    INFRA_CHECK(!reader.Find(Bytes("record/missing"), &found_key, &found_value));
    INFRA_CHECK(!index.Find("record/missing").has_value());

    // Decompression limits are enforced at the module boundary.
    auto rejected = registry.Decompress(encoded->codec_id, encoded->bytes,
                                        std::nullopt, block.size() - 1);
    INFRA_CHECK(!rejected);
    INFRA_CHECK(rejected.error().code ==
                infra::compression::ErrorCode::output_limit_exceeded);
}

} // namespace

int main() {
    try {
        TestEncodedCompressedAndVerifiedBlock();
        std::cout << "infra_integration_tests: PASS\n";
        return 0;
    } catch (const std::exception& exception) {
        std::cerr << "infra_integration_tests: FAIL: " << exception.what() << '\n';
        return 1;
    }
}
