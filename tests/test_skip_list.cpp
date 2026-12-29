#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <memory_resource>
#include <new>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "infra/containers/skip_list.hpp"
#include "test_support.hpp"

// 每次分配都失败的资源，用于验证"分配失败不得发布不完整节点"。
class FailingMemoryResource final : public std::pmr::memory_resource {
public:
    void FailNextAllocation() noexcept { fail_next_ = true; }

private:
    void* do_allocate(std::size_t bytes, std::size_t alignment) override {
        if (fail_next_) {
            fail_next_ = false;
            throw std::bad_alloc{};
        }
        return std::pmr::new_delete_resource()->allocate(bytes, alignment);
    }
    void do_deallocate(void* pointer, std::size_t bytes,
                       std::size_t alignment) override {
        std::pmr::new_delete_resource()->deallocate(pointer, bytes, alignment);
    }
    bool do_is_equal(const std::pmr::memory_resource& other) const noexcept override {
        return this == &other;
    }
    bool fail_next_{false};
};

// 按剩余次数抛异常的比较器，用于验证比较器异常不破坏结构。
struct ThrowingCompare final {
    std::shared_ptr<std::atomic<int>> calls_before_throw;

    bool operator()(int lhs, int rhs) const {
        int remaining = calls_before_throw->load(std::memory_order_relaxed);
        while (remaining >= 0) {
            if (remaining == 0)
                throw std::runtime_error("injected SkipList comparator failure");
            if (calls_before_throw->compare_exchange_weak(
                    remaining, remaining - 1, std::memory_order_relaxed)) break;
        }
        return lhs < rhs;
    }
};

// 析构时回调的值类型：验证 Erase/Clear 回收的析构逻辑在容器锁外执行，可安全重入。
struct ReentrantValue final {
    explicit ReentrantValue(std::function<void()> callback)
        : on_destroy(std::make_shared<std::function<void()>>(std::move(callback))) {}
    ~ReentrantValue() {
        if (on_destroy && on_destroy.use_count() == 1) (*on_destroy)();
    }
    std::shared_ptr<std::function<void()>> on_destroy;
};

// 确定性 LCG，用于模型化随机操作序列。
class Lcg final {
public:
    explicit Lcg(std::uint32_t seed) noexcept : state_(seed) {}
    std::uint32_t Next() noexcept {
        state_ = state_ * 1664525u + 1013904223u;
        return state_;
    }

private:
    std::uint32_t state_;
};

void TestBasicSemantics() {
    infra::containers::SkipList<int, std::string> list;
    INFRA_CHECK(list.Empty());
    INFRA_CHECK(list.Size() == 0);

    INFRA_CHECK(list.Insert(4, "four"));
    INFRA_CHECK(list.Insert(1, "one"));
    INFRA_CHECK(list.Insert(9, "nine"));
    INFRA_CHECK(!list.Insert(4, "duplicate"));
    INFRA_CHECK(list.Size() == 3);
    INFRA_CHECK(!list.Empty());

    INFRA_CHECK(list.Find(4) == std::optional<std::string>{"four"});
    INFRA_CHECK(list.Find(1) == std::optional<std::string>{"one"});
    INFRA_CHECK(list.Find(9) == std::optional<std::string>{"nine"});
    INFRA_CHECK(!list.Find(7));
    INFRA_CHECK(list.Contains(4));
    INFRA_CHECK(list.Contains(1));
    INFRA_CHECK(list.Contains(9));
    INFRA_CHECK(!list.Contains(7));

    const auto ordered = list.Snapshot();
    INFRA_CHECK(ordered.size() == 3);
    INFRA_CHECK(ordered[0].first == 1 && ordered[1].first == 4 &&
                ordered[2].first == 9);

    INFRA_CHECK(list.Erase(4));
    INFRA_CHECK(!list.Erase(4));
    INFRA_CHECK(!list.Find(4));
    INFRA_CHECK(!list.Contains(4));
    INFRA_CHECK(list.Size() == 2);
    INFRA_CHECK(list.PendingRetirements() == 0);

    list.Clear();
    INFRA_CHECK(list.Empty());
    INFRA_CHECK(list.Size() == 0);
    INFRA_CHECK(list.Snapshot().empty());
}

