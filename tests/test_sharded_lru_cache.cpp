#include "infra/cache/sharded_lru_cache.hpp"
#include "test_support.hpp"
#include <atomic>
#include <functional>
#include <iostream>
#include <memory>
#include <string>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

namespace {
using Cache = infra::cache::ShardedLRUCache<std::string, std::string>;

struct PerInstanceSeedHash final {
    inline static std::atomic<std::size_t> next_seed{0};
    std::size_t seed{next_seed.fetch_add(1, std::memory_order_relaxed)};

    std::size_t operator()(int key) const noexcept {
        return static_cast<std::size_t>(key) + seed;
    }
};

struct CopyFaultKey final {
    explicit CopyFaultKey(int input) noexcept : value(input) {}
    CopyFaultKey(const CopyFaultKey& other) : value(other.value) {
        if (copies_before_throw == 0) {
            throw std::runtime_error("injected key copy failure");
        }
        if (copies_before_throw > 0) --copies_before_throw;
    }
    CopyFaultKey(CopyFaultKey&&) noexcept = default;
    CopyFaultKey& operator=(const CopyFaultKey&) = default;
    CopyFaultKey& operator=(CopyFaultKey&&) noexcept = default;

    friend bool operator==(const CopyFaultKey&, const CopyFaultKey&) = default;

