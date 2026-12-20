#pragma once

// ============================================================================
// 文件: include/infra/containers/skip_list.hpp
// 模块: 容器组件：通用 PMR 跳表
// 职责: 提供按 Compare 排序的内存有序表，支持并发查找、串行修改和有序快照。
// 设计要点:
//   - 多层前向链表以随机层高降低平均查找步数，预期查找/插入/删除复杂度为 O(log N)。
//   - Find/Snapshot 使用共享锁，Insert/Erase/Clear 使用独占锁；这不是无锁跳表。
//   - 节点通过 PMR allocator 分配；resource 必须长于容器，且本容器单独串行化资源分配/释放。
// 线程安全与生命周期: 比较器及在锁内调用的 Key/Value 代码不得重入容器；资源回调也不得重入。读写锁负责结构一致性，不承诺 lock-free/wait-free。
// ============================================================================


#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <memory_resource>
#include <optional>
#include <shared_mutex>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <vector>

namespace infra::containers {

// 通用有序跳表。Find/Snapshot 使用共享锁；Insert/Erase/Clear 使用独占锁，因此允许并发读，写操作串行。
// Compare 必须满足严格弱序，且 const 调用可并发；比较器在列表锁内运行，不得重入本表。
// 比较器、Key/Value 的构造/复制以及 memory_resource 回调均不得重入本表，否则会死锁；Key/Value 析构必须 noexcept。
// 节点回收在 Erase/Clear 解锁后执行，容器析构时也会销毁所有元素；可抛析构会破坏 noexcept 回收路径。
// memory_resource 必须比 SkipList 活得更久；本表单独串行化对 resource 的分配/释放，
// 但同一 resource 被其他对象共享时，外部仍须负责同步。本容器不承诺 lock-free/wait-free。
template <class Key, class Value, class Compare = std::less<Key>,
          std::size_t MaxHeight = 16>
class SkipList final {
    static_assert(MaxHeight > 0);
    static_assert(std::is_nothrow_destructible_v<Key>,
                  "SkipList keys must be nothrow destructible");
    static_assert(std::is_nothrow_destructible_v<Value>,
                  "SkipList values must be nothrow destructible");

    struct Node {
        template <class K, class V>
        Node(std::size_t node_height, K&& node_key, V&& node_value)
            : height(node_height), key(std::forward<K>(node_key)),
              value(std::forward<V>(node_value)) {}

        std::size_t height;
        Key key;
        Value value;
        std::array<Node*, MaxHeight> next{};
    };

    using Allocator = std::pmr::polymorphic_allocator<Node>;

public:
    explicit SkipList(std::pmr::memory_resource* resource =
                          std::pmr::get_default_resource(),
                      Compare compare = Compare{})
        : allocator_(CheckedResource(resource)), compare_(std::move(compare)) {}

    // 析构要求调用方已确保没有线程继续访问容器；对象销毁阶段不再尝试取得内部锁。
    ~SkipList() { DestroyChain(head_[0]); }

    SkipList(const SkipList&) = delete;
    SkipList& operator=(const SkipList&) = delete;
    SkipList(SkipList&&) = delete;
    SkipList& operator=(SkipList&&) = delete;

    // 插入一个 Key/Value；若 Compare 判定存在等价 Key（双方均不小于对方），返回 false。
    // 原理：从最高层向下找各层前驱，先完整构造新节点，再逐层改链；构造抛异常时不发布节点。
    // 并发：独占锁保护查找前驱、随机层高和指针链接；节点构造及比较器调用期间也持锁。
    bool Insert(Key key, Value value) {
        std::unique_lock lock(mutex_);
        std::array<Node*, MaxHeight> predecessors{};
        FindPredecessors(key, predecessors);
        Node* candidate = predecessors[0] ? predecessors[0]->next[0] : head_[0];
        if (candidate && Equivalent(candidate->key, key)) return false;

        const auto height = RandomHeight();
        Node* node = AllocateNode();
        try {
            std::allocator_traits<Allocator>::construct(
                allocator_, node, height, std::move(key), std::move(value));
        } catch (...) {
            DeallocateNode(node);
            throw;
        }

        for (std::size_t level = 0; level < height; ++level) {
            Node*& link = predecessors[level] ? predecessors[level]->next[level]
                                               : head_[level];
            node->next[level] = link;
            link = node;
        }
        ++size_;
        return true;
    }

    // 查找等价 Key 并返回 Value 的副本；不存在返回 nullopt。共享锁允许多个读线程并行查找。
    // 跳表从最高层向下跳过小于目标的节点，最底层确认等价性，期望查找复杂度 O(log N)。
    [[nodiscard]] std::optional<Value> Find(const Key& key) const {
        std::shared_lock lock(mutex_);
        Node* current = nullptr;
        // 从最高层向下遍历；若当前层的 head 没有后继，说明该层为空，继续降低层级即可。
        for (std::size_t level = MaxHeight; level-- > 0;) {
            Node* next = current ? current->next[level] : head_[level];
            while (next && compare_(next->key, key)) {
                current = next;
                next = current->next[level];
            }
            if (level == 0 && next && Equivalent(next->key, key))
                return next->value;
        }
        return std::nullopt;
    }