// 单线程模型化测试：随机操作序列与 std::map 对照，覆盖插入/删除/查找/清空/快照。
void TestModelAgainstStdMap() {
    infra::containers::SkipList<std::uint32_t, std::uint32_t> list;
    std::map<std::uint32_t, std::uint32_t> model;
    Lcg rng(0x9e3779b9u);

    for (int step = 0; step < 20000; ++step) {
        const std::uint32_t op = rng.Next() % 100;
        const std::uint32_t key = rng.Next() % 512;
        const std::uint32_t value = rng.Next();

        if (op < 45) {
            const bool expected = model.emplace(key, value).second;
            INFRA_CHECK(list.Insert(key, value) == expected);
        } else if (op < 80) {
            const bool expected = model.erase(key) != 0;
            INFRA_CHECK(list.Erase(key) == expected);
        } else if (op < 95) {
            const auto found = list.Find(key);
            const auto expected = model.find(key);
            INFRA_CHECK(found.has_value() == (expected != model.end()));
            if (expected != model.end()) INFRA_CHECK(*found == expected->second);
            INFRA_CHECK(list.Contains(key) == (expected != model.end()));
        } else {
            model.clear();
            list.Clear();
        }

        if ((step % 256) == 0) {
            INFRA_CHECK(list.Size() == model.size());
            const auto snapshot = list.Snapshot();
            INFRA_CHECK(snapshot.size() == model.size());
            auto expected = model.begin();
            for (const auto& [k, v] : snapshot) {
                INFRA_CHECK(expected != model.end());
                INFRA_CHECK(k == expected->first && v == expected->second);
                ++expected;
            }
        }
    }
}

void TestNullResourceRejected() {
    bool rejected = false;
    try {
        infra::containers::SkipList<int, int> invalid(nullptr);
    } catch (const std::invalid_argument&) {
        rejected = true;
    }
    INFRA_CHECK(rejected);
}

void TestAllocationFault() {
    FailingMemoryResource resource;
    infra::containers::SkipList<int, int> list(&resource);
    resource.FailNextAllocation();
    bool failed = false;
    try {
        (void)list.Insert(7, 70);
    } catch (const std::bad_alloc&) {
        failed = true;
    }
    INFRA_CHECK(failed);
    INFRA_CHECK(list.Empty());
    INFRA_CHECK(list.Insert(7, 70));
    INFRA_CHECK(list.Find(7) == 70);
}

void TestMonotonicResource() {
    std::byte arena[8192];
    std::pmr::monotonic_buffer_resource resource(arena, sizeof(arena));
    {
        infra::containers::SkipList<int, int, std::less<int>, 8> custom(&resource);
        for (int i = 0; i < 50; ++i) INFRA_CHECK(custom.Insert(i, i * 10));
        INFRA_CHECK(custom.Find(27) == 270);
        INFRA_CHECK(custom.Snapshot().size() == 50);
        INFRA_CHECK(custom.Size() == 50);
    }
}

void TestMaxHeightOne() {
    infra::containers::SkipList<int, int, std::less<int>, 1> list;
    INFRA_CHECK(list.Insert(3, 30));
    INFRA_CHECK(list.Insert(1, 10));
    INFRA_CHECK(list.Insert(2, 20));
    INFRA_CHECK(!list.Insert(2, 200));
    INFRA_CHECK(list.Find(1) == 10);
    INFRA_CHECK(list.Contains(2));
    INFRA_CHECK(list.Erase(2));
    const auto snapshot = list.Snapshot();
    INFRA_CHECK(snapshot.size() == 2);
    INFRA_CHECK(snapshot[0].first == 1 && snapshot[1].first == 3);
}

