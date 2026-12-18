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
    ReentrantCache cache(64, 1);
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
        TestValueDestructorsRunOutsideShardLocks(); TestConcurrentAccess();
        std::cout << "infra_cache_tests: PASS\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "infra_cache_tests: FAIL: " << e.what() << '\n';
        return 1;
    }
}
