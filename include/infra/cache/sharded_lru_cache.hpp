#pragma once

// ============================================================================
// 文件: include/infra/cache/sharded_lru_cache.hpp
// 模块: 缓存组件：分片 LRU 缓存
// 职责: 提供按字节计费、固定分片容量的并发安全 LRU 缓存；每个分片独立维护哈希索引、最近使用顺序和容量账本。
// 设计要点:
//   - 先在锁外构造候选节点，再在分片锁内提交，避免分配/键复制失败破坏已有条目。
//   - 替换、淘汰和 Clear 将旧 Value 暂存，确保用户析构函数在分片锁释放后执行。
//   - 容量按 shard_count 均分，余数分配给前几个分片；分片之间不借用空闲容量。
// 线程安全与生命周期: 公开操作按分片加锁；Hash/KeyEqual 必须可并发调用、满足哈希相等性约定且不得重入本缓存。Value 通过 shared_ptr 返回，命中方可独立延长对象寿命。
// ============================================================================


#include <cstddef>
#include <functional>
#include <iterator>
#include <list>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace infra::cache {

// 按字节计费的分片 LRU 缓存。每个分片拥有硬性容量配额，未使用配额不会被其他分片借用。
// Hash 与 KeyEqual 必须是稳定、可默认构造且可并发调用的函数对象；分片路由固定使用同一个 Hash 实例，
// 各分片 map 则各自持有 Hash 副本。二者必须保持 hash/equal 约定，不得在回调期间重入本缓存。
// Key 的复制、比较和析构可能在分片锁内执行，也不得重入；Key/Value 析构必须 noexcept；Value 的退休析构在相应锁释放后执行。
template <class Key, class Value, class Hash = std::hash<Key>,
          class KeyEqual = std::equal_to<Key>>
class ShardedLRUCache final {
    static_assert(std::is_nothrow_destructible_v<Key>,
                  "ShardedLRUCache keys must be nothrow destructible");
    static_assert(std::is_nothrow_destructible_v<Value>,
                  "ShardedLRUCache values must be nothrow destructible");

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
    // 功能：创建固定分片数的缓存，并把总字节容量确定性地分摊到各分片。
    // 参数：capacity_bytes 为总计费容量；shard_count 为分片数，不能为 0。
    // 注意：分片容量固定，热点 Key 集中到同一分片时，可能在总容量尚有空闲时提前拒绝插入。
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

    // 功能：查找 Key，并在命中时把对应节点移动到本分片 LRU 链表头部。
    // 原理：哈希确定唯一分片；持有该分片互斥锁完成索引查找和 LRU 顺序更新。
    // 返回：命中返回共享的只读 Value；未命中返回空 shared_ptr。
    // 生命周期：返回值的 shared_ptr 使 Value 可在条目被替换/淘汰后继续存活。
    [[nodiscard]] std::shared_ptr<const Value> Lookup(const Key& key) {
        Shard& shard = ShardFor(key);
        std::lock_guard lock(shard.mutex);
        const auto it = shard.entries.find(key);
        if (it == shard.entries.end()) return {};

        Entry& entry = *it->second;
        shard.lru.splice(shard.lru.begin(), shard.lru, entry.lru_position);
        return entry.value;
    }

