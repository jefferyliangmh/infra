#pragma once

// ============================================================================
// 文件: include/infra/cache/sharded_lru_cache.hpp
// 模块: 缓存组件：分片 LRU 缓存
// 职责: 固定分片容量的并发 LRU。每个分片用开放链地址和侵入式 LRU，避免 list/map/Entry 多次分配。
// 设计要点:
//   - Hash 与 Key 复制发生在分片锁之外；KeyEqual 在锁内、任何结构修改之前完成。
//   - 淘汰下来的 Entry 在锁外析构，Value/Key 回调可以重入缓存而不会自死锁。
//   - 分片容量仍不互相借用。Clear 按分片下标顺序加锁。
// 线程安全: 公开操作按分片互斥。Hash/KeyEqual 必须可并发且不得在回调里假设已经持有分片锁。
// 析构等价于 Clear；调用方必须先停止其他线程的访问。
// ============================================================================

#include "infra/core/error.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <vector>

namespace infra::cache {

// Insert 的布尔结果保持为“是否写入成功”。code 只在失败时有意义，便于和 Errc 对齐。
struct CacheInsertResult {
    bool inserted{false};
    Errc code{Errc::invalid_argument};

    [[nodiscard]] explicit operator bool() const noexcept { return inserted; }
};

template <class Key, class Value, class Hash = std::hash<Key>,
          class KeyEqual = std::equal_to<Key>>
class ShardedLRUCache final {
    static_assert(std::is_nothrow_destructible_v<Key>,
                  "ShardedLRUCache keys must be nothrow destructible");
    static_assert(std::is_nothrow_destructible_v<Value>,
                  "ShardedLRUCache values must be nothrow destructible");

    struct Entry final {
        Entry(const Key& node_key, std::size_t node_hash,
              std::shared_ptr<const Value> node_value, std::size_t node_charge)
            : key(node_key), hash(node_hash), value(std::move(node_value)),
              charge(node_charge) {}

        Key key;
        std::size_t hash;
        std::shared_ptr<const Value> value;
        std::size_t charge;
        Entry* prev{nullptr};
        Entry* next{nullptr};
        Entry* chain{nullptr};
    };

    struct Shard final {
        mutable std::mutex mutex;
        std::vector<Entry*> buckets{8, nullptr};
        Entry* mru{nullptr};
        Entry* lru{nullptr};
        std::size_t size{0};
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
    ~ShardedLRUCache() { Clear(); }

    [[nodiscard]] std::shared_ptr<const Value> Lookup(const Key& key) {
        const std::size_t hash = shard_hash_(key);
        Shard& shard = *shards_[hash % shards_.size()];
        std::lock_guard lock(shard.mutex);
        Entry* entry = FindLocked(shard, key, hash);
        if (entry == nullptr) return {};
        Touch(shard, entry);
        return entry->value;
    }

    [[nodiscard]] CacheInsertResult Insert(
        const Key& key, std::shared_ptr<const Value> value, std::size_t charge) {
        if (!value) return {};
        if (charge == 0) return CacheInsertResult{false, Errc::invalid_argument};
        const std::size_t hash = shard_hash_(key);
        Shard& shard = *shards_[hash % shards_.size()];
        if (charge > shard.capacity) {
            return CacheInsertResult{false, Errc::resource_exhausted};
        }

        // 唯一一次 Key 复制发生在锁外。复制或后续分配失败时，分片内容不变。
        auto staged = std::make_unique<Entry>(key, hash, std::move(value), charge);
        std::vector<std::unique_ptr<Entry>> dead;
        std::vector<std::shared_ptr<const Value>> retired_values;
        {
            std::unique_lock lock(shard.mutex);
            Entry* existing = FindLocked(shard, key, hash);
            const std::size_t previous =
                existing != nullptr ? existing->charge : 0;
            const std::size_t charge_before = shard.charge - previous;
            const std::size_t room = shard.capacity - charge;
            const std::size_t required =
                charge_before > room ? charge_before - room : 0;

            std::size_t freed = 0;
            std::size_t victims = existing != nullptr ? 1 : 0;
            for (Entry* cursor = shard.lru;
                 cursor != nullptr && freed < required; cursor = cursor->prev) {
                if (cursor == existing) continue;
                freed += cursor->charge;
                ++victims;
            }
            dead.reserve(victims);
            if (existing != nullptr) retired_values.reserve(1);

            GrowIfNeeded(shard);

            if (existing != nullptr) {
                retired_values.push_back(std::move(existing->value));
                existing->value = std::move(staged->value);
                existing->charge = charge;
                Touch(shard, existing);
                shard.charge -= previous;
            } else {
                Entry* raw = staged.release();
                PushChain(shard, raw);
                PushMru(shard, raw);
                ++shard.size;
            }

            std::size_t still = 0;
            for (Entry* cursor = shard.lru;
                 cursor != nullptr && shard.charge > shard.capacity - charge;
                 cursor = shard.lru) {
                if (cursor == existing) {
                    // 替换目标已经在 MRU；若它仍在尾部，说明表里只剩它，循环必须停止。
                    if (shard.charge <= shard.capacity - charge) break;
                    if (cursor->prev == nullptr && cursor->next == nullptr) break;
                }
                Entry* victim = shard.lru;
                if (victim == existing) victim = existing->prev;
                if (victim == nullptr) break;
                UnlinkLru(shard, victim);
                UnlinkChain(shard, victim);
                shard.charge -= victim->charge;
                --shard.size;
                dead.push_back(std::unique_ptr<Entry>(victim));
                if (++still > victims + 1) break;
            }
            shard.charge += charge;
        }
        return CacheInsertResult{true, Errc::invalid_argument};
    }

