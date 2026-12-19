#include <cstdlib>
#include <cstddef>
#include <memory>
#include <span>
#include <vector>

#include "infra/compression/registry.hpp"

#define CHECK(condition) do { if (!(condition)) std::abort(); } while (false)

namespace {

class OversizedCodec final : public infra::compression::Codec {
public:
    [[nodiscard]] std::string_view Id() const noexcept override { return "oversized"; }

    [[nodiscard]] infra::compression::CodecResult Compress(
        std::span<const std::byte> input) const override {
        return infra::compression::Bytes(input.begin(), input.end());
    }

    // Deliberately violates the codec contract to verify the registry's
    // postcondition check. It cannot prevent this codec's own allocation.
    [[nodiscard]] infra::compression::CodecResult Decompress(
        std::span<const std::byte>,
        std::optional<std::size_t>,
        std::size_t max_output_size) const override {
        return infra::compression::Bytes(max_output_size + 1, std::byte{0});
    }
};

class PairCodec final : public infra::compression::Codec {
public:
    [[nodiscard]] std::string_view Id() const noexcept override { return "pair"; }

    [[nodiscard]] infra::compression::CodecResult Compress(
        std::span<const std::byte> input) const override {
        infra::compression::Bytes out;
        for (std::size_t i = 0; i < input.size();) {
            std::size_t count = 1;
            while (i + count < input.size() && input[i + count] == input[i] && count < 255)
                ++count;
            out.push_back(static_cast<std::byte>(count));
            out.push_back(input[i]);
            i += count;
        }
        return out;
    }

    [[nodiscard]] infra::compression::CodecResult Decompress(
        std::span<const std::byte> input,
        std::optional<std::size_t> expected_size,
        std::size_t max_output_size) const override {
        if (input.size() % 2 != 0)
            return std::unexpected(infra::compression::Error{
                infra::compression::ErrorCode::codec_failure, "truncated pair stream"});
        infra::compression::Bytes out;
        for (std::size_t i = 0; i < input.size(); i += 2) {
            const auto count = std::to_integer<unsigned int>(input[i]);
            if (count > max_output_size - out.size())
                return std::unexpected(infra::compression::Error{
                    infra::compression::ErrorCode::output_limit_exceeded, "output too large"});
            out.insert(out.end(), count, input[i + 1]);
        }
        if (expected_size && out.size() != *expected_size)
            return std::unexpected(infra::compression::Error{
                infra::compression::ErrorCode::size_mismatch, "unexpected decoded size"});
        return out;
    }
};

}  // namespace

int main() {
    using namespace infra::compression;
    Registry registry;
    CHECK(registry.Contains("none"));
    CHECK(!registry.Contains("pair"));
    CHECK(!registry.Register(nullptr));

    auto oversized_codec = std::make_shared<OversizedCodec>();
    CHECK(registry.Register(oversized_codec));
    auto rejected_oversized = registry.Decompress(
        "oversized", std::span<const std::byte>{}, std::nullopt, 8);
    CHECK(!rejected_oversized);
    CHECK(rejected_oversized.error().code == ErrorCode::output_limit_exceeded);

    auto codec = std::make_shared<PairCodec>();
    CHECK(registry.Register(codec));
    CHECK(!registry.Register(codec));

    const Bytes repeated(1000, std::byte{0x2a});
    auto compressed = registry.Compress("pair", repeated);
    CHECK(compressed && compressed->compressed());
    CHECK(compressed->codec_id == "pair");
    CHECK(compressed->bytes.size() < repeated.size());
    auto restored = registry.Decompress(compressed->codec_id, compressed->bytes,
                                        repeated.size(), repeated.size());
    CHECK(restored && *restored == repeated);

    const Bytes noise{std::byte{1}, std::byte{2}, std::byte{3}};
    auto fallback = registry.Compress("pair", noise);
    CHECK(fallback && !fallback->compressed() && fallback->bytes == noise);
    auto none = registry.Decompress("none", noise, noise.size(), noise.size());
    CHECK(none && *none == noise);

    auto unknown = registry.Compress("missing", repeated);
    CHECK(!unknown && unknown.error().code == ErrorCode::codec_not_found);
    auto too_large = registry.Decompress("none", repeated, std::nullopt, 10);
    CHECK(!too_large && too_large.error().code == ErrorCode::output_limit_exceeded);
    auto wrong_size = registry.Decompress("none", noise, 2, 10);
    CHECK(!wrong_size && wrong_size.error().code == ErrorCode::size_mismatch);
}
