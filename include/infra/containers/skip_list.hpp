#pragma once

// ============================================================================
// 文件: include/infra/containers/skip_list.hpp
// 模块: 容器组件：读侧无锁跳表
// 职责: 按 Compare 排序的并发有序表。查找和快照不获取互斥锁；修改在短独占窗口内完成。
// 设计要点:
//   - 读者只增加操作计数并沿原子指针遍历。写者把 pausing 置位后等待已在读的线程离开，
//     因此读路径没有 mutex，也不会和写者互相抢同一把读写锁。
//   - 比较器只在独占窗口内、且任何链接发布之前调用。比较器抛异常时独占窗口会先退出，结构不变。
//   - 节点分配与 Key/Value 析构发生在独占窗口之外，回调可以重入本表而不会卡住写者自己的锁。
//   - PMR allocate/deallocate 另有资源锁；该锁不覆盖构造和析构。
// 线程安全: Find/Insert/Erase/Clear/Snapshot/Size 可并发。不宣称写者 wait-free。
//   析构前调用方必须停止所有并发访问。比较器可以抛异常，但不要在比较器里重入本表。
// ============================================================================

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory_resource>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace infra::containers {

template <class Key, class Value, class Compare = std::less<Key>,
          std::size_t MaxHeight = 16>
class SkipList final {
    static_assert(MaxHeight > 0);
    static_assert(MaxHeight <= 32);
    static_assert(std::is_nothrow_destructible_v<Key>,
                  "SkipList keys must be nothrow destructible");
    static_assert(std::is_nothrow_destructible_v<Value>,
                  "SkipList values must be nothrow destructible");

    struct Node {
        template <class K, class V>
        Node(std::uint32_t node_height, K&& node_key, V&& node_value)
            : key(std::forward<K>(node_key)),
              value(std::forward<V>(node_value)),
              height(node_height) {}

        Key key;
        Value value;
        std::uint32_t height;
        std::array<std::atomic<Node*>, MaxHeight> next{};
    };

    struct Path {
        std::array<Node*, MaxHeight> preds{};
        std::array<Node*, MaxHeight> succs{};
    };

    using Allocator = std::pmr::polymorphic_allocator<Node>;

    class ReaderGuard final {
    public:
        explicit ReaderGuard(const SkipList* list) noexcept : list_(list) {
            list_->EnterRead();
        }
        ReaderGuard(const ReaderGuard&) = delete;
        ReaderGuard& operator=(const ReaderGuard&) = delete;
        ~ReaderGuard() { list_->ExitRead(); }

    private:
        const SkipList* list_;
    };

    class ExclusiveGuard final {
    public:
        explicit ExclusiveGuard(const SkipList* list) noexcept : list_(list) {
            list_->EnterExclusive();
        }
        ExclusiveGuard(const ExclusiveGuard&) = delete;
        ExclusiveGuard& operator=(const ExclusiveGuard&) = delete;
        ~ExclusiveGuard() { list_->ExitExclusive(); }

    private:
        const SkipList* list_;
    };

public:
    explicit SkipList(std::pmr::memory_resource* resource =
                          std::pmr::get_default_resource(),
                      Compare compare = Compare{})
        : allocator_(CheckedResource(resource)), compare_(std::move(compare)) {}

    ~SkipList() {
        Node* chain = head_[0].exchange(nullptr, std::memory_order_relaxed);
        while (chain != nullptr) {
            Node* next = chain->next[0].load(std::memory_order_relaxed);
            DestroyNode(chain);
            chain = next;
        }
    }

    SkipList(const SkipList&) = delete;
    SkipList& operator=(const SkipList&) = delete;
    SkipList(SkipList&&) = delete;
    SkipList& operator=(SkipList&&) = delete;

    bool Insert(Key key, Value value) {
        const std::size_t height = RandomHeight();
        Node* staged = nullptr;
        try {
            for (;;) {
                bool duplicate = false;
                bool published = false;
                {
                    ExclusiveGuard exclusive(this);
                    Path path{};
                    const Key& probe = staged != nullptr ? staged->key : key;
                    if (Locate(probe, path)) {
                        duplicate = true;
                    } else if (staged != nullptr) {
                        LinkNewNode(staged, height, path);
                        size_.fetch_add(1, std::memory_order_release);
                        published = true;
                    }
                }
                if (duplicate) {
                    if (staged != nullptr) DestroyNode(staged);
                    return false;
                }
                if (published) return true;
                staged = CreateNode(static_cast<std::uint32_t>(height),
                                    std::move(key), std::move(value));
            }
        } catch (...) {
            if (staged != nullptr) DestroyNode(staged);
            throw;
        }
    }

    [[nodiscard]] std::optional<Value> Find(const Key& key) const {
        ReaderGuard guard(this);
        Path path{};
        if (!Locate(key, path)) return std::nullopt;
        return path.succs[0]->value;
    }

    bool Erase(const Key& key) {
        Node* removed = nullptr;
        {
            ExclusiveGuard exclusive(this);
            Path path{};
            if (!Locate(key, path)) return false;
            removed = path.succs[0];
            UnlinkNode(removed, path);
            size_.fetch_sub(1, std::memory_order_release);
        }
        DestroyNode(removed);
        return true;
    }

    void Clear() {
        Node* chain = nullptr;
        {
            ExclusiveGuard exclusive(this);
            chain = head_[0].exchange(nullptr, std::memory_order_acq_rel);
            for (std::size_t level = 1; level < MaxHeight; ++level)
                head_[level].store(nullptr, std::memory_order_release);
            size_.store(0, std::memory_order_release);
        }
        while (chain != nullptr) {
            Node* next = chain->next[0].load(std::memory_order_relaxed);
            DestroyNode(chain);
            chain = next;
        }
    }

    [[nodiscard]] std::size_t Size() const noexcept {
        return size_.load(std::memory_order_acquire);
    }

    [[nodiscard]] bool Empty() const noexcept { return Size() == 0; }

    [[nodiscard]] std::vector<std::pair<Key, Value>> Snapshot() const {
        ReaderGuard guard(this);
        std::vector<std::pair<Key, Value>> result;
        result.reserve(size_.load(std::memory_order_relaxed));
        for (Node* node = head_[0].load(std::memory_order_acquire); node != nullptr;
             node = node->next[0].load(std::memory_order_acquire)) {
            result.emplace_back(node->key, node->value);
        }
        return result;
    }

private:
    static std::pmr::memory_resource* CheckedResource(
        std::pmr::memory_resource* resource) {
        if (resource == nullptr)
            throw std::invalid_argument("SkipList memory_resource must not be null");
        return resource;
    }

    void EnterRead() const noexcept {
        for (;;) {
            while (pausing_.load(std::memory_order_seq_cst))
                std::this_thread::yield();
            ops_.fetch_add(1, std::memory_order_seq_cst);
            if (!pausing_.load(std::memory_order_seq_cst)) return;
            ops_.fetch_sub(1, std::memory_order_seq_cst);
        }
    }

    void ExitRead() const noexcept {
        ops_.fetch_sub(1, std::memory_order_seq_cst);
    }

    void EnterExclusive() const noexcept {
        writer_mutex_.lock();
        pausing_.store(true, std::memory_order_seq_cst);
        while (ops_.load(std::memory_order_seq_cst) != 0)
            std::this_thread::yield();
    }

    void ExitExclusive() const noexcept {
        pausing_.store(false, std::memory_order_seq_cst);
        writer_mutex_.unlock();
    }

    [[nodiscard]] std::size_t RandomHeight() noexcept {
        std::uint32_t state = random_state_.load(std::memory_order_relaxed);
        std::uint32_t next = 0;
        do {
            next = state;
            next ^= next << 13;
            next ^= next >> 17;
            next ^= next << 5;
            if (next == 0) next = 0x9e3779b9u;
        } while (!random_state_.compare_exchange_weak(
            state, next, std::memory_order_relaxed, std::memory_order_relaxed));
        std::size_t height = 1;
        while (height < MaxHeight && (next & 3u) == 0u) {
            ++height;
            next >>= 2;
        }
        return height;
    }

    // 调用方必须已经处于独占窗口或读侧保护区。比较器异常会原样传播，且不会改链。
    [[nodiscard]] bool Locate(const Key& key, Path& path) const {
        Node* pred = nullptr;
        for (std::size_t level = MaxHeight; level-- > 0;) {
            Node* curr = pred != nullptr
                ? pred->next[level].load(std::memory_order_acquire)
                : head_[level].load(std::memory_order_acquire);
            while (curr != nullptr && compare_(curr->key, key)) {
                pred = curr;
                curr = curr->next[level].load(std::memory_order_acquire);
            }
            path.preds[level] = pred;
            path.succs[level] = curr;
        }
        return path.succs[0] != nullptr && Equivalent(path.succs[0]->key, key);
    }

    [[nodiscard]] bool Equivalent(const Key& lhs, const Key& rhs) const {
        return !compare_(lhs, rhs) && !compare_(rhs, lhs);
    }

    void LinkNewNode(Node* node, std::size_t height, const Path& path) noexcept {
        for (std::size_t level = 0; level < height; ++level)
            node->next[level].store(path.succs[level], std::memory_order_relaxed);
        for (std::size_t level = 0; level < height; ++level) {
            if (path.preds[level] != nullptr) {
                path.preds[level]->next[level].store(
                    node, std::memory_order_release);
            } else {
                head_[level].store(node, std::memory_order_release);
            }
        }
    }

    void UnlinkNode(Node* node, const Path& path) noexcept {
        for (std::size_t level = node->height; level-- > 0;) {
            Node* next = node->next[level].load(std::memory_order_relaxed);
            if (path.preds[level] != nullptr) {
                path.preds[level]->next[level].store(
                    next, std::memory_order_release);
            } else {
                head_[level].store(next, std::memory_order_release);
            }
        }
    }

    template <class K, class V>
    [[nodiscard]] Node* CreateNode(std::uint32_t height, K&& key, V&& value) {
        Node* raw = AllocateRaw();
        try {
            std::allocator_traits<Allocator>::construct(
                allocator_, raw, height, std::forward<K>(key), std::forward<V>(value));
        } catch (...) {
            DeallocateRaw(raw);
            throw;
        }
        return raw;
    }

    [[nodiscard]] Node* AllocateRaw() const {
        std::lock_guard lock(resource_mutex_);
        return allocator_.allocate(1);
    }

    void DeallocateRaw(Node* node) const noexcept {
        std::lock_guard lock(resource_mutex_);
        allocator_.deallocate(node, 1);
    }

    void DestroyNode(Node* node) const noexcept {
        std::allocator_traits<Allocator>::destroy(allocator_, node);
        DeallocateRaw(node);
    }

    mutable Allocator allocator_;
    Compare compare_;
    std::array<std::atomic<Node*>, MaxHeight> head_{};
    std::atomic<std::size_t> size_{0};
    std::atomic<std::uint32_t> random_state_{0x9e3779b9u};
    mutable std::atomic<bool> pausing_{false};
    mutable std::atomic<std::uint64_t> ops_{0};
    mutable std::mutex writer_mutex_;
    mutable std::mutex resource_mutex_;
};

}  // namespace infra::containers
