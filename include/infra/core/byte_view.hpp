#pragma once

// ============================================================================
// 文件: include/infra/core/byte_view.hpp
// 模块: 基础组件：字节视图与字符视图转换
// 职责: 统一字节数据的只读/可写借用类型，避免在通用接口中混用字符指针、裸指针和长度。
// 设计要点:
//   - ByteView/MutableByteView 是 std::span 别名，不分配内存，也不拥有底层数据。
//   - AsBytes/AsStringView 只重解释连续字节，不做编码转换、不添加终止符。
// 线程安全与生命周期: 返回视图的生命周期受原始存储约束；调用方必须确保底层对象在使用视图期间存活且地址稳定。
// ============================================================================

#include <cstddef>
#include <span>
#include <string_view>

namespace infra {

// ByteView/MutableByteView 是借用视图，不拥有存储，不执行复制、编码转换或生命周期管理。
using ByteView = std::span<const std::byte>;
using MutableByteView = std::span<std::byte>;

// 将字符序列按原始字节观察；不进行 UTF-8/本地代码页转换，也不包含字符串结尾的 '\0'。
[[nodiscard]] inline ByteView AsBytes(std::string_view text) noexcept {
    return std::as_bytes(std::span<const char>{text.data(), text.size()});
}

// 将字节区间按 char 序列观察；调用方须自行保证内容符合所需文本编码及字符串视图生命周期。
[[nodiscard]] inline std::string_view AsStringView(ByteView bytes) noexcept {
    if (bytes.empty()) return {};
    return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}

} // namespace infra