    int value;
    inline static int copies_before_throw{-1};
};

struct CopyFaultKeyHash final {
    std::size_t operator()(const CopyFaultKey& key) const noexcept {
        return std::hash<int>{}(key.value);
    }
};
std::shared_ptr<const std::string> Value(std::string v) {
    return std::make_shared<const std::string>(std::move(v));
}
void TestLru() {
    Cache c(64, 1);
    INFRA_CHECK(c.Insert("a", Value("A"), 16));
    INFRA_CHECK(c.Insert("b", Value("B"), 16));
    INFRA_CHECK(c.Insert("c", Value("C"), 16));
    INFRA_CHECK(c.Insert("d", Value("D"), 16));
    INFRA_CHECK(*c.Lookup("a") == "A");
    INFRA_CHECK(c.Insert("e", Value("E"), 16));
    INFRA_CHECK(!c.Lookup("b"));
    INFRA_CHECK(*c.Lookup("a") == "A");
    INFRA_CHECK(c.Size() == 4 && c.TotalCharge() == 64);
}
void TestShardSelectionUsesStableHashInstance() {
    using SaltedCache = infra::cache::ShardedLRUCache<int, std::string, PerInstanceSeedHash>;
    PerInstanceSeedHash::next_seed.store(0, std::memory_order_relaxed);
    SaltedCache cache(64, 2);

    INFRA_CHECK(cache.Insert(7, Value("first"), 1));
    INFRA_CHECK(cache.Lookup(7) != nullptr);
    INFRA_CHECK(cache.Insert(7, Value("replacement"), 1));
    INFRA_CHECK(cache.Size() == 1);
    const auto value = cache.Lookup(7);
    INFRA_CHECK(value && *value == "replacement");
}

void TestRehashKeepsEvictionIteratorsValid() {
    Cache cache(32, 1);

    // 超过多个 unordered_map load-factor 阈值，确保插入过程中发生多次 rehash。
    for (int i = 0; i < 32; ++i) {
        const auto key = "rehash-" + std::to_string(i);
        INFRA_CHECK(cache.Insert(key, Value(key), 1));
    }
    INFRA_CHECK(cache.Size() == 32);

    // 继续插入并反复触发 LRU 淘汰；每次都要通过 Entry 保存的 map iterator 删除。
    for (int i = 32; i < 96; ++i) {
        const auto key = "rehash-" + std::to_string(i);
        INFRA_CHECK(cache.Insert(key, Value(key), 1));
        INFRA_CHECK(cache.Size() == 32);
        INFRA_CHECK(cache.TotalCharge() == 32);
    }

    for (int i = 0; i < 64; ++i)
        INFRA_CHECK(!cache.Lookup("rehash-" + std::to_string(i)));
    for (int i = 64; i < 96; ++i) {
        const auto key = "rehash-" + std::to_string(i);
        const auto value = cache.Lookup(key);
        INFRA_CHECK(value && *value == key);
    }
}

void TestReplaceAndReject() {
    Cache c(32, 1);
    INFRA_CHECK(c.Insert("same", Value("old"), 12));
    INFRA_CHECK(c.Insert("same", Value("new"), 20));
    INFRA_CHECK(*c.Lookup("same") == "new");
    INFRA_CHECK(c.Size() == 1 && c.TotalCharge() == 20);
    INFRA_CHECK(!c.Insert("large", Value("x"), 33));
    INFRA_CHECK(!c.Insert("null", {}, 1));

    // The replacement target starts at the LRU tail. It must be excluded from
    // the eviction-count preflight because replacement moves it to MRU before eviction.
    Cache tail_replacement(32, 1);
    INFRA_CHECK(tail_replacement.Insert("a", Value("old-a"), 8));
    INFRA_CHECK(tail_replacement.Insert("b", Value("b"), 8));
    INFRA_CHECK(tail_replacement.Insert("c", Value("c"), 8));
    INFRA_CHECK(tail_replacement.Insert("d", Value("d"), 8));
    INFRA_CHECK(tail_replacement.Insert("a", Value("new-a"), 24));
    INFRA_CHECK(tail_replacement.Size() == 2);
    INFRA_CHECK(tail_replacement.TotalCharge() == 32);
    INFRA_CHECK(!tail_replacement.Lookup("b"));
    INFRA_CHECK(!tail_replacement.Lookup("c"));
    INFRA_CHECK(tail_replacement.Lookup("d") &&
                *tail_replacement.Lookup("d") == "d");
    INFRA_CHECK(tail_replacement.Lookup("a") &&
                *tail_replacement.Lookup("a") == "new-a");
}
void TestEraseLifetimeAndClear() {
    Cache c(64, 2);
    auto v = Value("held");
    std::weak_ptr<const std::string> weak = v;
    INFRA_CHECK(c.Insert("key", v, 8));
    auto handle = c.Lookup("key");
    v.reset();
    INFRA_CHECK(c.Erase("key"));
    INFRA_CHECK(!c.Lookup("key") && !weak.expired() && *handle == "held");
    handle.reset();
    INFRA_CHECK(weak.expired());
    INFRA_CHECK(c.Insert("x", Value("x"), 8));
    c.Clear();
    INFRA_CHECK(c.Size() == 0 && c.TotalCharge() == 0);
}

struct ReentrantValue final {
    explicit ReentrantValue(std::function<void()> callback)
        : on_destroy(std::move(callback)) {}
    ~ReentrantValue() {
        if (on_destroy) on_destroy();
    }
    std::function<void()> on_destroy;
};

void TestValueDestructorsRunOutsideShardLocks() {
    using ReentrantCache = infra::cache::ShardedLRUCache<int, ReentrantValue>;
    ReentrantCache cache(64, 4);
    std::atomic<int> callbacks{0};
    auto make_value = [&] {
        return std::make_shared<const ReentrantValue>([&] {
            (void)cache.Size();
            callbacks.fetch_add(1, std::memory_order_relaxed);
        });
    };

    auto erased = make_value();
    INFRA_CHECK(cache.Insert(1, erased, 8));
    erased.reset();
    INFRA_CHECK(cache.Erase(1));

    auto cleared = make_value();
    INFRA_CHECK(cache.Insert(2, cleared, 8));
    cleared.reset();
    cache.Clear();

    auto replaced_old = make_value();
    INFRA_CHECK(cache.Insert(3, replaced_old, 8));
    replaced_old.reset();
    INFRA_CHECK(cache.Insert(3, make_value(), 8));
    cache.Clear();

    INFRA_CHECK(callbacks.load(std::memory_order_relaxed) == 4);
}
void TestInsertFailureDoesNotEvictOrReplace() {
    using FaultCache =
        infra::cache::ShardedLRUCache<CopyFaultKey, int, CopyFaultKeyHash>;
    FaultCache cache(8, 1);
    const CopyFaultKey existing_key{1};
    const CopyFaultKey new_key{2};
    INFRA_CHECK(cache.Insert(
        existing_key, std::make_shared<const int>(101), 8));

    // The staged LRU key copy succeeds; the subsequent unordered_map key copy
    // fails. Existing contents must remain intact because eviction is not yet
    // part of the insertion commit.
    CopyFaultKey::copies_before_throw = 1;
    bool threw = false;
    try {
        (void)cache.Insert(new_key, std::make_shared<const int>(202), 8);
    } catch (const std::runtime_error&) {
        threw = true;
    }
    CopyFaultKey::copies_before_throw = -1;

    INFRA_CHECK(threw);
    const auto existing = cache.Lookup(existing_key);
    INFRA_CHECK(existing && *existing == 101);
    INFRA_CHECK(!cache.Lookup(new_key));
    INFRA_CHECK(cache.Size() == 1);
    INFRA_CHECK(cache.TotalCharge() == 8);
}


struct ThrowingHash final {
    inline static std::atomic<int> calls_before_throw{-1};
    std::size_t operator()(int) const {
        int remaining = calls_before_throw.load(std::memory_order_relaxed);
        while (remaining >= 0) {
            if (remaining == 0) throw std::runtime_error("injected hash failure");
            if (calls_before_throw.compare_exchange_weak(
                    remaining, remaining - 1, std::memory_order_relaxed)) break;
        }
        return 0;
    }
};
struct ThrowingEqual final {
    inline static std::atomic<bool> throw_now{false};
    bool operator()(int lhs, int rhs) const {
        if (throw_now.load(std::memory_order_relaxed))
            throw std::runtime_error("injected equality failure");
        return lhs == rhs;
    }
};
struct StressValue final { int key; int generation; };

void TestHashAndEqualFailuresAreAtomic() {
    using FaultCache =
        infra::cache::ShardedLRUCache<int, int, ThrowingHash, ThrowingEqual>;
    FaultCache hash_cache(8, 1);
    INFRA_CHECK(hash_cache.Insert(1, std::make_shared<const int>(101), 8));
    // Shard selection consumes the first hash call; map lookup throws on the
    // second one, before insertion/eviction begins.
    ThrowingHash::calls_before_throw.store(1, std::memory_order_relaxed);
    bool hash_threw = false;
    try {
        (void)hash_cache.Insert(2, std::make_shared<const int>(202), 8);
    } catch (const std::runtime_error&) { hash_threw = true; }
    ThrowingHash::calls_before_throw.store(-1, std::memory_order_relaxed);
    INFRA_CHECK(hash_threw);
    INFRA_CHECK(hash_cache.Size() == 1 && hash_cache.TotalCharge() == 8);
    const auto original = hash_cache.Lookup(1);
    INFRA_CHECK(original && *original == 101);
    INFRA_CHECK(!hash_cache.Lookup(2));

    FaultCache equal_cache(8, 1);
    INFRA_CHECK(equal_cache.Insert(1, std::make_shared<const int>(111), 8));
    ThrowingEqual::throw_now.store(true, std::memory_order_relaxed);
    bool equal_threw = false;
    try {
        (void)equal_cache.Insert(2, std::make_shared<const int>(222), 8);
    } catch (const std::runtime_error&) { equal_threw = true; }
    ThrowingEqual::throw_now.store(false, std::memory_order_relaxed);
    INFRA_CHECK(equal_threw);
    INFRA_CHECK(equal_cache.Size() == 1 && equal_cache.TotalCharge() == 8);
    const auto still_present = equal_cache.Lookup(1);
    INFRA_CHECK(still_present && *still_present == 111);
}

void TestSameKeyRacesWithClear() {
    using StressCache = infra::cache::ShardedLRUCache<int, StressValue>;
    StressCache cache(128, 1);
    std::atomic<int> failures{0};
    std::vector<std::thread> workers;
    for (int thread_id = 0; thread_id < 6; ++thread_id) {
        workers.emplace_back([&, thread_id] {
            for (int i = 0; i < 1200; ++i) {
                const int key = i % 8;
                auto value = std::make_shared<const StressValue>(
                    StressValue{key, thread_id * 1200 + i});
                if (!cache.Insert(key, std::move(value), sizeof(StressValue))) {
                    failures.fetch_add(1, std::memory_order_relaxed);
                    continue;
                }
                const auto found = cache.Lookup(key);
                if (found && found->key != key)
                    failures.fetch_add(1, std::memory_order_relaxed);
                if ((i % 3) == 0) (void)cache.Erase(key);
                if ((i % 97) == 0) cache.Clear();
                if (cache.Size() > 8 || cache.TotalCharge() > 128)
                    failures.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }
    for (auto& worker : workers) worker.join();
    cache.Clear();
    INFRA_CHECK(failures.load(std::memory_order_relaxed) == 0);
    INFRA_CHECK(cache.Size() == 0 && cache.TotalCharge() == 0);
}

void TestConcurrentAccess() {
    infra::cache::ShardedLRUCache<int, int> c(1'000'000, 16);
    constexpr int nthreads = 8, nkeys = 1000;
    std::atomic<int> failures{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < nthreads; ++t) threads.emplace_back([&, t] {
        for (int i = 0; i < nkeys; ++i) {
            const int key = t * nkeys + i;
            auto v = std::make_shared<const int>(key * 2);
            if (!c.Insert(key, v, sizeof(int))) { failures.fetch_add(1); continue; }
            auto got = c.Lookup(key);
            if (!got || *got != key * 2) failures.fetch_add(1);
        }
    });
    for (auto& t : threads) t.join();
    INFRA_CHECK(failures.load() == 0);
    INFRA_CHECK(c.Size() == static_cast<std::size_t>(nthreads * nkeys));
}
}
int main() {
    try {
        TestLru(); TestShardSelectionUsesStableHashInstance();
        TestRehashKeepsEvictionIteratorsValid();
        TestReplaceAndReject(); TestEraseLifetimeAndClear();
        TestValueDestructorsRunOutsideShardLocks();
        TestInsertFailureDoesNotEvictOrReplace();
        TestHashAndEqualFailuresAreAtomic();
        TestSameKeyRacesWithClear();
        TestConcurrentAccess();
        std::cout << "infra_cache_tests: PASS\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "infra_cache_tests: FAIL: " << e.what() << '\n';
        return 1;
    }
}
