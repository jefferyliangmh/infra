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

}  // namespace infra::filter::detail