    [[nodiscard]] bool Erase(const Key& key) {
        const std::size_t hash = shard_hash_(key);
        Shard& shard = *shards_[hash % shards_.size()];
        std::unique_ptr<Entry> dead;
        {
            std::lock_guard lock(shard.mutex);
            Entry* entry = FindLocked(shard, key, hash);
            if (entry == nullptr) return false;
            UnlinkLru(shard, entry);
            UnlinkChain(shard, entry);
            shard.charge -= entry->charge;
            --shard.size;
            dead.reset(entry);
        }
        return true;
    }

    void Clear() {
        std::vector<std::unique_ptr<Entry>> dead;
        {
            std::vector<std::unique_lock<std::mutex>> locks;
            locks.reserve(shards_.size());
            for (auto& shard : shards_) locks.emplace_back(shard->mutex);
            std::size_t total = 0;
            for (const auto& shard : shards_) total += shard->size;
            dead.reserve(total);
            for (auto& shard : shards_) {
                for (Entry* entry = shard->mru; entry != nullptr;) {
                    Entry* next = entry->next;
                    dead.push_back(std::unique_ptr<Entry>(entry));
                    entry = next;
                }
                shard->mru = nullptr;
                shard->lru = nullptr;
                shard->size = 0;
                shard->charge = 0;
                std::fill(shard->buckets.begin(), shard->buckets.end(), nullptr);
            }
        }
    }

    [[nodiscard]] std::size_t TotalCharge() const {
        std::size_t total = 0;
        for (const auto& shard : shards_) {
            std::lock_guard lock(shard->mutex);
            total += shard->charge;
        }
        return total;
    }

    [[nodiscard]] std::size_t Size() const {
        std::size_t total = 0;
        for (const auto& shard : shards_) {
            std::lock_guard lock(shard->mutex);
            total += shard->size;
        }
        return total;
    }

    [[nodiscard]] std::size_t ShardCount() const noexcept { return shards_.size(); }

private:
    [[nodiscard]] Entry* FindLocked(
        Shard& shard, const Key& key, std::size_t hash) const {
        if (shard.buckets.empty()) return nullptr;
        const std::size_t index = hash & (shard.buckets.size() - 1);
        for (Entry* entry = shard.buckets[index]; entry != nullptr; entry = entry->chain) {
            if (entry->hash == hash && equal_(entry->key, key)) return entry;
        }
        return nullptr;
    }

    static void PushMru(Shard& shard, Entry* entry) noexcept {
        entry->prev = nullptr;
        entry->next = shard.mru;
        if (shard.mru != nullptr) shard.mru->prev = entry;
        shard.mru = entry;
        if (shard.lru == nullptr) shard.lru = entry;
    }

    static void UnlinkLru(Shard& shard, Entry* entry) noexcept {
        if (entry->prev != nullptr) entry->prev->next = entry->next;
        else shard.mru = entry->next;
        if (entry->next != nullptr) entry->next->prev = entry->prev;
        else shard.lru = entry->prev;
        entry->prev = nullptr;
        entry->next = nullptr;
    }

    static void Touch(Shard& shard, Entry* entry) noexcept {
        if (shard.mru == entry) return;
        UnlinkLru(shard, entry);
        PushMru(shard, entry);
    }

    static void PushChain(Shard& shard, Entry* entry) noexcept {
        const std::size_t index = entry->hash & (shard.buckets.size() - 1);
        entry->chain = shard.buckets[index];
        shard.buckets[index] = entry;
    }

    static void UnlinkChain(Shard& shard, Entry* entry) noexcept {
        const std::size_t index = entry->hash & (shard.buckets.size() - 1);
        Entry** cursor = &shard.buckets[index];
        while (*cursor != nullptr && *cursor != entry) cursor = &(*cursor)->chain;
        if (*cursor == entry) *cursor = entry->chain;
        entry->chain = nullptr;
    }

    static void GrowIfNeeded(Shard& shard) {
        if (shard.size + 1 < shard.buckets.size()) return;
        const std::size_t next = shard.buckets.size() << 1;
        if (next == 0) throw std::length_error("cache bucket count overflow");
        std::vector<Entry*> grown(next, nullptr);
        for (Entry* head : shard.buckets) {
            for (Entry* entry = head; entry != nullptr;) {
                Entry* next_entry = entry->chain;
                const std::size_t index = entry->hash & (next - 1);
                entry->chain = grown[index];
                grown[index] = entry;
                entry = next_entry;
            }
        }
        shard.buckets.swap(grown);
    }

    Hash shard_hash_{};
    KeyEqual equal_{};
    std::vector<std::unique_ptr<Shard>> shards_;
};

} // namespace infra::cache
