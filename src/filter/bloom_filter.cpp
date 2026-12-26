// ============================================================================
// 文件: src/filter/bloom_filter.cpp
// 模块: 过滤组件：Bloom Filter 构建与查询
// 职责: 把 XXH64 哈希映射到紧凑位数组，以概率型预筛查减少后续精确索引访问。
// 设计要点:
//   - 位数按 key_count * bits_per_key 计算，并向上对齐到 64 bit word；最小使用 64 bit。
//   - 探测次数近似使用 bits_per_key * ln(2)，并限制在 [1, 30]，控制误判率与 CPU 成本。
//   - 使用双重哈希 position(i) = h1 + i * delta，避免为每个探测点重复完整哈希输入。
//   - Builder 先预留完整批量哈希容量，再执行 noexcept 哈希，保证 AddBatch 不留下半批结果。
// 注意事项: Bloom Filter 可误判存在但不能误判不存在；构建和查询必须使用相同 seed 与哈希方案。
// ============================================================================

#include "infra/filter/bloom_filter.hpp"

#include "infra/hash/xxh64.hpp"
#include "bloom_filter_internal.hpp"

#include <algorithm>
#include <bit>
#include <limits>
#include <stdexcept>
#include <utility>

namespace infra::filter {
namespace {

// Bloom 的近似最优探测次数为 (m/n) * ln(2)。这里以 0.69 近似 ln(2)，
// 并将次数限制到 [1, 30]，避免极端参数导致循环成本过高或出现 0 次探测。
[[nodiscard]] std::size_t ProbeCountFor(std::uint32_t bits_per_key) noexcept {
    const auto probes = static_cast<std::size_t>(
        static_cast<double>(bits_per_key) * 0.69);
    return std::clamp<std::size_t>(probes, 1, 30);
}

// 计算位数组长度，向上取到 2 的幂，查询用掩码代替取模。
// 所有乘法与对齐都先做溢出检查，避免 size_t 回绕后分配过小的数组。
[[nodiscard]] std::size_t CheckedBitCount(
    std::size_t key_count, std::uint32_t bits_per_key) {
    constexpr std::size_t kMinimumBits = 64;
    if (key_count > (std::numeric_limits<std::size_t>::max() - 7) / bits_per_key) {
        throw std::length_error("Bloom filter size overflows size_t");
    }
    const std::size_t requested = key_count * bits_per_key;
    const std::size_t bits = std::max(kMinimumBits, requested);
    if (bits > (std::numeric_limits<std::size_t>::max)() / 2 + 1) {
        throw std::length_error("Bloom filter word count overflows size_t");
    }
    const std::size_t rounded = std::bit_ceil(bits);
    if (rounded > (std::numeric_limits<std::size_t>::max)() - 63) {
        throw std::length_error("Bloom filter word count overflows size_t");
    }
    return rounded;
}

} // namespace

BloomFilter::BloomFilter(std::vector<std::uint64_t> words,
                         std::size_t bit_count,
                         std::size_t probe_count,
                         std::uint64_t seed) noexcept
    : words_(std::move(words)),
      bit_count_(bit_count),
      bit_mask_(bit_count == 0 ? 0 : bit_count - 1),
      probe_count_(probe_count),
      seed_(seed) {}

bool BloomFilter::MightContain(ByteView key) const noexcept {
    if (Empty()) return true;
    return MightContainHash(infra::hash::XXH64::Compute(key, seed_));
}

// 查询路径只读。位下标是 2 的幂掩码，避免热路径整数除法。
// 若任一探测位为 0，可确定该 Key 从未被插入；全部为 1 只代表可能存在。
bool BloomFilter::MightContainHash(std::uint64_t hash) const noexcept {
    if (Empty()) return true;

    const std::uint64_t first = static_cast<std::uint32_t>(hash);
    const std::uint64_t delta = detail::BloomProbeDelta(hash);
    std::uint64_t position = first;

    for (std::size_t i = 0; i < probe_count_; ++i) {
        const std::size_t bit = static_cast<std::size_t>(position) & bit_mask_;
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

// 批量添加采用预留后提交：先检查 max_size 算术并 Reserve 完整目标容量。
// XXH64::Compute 为 noexcept；Reserve 成功后追加哈希不会再因 vector 扩容失败而留下部分批次。
void BloomFilterBuilder::AddBatch(std::span<const ByteView> keys) {
    if (keys.size() > hashes_.max_size() - hashes_.size()) {
        throw std::length_error("Bloom filter hash batch exceeds vector max_size");
    }
    hashes_.reserve(hashes_.size() + keys.size());
    // 完整容量会在追加任何哈希前预留；哈希计算本身为 noexcept，
    // 因此分配失败不会留下只追加了一部分的批次。
    for (const ByteView key : keys) Add(key);
}

// Finish 是右值限定操作，表示消费构建过程并生成不可变过滤器。
// 先精确计算/分配最终位数组，再遍历收集的哈希并置位；返回后不再保留可变 Builder 状态。
BloomFilter BloomFilterBuilder::Finish() && {
    if (hashes_.empty()) return {};

    const std::size_t bit_count = CheckedBitCount(hashes_.size(), bits_per_key_);
    std::vector<std::uint64_t> words(bit_count / 64, 0);

    // 位数组分配成功后再移动哈希缓冲：若前面的尺寸检查或分配失败，Builder 原内容仍可重试。
    auto hashes = std::move(hashes_);
    hashes_.clear(); // 让已消费状态可观察为 NumKeys() == 0，而不依赖 moved-from vector 的未指定内容。

    // 双重哈希产生一组探测位置：每轮 position += delta；uint64_t 自然模 2^64 回绕，
    // 再对 bit_count 取模映射到位数组。BloomProbeDelta 保证步长非零，避免重复探测同一位。
    for (const std::uint64_t hash : hashes) {
        std::uint64_t position = static_cast<std::uint32_t>(hash);
        const std::uint64_t delta = detail::BloomProbeDelta(hash);
        for (std::size_t i = 0; i < probe_count_; ++i) {
            const std::size_t bit = static_cast<std::size_t>(position) & (bit_count - 1);
            words[bit / 64] |= std::uint64_t{1} << (bit % 64);
            position += delta;
        }
    }

    return BloomFilter(std::move(words), bit_count, probe_count_, seed_);
}

} // namespace infra::filter
