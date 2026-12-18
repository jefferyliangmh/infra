#include "infra/compression/registry.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string_view>

namespace {

class FuzzRleCodec final : public infra::compression::Codec {
public:
    [[nodiscard]] std::string_view Id() const noexcept override {
        return "fuzz-rle";
    }

    [[nodiscard]] infra::compression::CodecResult Compress(
        std::span<const std::byte> input) const override {
        return infra::compression::Bytes(input.begin(), input.end());
    }

    [[nodiscard]] infra::compression::CodecResult Decompress(
        std::span<const std::byte> input,
        std::optional<std::size_t> expected_size,
        std::size_t max_output_size) const override {
        if (input.size() % 2 != 0) {
            return std::unexpected(infra::compression::Error{
                infra::compression::ErrorCode::codec_failure, "odd RLE input"});
        }

        infra::compression::Bytes output;
        for (std::size_t i = 0; i < input.size(); i += 2) {
            const auto count = std::to_integer<std::size_t>(input[i]);
            if (output.size() > max_output_size ||
                count > max_output_size - output.size()) {
                return std::unexpected(infra::compression::Error{
                    infra::compression::ErrorCode::output_limit_exceeded,
                    "fuzz output cap"});
            }
            output.insert(output.end(), count, input[i + 1]);
        }

        if (expected_size && output.size() != *expected_size) {
            return std::unexpected(infra::compression::Error{
                infra::compression::ErrorCode::size_mismatch, "size mismatch"});
        }
        return output;
    }
};

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    constexpr std::size_t kMaxOutput = 1u << 20;
    const auto* bytes = reinterpret_cast<const std::byte*>(data);
    const std::span<const std::byte> input(bytes, size);

    infra::compression::Registry registry;
    (void)registry.Register(std::make_shared<FuzzRleCodec>());
    (void)registry.Decompress("fuzz-rle", input, std::nullopt, kMaxOutput);
    (void)registry.Decompress("none", input, std::nullopt, kMaxOutput);
    return 0;
}