void TestConcurrentInsertFind() {
    infra::containers::SkipList<int, int> list;
    std::atomic<bool> failed{false};
    std::vector<std::thread> workers;
    for (int t = 0; t < 4; ++t) {
        workers.emplace_back([&, t] {
            for (int i = 0; i < 500; ++i) {
                const int key = t * 500 + i;
                if (!list.Insert(key, key + 1)) failed = true;
                if (list.Find(key) != key + 1) failed = true;
            }
        });
    }
    for (auto& worker : workers) worker.join();
    INFRA_CHECK(!failed.load());
    INFRA_CHECK(list.Size() == 2000);
    for (int i = 0; i < 2000; i += 2) INFRA_CHECK(list.Erase(i));
    INFRA_CHECK(list.Size() == 1000);
}

void TestConcurrentInsertErase() {
    // 多线程各自插入并删除唯一键：验证无锁结构在并发修改+回收下最终为空、大小一致。
    infra::containers::SkipList<int, int> list;
    std::atomic<bool> failed{false};
    std::vector<std::thread> workers;
    for (int t = 0; t < 6; ++t) {
        workers.emplace_back([&, t] {
            for (int i = 0; i < 300; ++i) {
                const int key = t * 1000 + i;
                if (!list.Insert(key, key)) failed = true;
                if (!list.Erase(key)) failed = true;
            }
        });
    }
    for (auto& worker : workers) worker.join();
    INFRA_CHECK(!failed.load());
    INFRA_CHECK(list.Empty());
    INFRA_CHECK(list.Size() == 0);
    INFRA_CHECK(list.Snapshot().empty());
}

void TestConcurrentMixedReadWrite() {
    constexpr std::size_t kReaders = 3;
    constexpr std::size_t kPreloaded = 2048;
    constexpr std::size_t kWrites = 2000;
    infra::containers::SkipList<int, int> list;
    for (std::size_t i = 0; i < kPreloaded; ++i) INFRA_CHECK(list.Insert(int(i), int(i)));

    std::atomic<bool> failed{false};
    std::atomic<bool> stop{false};
    std::vector<std::thread> readers;
    for (std::size_t r = 0; r < kReaders; ++r) {
        readers.emplace_back([&, r] {
            std::uint64_t local = 0;
            while (!stop.load(std::memory_order_acquire)) {
                for (std::size_t i = 0; i < 64; ++i) {
                    const int key = int((i * 31u + r * 977u) % kPreloaded);
                    if (!list.Contains(key)) failed = true;
                    local += std::uint64_t(key);
                }
            }
            (void)local;
        });
    }
    for (std::size_t i = 0; i < kWrites; ++i)
        INFRA_CHECK(list.Insert(int(kPreloaded + i), int(i)));
    stop.store(true, std::memory_order_release);
    for (auto& reader : readers) reader.join();

    INFRA_CHECK(!failed.load());
    INFRA_CHECK(list.Size() == kPreloaded + kWrites);
}

void TestComparatorExceptionsPreserveStructure() {
    auto budget = std::make_shared<std::atomic<int>>(-1);
    using FaultList = infra::containers::SkipList<int, int, ThrowingCompare>;
    FaultList list(std::pmr::get_default_resource(), ThrowingCompare{budget});
    INFRA_CHECK(list.Insert(10, 100));
    INFRA_CHECK(list.Insert(20, 200));
    INFRA_CHECK(list.Insert(30, 300));
    const auto expected = list.Snapshot();

    auto expect_throw = [&](auto&& operation) {
        bool threw = false;
        try {
            operation();
        } catch (const std::runtime_error&) {
            threw = true;
        }
        INFRA_CHECK(threw);
        budget->store(-1, std::memory_order_relaxed);
        INFRA_CHECK(list.Size() == expected.size());
        INFRA_CHECK(list.Snapshot() == expected);
    };

    budget->store(0, std::memory_order_relaxed);
    expect_throw([&] { (void)list.Insert(25, 250); });
    budget->store(0, std::memory_order_relaxed);
    expect_throw([&] { (void)list.Erase(20); });
    budget->store(0, std::memory_order_relaxed);
    expect_throw([&] { (void)list.Find(20); });

    // 单层跳表：等价性检查抛异常时不改变结构。
    auto duplicate_budget = std::make_shared<std::atomic<int>>(-1);
    using OneLevelFaultList =
        infra::containers::SkipList<int, int, ThrowingCompare, 1>;
    OneLevelFaultList single(std::pmr::get_default_resource(),
                             ThrowingCompare{duplicate_budget});
    INFRA_CHECK(single.Insert(7, 70));
    duplicate_budget->store(1, std::memory_order_relaxed);
    bool duplicate_threw = false;
    try {
        (void)single.Insert(7, 700);
    } catch (const std::runtime_error&) {
        duplicate_threw = true;
    }
    duplicate_budget->store(-1, std::memory_order_relaxed);
    INFRA_CHECK(duplicate_threw);
    INFRA_CHECK(single.Size() == 1 && single.Find(7) == 70);
}

