#pragma once

#include "infra/core/error.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <list>
#include <memory>
#include <mutex>
#include <new>
#include <stdexcept>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace infra::cache {

template <class Key>
struct DefaultKeyEqual final {
    [[nodiscard]] bool operator()(const Key& left, const Key& right) const
        noexcept(noexcept(left == right)) {
        return left == right;
    }
};

// A sharded, byte-charge-bounded LRU cache.
//
// Values are immutable once inserted. Lookup returns a shared ownership handle;
// erasing or evicting an entry only drops the cache's owner and never invalidates
// outstanding handles. Value destruction for evicted/erased entries occurs after
// the shard lock is released.
//
// Hash and KeyEqual must be deterministic and noexcept. Key must be copyable and
// nothrow-destructible. Each operation is internally synchronized.
template <
    class Key,
    class Value,
    class Hash = std::hash<Key>,
    class KeyEqual = DefaultKeyEqual<Key>>
class ShardedLRUCache final {
    static_assert(std::is_copy_constructible_v<Key>,
        "ShardedLRUCache keys must be copy constructible");
    static_assert(std::is_nothrow_destructible_v<Key>,
        "ShardedLRUCache keys must have noexcept destructors");
    static_assert(std::is_nothrow_destructible_v<Value>,
        "ShardedLRUCache values must have noexcept destructors");
    static_assert(noexcept(std::declval<const Hash&>()(std::declval<const Key&>())),
        "ShardedLRUCache Hash must be noexcept");
    static_assert(noexcept(std::declval<const KeyEqual&>()(
        std::declval<const Key&>(), std::declval<const Key&>())),
        "ShardedLRUCache KeyEqual must be noexcept");

public:
    using Handle = std::shared_ptr<const Value>;

    enum class InsertDisposition {
        cached,
        capacity_exceeded,
        storage_unavailable
    };

    struct InsertOutcome final {
        Handle value;
        InsertDisposition disposition{InsertDisposition::storage_unavailable};

        [[nodiscard]] bool Cached() const noexcept {
            return disposition == InsertDisposition::cached;
        }
    };

    static constexpr unsigned int kMaximumShardBits = 16;

    explicit ShardedLRUCache(
        std::size_t capacity,
        unsigned int shard_bits = 4,
        Hash hash = {},
        KeyEqual equal = {})
        : capacity_(capacity),
          hash_(std::move(hash)),
          equal_(std::move(equal)) {
        if (shard_bits > kMaximumShardBits) {
            throw std::invalid_argument("ShardedLRUCache shard_bits exceeds 16");
        }

        // Every non-empty shard must receive at least one byte of capacity.
        // Reduce the requested power-of-two shard count for tiny caches.
        std::size_t count = std::size_t{1} << shard_bits;
        while (count > 1 && count > capacity_) {
            count >>= 1;
        }

        shard_bits_ = 0;
        for (std::size_t n = count; n > 1; n >>= 1) {
            ++shard_bits_;
        }

        shards_.reserve(count);
        const std::size_t base_capacity = capacity_ / count;
        const std::size_t remainder = capacity_ % count;

        for (std::size_t index = 0; index < count; ++index) {
            const std::size_t shard_capacity =
                base_capacity + (index < remainder ? 1u : 0u);
            shards_.push_back(std::make_unique<Shard>(
                shard_capacity, hash_, equal_));
        }
    }

    ShardedLRUCache(const ShardedLRUCache&) = delete;
    ShardedLRUCache& operator=(const ShardedLRUCache&) = delete;
    ShardedLRUCache(ShardedLRUCache&&) = delete;
    ShardedLRUCache& operator=(ShardedLRUCache&&) = delete;

    [[nodiscard]] std::size_t Capacity() const noexcept { return capacity_; }
    [[nodiscard]] std::size_t ShardCount() const noexcept { return shards_.size(); }

    // Returns a pinned immutable handle or an empty handle on miss.
    [[nodiscard]] Handle Lookup(const Key& key) {
        Shard& shard = ShardFor(key);
        std::lock_guard lock(shard.mutex);

        const auto found = shard.index.find(key);
        if (found == shard.index.end()) {
            return {};
        }

        const auto node = found->second;
        shard.lru.splice(shard.lru.begin(), shard.lru, node);
        return node->value;
    }

