#include "infra/compression/registry.hpp"

#include <mutex>
#include <utility>

namespace infra::compression {
namespace {

class NoneCodec final : public Codec {
public:
    [[nodiscard]] std::string_view Id() const noexcept override { return "none"; }

    [[nodiscard]] CodecResult Compress(std::span<const std::byte> input) const override {
        return Bytes(input.begin(), input.end());
    }

    [[nodiscard]] CodecResult Decompress(
        std::span<const std::byte> input,
        std::optional<std::size_t> expected_size,
        std::size_t max_output_size) const override {
        if (input.size() > max_output_size)
            return std::unexpected(Error{ErrorCode::output_limit_exceeded,
                                         "uncompressed payload exceeds output limit"});
        if (expected_size && input.size() != *expected_size)
            return std::unexpected(Error{ErrorCode::size_mismatch,
                                         "uncompressed payload size mismatch"});
        return Bytes(input.begin(), input.end());
    }
};

}  // namespace

Registry::Registry() {
    codecs_.emplace("none", std::make_shared<NoneCodec>());
}

std::expected<void, Error> Registry::Register(std::shared_ptr<const Codec> codec) {
    if (!codec)
        return std::unexpected(Error{ErrorCode::invalid_argument,
                                     "codec and non-empty codec id are required"});
    const std::string id(codec->Id());
    if (id.empty())
        return std::unexpected(Error{ErrorCode::invalid_argument,
                                     "codec and non-empty codec id are required"});
    if (id == "none")
        return std::unexpected(Error{ErrorCode::invalid_argument,
                                     "codec id 'none' is reserved"});
    std::unique_lock lock(mutex_);
    if (codecs_.contains(id))
        return std::unexpected(Error{ErrorCode::duplicate_codec,
                                     "codec id is already registered"});
    codecs_.emplace(id, std::move(codec));
    return {};
}

bool Registry::Contains(std::string_view codec_id) const {
    return static_cast<bool>(FindCodec(codec_id));
}

std::shared_ptr<const Codec> Registry::FindCodec(std::string_view codec_id) const {
    std::shared_lock lock(mutex_);
    const auto it = codecs_.find(std::string(codec_id));
    return it == codecs_.end() ? nullptr : it->second;
}

std::expected<CompressedBlock, Error> Registry::Compress(
    std::string_view codec_id, std::span<const std::byte> input) const {
    auto codec = FindCodec(codec_id);
    if (!codec)
        return std::unexpected(Error{ErrorCode::codec_not_found,
                                     "requested codec is not registered"});
    if (codec_id == "none")
        return CompressedBlock{"none", Bytes(input.begin(), input.end())};

    auto encoded = codec->Compress(input);
    if (!encoded) return std::unexpected(encoded.error());
    if (encoded->size() >= input.size())
        return CompressedBlock{"none", Bytes(input.begin(), input.end())};
    return CompressedBlock{std::string(codec_id), std::move(*encoded)};
}

std::expected<Bytes, Error> Registry::Decompress(
    std::string_view codec_id, std::span<const std::byte> input,
    std::optional<std::size_t> expected_size,
    std::size_t max_output_size) const {
    if (expected_size && *expected_size > max_output_size)
        return std::unexpected(Error{ErrorCode::output_limit_exceeded,
                                     "expected size exceeds configured output limit"});
    auto codec = FindCodec(codec_id);
    if (!codec)
        return std::unexpected(Error{ErrorCode::codec_not_found,
                                     "payload codec is not registered"});
    auto decoded = codec->Decompress(input, expected_size, max_output_size);
    if (!decoded) return std::unexpected(decoded.error());
    if (decoded->size() > max_output_size)
        return std::unexpected(Error{ErrorCode::output_limit_exceeded,
                                     "codec output exceeds configured output limit"});
    if (expected_size && decoded->size() != *expected_size)
        return std::unexpected(Error{ErrorCode::size_mismatch,
                                     "decoded payload size mismatch"});
    return decoded;
}

}  // namespace infra::compression