    // 删除等价 Key。先在独占锁内改写所有前驱链接并摘下节点，再解锁后析构 Key/Value，
    // 避免用户析构逻辑在持有容器锁时执行；不存在时返回 false。
    bool Erase(const Key& key) {
        Node* retired = nullptr;
        {
            std::unique_lock lock(mutex_);
            std::array<Node*, MaxHeight> predecessors{};
            FindPredecessors(key, predecessors);
            Node* target = predecessors[0] ? predecessors[0]->next[0] : head_[0];
            if (!target || !Equivalent(target->key, key)) return false;

            for (std::size_t level = 0; level < target->height; ++level) {
                Node*& link = predecessors[level] ? predecessors[level]->next[level]
                                                   : head_[level];
                link = target->next[level];
            }
            --size_;
            retired = target;
        }
        // Key/Value 的用户析构函数仅在列表锁释放后运行，避免析构逻辑重入容器造成死锁。
        DestroyNode(retired);
        return true;
    }

    // 原子地把整条底层链从结构中摘除并把 size 置零；节点链的实际析构在锁外完成。
    // 调用后其他线程可看到空表，而旧节点只由本次 Clear 的局部链表持有。
    void Clear() {
        Node* retired = nullptr;
        {
            std::unique_lock lock(mutex_);
            retired = head_[0];
            head_.fill(nullptr);
            size_ = 0;
        }
        DestroyChain(retired);
    }

    [[nodiscard]] std::size_t Size() const {
        std::shared_lock lock(mutex_);
        return size_;
    }

    [[nodiscard]] bool Empty() const { return Size() == 0; }

    // 返回按 Compare 顺序排列的独立副本；调用方不会得到内部 Node 指针或迭代器。
    // 复制期间持共享锁，因此快照内部顺序和值来自同一个结构状态；复制异常向调用方传播。
    [[nodiscard]] std::vector<std::pair<Key, Value>> Snapshot() const {
        std::shared_lock lock(mutex_);
        std::vector<std::pair<Key, Value>> result;
        result.reserve(size_);
        for (Node* node = head_[0]; node; node = node->next[0])
            result.emplace_back(node->key, node->value);
        return result;
    }

private:
    static std::pmr::memory_resource* CheckedResource(
        std::pmr::memory_resource* resource) {
        if (resource == nullptr)
            throw std::invalid_argument("SkipList memory_resource must not be null");
        return resource;
    }

    Node* AllocateNode() {
        std::lock_guard resource_lock(resource_mutex_);
        return allocator_.allocate(1);
    }

    void DeallocateNode(Node* node) noexcept {
        std::lock_guard resource_lock(resource_mutex_);
        allocator_.deallocate(node, 1);
    }

    [[nodiscard]] bool Equivalent(const Key& lhs, const Key& rhs) const {
        return !compare_(lhs, rhs) && !compare_(rhs, lhs);
    }

    void FindPredecessors(const Key& key,
                          std::array<Node*, MaxHeight>& predecessors) const {
        Node* current = nullptr;
        for (std::size_t level = MaxHeight; level-- > 0;) {
            Node* next = current ? current->next[level] : head_[level];
            while (next && compare_(next->key, key)) {
                current = next;
                next = current->next[level];
            }
            predecessors[level] = current;
        }
    }

    // 通过可复现的 xorshift32 生成几何分布层高；最低层必有节点，更高层概率逐级下降。
    // 该状态只在 Insert 的独占锁内访问，固定种子便于测试复现，不影响持久化字节格式。
    [[nodiscard]] std::size_t RandomHeight() noexcept {
        // xorshift32 伪随机数更新；仅在 Insert 的独占锁内访问，避免随机状态发生数据竞争。
        std::uint32_t x = random_state_;
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        random_state_ = x ? x : 0x9e3779b9u;
        std::size_t height = 1;
        while (height < MaxHeight && (x & 3u) == 0u) {
            ++height;
            x >>= 2;
        }
        return height;
    }

    void DestroyChain(Node* current) noexcept {
        while (current) {
            Node* next = current->next[0];
            DestroyNode(current);
            current = next;
        }
    }

    void DestroyNode(Node* node) noexcept {
        std::allocator_traits<Allocator>::destroy(allocator_, node);
        DeallocateNode(node);
    }

    mutable std::shared_mutex mutex_;
    // Erase/Clear 在释放结构互斥量后才销毁节点；Allocate 可能与节点销毁并行，因此对底层 memory_resource
    // 另用 resource_mutex_ 串行化分配/释放，支持 unsynchronized_pool_resource 等非并发资源。
    mutable std::mutex resource_mutex_;
    Allocator allocator_;
    Compare compare_;
    std::array<Node*, MaxHeight> head_{};
    std::size_t size_{0};
    std::uint32_t random_state_{0x9e3779b9u};
};

}  // namespace infra::containers
