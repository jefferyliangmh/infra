#pragma once

// ============================================================================
// 文件: include/infra/codec/crc32c.hpp
// 模块: 编码校验组件：CRC-32C
// 职责: 提供 Castagnoli CRC-32C 的一次性计算、增量扩展和后端能力查询。
// 设计要点:
//   - 输入按字节解释，不依赖宿主机字节序或结构体布局。
//   - 首次使用时检查 CPU SSE4.2 能力并解析实现函数；不支持硬件指令时使用软件查表实现。
//   - CRC 用于检测意外损坏，不提供抗恶意篡改能力。
// 线程安全与生命周期: 接口无共享可变状态，允许多线程并发调用；ByteView 仅在本次调用期间借用。
// ============================================================================


#include "infra/core/byte_view.hpp"

#include <cstdint>

namespace infra::codec {

// 实际采用的 CRC32C 实现路径，仅用于诊断/基准记录，不改变计算结果。
enum class Crc32cBackend {
    software,
    hardware_sse42
};

// CRC-32C（Castagnoli）校验。反射多项式、初始值/最终异或和输出定义由算法标准固定。
// Compute 从标准初始状态计算；Extend 以先前已完成的 CRC 继续处理后续字节，适合分段输入。
// 首次调用时执行运行期 CPU 特征检查并缓存函数指针；不支持 SSE4.2 时使用软件查表路径。
// 本算法用于检测传输/存储中的意外损坏，不具备密码学抗碰撞或防篡改属性。
class CRC32C final {
public:
    using Value = std::uint32_t;

    CRC32C() = delete;

    // 功能：计算整个输入区间的 CRC32C。空输入返回算法定义的空消息 CRC。
    // 线程安全：无可变调用状态，可并发调用；input 是借用视图，仅在本次调用期间有效。
    [[nodiscard]] static Value Compute(ByteView input) noexcept;
    // 功能：把 input 接续到 previous_crc 对应的数据流后，返回新的 CRC32C。
    // 注意：previous_crc 必须是本接口/标准 CRC32C 的已完成输出值，而不是内部未取反寄存器。
    [[nodiscard]] static Value Extend(Value previous_crc, ByteView input) noexcept;

    // 强制使用可移植的软件查表实现，供诊断、差分测试和硬件/软件 A/B 性能比较使用。
    // 强制使用软件查表实现，供差分测试、基准和不支持硬件指令的环境调用。
    [[nodiscard]] static Value ComputeSoftware(ByteView input) noexcept;
    // 软件版本的增量计算；语义与 Extend 完全一致，不经过 CPU 特征分派。
    [[nodiscard]] static Value ExtendSoftware(Value previous_crc, ByteView input) noexcept;

    // 查询当前 CPU 与编译目标是否具备本实现所需的 SSE4.2 CRC 指令；结果会缓存。
    [[nodiscard]] static bool HardwareAvailable() noexcept;
    // 返回 Resolve() 实际选择的实现后端，用于日志或基准说明。
    [[nodiscard]] static Crc32cBackend EffectiveBackend() noexcept;

private:
    using ImplFn = Value (*)(Value, ByteView) noexcept;

    [[nodiscard]] static ImplFn Resolve() noexcept;
    [[nodiscard]] static Value ComputeSoftwareImpl(Value previous_crc, ByteView input) noexcept;
    [[nodiscard]] static Value ComputeHardware(Value previous_crc, ByteView input) noexcept;
};

} // namespace infra::codec
