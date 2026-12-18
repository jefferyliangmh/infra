#include "infra/cache/sharded_lru_cache.hpp"
#include "test_support.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {
using infra::cache::ShardedLRUCache;

void TestLruPromotionAndPinnedHandleAfterEviction() {
    ShardedLRUCache<int, std::string> cache(160, 0);

    auto first = cache.Insert(1, "one", 80);
    auto second = cache.Insert(2, "two", 80);
    INFRA_CHECK(first && first->Cached());
    INFRA_CHECK(second && second->Cached());

    // Promote key 1, so key 2 becomes the least-recently-used entry.
    auto first_hit = cache.Lookup(1);
    INFRA_CHECK(first_hit && *first_hit == "one");

    auto third = cache.Insert(3, "three", 80);
    INFRA_CHECK(third && third->Cached());

    INFRA_CHECK(cache.Lookup(1));
    INFRA_CHECK(!cache.Lookup(2));
    INFRA_CHECK(cache.Lookup(3));

    // The caller's handle pins the value even though the cache evicted its key.
    INFRA_CHECK(second->value && *second->value == "two");
    INFRA_CHECK(cache.TotalCharge() == 160);
}

void TestOversizedAdmissionDoesNotEvictAndKeepsValueHandle() {
    ShardedLRUCache<int, std::string> cache(100, 0);

    auto resident = cache.Insert(1, "resident", 70);
    INFRA_CHECK(resident && resident->Cached());

    auto oversized = cache.Insert(2, "still usable", 101);
    INFRA_CHECK(oversized);
    INFRA_CHECK(!oversized->Cached());
    INFRA_CHECK(oversized->disposition ==
        ShardedLRUCache<int, std::string>::InsertDisposition::capacity_exceeded);
    INFRA_CHECK(oversized->value && *oversized->value == "still usable");

    // Replacing an existing key with an oversized value must preserve the old entry.
    auto oversized_replacement = cache.Insert(1, "too large", 101);
    INFRA_CHECK(oversized_replacement);
    INFRA_CHECK(!oversized_replacement->Cached());
    auto still_resident = cache.Lookup(1);
    INFRA_CHECK(still_resident && *still_resident == "resident");
    INFRA_CHECK(cache.TotalCharge() == 70);
}

void TestReplacementEvictsAndPreservesOldPinnedValue() {
    ShardedLRUCache<int, std::string> cache(150, 0);

    auto old_value = cache.Insert(1, "old", 60);
    auto other_value = cache.Insert(2, "other", 60);
    INFRA_CHECK(old_value && old_value->Cached());
    INFRA_CHECK(other_value && other_value->Cached());

    auto replacement = cache.Insert(1, "replacement", 100);
    INFRA_CHECK(replacement && replacement->Cached());
    INFRA_CHECK(replacement->value && *replacement->value == "replacement");

    auto cached = cache.Lookup(1);
    INFRA_CHECK(cached && *cached == "replacement");
    INFRA_CHECK(!cache.Lookup(2));
    INFRA_CHECK(old_value->value && *old_value->value == "old");
    INFRA_CHECK(cache.TotalCharge() == 100);
}

struct TrackedValue final {
    std::shared_ptr<std::atomic<int>> destructions;
    int value{0};

    TrackedValue(std::shared_ptr<std::atomic<int>> count, int v)
        : destructions(std::move(count)), value(v) {}

    TrackedValue(const TrackedValue&) = delete;
    TrackedValue& operator=(const TrackedValue&) = delete;

    TrackedValue(TrackedValue&& other) noexcept
        : destructions(std::move(other.destructions)), value(other.value) {}

    ~TrackedValue() noexcept {
        if (destructions) {
            destructions->fetch_add(1, std::memory_order_relaxed);
        }
    }
};

void TestEraseAndClearRespectHandleLifetime() {
    using Cache = ShardedLRUCache<int, TrackedValue>;
    auto destructions = std::make_shared<std::atomic<int>>(0);
    Cache cache(256, 0);

    auto inserted = cache.Insert(7, TrackedValue{destructions, 7}, 64);
    INFRA_CHECK(inserted && inserted->Cached());
    auto pinned = inserted->value;

    INFRA_CHECK(cache.Erase(7));
    INFRA_CHECK(!cache.Lookup(7));
    INFRA_CHECK(destructions->load(std::memory_order_relaxed) == 0);
    INFRA_CHECK(pinned && pinned->value == 7);

    pinned.reset();
    inserted->value.reset();
    INFRA_CHECK(destructions->load(std::memory_order_relaxed) == 1);

    auto after_clear = cache.Insert(8, TrackedValue{destructions, 8}, 64);
    INFRA_CHECK(after_clear && after_clear->Cached());
    auto clear_pin = after_clear->value;
    cache.Clear();
    INFRA_CHECK(!cache.Lookup(8));
    INFRA_CHECK(destructions->load(std::memory_order_relaxed) == 1);
    INFRA_CHECK(clear_pin && clear_pin->value == 8);

    clear_pin.reset();
    after_clear->value.reset();
    INFRA_CHECK(destructions->load(std::memory_order_relaxed) == 2);
}

