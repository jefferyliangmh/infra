#pragma once

// ============================================================================
// 文件: src/filter/bloom_filter_internal.hpp
// 模块: Bloom Filter 内部算法：双重哈希探测步长
// 职责: 从 64 位主哈希生成第二路探测增量，供构建和查询共享同一映射规则。
// 设计要点:
//   - 取哈希高 32 位并循环旋转，降低与低 32 位起点之间的直接相关性。
//   - 若结果恰好为 0，替换为固定非零常量，确保探测序列能继续前进。
// 注意事项: 构建和查询必须始终调用同一函数，否则同一 Key 会生成不同位序列并可能产生假阴性。
// ============================================================================

#include <cstddef>
#include <cstdint>

namespace infra::filter::detail {

// 生成非零探测增量。非零是必要条件：delta==0 会使所有 probe 命中同一位，破坏预期误判率。
// 旋转高 32 位而不是直接复用低位，作为第二路哈希近似，降低探测序列间相关性。
[[nodiscard]] inline constexpr std::uint32_t BloomProbeDelta(
    std::uint64_t hash) noexcept {
    const auto high = static_cast<std::uint32_t>(hash >> 32);
    const auto rotated = static_cast<std::uint32_t>((high >> 17) | (high << 15));
    return rotated == 0 ? 0x9e3779b9u : rotated;
}

// hash id 2 使用奇数步长。Bloom 位数始终按 64 对齐，设 bit_count=64*m；
// 对任意奇数 delta，gcd(delta, 64*m)=gcd(delta, m) 且该最大公约数不大于 m，
// 因而探测周期 bit_count/gcd(delta, bit_count) 至少为 64。当前 probe_count 最大为 30，
// 所以单个 key 的所有探测位置互不重复。该性质不要求 delta 与 bit_count 互质，
// 也不改变旧 hash id 1 的映射语义。
[[nodiscard]] inline constexpr std::uint32_t BloomProbeDeltaOdd(
    std::uint64_t hash) noexcept {
    return BloomProbeDelta(hash) | 1u;
}

// 将 Bloom 的线性 bit position 拆为 word index 与 bit offset。
// 起点/步长只在构造时各做一次 word_count 取模；Advance() 使用加法、进位和一次回绕，
// 与 (position + delta) % bit_count 完全等价，但不会在每个 probe 中执行整数除法。
// 前置条件：bit_count >= 64 且为 64 的倍数；delta 可以是旧版或新版映射产生的任意 32 位步长。
class BloomProbeCursor final {
public:
    [[nodiscard]] inline constexpr BloomProbeCursor(
        std::uint32_t hash_low, std::uint32_t delta,
        std::size_t bit_count) noexcept
        : word_count_(bit_count / 64),
          word_index_((static_cast<std::size_t>(hash_low) >> 6) % word_count_),
          bit_offset_(static_cast<std::size_t>(hash_low) & 63u),
          word_step_((static_cast<std::size_t>(delta) >> 6) % word_count_),
          bit_step_(static_cast<std::size_t>(delta) & 63u) {}

    [[nodiscard]] inline constexpr std::size_t WordIndex() const noexcept {
        return word_index_;
    }

    [[nodiscard]] inline constexpr std::size_t BitOffset() const noexcept {
        return bit_offset_;
    }

    [[nodiscard]] inline constexpr std::uint64_t Mask() const noexcept {
        return std::uint64_t{1} << bit_offset_;
    }

    inline constexpr void Advance() noexcept {
        const auto bit_sum = bit_offset_ + bit_step_; // 最大 126，无溢出风险
        bit_offset_ = bit_sum & 63u;
        const auto word_advance = word_step_ + (bit_sum >> 6);
        const auto next_word = word_index_ + word_advance;
        // word_index_ 与 word_step_ 均小于 word_count_，进位至多为 1，
        // 因此 next_word < 2 * word_count_，一次减法即可完成循环回绕。
        word_index_ = next_word >= word_count_
            ? next_word - word_count_
            : next_word;
    }

private:
    std::size_t word_count_;
    std::size_t word_index_;
    std::size_t bit_offset_;
    std::size_t word_step_;
    std::size_t bit_step_;
};

}  // namespace infra::filter::detail
