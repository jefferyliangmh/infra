#pragma once

// ============================================================================
// 文件: include/infra/core/buffer.hpp
// 模块: 基础组件：拥有型字节缓冲区
// 职责: 封装连续字节存储并明确区分拥有型 Buffer 与借用型 ByteView。
// 设计要点:
//   - 内部使用 vector<byte> 管理存储；Resize/Reserve 可能使已有视图失效。
//   - View 返回只读借用视图，MutableView 返回可写借用视图，不转移所有权。
// 线程安全与生命周期: Buffer 本身不提供并发同步；多线程共享前必须保证存储不再发生修改/扩容，或由调用方提供外部同步。
// ============================================================================

#include "infra/core/byte_view.hpp"
#include <cstddef>
#include <vector>

namespace infra {

// Buffer 拥有自己的字节存储。任何 Resize 都可能改变旧视图覆盖的元素范围；Reserve 若触发重新分配也会使旧视图失效。
// Clear 会结束当前所有字节元素的生命周期并使旧视图失效，但不会修改已返回 span 对象自身的 size，也通常不释放 capacity。
// Buffer 本身不提供线程同步；共享只读视图时必须保证底层存储及其元素生命周期在整个使用期间保持稳定。
class Buffer final {
public:
    Buffer() = default;
    explicit Buffer(std::size_t size) : bytes_(size) {}

    [[nodiscard]] std::size_t Size() const noexcept { return bytes_.size(); }
    [[nodiscard]] bool Empty() const noexcept { return bytes_.empty(); }
    [[nodiscard]] std::size_t Capacity() const noexcept { return bytes_.capacity(); }

    // 调整逻辑长度；扩容后新增字节值初始化为零，扩容可能使所有旧视图失效。
    void Resize(std::size_t size) { bytes_.resize(size); }
    // 仅调整容量、不改变逻辑长度；若发生重新分配，同样会使旧视图失效。
    void Reserve(std::size_t capacity) { bytes_.reserve(capacity); }
    void Clear() noexcept { bytes_.clear(); }

    // 返回只读借用视图；视图不增加 Buffer 的引用计数，不能超出 Buffer 存活期。
    [[nodiscard]] ByteView View() const noexcept { return bytes_; }
    // 返回可写借用视图；调用方不得在视图仍被使用时执行可能改变存储地址/长度的操作。
    [[nodiscard]] MutableByteView MutableView() noexcept { return bytes_; }

private:
    std::vector<std::byte> bytes_;
};

} // namespace infra
