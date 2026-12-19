#include "infra/cache/sharded_lru_cache.hpp"
#include "test_support.hpp"
#include <atomic>
#include <functional>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {
using Cache = infra::cache::ShardedLRUCache<std::string, std::string>;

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
void TestReplaceAndReject() {
    Cache c(32, 1);
    INFRA_CHECK(c.Insert("same", Value("old"), 12));
    INFRA_CHECK(c.Insert("same", Value("new"), 20));
    INFRA_CHECK(*c.Lookup("same") == "new");
    INFRA_CHECK(c.Size() == 1 && c.TotalCharge() == 20);
    INFRA_CHECK(!c.Insert("large", Value("x"), 33));
    INFRA_CHECK(!c.Insert("null", {}, 1));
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
        TestLru(); TestReplaceAndReject(); TestEraseLifetimeAndClear();
        TestValueDestructorsRunOutsideShardLocks();
        TestInsertFailureDoesNotEvictOrReplace();
        TestConcurrentAccess();
        std::cout << "infra_cache_tests: PASS\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "infra_cache_tests: FAIL: " << e.what() << '\n';
        return 1;
    }
}
