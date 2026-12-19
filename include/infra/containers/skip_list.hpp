#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <memory_resource>
#include <optional>
#include <shared_mutex>
#include <stdexcept>
#include <utility>
#include <vector>

namespace infra::containers {

// A generic ordered skip list. Readers share a lock and mutations are serialized.
// Compare must provide a strict weak ordering; its const call operator must be
// safe for concurrent calls because Find/Snapshot may run under shared locks.
// Compare runs while a list lock is held and must not re-enter this list;
// exceptions propagate before structural mutation is committed. Key/Value
// operations invoked while a list lock is held must also not re-enter the list.
// The memory_resource must outlive the list; this list serializes its own
// allocate/deallocate calls to support unsynchronized resources. Resource
// callbacks must not re-enter this list, and other users of the same resource
// must provide their own synchronization. This deliberately makes no lock-free
// or wait-free guarantee.
template <class Key, class Value, class Compare = std::less<Key>,
          std::size_t MaxHeight = 16>
class SkipList final {
    static_assert(MaxHeight > 0);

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

    // Destruction requires exclusive ownership of the object; no lock is needed.
    ~SkipList() { DestroyChain(head_[0]); }

    SkipList(const SkipList&) = delete;
    SkipList& operator=(const SkipList&) = delete;
    SkipList(SkipList&&) = delete;
    SkipList& operator=(SkipList&&) = delete;

    // Returns false if an equivalent key already exists.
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

    [[nodiscard]] std::optional<Value> Find(const Key& key) const {
        std::shared_lock lock(mutex_);
        Node* current = nullptr;
        // Traverse from the highest level down; a missing head link simply
        // means this level is empty.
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
        // User Key/Value destructors run only after the list lock is released.
        DestroyNode(retired);
        return true;
    }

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

    // Returns a stable, ordered copy; iteration never exposes internal nodes.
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

    [[nodiscard]] std::size_t RandomHeight() noexcept {
        // Xorshift32; accessed only while holding the exclusive lock.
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
    // Erase/Clear destroy nodes after releasing mutex_; allocation may proceed
    // concurrently, so serialize the underlying resource independently.
    mutable std::mutex resource_mutex_;
    Allocator allocator_;
    Compare compare_;
    std::array<Node*, MaxHeight> head_{};
    std::size_t size_{0};
    std::uint32_t random_state_{0x9e3779b9u};
};

}  // namespace infra::containers
