#include "infra/filter/bloom_filter.hpp"

#include "infra/hash/xxh64.hpp"

#include <algorithm>
#include <bit>
#include <limits>
#include <stdexcept>
#include <utility>

namespace infra::filter {
namespace {

[[nodiscard]] std::size_t ProbeCountFor(std::uint32_t bits_per_key) noexcept {
    const auto probes = static_cast<std::size_t>(
        static_cast<double>(bits_per_key) * 0.69);
    return std::clamp<std::size_t>(probes, 1, 30);
}

[[nodiscard]] std::size_t CheckedBitCount(
    std::size_t key_count, std::uint32_t bits_per_key) {
    constexpr std::size_t kMinimumBits = 64;
    if (key_count > (std::numeric_limits<std::size_t>::max() - 7) / bits_per_key) {
        throw std::length_error("Bloom filter size overflows size_t");
    }
    const std::size_t requested = key_count * bits_per_key;
    const std::size_t bits = std::max(kMinimumBits, requested);
    if (bits > std::numeric_limits<std::size_t>::max() - 63) {
        throw std::length_error("Bloom filter word count overflows size_t");
    }
    return ((bits + 63) / 64) * 64;
}

[[nodiscard]] std::uint64_t ProbeDelta(std::uint64_t hash) noexcept {
    const auto high = static_cast<std::uint32_t>(hash >> 32);
    return static_cast<std::uint32_t>((high >> 17) | (high << 15));
}

} // namespace

BloomFilter::BloomFilter(std::vector<std::uint64_t> words,
                         std::size_t bit_count,
                         std::size_t probe_count,
                         std::uint64_t seed) noexcept
    : words_(std::move(words)),
      bit_count_(bit_count),
      probe_count_(probe_count),
      seed_(seed) {}

bool BloomFilter::MightContain(ByteView key) const noexcept {
    if (Empty()) return true;

    const std::uint64_t hash = infra::hash::XXH64::Compute(key, seed_);
    const std::uint64_t first = static_cast<std::uint32_t>(hash);
    const std::uint64_t delta = ProbeDelta(hash);
    std::uint64_t position = first;

    for (std::size_t i = 0; i < probe_count_; ++i) {
        const std::size_t bit = static_cast<std::size_t>(position % bit_count_);
        if ((words_[bit / 64] & (std::uint64_t{1} << (bit % 64))) == 0) {
            return false;
        }
        position += delta;
    }
    return true;
}

BloomFilterBuilder::BloomFilterBuilder(
    std::uint32_t bits_per_key, std::uint64_t seed) noexcept
    : bits_per_key_(std::clamp<std::uint32_t>(bits_per_key, 1, 30)),
      probe_count_(ProbeCountFor(bits_per_key_)),
      seed_(seed) {}

void BloomFilterBuilder::Add(ByteView key) {
    hashes_.push_back(infra::hash::XXH64::Compute(key, seed_));
}

void BloomFilterBuilder::AddHash(std::uint64_t hash) {
    hashes_.push_back(hash);
}

void BloomFilterBuilder::AddBatch(std::span<const ByteView> keys) {
    if (keys.size() > hashes_.max_size() - hashes_.size()) {
        throw std::length_error("Bloom filter hash batch exceeds vector max_size");
    }
    hashes_.reserve(hashes_.size() + keys.size());
    // Capacity is fully reserved before adding any hash; hashing itself is
    // noexcept, so allocation failure cannot leave a partial batch appended.
    for (const ByteView key : keys) Add(key);
}

BloomFilter BloomFilterBuilder::Finish() && {
    if (hashes_.empty()) return {};

    const std::size_t bit_count = CheckedBitCount(hashes_.size(), bits_per_key_);
    std::vector<std::uint64_t> words(bit_count / 64, 0);

    for (const std::uint64_t hash : hashes_) {
        std::uint64_t position = static_cast<std::uint32_t>(hash);
        const std::uint64_t delta = ProbeDelta(hash);
        for (std::size_t i = 0; i < probe_count_; ++i) {
            const std::size_t bit = static_cast<std::size_t>(position % bit_count);
            words[bit / 64] |= std::uint64_t{1} << (bit % 64);
            position += delta;
        }
    }

    return BloomFilter(std::move(words), bit_count, probe_count_, seed_);
}

} // namespace infra::filter
