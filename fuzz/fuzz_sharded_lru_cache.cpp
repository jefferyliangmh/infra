#include "infra/cache/sharded_lru_cache.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <list>
#include <memory>
#include <unordered_map>

namespace {

constexpr std::size_t kShardCount = 4;
constexpr std::size_t kShardCapacity = 64;
using Cache = infra::cache::ShardedLRUCache<int, int>;

struct ModelEntry final {
    int value;
    std::size_t charge;
    std::list<int>::iterator position;
};
struct ModelShard final {
    std::list<int> lru; // front is most recently used
    std::unordered_map<int, ModelEntry> entries;
    std::size_t charge{0};
};

std::size_t ShardIndex(int key) {
    return std::hash<int>{}(key) % kShardCount;
}

std::size_t ModelSize(const ModelShard (&shards)[kShardCount]) {
    std::size_t total = 0;
    for (const auto& shard : shards) total += shard.entries.size();
    return total;
}

std::size_t ModelCharge(const ModelShard (&shards)[kShardCount]) {
    std::size_t total = 0;
    for (const auto& shard : shards) total += shard.charge;
    return total;
}

void ModelInsert(ModelShard& shard, int key, int value, std::size_t charge) {
    auto existing = shard.entries.find(key);
    if (existing != shard.entries.end()) {
        shard.charge -= existing->second.charge;
        shard.lru.erase(existing->second.position);
        shard.entries.erase(existing);
    }

    shard.lru.push_front(key);
    shard.entries.emplace(key, ModelEntry{value, charge, shard.lru.begin()});
    shard.charge += charge;

    while (shard.charge > kShardCapacity) {
        const int victim = shard.lru.back();
        const auto it = shard.entries.find(victim);
        if (it == shard.entries.end()) std::abort();
        shard.charge -= it->second.charge;
        shard.entries.erase(it);
        shard.lru.pop_back();
    }
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(
    const std::uint8_t* data, std::size_t size) {
    Cache cache(kShardCapacity * kShardCount, kShardCount);
    ModelShard model[kShardCount];

    const std::size_t operations = (std::min)(size / 3, std::size_t{2048});
    for (std::size_t i = 0; i < operations; ++i) {
        const auto* op = data + i * 3;
        const int key = static_cast<int>(op[1]);
        auto& shard = model[ShardIndex(key)];

        switch (op[0] % 4) {
        case 0: {
            const int value = static_cast<int>(op[2]);
            const std::size_t charge = static_cast<std::size_t>(op[2] % 32u) + 1;
            if (!cache.Insert(key, std::make_shared<const int>(value), charge))
                std::abort();
            ModelInsert(shard, key, value, charge);
            break;
        }
        case 1: {
            const auto it = shard.entries.find(key);
            const auto actual = cache.Lookup(key);
            if (it == shard.entries.end()) {
                if (actual) std::abort();
            } else {
                if (!actual || *actual != it->second.value) std::abort();
                shard.lru.splice(shard.lru.begin(), shard.lru, it->second.position);
                it->second.position = shard.lru.begin();
            }
            break;
        }
        case 2: {
            const auto it = shard.entries.find(key);
            const bool expected = it != shard.entries.end();
            if (cache.Erase(key) != expected) std::abort();
            if (expected) {
                shard.charge -= it->second.charge;
                shard.lru.erase(it->second.position);
                shard.entries.erase(it);
            }
            break;
        }
        case 3:
            cache.Clear();
            for (auto& current : model) {
                current.entries.clear();
                current.lru.clear();
                current.charge = 0;
            }
            break;
        }

        if (cache.Size() != ModelSize(model)) std::abort();
        if (cache.TotalCharge() != ModelCharge(model)) std::abort();
        for (const auto& current : model) {
            if (current.charge > kShardCapacity) std::abort();
        }
    }

    cache.Clear();
    if (cache.Size() != 0 || cache.TotalCharge() != 0) std::abort();
    return 0;
}