void TestReentrantDestructor() {
    infra::containers::SkipList<int, ReentrantValue> reentrant;
    std::atomic<int> destructor_calls{0};
    auto value = [&] {
        return ReentrantValue([&] {
            (void)reentrant.Size();
            destructor_calls.fetch_add(1, std::memory_order_relaxed);
        });
    };
    INFRA_CHECK(reentrant.Insert(1, value()));
    INFRA_CHECK(reentrant.Erase(1));
    INFRA_CHECK(destructor_calls.load(std::memory_order_relaxed) == 1);
    INFRA_CHECK(reentrant.Insert(2, value()));
    INFRA_CHECK(reentrant.Insert(3, value()));
    reentrant.Clear();
    INFRA_CHECK(destructor_calls.load(std::memory_order_relaxed) == 3);
    INFRA_CHECK(reentrant.Empty());
}

struct CrossListCompare {
    infra::containers::SkipList<int, int, CrossListCompare>* other = nullptr;
    bool operator()(const int& left, const int& right) const {
        if (other != nullptr) (void)other->Contains(left);
        return left < right;
    }
};

void TestNestedSameTypeListDoesNotTerminate() {
    using List = infra::containers::SkipList<int, int, CrossListCompare>;
    List inner(std::pmr::get_default_resource(), CrossListCompare{});
    CrossListCompare compare;
    compare.other = &inner;
    List outer(std::pmr::get_default_resource(), compare);
    INFRA_CHECK(inner.Insert(1, 1));
    INFRA_CHECK(outer.Insert(0, 0));
    INFRA_CHECK(outer.Insert(2, 2));
    INFRA_CHECK(outer.Contains(2));
    INFRA_CHECK(inner.Find(1) == 1);
}

void TestSynchronizedPoolResource() {
    // 显式线程安全资源：并发插入/删除共享同一个资源应安全且不串行化。
    std::pmr::synchronized_pool_resource resource;
    infra::containers::SkipList<int, int> list(&resource);
    std::atomic<bool> failed{false};
    std::vector<std::thread> workers;
    for (int t = 0; t < 4; ++t) {
        workers.emplace_back([&, t] {
            for (int i = 0; i < 400; ++i) {
                const int key = t * 1000 + i;
                if (!list.Insert(key, key)) failed = true;
                if (!list.Erase(key)) failed = true;
            }
        });
    }
    for (auto& worker : workers) worker.join();
    INFRA_CHECK(!failed.load());
    INFRA_CHECK(list.Empty());
}

void TestCollectGarbage() {
    infra::containers::SkipList<int, int> list;
    for (int i = 0; i < 1000; ++i) INFRA_CHECK(list.Insert(i, i));
    for (int i = 0; i < 1000; ++i) INFRA_CHECK(list.Erase(i));
    INFRA_CHECK(list.Empty());
    INFRA_CHECK(list.PendingRetirements() == 0);
    INFRA_CHECK(list.CollectGarbage() == 0);
}

