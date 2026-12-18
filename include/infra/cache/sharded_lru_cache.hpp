#pragma once
#include <cstddef>
#include <functional>
#include <list>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <unordered_map>
#include <utility>
#include <vector>

namespace infra::cache {
template <class Key, class Value, class Hash = std::hash<Key>, class KeyEqual = std::equal_to<Key>>
class ShardedLRUCache final {
public:
    explicit ShardedLRUCache(std::size_t capacity_bytes, std::size_t shard_count = 16) {
        if (shard_count == 0) throw std::invalid_argument("ShardedLRUCache requires at least one shard");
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
        shard.lru.splice(shard.lru.begin(), shard.lru, it->second.lru_position);
        return it->second.value;
    }

    [[nodiscard]] bool Insert(const Key& key, std::shared_ptr<const Value> value, std::size_t charge) {
        if (!value || charge == 0) return false;
        Shard& shard = ShardFor(key);
        if (charge > shard.capacity) return false;
        // Keep removed values alive until after the shard lock is released.
        std::vector<std::shared_ptr<const Value>> retired_values;
        // Retain the incoming value too: a throwing map insertion may destroy
        // its moved-from temporary while the shard lock is still held.
        [[maybe_unused]] const std::shared_ptr<const Value> insertion_guard = value;
        std::lock_guard lock(shard.mutex);
        retired_values.reserve(shard.entries.size());
        const auto existing = shard.entries.find(key);
        if (existing != shard.entries.end()) {
            shard.charge -= existing->second.charge;
            retired_values.push_back(std::move(existing->second.value));
            shard.lru.erase(existing->second.lru_position);
            shard.entries.erase(existing);
        }
        while (shard.charge > shard.capacity - charge)
            EvictLeastRecent(shard, retired_values);
        auto lru_position = shard.lru.insert(shard.lru.begin(), key);
        try {
            const auto [it, inserted] = shard.entries.emplace(
                key, Entry{std::move(value), charge, lru_position});
            (void)it;
            if (!inserted) {
                shard.lru.erase(lru_position);
                return false;
            }
            shard.charge += charge;
            return true;
        } catch (...) {
            shard.lru.erase(lru_position);
            throw;
        }
    }

    [[nodiscard]] bool Erase(const Key& key) {
        Shard& shard = ShardFor(key);
        std::shared_ptr<const Value> retired_value;
        {
            std::lock_guard lock(shard.mutex);
            const auto it = shard.entries.find(key);
            if (it == shard.entries.end()) return false;
            shard.charge -= it->second.charge;
            retired_value = std::move(it->second.value);
            shard.lru.erase(it->second.lru_position);
            shard.entries.erase(it);
        }
        return true;
    }

    void Clear() {
        // Values are released only after every shard lock has been dropped.
        std::vector<std::shared_ptr<const Value>> retired_values;
        for (auto& ptr : shards_) {
            Shard& shard = *ptr;
            std::lock_guard lock(shard.mutex);
            retired_values.reserve(retired_values.size() + shard.entries.size());
            for (auto& [key, entry] : shard.entries) {
                (void)key;
                retired_values.push_back(std::move(entry.value));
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

    [[nodiscard]] std::size_t ShardCount() const noexcept { return shards_.size(); }

private:
    struct Entry {
        std::shared_ptr<const Value> value;
        std::size_t charge;
        typename std::list<Key>::iterator lru_position;
    };
    struct Shard {
        mutable std::mutex mutex;
        std::list<Key> lru;
        std::unordered_map<Key, Entry, Hash, KeyEqual> entries;
        std::size_t charge = 0;
        std::size_t capacity = 0;
    };
    [[nodiscard]] Shard& ShardFor(const Key& key) const {
        return *shards_[Hash{}(key) % shards_.size()];
    }
    static void EvictLeastRecent(
        Shard& shard, std::vector<std::shared_ptr<const Value>>& retired_values) {
        const Key& key = shard.lru.back();
        const auto it = shard.entries.find(key);
        if (it != shard.entries.end()) {
            shard.charge -= it->second.charge;
            retired_values.push_back(std::move(it->second.value));
            shard.entries.erase(it);
        }
        shard.lru.pop_back();
    }
    std::vector<std::unique_ptr<Shard>> shards_;
};
} // namespace infra::cache
