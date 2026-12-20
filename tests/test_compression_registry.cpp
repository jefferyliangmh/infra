#include <cstdlib>
#include <atomic>
#include <cstddef>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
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

class ThrowingCodec final : public infra::compression::Codec {
public:
    [[nodiscard]] std::string_view Id() const noexcept override { return "throwing"; }

    [[nodiscard]] infra::compression::CodecResult Compress(
        std::span<const std::byte>) const override {
        throw std::runtime_error("codec compression threw");
    }

    [[nodiscard]] infra::compression::CodecResult Decompress(
        std::span<const std::byte>, std::optional<std::size_t>,
        std::size_t) const override {
        throw 42;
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


class ConcurrentCodec final : public infra::compression::Codec {
public:
    explicit ConcurrentCodec(std::string id) : id_(std::move(id)) {}
    [[nodiscard]] std::string_view Id() const noexcept override { return id_; }

    [[nodiscard]] infra::compression::CodecResult Compress(
        std::span<const std::byte> input) const override {
        calls_.fetch_add(1, std::memory_order_relaxed);
        return infra::compression::Bytes(input.begin(), input.end());
    }

    [[nodiscard]] infra::compression::CodecResult Decompress(
        std::span<const std::byte> input,
        std::optional<std::size_t> expected_size,
        std::size_t max_output_size) const override {
        calls_.fetch_add(1, std::memory_order_relaxed);
        if (input.size() > max_output_size)
            return std::unexpected(infra::compression::Error{
                infra::compression::ErrorCode::output_limit_exceeded, "test limit"});
        if (expected_size && input.size() != *expected_size)
            return std::unexpected(infra::compression::Error{
                infra::compression::ErrorCode::size_mismatch, "test size"});
        return infra::compression::Bytes(input.begin(), input.end());
    }

    [[nodiscard]] std::size_t Calls() const noexcept {
        return calls_.load(std::memory_order_relaxed);
    }

private:
    std::string id_;
    mutable std::atomic<std::size_t> calls_{0};
};

void TestConcurrentRegistrationAndDispatch() {
    using namespace infra::compression;
    Registry registry;
    auto codec = std::make_shared<ConcurrentCodec>("concurrent");
    CHECK(registry.Register(codec));
    const Bytes payload(32, std::byte{0x5a});
    std::atomic<int> failures{0};
    std::atomic<int> duplicate_successes{0};
    std::vector<std::thread> workers;

    for (int t = 0; t < 8; ++t) {
        workers.emplace_back([&, t] {
            for (int i = 0; i < 300; ++i) {
                auto decoded = registry.Decompress(
                    "concurrent", payload, payload.size(), payload.size());
                if (!decoded || *decoded != payload)
                    failures.fetch_add(1, std::memory_order_relaxed);
                auto encoded = registry.Compress("concurrent", payload);
                if (!encoded || encoded->codec_id != "none" ||
                    encoded->bytes != payload)
                    failures.fetch_add(1, std::memory_order_relaxed);
                if (!registry.Contains("concurrent"))
                    failures.fetch_add(1, std::memory_order_relaxed);
            }
            auto unique = std::make_shared<ConcurrentCodec>(
                "parallel-" + std::to_string(t));
            if (!registry.Register(std::move(unique)))
                failures.fetch_add(1, std::memory_order_relaxed);
        });
    }

    for (int t = 0; t < 8; ++t) {
        workers.emplace_back([&] {
            auto duplicate = std::make_shared<ConcurrentCodec>("one-winner");
            auto result = registry.Register(std::move(duplicate));
            if (result)
                duplicate_successes.fetch_add(1, std::memory_order_relaxed);
            else if (result.error().code != ErrorCode::duplicate_codec)
                failures.fetch_add(1, std::memory_order_relaxed);
        });
    }

    for (auto& worker : workers) worker.join();
    CHECK(failures.load(std::memory_order_relaxed) == 0);
    CHECK(duplicate_successes.load(std::memory_order_relaxed) == 1);
    CHECK(codec->Calls() >= 8u * 300u * 2u);
    CHECK(registry.Contains("one-winner"));
    for (int t = 0; t < 8; ++t)
        CHECK(registry.Contains("parallel-" + std::to_string(t)));
}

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

    auto throwing_codec = std::make_shared<ThrowingCodec>();
    CHECK(registry.Register(throwing_codec));
    auto throwing_compress = registry.Compress(
        "throwing", std::span<const std::byte>{});
    CHECK(!throwing_compress &&
          throwing_compress.error().code == ErrorCode::codec_failure &&
          throwing_compress.error().message == "codec compression threw");
    auto throwing_decompress = registry.Decompress(
        "throwing", std::span<const std::byte>{}, std::nullopt, 1024);
    CHECK(!throwing_decompress &&
          throwing_decompress.error().code == ErrorCode::codec_failure &&
          throwing_decompress.error().message ==
              "codec decompression raised a non-standard exception");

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

    TestConcurrentRegistrationAndDispatch();
}
