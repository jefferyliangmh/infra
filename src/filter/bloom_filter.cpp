#include "infra/filter/bloom_filter.hpp"
#include "infra/hash/xxh64.hpp"
#include "infra/codec/crc32c.hpp"
#include "bloom_filter_internal.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <utility>

namespace infra::filter {
namespace {
constexpr std::array<std::byte, 8> kMagic{
    static_cast<std::byte>('I'), static_cast<std::byte>('N'),
    static_cast<std::byte>('F'), static_cast<std::byte>('R'),
    static_cast<std::byte>('A'), static_cast<std::byte>('B'),
    static_cast<std::byte>('F'), std::byte{0}};
constexpr std::uint16_t kVersion = 2;
constexpr std::uint16_t kHeader = 36;
constexpr std::size_t kTrailer = sizeof(std::uint32_t);
constexpr std::uint32_t kLegacyHashId = 1; // 历史 XXH64 + 原始双重哈希映射，保持历史兼容
constexpr std::uint32_t kCurrentHashId = 2; // XXH64 + 奇数探测步长
// 仅在内存态 words_ 尾部使用；不写入 v2 payload，也不改变 BloomFilter 对象布局。
constexpr std::uint64_t kLegacyMappingMarker = 0x6c65676163793121ULL; // "legacy1!"
constexpr std::size_t kScale = 1000;
constexpr double kLn2 = 0.6931471805599453094;

void AppendLE(std::vector<std::byte>& out, std::uint64_t value, std::size_t width) {
    for (std::size_t i = 0; i < width; ++i) {
        out.push_back(static_cast<std::byte>(value & 0xffu));
        value >>= 8;
    }
}
std::uint64_t ReadLE(ByteView in, std::size_t offset, std::size_t width) noexcept {
    std::uint64_t value = 0;
    for (std::size_t i = 0; i < width; ++i)
        value |= static_cast<std::uint64_t>(
            std::to_integer<std::uint8_t>(in[offset + i])) << (i * 8);
    return value;
}
std::uint32_t Normalize(double bits) noexcept {
    if (!std::isfinite(bits)) bits = 10.0;
    return static_cast<std::uint32_t>(std::llround(std::clamp(bits, 1.0, 30.0) * 1000.0));
}
std::size_t Probes(std::uint32_t milli) noexcept {
    return std::clamp<std::size_t>(
        static_cast<std::size_t>(std::llround((milli / 1000.0) * kLn2)), 1, 30);
}
std::size_t CheckedBitCount(std::size_t count, std::uint32_t milli) {
    const auto max = std::numeric_limits<std::size_t>::max();
    if (count > max / milli) throw std::length_error("Bloom size overflow");
    const auto scaled = count * milli;
    const auto requested = scaled / kScale + (scaled % kScale != 0);
    const auto bits = std::max<std::size_t>(64, requested);
    if (bits > max - 63) throw std::length_error("Bloom bit alignment overflow");
    return ((bits + 63) / 64) * 64;
}
} // namespace

BloomFilter::BloomFilter(std::vector<std::uint64_t> words, std::size_t bits,
                         std::size_t probes, std::uint64_t seed) noexcept
    : words_(std::move(words)), bit_count_(bits), probe_count_(probes), seed_(seed) {}

bool BloomFilter::MightContain(ByteView key) const noexcept {
    if (Empty()) return true;
    const auto hash = infra::hash::XXH64::Compute(key, seed_);
    std::uint64_t pos = static_cast<std::uint32_t>(hash);
    const bool legacy_mapping = !words_.empty() &&
        words_.size() == bit_count_ / 64 + 1 &&
        words_.back() == kLegacyMappingMarker;
    const auto delta = legacy_mapping
        ? detail::BloomProbeDelta(hash)
        : detail::BloomProbeDeltaOdd(hash);
    for (std::size_t i = 0; i < ProbeCount(); ++i) {
        const auto bit = static_cast<std::size_t>(pos % bit_count_);
        if ((words_[bit / 64] & (std::uint64_t{1} << (bit % 64))) == 0) return false;
        pos += delta;
    }
    return true;
}

std::vector<std::byte> BloomFilter::Serialize() const {
    const auto expected_words = bit_count_ / 64;
    const bool legacy_mapping = !words_.empty() &&
        words_.size() == expected_words + 1 &&
        words_.back() == kLegacyMappingMarker;
    const auto expected_storage_words = expected_words + (legacy_mapping ? 1u : 0u);
    if ((bit_count_ == 0 && ((!words_.empty() && !legacy_mapping) || probe_count_ != 0)) ||
        (bit_count_ != 0 && (bit_count_ < 64 || bit_count_ % 64 != 0 ||
         probe_count_ == 0 || probe_count_ > 30 || words_.size() != expected_storage_words)))
        throw std::logic_error("inconsistent Bloom filter state");
    constexpr std::size_t kFixedBytes = kHeader + kTrailer;
    if (expected_words > (std::vector<std::byte>{}.max_size() - kFixedBytes) / 8)
        throw std::length_error("Bloom serialization size overflow");
    std::vector<std::byte> out;
    out.reserve(kFixedBytes + expected_words * 8);
    out.insert(out.end(), kMagic.begin(), kMagic.end());
    AppendLE(out, kVersion, 2);
    AppendLE(out, kHeader, 2);
    AppendLE(out, legacy_mapping ? kLegacyHashId : kCurrentHashId, 4);
    AppendLE(out, probe_count_, 4);
    AppendLE(out, bit_count_, 8);
    AppendLE(out, seed_, 8);
    for (std::size_t i = 0; i < expected_words; ++i)
        AppendLE(out, words_[i], 8);
    // The checksum protects structurally valid header changes (e.g. seed or
    // probe count corruption), which could otherwise turn a Bloom negative
    // into a false negative after deserialization.
    AppendLE(out, infra::codec::CRC32C::Compute(out), kTrailer);
    return out;
}

std::expected<BloomFilter, BloomFilterSerializationError>
BloomFilter::Deserialize(ByteView in) {
    if (in.size() < kHeader + kTrailer)
        return std::unexpected(BloomFilterSerializationError::input_too_small);
    if (!std::equal(kMagic.begin(), kMagic.end(), in.begin()))
        return std::unexpected(BloomFilterSerializationError::invalid_magic);
    if (ReadLE(in, 8, 2) != kVersion)
        return std::unexpected(BloomFilterSerializationError::unsupported_version);
    if (ReadLE(in, 10, 2) != kHeader)
        return std::unexpected(BloomFilterSerializationError::invalid_header);
    const auto hash_id = static_cast<std::uint32_t>(ReadLE(in, 12, 4));
    if (hash_id != kLegacyHashId && hash_id != kCurrentHashId)
        return std::unexpected(BloomFilterSerializationError::unsupported_hash);

    const auto probes = ReadLE(in, 16, 4);
    const auto bits64 = ReadLE(in, 20, 8);
    const auto seed = ReadLE(in, 28, 8);
    if (bits64 == 0) {
        if (probes != 0)
            return std::unexpected(BloomFilterSerializationError::invalid_parameters);
        if (in.size() != kHeader + kTrailer)
            return std::unexpected(BloomFilterSerializationError::size_mismatch);
        const auto stored_crc = ReadLE(in, kHeader, kTrailer);
        const auto computed_crc = infra::codec::CRC32C::Compute(in.first(kHeader));
        if (stored_crc != computed_crc)
            return std::unexpected(BloomFilterSerializationError::checksum_mismatch);
        std::vector<std::uint64_t> words;
        if (hash_id == kLegacyHashId) words.push_back(kLegacyMappingMarker);
        return BloomFilter(std::move(words), 0, 0, seed);
    }
    if (bits64 < 64 || bits64 % 64 != 0 || probes == 0 || probes > 30)
        return std::unexpected(BloomFilterSerializationError::invalid_parameters);
    if constexpr (sizeof(std::size_t) < sizeof(std::uint64_t)) {
        if (bits64 > std::numeric_limits<std::size_t>::max())
            return std::unexpected(BloomFilterSerializationError::size_overflow);
    }
    const auto count = bits64 / 64;
    constexpr std::size_t kFixedBytes = kHeader + kTrailer;
    const auto max_words = std::vector<std::uint64_t>{}.max_size();
    const auto extra_words = hash_id == kLegacyHashId ? std::size_t{1} : std::size_t{0};
    if (count > max_words || count > max_words - extra_words ||
        count > (std::numeric_limits<std::size_t>::max() - kFixedBytes) / 8)
        return std::unexpected(BloomFilterSerializationError::size_overflow);
    const auto payload_size = kHeader + static_cast<std::size_t>(count) * 8;
    const auto expected_size = payload_size + kTrailer;
    if (in.size() != expected_size)
        return std::unexpected(BloomFilterSerializationError::size_mismatch);
    const auto stored_crc = ReadLE(in, payload_size, kTrailer);
    const auto computed_crc = infra::codec::CRC32C::Compute(in.first(payload_size));
    if (stored_crc != computed_crc)
        return std::unexpected(BloomFilterSerializationError::checksum_mismatch);

    std::vector<std::uint64_t> words;
    words.reserve(static_cast<std::size_t>(count) + extra_words);
    for (std::size_t offset = kHeader; offset < payload_size; offset += 8)
        words.push_back(ReadLE(in, offset, 8));
    if (hash_id == kLegacyHashId) words.push_back(kLegacyMappingMarker);
    return BloomFilter(std::move(words), static_cast<std::size_t>(bits64),
                       static_cast<std::size_t>(probes), seed);
}

BloomFilterBuilder::BloomFilterBuilder(double bits, std::uint64_t seed) noexcept
    : bits_per_key_milli_(Normalize(bits)),
      probe_count_(Probes(bits_per_key_milli_)), seed_(seed) {}

void BloomFilterBuilder::Add(ByteView key) {
    hashes_.push_back(infra::hash::XXH64::Compute(key, seed_));
}
void BloomFilterBuilder::AddHash(std::uint64_t hash) { hashes_.push_back(hash); }
void BloomFilterBuilder::AddBatch(std::span<const ByteView> keys) {
    if (keys.size() > hashes_.max_size() - hashes_.size())
        throw std::length_error("Bloom batch exceeds vector max_size");
    hashes_.reserve(hashes_.size() + keys.size());
    for (const auto key : keys) Add(key);
}
BloomFilter BloomFilterBuilder::Finish() && {
    if (hashes_.empty()) return {};
    const auto bits = CheckedBitCount(hashes_.size(), bits_per_key_milli_);
    std::vector<std::uint64_t> words(bits / 64, 0);
    auto hashes = std::move(hashes_);
    hashes_.clear();
    for (auto hash : hashes) {
        std::uint64_t pos = static_cast<std::uint32_t>(hash);
        const auto delta = detail::BloomProbeDeltaOdd(hash);
        for (std::size_t i = 0; i < probe_count_; ++i) {
            const auto bit = static_cast<std::size_t>(pos % bits);
            words[bit / 64] |= std::uint64_t{1} << (bit % 64);
            pos += delta;
        }
    }
    return BloomFilter(std::move(words), bits, probe_count_, seed_);
}
} // namespace infra::filter
