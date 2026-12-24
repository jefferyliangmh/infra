#pragma once

// ============================================================================
// 文件: include/infra/hash/xxh64.hpp
// 模块: 哈希组件：XXH64 非密码学哈希
// 职责: 提供确定性、跨平台一致的 64 位快速非密码学哈希及批量计算接口。
// 设计要点:
//   - 输入按 little-endian 解释；实现使用 memcpy 读取并按宿主端序规范化，避免未对齐解引用和严格别名问题。
//   - 支持 seed，使不同用途可使用不同哈希域；算法输出兼容 xxHash XXH64 规范。
//   - 哈希适用于散列分布、Bloom Filter 和缓存索引，不适合密码、签名或对抗性输入安全。
// 线程安全与生命周期: 无内部可变状态，可并发调用；ByteView 为借用输入，只在本次调用期间读取。
// ============================================================================


#include "infra/core/byte_view.hpp"

#include <cstddef>
#include <cstdint>
#include <span>

namespace infra::hash {

// 无状态 XXH64（兼容 xxHash 0.6/0.8 规范），输入明确按 little-endian 解码，避免宿主端序差异。
// 这是非密码学哈希：适用于哈希表、Bloom Filter 和数据校验辅助，不适用于密钥派生/签名/防攻击。
class XXH64 final {
public:
    using Value = std::uint64_t;

    XXH64() = delete;

    // 计算单段字节的 64 位哈希；seed 用于把不同用途的哈希域隔离。
    // 输入允许非对齐地址，函数不会要求调用方补齐或转换字节序。
    [[nodiscard]] static Value Compute(ByteView input, Value seed = 0) noexcept;

    // 批量计算：每个输入独立按相同 seed 计算；最多写入 min(inputs.size(), output.size()) 项，
    // output 中剩余位置保持不变。调用结束后不会保存任何输入视图。 
    static void ComputeBatch(
        std::span<const ByteView> inputs,
        std::span<Value> output,
        Value seed = 0) noexcept;
};

} // namespace infra::hash
