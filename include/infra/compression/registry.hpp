#pragma once

#include <cstddef>
#include <expected>
#include <memory>
#include <optional>
#include <shared_mutex>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace infra::compression {

enum class ErrorCode {
    invalid_argument,
    duplicate_codec,
    codec_not_found,
    codec_failure,
    output_limit_exceeded,
    size_mismatch,
};

struct Error {
    ErrorCode code;
    std::string message;
};

using Bytes = std::vector<std::byte>;
using CodecResult = std::expected<Bytes, Error>;

class Codec {
public:
    virtual ~Codec() = default;
    [[nodiscard]] virtual std::string_view Id() const noexcept = 0;
    [[nodiscard]] virtual CodecResult Compress(std::span<const std::byte> input) const = 0;
    // Implementations must not produce more than max_output_size bytes.
    [[nodiscard]] virtual CodecResult Decompress(
        std::span<const std::byte> input,
        std::optional<std::size_t> expected_size,
        std::size_t max_output_size) const = 0;
};

struct CompressedBlock {
    std::string codec_id;
    Bytes bytes;
    [[nodiscard]] bool compressed() const noexcept { return codec_id != "none"; }
};

// Thread-safe codec registry and policy layer. It does not define a file format,
// codec numeric IDs, framing, checksums, or a built-in compression algorithm.
class Registry final {
public:
    Registry();

    [[nodiscard]] std::expected<void, Error> Register(std::shared_ptr<const Codec> codec);
    [[nodiscard]] bool Contains(std::string_view codec_id) const;

    // If compression does not reduce size, the original bytes are returned with
    // codec_id "none". Codec failures are reported rather than silently hidden.
    [[nodiscard]] std::expected<CompressedBlock, Error> Compress(
        std::string_view codec_id, std::span<const std::byte> input) const;

    [[nodiscard]] std::expected<Bytes, Error> Decompress(
        std::string_view codec_id, std::span<const std::byte> input,
        std::optional<std::size_t> expected_size,
        std::size_t max_output_size) const;

private:
    [[nodiscard]] std::shared_ptr<const Codec> FindCodec(std::string_view codec_id) const;

    mutable std::shared_mutex mutex_;
    std::unordered_map<std::string, std::shared_ptr<const Codec>> codecs_;
};

}  // namespace infra::compression