// 同键并发插入的线性化：多个线程对同一键 Insert，恰好一个成功，其余返回 false（重复键），
// 且最终值必须是某个插入者写入的值——验证"正确接收数据"与"明确回复"之间无不确定行为。
void TestConcurrentSameKeyInsert() {
    for (int round = 0; round < 20; ++round) {
        infra::containers::SkipList<int, int> list;
        constexpr int kKey = 42;
        constexpr int kThreads = 8;
        std::atomic<int> winners{0};
        std::vector<std::thread> workers;
        for (int t = 0; t < kThreads; ++t) {
            workers.emplace_back([&, t] {
                if (list.Insert(kKey, t * 100))
                    winners.fetch_add(1, std::memory_order_relaxed);
            });
        }
        for (auto& worker : workers) worker.join();
        INFRA_CHECK(winners.load(std::memory_order_relaxed) == 1);
        INFRA_CHECK(list.Size() == 1);
        const auto found = list.Find(kKey);
        INFRA_CHECK(found.has_value());
        INFRA_CHECK(*found % 100 == 0 && *found >= 0 && *found <= (kThreads - 1) * 100);
        INFRA_CHECK(list.Erase(kKey));
        INFRA_CHECK(list.Empty());
    }
}

// 同键并发删除的线性化：多个线程对同一键 Erase，恰好一个成功，其余返回 false（键已不存在）。
void TestConcurrentSameKeyErase() {
    for (int round = 0; round < 20; ++round) {
        infra::containers::SkipList<int, int> list;
        constexpr int kKey = 42;
        constexpr int kThreads = 8;
        INFRA_CHECK(list.Insert(kKey, 7));
        std::atomic<int> winners{0};
        std::vector<std::thread> workers;
        for (int t = 0; t < kThreads; ++t) {
            workers.emplace_back([&] {
                if (list.Erase(kKey)) winners.fetch_add(1, std::memory_order_relaxed);
            });
        }
        for (auto& worker : workers) worker.join();
        INFRA_CHECK(winners.load(std::memory_order_relaxed) == 1);
        INFRA_CHECK(list.Empty());
        INFRA_CHECK(list.Size() == 0);
    }
}

// 并发 Clear 与插入竞争：验证原子 Clear 不产生孤儿节点、不丢值、Size 与快照一致。
// 无论最终保留了哪些键，每个可找到键的值必须正确，快照有序且无重复，Size 必须等于快照大小。
void TestConcurrentClearAndInsert() {
    for (int round = 0; round < 20; ++round) {
        infra::containers::SkipList<int, int> list;
        constexpr int kPreloaded = 512;
        for (int i = 0; i < kPreloaded; ++i) INFRA_CHECK(list.Insert(i, i * 10));

        std::atomic<bool> clear_done{false};
        std::vector<std::thread> inserters;
        for (int t = 0; t < 4; ++t) {
            inserters.emplace_back([&, t] {
                for (int i = 0; i < 200; ++i) {
                    const int key = 100000 + t * 1000 + i;
                    (void)list.Insert(key, key * 10);  // 可能被并发 Clear 清除，忽略返回值
                }
            });
        }
        std::thread clearer([&] {
            list.Clear();
            clear_done.store(true, std::memory_order_release);
        });
        for (auto& worker : inserters) worker.join();
        clearer.join();
        INFRA_CHECK(clear_done.load(std::memory_order_acquire));

        const auto snapshot = list.Snapshot();
        INFRA_CHECK(snapshot.size() == list.Size());
        for (std::size_t i = 1; i < snapshot.size(); ++i)
            INFRA_CHECK(snapshot[i - 1].first < snapshot[i].first);
        for (const auto& [key, value] : snapshot) {
            INFRA_CHECK(list.Find(key) == value);
            INFRA_CHECK(value == key * 10);
        }
    }
}

int main() {
    try {
        TestNullResourceRejected();
        TestAllocationFault();
        TestBasicSemantics();
        TestMonotonicResource();
        TestModelAgainstStdMap();
        TestMaxHeightOne();
        TestConcurrentInsertFind();
        TestConcurrentInsertErase();
        TestConcurrentMixedReadWrite();
        TestConcurrentSameKeyInsert();
        TestConcurrentSameKeyErase();
        TestConcurrentClearAndInsert();
        TestComparatorExceptionsPreserveStructure();
        TestReentrantDestructor();
        TestNestedSameTypeListDoesNotTerminate();
        TestSynchronizedPoolResource();
        TestCollectGarbage();
        std::cout << "infra_containers_tests: PASS\n";
        return 0;
    } catch (const std::exception& exception) {
        std::cerr << "infra_containers_tests: FAIL: " << exception.what() << '\n';
        return 1;
    }
}
