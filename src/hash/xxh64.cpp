// ============================================================================
// 文件: src/hash/xxh64.cpp
// 模块: 哈希组件：XXH64 标量实现
// 职责: 提供确定性、跨平台一致的 64 位非密码学哈希，支持任意长度和非对齐输入。
// 设计要点:
//   - 常量与 Round/MergeRound 按 XXH64 规范定义，输出对 seed 和输入字节序列确定。
//   - Read32LE/Read64LE 使用 memcpy 读取整数，并在大端主机执行字节交换；不执行未对齐类型解引用。
//   - 输入按 32 字节分块累积四条 lane；剩余数据按 8/4/1 字节分段处理，最后执行 avalanche。
// 注意事项: XXH64 不具备密码学抗碰撞性；不要用于密码哈希、签名、认证或抵御恶意构造输入。
// ============================================================================

#include "infra/hash/xxh64.hpp"

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace infra::hash {
namespace {

constexpr std::uint64_t kPrime1 = 0x9E3779B185EBCA87ULL;
constexpr std::uint64_t kPrime2 = 0xC2B2AE3D27D4EB4FULL;
constexpr std::uint64_t kPrime3 = 0x165667B19E3779F9ULL;
constexpr std::uint64_t kPrime4 = 0x85EBCA77C2B2AE63ULL;
constexpr std::uint64_t kPrime5 = 0x27D4EB2F165667C5ULL;

// 显式读取 4 字节 little-endian 值。memcpy 避免未对齐解引用和严格别名问题；大端主机执行字节交换。
[[nodiscard]] std::uint32_t Read32LE(const std::byte* p) noexcept {
    std::uint32_t value = 0;
    std::memcpy(&value, p, sizeof(value));
    if constexpr (std::endian::native == std::endian::big) {
        value = std::byteswap(value);
    }
    return value;
}

// 显式读取 8 字节 little-endian 值；memcpy 不要求输入地址对齐，大端主机执行字节交换。
[[nodiscard]] std::uint64_t Read64LE(const std::byte* p) noexcept {
    std::uint64_t value = 0;
    std::memcpy(&value, p, sizeof(value));
    if constexpr (std::endian::native == std::endian::big) {
        value = std::byteswap(value);
    }
    return value;
}

// XXH64 的 lane round：乘以 Prime2 混合当前输入块，循环左移 31 bit，再乘 Prime1。
// 每条 64 位 lane 独立累积，提升长输入的指令级并行度。
[[nodiscard]] std::uint64_t Round(
    std::uint64_t accumulator, std::uint64_t lane) noexcept {
    accumulator += lane * kPrime2;
    accumulator = std::rotl(accumulator, 31);
    return accumulator * kPrime1;
}

// 将一条 lane 的结果并入总 hash；与 Round 分工，避免四条 lane 的状态直接相加造成结构性弱点。
[[nodiscard]] std::uint64_t MergeRound(
    std::uint64_t accumulator, std::uint64_t value) noexcept {
    accumulator ^= Round(0, value);
    return accumulator * kPrime1 + kPrime4;
}

// XXH64 最终扩散阶段。独立封装以便空视图路径也能返回标准空输入哈希。
[[nodiscard]] std::uint64_t Avalanche(std::uint64_t hash) noexcept {
    hash ^= hash >> 33;
    hash *= kPrime2;
    hash ^= hash >> 29;
    hash *= kPrime3;
    hash ^= hash >> 32;
    return hash;
}

} // namespace

// XXH64 主流程。32 字节及以上采用四路并行累积；短输入使用 seed + Prime5 起始状态。
// 所有读取均有长度检查，input 可为空或非对齐；不分配内存且不保存输入视图。
XXH64::Value XXH64::Compute(ByteView input, Value seed) noexcept {
    const std::byte* p = input.data();
    // 默认构造的空 span 允许 data()==nullptr。提前处理可避免把空指针传入 memcpy，
    // 同时明确返回 XXH64 标准空输入结果；非空 span 的 data() 必须指向有效连续存储。
    if (p == nullptr) return Avalanche(seed + kPrime5);
    const std::byte* const end = p + input.size();
    std::uint64_t hash = 0;

    // 主循环每轮消费 32 字节，分别更新 v1..v4。输入越长，四路累积越能隐藏依赖链延迟。
    if (input.size() >= 32) {
        const std::byte* const limit = end - 32;
        std::uint64_t v1 = seed + kPrime1 + kPrime2;
        std::uint64_t v2 = seed + kPrime2;
        std::uint64_t v3 = seed;
        std::uint64_t v4 = seed - kPrime1;

        do {
            v1 = Round(v1, Read64LE(p)); p += 8;
            v2 = Round(v2, Read64LE(p)); p += 8;
            v3 = Round(v3, Read64LE(p)); p += 8;
            v4 = Round(v4, Read64LE(p)); p += 8;
        } while (p <= limit);

        hash = std::rotl(v1, 1) + std::rotl(v2, 7)
             + std::rotl(v3, 12) + std::rotl(v4, 18);
        hash = MergeRound(hash, v1);
        hash = MergeRound(hash, v2);
        hash = MergeRound(hash, v3);
        hash = MergeRound(hash, v4);
    } else {
        hash = seed + kPrime5;
    }

    hash += static_cast<std::uint64_t>(input.size());

    // 处理 32 字节主循环后的 8 字节尾块。
    while (p != end && static_cast<std::size_t>(end - p) >= 8) {
        const std::uint64_t lane = Round(0, Read64LE(p));
        hash ^= lane;
        hash = std::rotl(hash, 27) * kPrime1 + kPrime4;
        p += 8;
    }

    // 剩余至少 4 字节时一次读取 32 位；该条件保证 Read32LE 不越界。
    if (p != end && static_cast<std::size_t>(end - p) >= 4) {
        hash ^= static_cast<std::uint64_t>(Read32LE(p)) * kPrime1;
        hash = std::rotl(hash, 23) * kPrime2 + kPrime3;
        p += 4;
    }

    // 最后 0..3 字节逐字节吸收；任何输入长度都恰好消费一次，不读取尾部之外的数据。
    while (p != end) {
        hash ^= std::to_integer<std::uint64_t>(*p) * kPrime5;
        hash = std::rotl(hash, 11) * kPrime1;
        ++p;
    }

    // Avalanche 最终扩散阶段：将尾部和低位变化扩散到整个 64 位结果。
    return Avalanche(hash);
}

// 批量接口只负责便利性，不保证 SIMD 向量化；每个元素独立调用同一个 Compute，
// 输出只覆盖双方 span 的较短长度，多余输出元素保持原值。
void XXH64::ComputeBatch(
    std::span<const ByteView> inputs,
    std::span<Value> output,
    Value seed) noexcept {
    const std::size_t count = (inputs.size() < output.size())
        ? inputs.size() : output.size();
    for (std::size_t i = 0; i < count; ++i) {
        output[i] = Compute(inputs[i], seed);
    }
}

} // namespace infra::hash
