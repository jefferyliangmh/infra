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

}  // namespace infra::filter::detail
