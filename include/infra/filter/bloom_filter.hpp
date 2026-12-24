#pragma once

// 不可变 Bloom Filter：并发只读、0.001 bits/key 精度、跨端序持久化。
#include "infra/core/byte_view.hpp"
#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <vector>

namespace infra::filter {

enum class BloomFilterSerializationError {
    input_too_small, invalid_magic, unsupported_version, unsupported_hash,
    invalid_header, invalid_parameters, size_overflow, size_mismatch,
    checksum_mismatch
};

class BloomFilter final {
public:
    BloomFilter() = default;
    [[nodiscard]] bool MightContain(ByteView key) const noexcept;
    [[nodiscard]] bool Empty() const noexcept { return bit_count_ == 0; }
    [[nodiscard]] std::size_t BitCount() const noexcept { return bit_count_; }
    [[nodiscard]] std::size_t ProbeCount() const noexcept { return probe_count_; }
    [[nodiscard]] std::vector<std::byte> Serialize() const;
    [[nodiscard]] static std::expected<BloomFilter, BloomFilterSerializationError>
    Deserialize(ByteView encoded);

private:
    friend class BloomFilterBuilder;
    BloomFilter(std::vector<std::uint64_t>, std::size_t, std::size_t,
                std::uint64_t) noexcept;
    std::vector<std::uint64_t> words_;
    std::size_t bit_count_{0};
    std::size_t probe_count_{0};
    std::uint64_t seed_{0};
};

class BloomFilterBuilder final {
public:
    // 支持整数或小数 bits/key；归一化到 1.000..30.000，最多保留三位小数。
    // 使用单一 double 入口，避免 int 实参在 uint32_t/double 重载间产生歧义。
    explicit BloomFilterBuilder(double bits_per_key = 10.0,
                                std::uint64_t seed = 0) noexcept;
    void Add(ByteView key);
    void AddHash(std::uint64_t hash);
    void AddBatch(std::span<const ByteView> keys);
    [[nodiscard]] std::size_t NumKeys() const noexcept { return hashes_.size(); }
    [[nodiscard]] BloomFilter Finish() &&;

private:
    std::uint32_t bits_per_key_milli_;
    std::size_t probe_count_;
    std::uint64_t seed_;
    std::vector<std::uint64_t> hashes_;
};

} // namespace infra::filter
