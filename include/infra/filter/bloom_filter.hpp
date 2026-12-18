#pragma once

#include "infra/core/byte_view.hpp"

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace infra::filter {

// Immutable, in-memory Bloom filter. Empty filters conservatively return true.
// Once constructed, queries are read-only and safe for concurrent callers.
class BloomFilter final {
public:
    BloomFilter() = default;

    [[nodiscard]] bool MightContain(ByteView key) const noexcept;
    [[nodiscard]] bool Empty() const noexcept { return bit_count_ == 0; }
    [[nodiscard]] std::size_t BitCount() const noexcept { return bit_count_; }
    [[nodiscard]] std::size_t ProbeCount() const noexcept { return probe_count_; }

private:
    friend class BloomFilterBuilder;
    BloomFilter(std::vector<std::uint64_t> words,
                std::size_t bit_count,
                std::size_t probe_count,
                std::uint64_t seed) noexcept;

    std::vector<std::uint64_t> words_;
    std::size_t bit_count_ = 0;
    std::size_t probe_count_ = 0;
    std::uint64_t seed_ = 0;
};

// Single-writer builder. It buffers hashes until Finish() knows the final
// filter size; the resulting BloomFilter is immutable and multi-reader safe.
class BloomFilterBuilder final {
public:
    explicit BloomFilterBuilder(std::uint32_t bits_per_key = 10,
                                std::uint64_t seed = 0) noexcept;

    void Add(ByteView key);
    void AddHash(std::uint64_t hash);
    void AddBatch(std::span<const ByteView> keys);

    [[nodiscard]] std::size_t NumKeys() const noexcept { return hashes_.size(); }
    [[nodiscard]] BloomFilter Finish() &&;

private:
    std::uint32_t bits_per_key_;
    std::size_t probe_count_;
    std::uint64_t seed_;
    std::vector<std::uint64_t> hashes_;
};

} // namespace infra::filter
