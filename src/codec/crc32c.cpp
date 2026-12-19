// ============================================================================
// 文件: src/codec/crc32c.cpp
// 模块: 编码校验组件：CRC-32C 软件实现与 SSE4.2 运行期分派
// 职责: 提供与硬件能力无关的 CRC32C 统一入口，并在支持的 x86 CPU 上使用专用指令加速。
// 设计要点:
//   - 软件路径使用反射 Castagnoli 多项式构建 256 项查表，适合不支持 SSE4.2 的平台。
//   - 硬件路径只在编译目标包含可用 intrinsics 且运行期 CPUID 确认 SSE4.2 时启用。
//   - Resolve 的函数指针通过函数局部 static 初始化缓存，避免每个数据块重复检测 CPU 能力。
//   - 硬件读取使用 memcpy 组装非对齐字，避免未定义的非对齐访问和严格别名问题。
// ============================================================================

#include "infra/codec/crc32c.hpp"

#include <array>
#include <cstddef>
#include <cstring>

#if defined(__aarch64__) || defined(_M_ARM64)
#define INFRA_CRC32C_HAS_SSE42 0
#elif (defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)) && \
    (defined(__GNUC__) || defined(__clang__) || defined(_MSC_VER))
#define INFRA_CRC32C_HAS_SSE42 1
#include <nmmintrin.h>
#if defined(_MSC_VER)
#include <intrin.h>
#else
#include <cpuid.h>
#endif
#else
#define INFRA_CRC32C_HAS_SSE42 0
#endif