struct ReentrantValue;
using ReentrantCache = ShardedLRUCache<int, ReentrantValue>;

struct ReentrantValue final {
    ReentrantCache* cache{nullptr};
    std::atomic<int>* callbacks{nullptr};
    bool reenter{false};

    ReentrantValue(
        ReentrantCache* owner, std::atomic<int>* count, bool should_reenter)
        : cache(owner), callbacks(count), reenter(should_reenter) {}

    ReentrantValue(const ReentrantValue&) = delete;
    ReentrantValue& operator=(const ReentrantValue&) = delete;

    ReentrantValue(ReentrantValue&& other) noexcept
        : cache(std::exchange(other.cache, nullptr)),
          callbacks(std::exchange(other.callbacks, nullptr)),
          reenter(std::exchange(other.reenter, false)) {}

    ~ReentrantValue() noexcept {
        if (cache != nullptr && reenter) {
            // Eviction/erase must release the shard lock before destroying Value.
            (void)cache->Lookup(-1);
            callbacks->fetch_add(1, std::memory_order_relaxed);
        }
    }
};

void TestEvictedValueDestructorRunsOutsideShardLock() {
    ReentrantCache cache(128, 0);
    std::atomic<int> callbacks{0};

    auto first = cache.Insert(1, ReentrantValue{&cache, &callbacks, true}, 64);
    auto second = cache.Insert(2, ReentrantValue{&cache, &callbacks, false}, 64);
    INFRA_CHECK(first && first->Cached());
    INFRA_CHECK(second && second->Cached());

    // Drop caller ownership. Only the cache now owns the first value.
    first->value.reset();

    auto third = cache.Insert(3, ReentrantValue{&cache, &callbacks, false}, 64);
    INFRA_CHECK(third && third->Cached());
    INFRA_CHECK(callbacks.load(std::memory_order_relaxed) == 1);

    second->value.reset();
    third->value.reset();
    cache.Clear();
}

void TestShardCountAndInvalidConfiguration() {
    ShardedLRUCache<int, int> small_cache(2, 4);
    INFRA_CHECK(small_cache.ShardCount() == 2);
    INFRA_CHECK(small_cache.Capacity() == 2);

    bool threw = false;
    try {
        ShardedLRUCache<int, int> invalid_cache(1024, 17);
        (void)invalid_cache;
    } catch (const std::invalid_argument&) {
        threw = true;
    }
    INFRA_CHECK(threw);

    ShardedLRUCache<int, int> zero_cache(0, 4);
    auto not_admitted = zero_cache.Insert(1, 42, 1);
    INFRA_CHECK(not_admitted && !not_admitted->Cached());
    INFRA_CHECK(not_admitted->value && *not_admitted->value == 42);
    INFRA_CHECK(zero_cache.TotalCharge() == 0);
}

void TestConcurrentLookupInsertErase() {
    ShardedLRUCache<std::uint64_t, std::uint64_t> cache(64 * 1024, 4);
    std::atomic<int> failures{0};
    std::vector<std::thread> workers;

    for (std::uint64_t worker = 0; worker < 8; ++worker) {
        workers.emplace_back([&, worker] {
            for (std::uint64_t iteration = 0; iteration < 4000; ++iteration) {
                const std::uint64_t key = (worker * 17 + iteration) % 512;
                auto inserted = cache.Insert(key, iteration, 128);
                if (!inserted || !inserted->value) {
                    failures.fetch_add(1, std::memory_order_relaxed);
                    continue;
                }

                auto hit = cache.Lookup(key);
                if (hit && **hit > iteration) {
                    failures.fetch_add(1, std::memory_order_relaxed);
                }

                if ((iteration % 11) == 0) {
                    (void)cache.Erase((key + 1) % 512);
                }
            }
        });
    }

    for (auto& worker : workers) {
        worker.join();
    }

    INFRA_CHECK(failures.load(std::memory_order_relaxed) == 0);
    INFRA_CHECK(cache.TotalCharge() <= cache.Capacity());
}

} // namespace

int main() {
    try {
        TestLruPromotionAndPinnedHandleAfterEviction();
        TestOversizedAdmissionDoesNotEvictAndKeepsValueHandle();
        TestReplacementEvictsAndPreservesOldPinnedValue();
        TestEraseAndClearRespectHandleLifetime();
        TestEvictedValueDestructorRunsOutsideShardLock();
        TestShardCountAndInvalidConfiguration();
        TestConcurrentLookupInsertErase();
        std::cout << "infra_cache_tests: PASS\n";
        return 0;
    } catch (const std::exception& exception) {
        std::cerr << "infra_cache_tests: FAIL: " << exception.what() << '\n';
        return 1;
    }
}