    // Inserts or replaces one value.
    //
    // charge is the caller's byte estimate and must include payload plus any
    // metadata the caller wishes to account for. It must be non-zero.
    //
    // The returned handle is valid even when the value is not admitted to cache.
    // capacity_exceeded means the item is larger than its assigned shard budget;
    // storage_unavailable means the cache could not allocate its index/list node.
    // In both cases the caller still owns outcome.value and can use it directly.
    //
    // Replacing an existing key updates the cache entry; handles to the previous
    // value remain valid and continue to observe the old immutable value.
    [[nodiscard]] Result<InsertOutcome> Insert(
        Key key, Value value, std::size_t charge) {
        if (charge == 0) {
            return Fail(Errc::invalid_argument, "cache charge must be non-zero");
        }

        Shard& shard = ShardFor(key);

        Handle new_value;
        try {
            new_value = std::make_shared<const Value>(std::move(value));
        } catch (const std::bad_alloc&) {
            return Fail(Errc::out_of_memory, "cache value allocation failed");
        } catch (const std::exception& exception) {
            return Fail(Errc::construction_failed, exception.what());
        } catch (...) {
            return Fail(Errc::construction_failed, "cache value construction failed");
        }

        if (charge > shard.capacity) {
            return InsertOutcome{std::move(new_value), InsertDisposition::capacity_exceeded};
        }

        // Nodes removed from the active LRU are spliced here. Their shared_ptr
        // values are destroyed only after the lock scope below has ended.
        std::list<Node> retired_nodes;
        Handle retired_replaced_value;
        InsertDisposition disposition = InsertDisposition::cached;

        {
            std::lock_guard lock(shard.mutex);

            const auto existing = shard.index.find(key);
            if (existing != shard.index.end()) {
                const auto node = existing->second;

                // Remove the old charge before making room for the replacement.
                shard.charge -= node->charge;
                retired_replaced_value = std::move(node->value);
                node->value = new_value;
                node->charge = charge;
                shard.lru.splice(shard.lru.begin(), shard.lru, node);

                while (charge > shard.capacity - shard.charge) {
                    EvictLeastRecentlyUsed(shard, retired_nodes);
                }

                shard.charge += charge;
            } else {
                // Add the node and index before eviction so allocation failure
                // cannot discard pre-existing cache entries.
                try {
                    shard.lru.emplace_front(key, new_value, charge);
                } catch (...) {
                    return InsertOutcome{
                        std::move(new_value), InsertDisposition::storage_unavailable};
                }

                const auto node = shard.lru.begin();
                try {
                    const auto [iterator, inserted] =
                        shard.index.emplace(node->key, node);
                    (void)iterator;
                    if (!inserted) {
                        shard.lru.pop_front();
                        return InsertOutcome{
                            std::move(new_value), InsertDisposition::storage_unavailable};
                    }
                } catch (...) {
                    // new_value remains an owner, so popping the list node under
                    // the lock cannot destroy the user value under that lock.
                    shard.lru.pop_front();
                    return InsertOutcome{
                        std::move(new_value), InsertDisposition::storage_unavailable};
                }

                while (charge > shard.capacity - shard.charge) {
                    EvictLeastRecentlyUsed(shard, retired_nodes);
                }

                shard.charge += charge;
            }
        }

        // retired_nodes and retired_replaced_value are released outside the lock.
        return InsertOutcome{std::move(new_value), disposition};
    }

    // Removes one key. Any previously returned Handle remains valid.
    [[nodiscard]] bool Erase(const Key& key) {
        std::list<Node> retired_nodes;
        bool erased = false;

        {
            Shard& shard = ShardFor(key);
            std::lock_guard lock(shard.mutex);

            const auto found = shard.index.find(key);
            if (found == shard.index.end()) {
                return false;
            }

            const auto node = found->second;
            shard.charge -= node->charge;
            shard.index.erase(found);
            retired_nodes.splice(retired_nodes.end(), shard.lru, node);
            erased = true;
        }

        return erased;
    }

    // Clears each shard in turn. This is thread-safe, but not a global atomic
    // snapshot: concurrent inserts may repopulate shards already cleared.
    void Clear() {
        std::list<Node> retired_nodes;

        for (auto& shard_pointer : shards_) {
            Shard& shard = *shard_pointer;
            std::lock_guard lock(shard.mutex);
            shard.index.clear();
            shard.charge = 0;
            retired_nodes.splice(retired_nodes.end(), shard.lru);
        }
    }

    // Weakly consistent aggregate; each shard is sampled under its own lock.
    [[nodiscard]] std::size_t TotalCharge() const {
        std::size_t total = 0;
        for (const auto& shard_pointer : shards_) {
            const Shard& shard = *shard_pointer;
            std::lock_guard lock(shard.mutex);
            total += shard.charge;
        }
        return total;
    }

private:
    struct Node final {
        Node(const Key& node_key, Handle node_value, std::size_t node_charge)
            : key(node_key), value(std::move(node_value)), charge(node_charge) {}

        Key key;
        Handle value;
        std::size_t charge;
    };

    using LruList = std::list<Node>;
    using LruIterator = typename LruList::iterator;
    using Index = std::unordered_map<Key, LruIterator, Hash, KeyEqual>;

    struct Shard final {
        Shard(std::size_t shard_capacity, const Hash& hash, const KeyEqual& equal)
            : index(0, hash, equal), capacity(shard_capacity) {}

        mutable std::mutex mutex;
        LruList lru;       // front = most recently used; back = eviction candidate
        Index index;       // key -> corresponding LRU node
        std::size_t charge{0};
        const std::size_t capacity;
    };

    [[nodiscard]] Shard& ShardFor(const Key& key) const noexcept {
        if (shard_bits_ == 0) {
            return *shards_.front();
        }

        constexpr unsigned int kHashBits =
            std::numeric_limits<std::size_t>::digits;
        const std::size_t hash = hash_(key);
        const std::size_t shard_index = hash >> (kHashBits - shard_bits_);
        return *shards_[shard_index];
    }

    static void EvictLeastRecentlyUsed(
        Shard& shard, std::list<Node>& retired_nodes) {
        const auto victim = std::prev(shard.lru.end());
        const auto indexed = shard.index.find(victim->key);
        if (indexed != shard.index.end()) {
            shard.index.erase(indexed);
        }

        shard.charge -= victim->charge;
        retired_nodes.splice(retired_nodes.end(), shard.lru, victim);
    }

    const std::size_t capacity_;
    const Hash hash_;
    const KeyEqual equal_;
    unsigned int shard_bits_{0};
    std::vector<std::unique_ptr<Shard>> shards_;
};

} // namespace infra::cache