namespace infra::codec {
namespace {

// CRC-32C 的反射形式多项式 0x1EDC6F41；逐位右移时使用其反射表示 0x82F63B78。
constexpr std::uint32_t kReflectedCastagnoliPolynomial = 0x82F63B78u;

// 为每个可能的输入字节预计算 8 轮多项式更新结果。函数局部 static 的初始化由 C++ 运行时保证线程安全，
// 初始化完成后仅返回只读表引用，后续所有线程共享，不再重复构建。
[[nodiscard]] const std::array<std::uint32_t, 256>& CrcTable() noexcept {
    static const std::array<std::uint32_t, 256> table = [] {
        std::array<std::uint32_t, 256> result{};
        for (std::uint32_t i = 0; i < result.size(); ++i) {
            std::uint32_t value = i;
            for (int bit = 0; bit < 8; ++bit) {
                value = (value & 1u) != 0
                    ? (kReflectedCastagnoliPolynomial ^ (value >> 1))
                    : (value >> 1);
            }
            result[i] = value;
        }
        return result;
    }();
    return table;
}

} // namespace

CRC32C::Value CRC32C::Compute(ByteView input) noexcept {
    return Resolve()(0, input);
}

CRC32C::Value CRC32C::Extend(Value previous_crc, ByteView input) noexcept {
    return Resolve()(previous_crc, input);
}

CRC32C::Value CRC32C::ComputeSoftware(ByteView input) noexcept {
    return ExtendSoftware(0, input);
}

// 软件增量实现。previous_crc 是上一次对外返回的 CRC 值，先撤销最终 XOR，
// 按字节查表更新内部寄存器，最后重新执行最终 XOR，确保分段 Extend 与一次性 Compute 等价。
CRC32C::Value CRC32C::ExtendSoftware(
    Value previous_crc, ByteView input) noexcept {
    std::uint32_t crc = previous_crc ^ 0xFFFFFFFFu;
    const auto& table = CrcTable();

    for (const std::byte byte : input) {
        const auto value = std::to_integer<std::uint8_t>(byte);
        const auto index = static_cast<std::uint8_t>(crc ^ value);
        crc = table[index] ^ (crc >> 8);
    }

    return crc ^ 0xFFFFFFFFu;
}

// 查询 CPU 是否支持 SSE4.2 CRC 指令。宏只控制本编译目标是否能生成 intrinsics；
// CPUID 则确认当前运行 CPU 确实支持该指令。两层条件缺一不可，避免在不支持的 CPU 上执行非法指令。
bool CRC32C::HardwareAvailable() noexcept {
#if INFRA_CRC32C_HAS_SSE42
    static const bool available = []() noexcept {
#if defined(_MSC_VER)
        int registers[4]{};
        __cpuid(registers, 1);
        return (registers[2] & (1 << 20)) != 0;
#else
        unsigned int eax = 0;
        unsigned int ebx = 0;
        unsigned int ecx = 0;
        unsigned int edx = 0;
        if (__get_cpuid(1, &eax, &ebx, &ecx, &edx) == 0) {
            return false;
        }
        return (ecx & (1u << 20)) != 0;
#endif
    }();
    return available;
#else
    return false;
#endif
}

// 只解析一次实际计算函数。函数局部 static 初始化安全，随后函数指针只读；Compute/Extend 不需要持锁。
CRC32C::ImplFn CRC32C::Resolve() noexcept {
    // C++ 保证函数局部 static 的初始化线程安全。解析后的函数指针只读，后续 Compute/Extend 不需要持锁。
    // 不暴露可变全局开关，避免运行期切换硬件实现时与并发计算发生竞态。
    static const ImplFn implementation =
        HardwareAvailable() ? &ComputeHardware : &ComputeSoftwareImpl;
    return implementation;
}

// 返回当前构建/运行环境实际可采用的后端；它与 Resolve 的能力检查保持同一条件。
Crc32cBackend CRC32C::EffectiveBackend() noexcept {
    // Do not infer the selected backend from function-pointer identity:
    // link-time identical-code folding can merge the software-only stubs
    // on architectures where SSE4.2 is not compiled in.
    return HardwareAvailable()
        ? Crc32cBackend::hardware_sse42
        : Crc32cBackend::software;
}

CRC32C::Value CRC32C::ComputeSoftwareImpl(
    Value previous_crc, ByteView input) noexcept {
    return ExtendSoftware(previous_crc, input);
}

#if INFRA_CRC32C_HAS_SSE42 && (defined(__GNUC__) || defined(__clang__))
__attribute__((target("sse4.2")))
#endif
// SSE4.2 专用实现。GCC/Clang 的 target 属性只扩大此函数的指令集，不要求整个二进制以 SSE4.2 为基线。
// 调用前 Resolve 已完成 CPUID 检查；不支持硬件的编译目标会在下方编译成软件回退。
CRC32C::Value CRC32C::ComputeHardware(
    Value previous_crc, ByteView input) noexcept {
#if INFRA_CRC32C_HAS_SSE42
    std::uint32_t crc = previous_crc ^ 0xFFFFFFFFu;
    const auto* data = reinterpret_cast<const unsigned char*>(input.data());
    std::size_t remaining = input.size();

#if defined(__x86_64__) || defined(_M_X64)
    // x86-64 支持 64 位 CRC 指令，批量处理主循环可减少每字节指令数。
    // memcpy 允许 input 地址非对齐，并避免把字节缓冲区强转为 uint64_t* 后直接解引用。
    while (remaining >= sizeof(std::uint64_t)) {
        std::uint64_t word = 0;
        std::memcpy(&word, data, sizeof(word));
        crc = static_cast<std::uint32_t>(_mm_crc32_u64(crc, word));
        data += sizeof(word);
        remaining -= sizeof(word);
    }
#endif

    // 处理剩余的完整 32 位字；同样使用 memcpy，保持任意输入对齐方式均合法。
    while (remaining >= sizeof(std::uint32_t)) {
        std::uint32_t word = 0;
        std::memcpy(&word, data, sizeof(word));
        crc = _mm_crc32_u32(crc, word);
        data += sizeof(word);
        remaining -= sizeof(word);
    }

    // 最后不足一个机器字节组的尾部逐字节处理，确保任意输入长度都不会越界读取。
    while (remaining > 0) {
        crc = _mm_crc32_u8(crc, *data);
        ++data;
        --remaining;
    }

    return crc ^ 0xFFFFFFFFu;
#else
    return ExtendSoftware(previous_crc, input);
#endif
}

} // namespace infra::codec