    // 功能：插入新条目或原位替换同 Key 的 Value，并按字节预算淘汰最久未使用条目。
    // 原理：先在锁外分配 LRU 节点和候选 Entry；锁内预留旧 Value 暂存空间后再提交。
    //        新条目先进入索引，再链接 LRU；替换则复用 Entry 地址，修正 LRU 迭代器。
    // 异常安全：哈希、键复制或容器分配在提交前失败时，不淘汰已有条目；旧 Value
    //        被移入局部退休列表，析构发生在分片锁释放后，避免用户析构代码重入死锁。
    // 参数：charge 是调用方定义的字节成本，不会自动按 sizeof(Value) 推断。
    // 返回：成功返回 true；空 Value、零成本或单条成本超过分片容量时返回 false。
    [[nodiscard]] bool Insert(
        const Key& key, std::shared_ptr<const Value> value, std::size_t charge) {
        if (!value || charge == 0) return false;

        Shard& shard = ShardFor(key);
        if (charge > shard.capacity) return false;

        // 两项暂存分配/复制均在取得分片锁之前完成，避免分配器或用户复制代码在锁内运行。
        LruList staged_lru;
        staged_lru.emplace_front(key, nullptr);
        const auto staged_position = staged_lru.begin();
        auto candidate = std::make_unique<Entry>(
            Entry{std::move(value), charge, staged_position, {}});
        // 即使 unordered_map 插入在移动候选节点后抛异常，也要通过局部 shared_ptr 保持新 Value 存活，
        // 直到异常路径退出并在分片锁释放后执行其析构。
        [[maybe_unused]] const std::shared_ptr<const Value> insertion_guard =
            candidate->value;

        std::vector<std::shared_ptr<const Value>> retired_values;
        std::unique_lock lock(shard.mutex);
        const auto existing = shard.entries.find(key);

        // 只为本次确实会退休的 Value 预留空间，而不是按整个分片大小分配临时数组。
        // 先模拟替换后的计费状态，并按 LRU 尾部计算所需淘汰数；目标条目在替换时会移到队首，
        // 因此不能把它计入后续淘汰。reserve 仍发生在任何结构修改之前，失败时缓存保持不变。
        const std::size_t previous_charge =
            existing != shard.entries.end() ? existing->second->charge : 0;
        const std::size_t charge_before_insert = shard.charge - previous_charge;
        const std::size_t required_eviction_charge =
            charge_before_insert > shard.capacity - charge
                ? charge_before_insert - (shard.capacity - charge)
                : 0;
        std::size_t retirement_count =
            existing != shard.entries.end() ? 1 : 0;
        if (required_eviction_charge != 0) {
            std::size_t freed_charge = 0;
            for (auto position = shard.lru.rbegin();
                 position != shard.lru.rend() &&
                 freed_charge < required_eviction_charge;
                 ++position) {
                if (existing != shard.entries.end() &&
                    position->entry == existing->second.get())
                    continue;
                freed_charge += position->entry->charge;
                ++retirement_count;
            }
        }
        retired_values.reserve(retirement_count);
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
            // 如果此处键复制、Hash、KeyEqual 或容器分配失败，已有条目尚未淘汰，
            // 候选 LRU 节点仍由局部变量管理，异常退出后可安全回收。
            const auto previous_bucket_count = shard.entries.bucket_count();
            typename EntryMap::iterator inserted_position;
            Entry* inserted_entry = nullptr;
            bool inserted = false;
            try {
                const auto result =
                    shard.entries.emplace(key, std::move(candidate));
                inserted_position = result.first;
                inserted = result.second;
                if (inserted) inserted_entry = result.first->second.get();
            } catch (...) {
                // emplace 可能先完成 rehash、随后在 Key/Hash/节点构造中抛异常。
                // 即使没有插入新条目，也必须修复 rehash 已使之失效的旧迭代器。
                if (shard.entries.bucket_count() != previous_bucket_count)
                    RefreshMapPositions(shard);
                throw;
            }

            if (shard.entries.bucket_count() != previous_bucket_count) {
                // unordered_map rehash 会使全部 iterator 失效；只在桶数组扩容时
                // 扫描并重绑，正常插入路径不承担 O(n) 更新成本。
                // 只保存 Entry*：rehash 会使 iterator 失效，但不会使元素引用/指针失效。
                RefreshMapPositions(shard);
            } else if (inserted) {
                inserted_entry->map_position = inserted_position;
            }
            if (!inserted) return false;

            // Entry 由 unique_ptr 单独分配；unordered_map rehash 不会移动该对象。
            // 后续链接 LRU 只使用稳定的 Entry*，不再触碰可能已失效的 inserted_position。
            Entry& target = *inserted_entry;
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

    // 功能：删除指定 Key，并扣减该条目的字节成本。
    // 原理：在分片锁内摘除索引与 LRU 节点；Value 的最后一次引用在锁外释放。
    // 返回：实际删除条目时返回 true；Key 不存在时返回 false。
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

    // 功能：清空所有分片。
    // 原理：按 shards_ 固定顺序取得全部分片锁，先统计并预留完整退休列表，再统一摘除条目。
    // 异常安全：锁数组或退休列表分配失败时不会开始修改缓存；所有 Value 在锁释放后析构。
    // 并发语义：执行期间会短暂阻塞所有分片操作，适用于明确的全量清理边界。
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

    // 功能：汇总当前所有分片的字节计费值。逐分片加锁，因此是安全采样值，
    //        但并非跨全部分片同一时刻的原子快照。
    [[nodiscard]] std::size_t TotalCharge() const {
        std::size_t total = 0;
        for (const auto& ptr : shards_) {
            Shard& shard = *ptr;
            std::lock_guard lock(shard.mutex);
            total += shard.charge;
        }
        return total;
    }

    // 功能：汇总条目数。与 TotalCharge 一样，结果是逐分片加锁得到的并发观测值。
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
        return *shards_[shard_hash_(key) % shards_.size()];
    }

    // unordered_map 的 rehash 会使所有迭代器失效，但不会移动节点对象。
    // 每当插入改变 bucket_count 时，在分片锁内重建 Entry 保存的删除迭代器。
    static void RefreshMapPositions(Shard& shard) noexcept {
        for (auto it = shard.entries.begin(); it != shard.entries.end(); ++it)
            it->second->map_position = it;
    }

    // 内部步骤：移除本分片 LRU 链表尾部节点（最近最少使用项）。先把 Value 句柄
    // 移入退休列表，再通过 Entry 保存的 map 迭代器删除索引，避免淘汰路径再次调用
    // 可能抛异常或重入的 Hash/KeyEqual；实际 Value 析构延后到锁外。
    static void EvictLeastRecent(
        Shard& shard,
        std::vector<std::shared_ptr<const Value>>& retired_values) {
        const auto position = std::prev(shard.lru.end());
        Entry* const entry = position->entry;
        shard.charge -= entry->charge;
        retired_values.push_back(std::move(entry->value));
        // 使用 Entry 中保存的稳定节点迭代器删除索引；变更一旦开始，淘汰路径不再调用 Hash/KeyEqual，
        // 避免用户函数再次抛异常或重入缓存。
        shard.entries.erase(entry->map_position);
        shard.lru.erase(position);
    }

    // 分片选择必须使用长期稳定的同一个 Hash 实例；每次临时 Hash{} 可能产生不同的实例盐值。
    Hash shard_hash_{};
    std::vector<std::unique_ptr<Shard>> shards_;
};

} // namespace infra::cache
