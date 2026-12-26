#pragma once

// ============================================================================
// 文件: include/infra/memory/arena.hpp
// 模块: 内存组件：单调增长 Arena 分配器
// 职责: 为批量生命周期对象提供按块分配和整体回收，减少小对象反复 malloc/free 的开销。
// 设计要点:
//   - Allocate 优先使用当前块的对齐游标；放不下时再复用已有块的剩余空间，最后才申请新块。
//   - Rewind 使全部旧指针失效，但保留已申请的块以便下一轮复用；Reset 才把块归还系统。
//   - Allocate/Rewind/Reset 不逐个析构对象；Create 仅允许 trivially_destructible 类型。
//   - 对齐要求为非零 2 的幂；所有大小计算先检查溢出，失败返回 Result 而不是返回未对齐内存。
// 线程安全与生命周期: Arena 线程亲和/非线程安全，调用方需外部串行化 Allocate/Create/Rewind/Reset。Rewind、Reset 或析构会立即使此前返回的所有指针和 span 失效。
// ============================================================================

#include "infra/core/error.hpp"
#include "infra/core/byte_view.hpp"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <exception>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <vector>

namespace infra {

// 单调增长 Arena。线程亲和/非线程安全：Allocate/Create/Rewind/Reset 必须由调用方外部串行化。
// Rewind、Reset 和析构都会立即使此前返回的所有指针/span 失效。
// Rewind 只把各块游标归零并保留容量，适合重复的批量分配；Reset 释放全部块。
// Arena 不会逐个调用对象析构函数；Create 仅允许平凡可析构类型，确保整体释放内存块时不会跳过
// 必须执行的资源释放逻辑。含有文件句柄、锁、智能指针等 RAII 成员的对象不得通过 Create 创建。
class Arena final {
public:
    explicit Arena(std::size_t block_size = 4096) : block_size_(block_size) {
        if (block_size_ == 0) {
            throw std::invalid_argument("Arena block_size must be greater than zero");
        }
    }

    ~Arena() { Reset(); }
    Arena(const Arena&) = delete;
    Arena& operator=(const Arena&) = delete;
    Arena(Arena&&) = delete;
    Arena& operator=(Arena&&) = delete;

    // 分配至少 bytes 字节并满足 alignment 对齐。alignment 必须为非零 2 的幂。
    // 先尝试当前块；放不下时扫描其他已保留块的剩余空间，仍不够才申请新块。
    // 返回的 span 不拥有内存，生命周期由 Arena 管理；失败以 Errc 返回，不抛出分配失败异常。
    [[nodiscard]] Result<MutableByteView> Allocate(
        std::size_t bytes,
        std::size_t alignment = alignof(std::max_align_t)) {
        // 参数合法性与请求大小无关：即使 bytes == 0，也拒绝非法 alignment，
        // 避免零长度调用意外绕过同一 API 的对齐约束。
        if (!std::has_single_bit(alignment)) {
            return Fail(Errc::invalid_alignment, "alignment must be a non-zero power of two");
        }
        if (bytes == 0) return MutableByteView{};
        if (bytes > std::numeric_limits<std::size_t>::max() - (alignment - 1)) {
            return Fail(Errc::resource_exhausted, "allocation size overflow");
        }

        if (auto placed = TryPlace(active_, bytes, alignment)) return *placed;
        for (std::size_t index = 0; index < blocks_.size(); ++index) {
            if (index == active_) continue;
            if (auto placed = TryPlace(index, bytes, alignment)) {
                active_ = index;
                return *placed;
            }
        }

        const std::size_t allocation_alignment =
            std::max(alignment, alignof(std::max_align_t));
        const std::size_t capacity = std::max(block_size_, bytes);
        void* raw = ::operator new(
            capacity, std::align_val_t{allocation_alignment}, std::nothrow);
        if (raw == nullptr) return Fail(Errc::out_of_memory, "Arena block allocation failed");

        auto* data = static_cast<std::byte*>(raw);
        try {
            blocks_.push_back(Block{data, capacity, bytes, allocation_alignment});
        } catch (...) {
            ::operator delete(raw, std::align_val_t{allocation_alignment});
            return Fail(Errc::out_of_memory, "Arena bookkeeping allocation failed");
        }
        active_ = blocks_.size() - 1;
        return MutableByteView{data, bytes};
    }

    // 在 Arena 分配区间上 placement-new 构造 T。静态限制 trivially_destructible，
    // 因 Reset/析构只释放内存块而不会逐对象调用析构函数。
    template <class T, class... Args>
    [[nodiscard]] Result<T*> Create(Args&&... args) {
        static_assert(std::is_trivially_destructible_v<T>,
            "Arena::Create requires a trivially destructible type");
        auto memory = Allocate(sizeof(T), alignof(T));
        if (!memory) return std::unexpected(memory.error());
        try {
            return std::construct_at(
                reinterpret_cast<T*>(memory->data()), std::forward<Args>(args)...);
        } catch (const std::exception& exception) {
            return Fail(Errc::construction_failed, exception.what());
        } catch (...) {
            return Fail(Errc::construction_failed, "Arena object construction failed");
        }
    }

    // Rewind 立即使此前返回的指针和视图失效，但不把块归还操作系统。
    // 下一轮 Allocate 从已保留容量重新开始，避免重复批量分配时反复向系统申请内存。
    void Rewind() noexcept {
        for (Block& block : blocks_) block.used = 0;
        active_ = 0;
    }

    // Reset 会立即使此前通过 Allocate/Create 返回的所有指针和视图失效，调用方不得继续访问。
    // 释放所有标准块和大块并清零账本；不运行对象析构，所有先前返回的指针立即失效。
    void Reset() noexcept {
        for (const Block& block : blocks_) {
            ::operator delete(block.data, std::align_val_t{block.alignment});
        }
        blocks_.clear();
        active_ = 0;
    }

    // 已提交给调用方的字节数，包含为满足对齐而跳过的块内填充，不含块尾未使用容量。
    [[nodiscard]] std::size_t BytesUsed() const noexcept {
        std::size_t total = 0;
        for (const Block& block : blocks_) total += block.used;
        return total;
    }

    // 返回已向系统申请的总容量（包含块内尚未使用空间），不是已分配对象字节数。
    [[nodiscard]] std::size_t BytesReserved() const noexcept {
        std::size_t total = 0;
        for (const Block& block : blocks_) total += block.size;
        return total;
    }
    [[nodiscard]] std::size_t BlockCount() const noexcept { return blocks_.size(); }

private:
    struct Block final {
        std::byte* data{};
        std::size_t size{};
        std::size_t used{};
        std::size_t alignment{};
    };

    std::size_t block_size_;
    std::vector<Block> blocks_;
    std::size_t active_{0};

    [[nodiscard]] std::optional<MutableByteView> TryPlace(
        std::size_t index, std::size_t bytes, std::size_t alignment) {
        if (index >= blocks_.size()) return std::nullopt;
        Block& block = blocks_[index];
        if (block.used > block.size) return std::nullopt;
        void* candidate = block.data + block.used;
        std::size_t space = block.size - block.used;
        if (void* aligned = std::align(alignment, bytes, candidate, space)) {
            auto* begin = static_cast<std::byte*>(aligned);
            block.used = static_cast<std::size_t>(begin - block.data) + bytes;
            return MutableByteView{begin, bytes};
        }
        return std::nullopt;
    }
};

} // namespace infra
