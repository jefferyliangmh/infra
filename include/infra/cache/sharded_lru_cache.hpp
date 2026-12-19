#pragma once

#include <cstddef>
#include <functional>
#include <iterator>
#include <list>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <unordered_map>
#include <utility>
#include <vector>

namespace infra::cache {

// Thread-safe, byte-charged LRU cache. Each shard has a hard capacity partition;
// unused capacity is not borrowed by other shards. Hash and KeyEqual must be
// stable, default-constructible function objects safe for concurrent calls.
// They must preserve the hash/equality contract and must not re-enter this cache.
template <class Key, class Value, class Hash = std::hash<Key>,
          class KeyEqual = std::equal_to<Key>>
class ShardedLRUCache final {
    struct Entry;

    struct LruNode final {
        LruNode(const Key& node_key, Entry* node_entry)
            : key(node_key), entry(node_entry) {}

        Key key;
        Entry* entry{nullptr};
    };

    using LruList = std::list<LruNode>;
    using EntryMap = std::unordered_map<Key, std::unique_ptr<Entry>, Hash, KeyEqual>;

    struct Entry final {
        std::shared_ptr<const Value> value;
        std::size_t charge;
        typename LruList::iterator lru_position;
        typename EntryMap::iterator map_position{};
    };

    struct Shard final {
        mutable std::mutex mutex;
        LruList lru;
        EntryMap entries;
        std::size_t charge{0};
        std::size_t capacity{0};
    };

public:
    explicit ShardedLRUCache(
        std::size_t capacity_bytes, std::size_t shard_count = 16) {
        if (shard_count == 0) {
            throw std::invalid_argument(
                "ShardedLRUCache requires at least one shard");
        }
        shards_.reserve(shard_count);
        const auto base = capacity_bytes / shard_count;
        const auto remainder = capacity_bytes % shard_count;
        for (std::size_t i = 0; i < shard_count; ++i) {
            auto shard = std::make_unique<Shard>();
            shard->capacity = base + (i < remainder ? 1 : 0);
            shards_.push_back(std::move(shard));
        }
    }

    ShardedLRUCache(const ShardedLRUCache&) = delete;
    ShardedLRUCache& operator=(const ShardedLRUCache&) = delete;
    ShardedLRUCache(ShardedLRUCache&&) = delete;
    ShardedLRUCache& operator=(ShardedLRUCache&&) = delete;

    [[nodiscard]] std::shared_ptr<const Value> Lookup(const Key& key) {
        Shard& shard = ShardFor(key);
        std::lock_guard lock(shard.mutex);
        const auto it = shard.entries.find(key);
        if (it == shard.entries.end()) return {};

        Entry& entry = *it->second;
        shard.lru.splice(shard.lru.begin(), shard.lru, entry.lru_position);
        return entry.value;
    }

    // Stages the LRU node and map entry before evicting or replacing anything.
    // Allocation/key-copy failure therefore leaves the existing shard contents
    // and LRU order unchanged.
    [[nodiscard]] bool Insert(
        const Key& key, std::shared_ptr<const Value> value, std::size_t charge) {
        if (!value || charge == 0) return false;

        Shard& shard = ShardFor(key);
        if (charge > shard.capacity) return false;

        // Both staging allocations/copies happen before taking the shard lock.
        LruList staged_lru;
        staged_lru.emplace_front(key, nullptr);
        const auto staged_position = staged_lru.begin();
        auto candidate = std::make_unique<Entry>(
            Entry{std::move(value), charge, staged_position, {}});
        // Keep the new Value alive if unordered_map insertion throws after it
        // has moved the candidate node into an internal temporary.
        [[maybe_unused]] const std::shared_ptr<const Value> insertion_guard =
            candidate->value;

        std::vector<std::shared_ptr<const Value>> retired_values;
        std::lock_guard lock(shard.mutex);
        // At most the entries that existed before this operation can be retired.
        // Reserve before mutating so pushing retired handles cannot allocate under
        // the lock and cannot interrupt the commit half-way through.
        retired_values.reserve(shard.entries.size());

        const auto existing = shard.entries.find(key);
        if (existing != shard.entries.end()) {
            Entry& target = *existing->second;
            const auto previous_charge = target.charge;
            const auto previous_position = target.lru_position;

            retired_values.push_back(std::move(target.value));
            target.value = std::move(candidate->value);
            target.charge = charge;
            staged_position->entry = &target;
            shard.lru.splice(shard.lru.begin(), staged_lru, staged_position);
            target.lru_position = staged_position;
            shard.lru.erase(previous_position);
            shard.charge -= previous_charge;
        } else {
            // If key copying, hashing, equality, or allocation fails here, no
            // pre-existing entry has been evicted and the staged list remains local.
            const auto [it, inserted] =
                shard.entries.emplace(key, std::move(candidate));
            if (!inserted) return false;

            Entry& target = *it->second;
            target.map_position = it;
            staged_position->entry = &target;
            shard.lru.splice(shard.lru.begin(), staged_lru, staged_position);
            target.lru_position = staged_position;
        }

        while (shard.charge > shard.capacity - charge) {
            EvictLeastRecent(shard, retired_values);
        }
        shard.charge += charge;
        return true;
    }

    [[nodiscard]] bool Erase(const Key& key) {
        Shard& shard = ShardFor(key);
        std::shared_ptr<const Value> retired_value;
        {
            std::lock_guard lock(shard.mutex);
            const auto it = shard.entries.find(key);
            if (it == shard.entries.end()) return false;

            Entry& entry = *it->second;
            shard.charge -= entry.charge;
            retired_value = std::move(entry.value);
            shard.lru.erase(entry.lru_position);
            shard.entries.erase(it);
        }
        return true;
    }

    // Locks shards in a stable order and reserves the complete retirement list
    // before changing any shard. Allocation failure therefore leaves the cache
    // untouched; Value destructors run only after all shard locks are released.
    void Clear() {
        std::vector<std::shared_ptr<const Value>> retired_values;
        std::vector<std::unique_lock<std::mutex>> locks;
        locks.reserve(shards_.size());
        for (auto& ptr : shards_) {
            locks.emplace_back(ptr->mutex);
        }

        std::size_t total_entries = 0;
        for (const auto& ptr : shards_) {
            const auto count = ptr->entries.size();
            if (count > retired_values.max_size() - total_entries) {
                throw std::length_error("cache clear retirement list is too large");
            }
            total_entries += count;
        }
        retired_values.reserve(total_entries);

        for (auto& ptr : shards_) {
            Shard& shard = *ptr;
            for (auto& [key, entry] : shard.entries) {
                (void)key;
                retired_values.push_back(std::move(entry->value));
            }
            shard.entries.clear();
            shard.lru.clear();
            shard.charge = 0;
        }
    }

    [[nodiscard]] std::size_t TotalCharge() const {
        std::size_t total = 0;
        for (const auto& ptr : shards_) {
            Shard& shard = *ptr;
            std::lock_guard lock(shard.mutex);
            total += shard.charge;
        }
        return total;
    }

    [[nodiscard]] std::size_t Size() const {
        std::size_t total = 0;
        for (const auto& ptr : shards_) {
            Shard& shard = *ptr;
            std::lock_guard lock(shard.mutex);
            total += shard.entries.size();
        }
        return total;
    }

    [[nodiscard]] std::size_t ShardCount() const noexcept {
        return shards_.size();
    }

private:
    [[nodiscard]] Shard& ShardFor(const Key& key) const {
        return *shards_[Hash{}(key) % shards_.size()];
    }

    static void EvictLeastRecent(
        Shard& shard,
        std::vector<std::shared_ptr<const Value>>& retired_values) {
        const auto position = std::prev(shard.lru.end());
        Entry* const entry = position->entry;
        shard.charge -= entry->charge;
        retired_values.push_back(std::move(entry->value));
        // Erase by the stable node iterator; eviction does not call Hash/KeyEqual
        // again after the mutation has begun.
        shard.entries.erase(entry->map_position);
        shard.lru.erase(position);
    }

    std::vector<std::unique_ptr<Shard>> shards_;
};

} // namespace infra::cache
