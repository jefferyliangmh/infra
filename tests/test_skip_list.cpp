#include <atomic>
#include <chrono>
#include <cstddef>
#include <exception>
#include <functional>
#include <iostream>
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

class OverlapDetectingMemoryResource final : public std::pmr::memory_resource {
private:
    void* do_allocate(std::size_t bytes, std::size_t alignment) override {
        Enter();
        try {
            std::this_thread::sleep_for(std::chrono::microseconds(20));
            auto* result = std::pmr::new_delete_resource()->allocate(bytes, alignment);
            Leave();
            return result;
        } catch (...) {
            Leave();
            throw;
        }
    }

    void do_deallocate(void* pointer, std::size_t bytes,
                       std::size_t alignment) override {
        Enter();
        std::this_thread::sleep_for(std::chrono::microseconds(20));
        std::pmr::new_delete_resource()->deallocate(pointer, bytes, alignment);
        Leave();
    }

    bool do_is_equal(const std::pmr::memory_resource& other) const noexcept override {
        return this == &other;
    }

public:
    [[nodiscard]] int Overlaps() const noexcept {
        return overlaps_.load(std::memory_order_relaxed);
    }

private:
    void Enter() noexcept {
        if (active_.fetch_add(1, std::memory_order_acq_rel) != 0)
            overlaps_.fetch_add(1, std::memory_order_relaxed);
    }
    void Leave() noexcept { active_.fetch_sub(1, std::memory_order_release); }

    std::atomic<int> active_{0};
    std::atomic<int> overlaps_{0};
};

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

struct ReentrantValue final {
    explicit ReentrantValue(std::function<void()> callback)
        : on_destroy(std::make_shared<std::function<void()>>(std::move(callback))) {}
    ~ReentrantValue() {
        // Copies made by Insert's by-value API share one logical payload.
        // Invoke the callback only when the last copy is destroyed.
        if (on_destroy && on_destroy.use_count() == 1) (*on_destroy)();
    }
    std::shared_ptr<std::function<void()>> on_destroy;
};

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

    auto duplicate_budget = std::make_shared<std::atomic<int>>(-1);
    using OneLevelFaultList =
        infra::containers::SkipList<int, int, ThrowingCompare, 1>;
    OneLevelFaultList single(std::pmr::get_default_resource(),
                             ThrowingCompare{duplicate_budget});
    INFRA_CHECK(single.Insert(7, 70));
    // One comparison is made by predecessor search; the next is the
    // equivalence check for the duplicate key.
    duplicate_budget->store(1, std::memory_order_relaxed);
    bool duplicate_threw = false;
    try {
        (void)single.Insert(7, 700);
    } catch (const std::runtime_error&) {
        duplicate_threw = true;
    }
    duplicate_budget->store(-1, std::memory_order_relaxed);
    INFRA_CHECK(duplicate_threw);

    duplicate_budget->store(1, std::memory_order_relaxed);
    bool erase_equivalence_threw = false;
    try {
        (void)single.Erase(7);
    } catch (const std::runtime_error&) {
        erase_equivalence_threw = true;
    }
    duplicate_budget->store(-1, std::memory_order_relaxed);
    INFRA_CHECK(erase_equivalence_threw);
    INFRA_CHECK(single.Size() == 1 && single.Find(7) == 70);
}

void TestMaxHeightOne() {
    infra::containers::SkipList<int, int, std::less<int>, 1> list;
    INFRA_CHECK(list.Insert(3, 30));
    INFRA_CHECK(list.Insert(1, 10));
    INFRA_CHECK(list.Insert(2, 20));
    INFRA_CHECK(!list.Insert(2, 200));
    INFRA_CHECK(list.Find(1) == 10);
    INFRA_CHECK(list.Erase(2));
    const auto snapshot = list.Snapshot();
    INFRA_CHECK(snapshot.size() == 2);
    INFRA_CHECK(snapshot[0].first == 1 && snapshot[1].first == 3);
}

void TestMemoryResourceCallsAreSerialized() {
    OverlapDetectingMemoryResource resource;
    infra::containers::SkipList<int, int> list(&resource);
    std::vector<std::thread> workers;
    for (int t = 0; t < 6; ++t) {
        workers.emplace_back([&, t] {
            for (int i = 0; i < 300; ++i) {
                const int key = t * 1000 + i;
                if (!list.Insert(key, key)) std::terminate();
                if (!list.Erase(key)) std::terminate();
            }
        });
    }
    for (auto& worker : workers) worker.join();
    INFRA_CHECK(list.Empty());
    INFRA_CHECK(resource.Overlaps() == 0);
}

int main() {
    try {
        bool rejected_null_resource = false;
        try {
            infra::containers::SkipList<int, int> invalid(nullptr);
        } catch (const std::invalid_argument&) {
            rejected_null_resource = true;
        }
        INFRA_CHECK(rejected_null_resource);

        // A failing caller-supplied allocator must not publish a partial node.
        FailingMemoryResource failing_resource;
        infra::containers::SkipList<int, int> allocation_faults(&failing_resource);
        failing_resource.FailNextAllocation();
        bool allocation_failed = false;
        try {
            (void)allocation_faults.Insert(7, 70);
        } catch (const std::bad_alloc&) {
            allocation_failed = true;
        }
        INFRA_CHECK(allocation_failed);
        INFRA_CHECK(allocation_faults.Empty());
        INFRA_CHECK(allocation_faults.Insert(7, 70));
        INFRA_CHECK(allocation_faults.Find(7) == 70);

        infra::containers::SkipList<int, std::string> list;
        INFRA_CHECK(list.Empty());
        INFRA_CHECK(list.Insert(4, "four"));
        INFRA_CHECK(list.Insert(1, "one"));
        INFRA_CHECK(list.Insert(9, "nine"));
        INFRA_CHECK(!list.Insert(4, "duplicate"));
        INFRA_CHECK(list.Size() == 3);
        INFRA_CHECK(list.Find(4) == std::optional<std::string>{"four"});
        INFRA_CHECK(!list.Find(7));

        const auto ordered = list.Snapshot();
        INFRA_CHECK(ordered.size() == 3);
        INFRA_CHECK(ordered[0].first == 1 && ordered[1].first == 4 &&
                    ordered[2].first == 9);

        INFRA_CHECK(list.Erase(4));
        INFRA_CHECK(!list.Erase(4));
        INFRA_CHECK(!list.Find(4));
        INFRA_CHECK(list.Size() == 2);
        list.Clear();
        INFRA_CHECK(list.Empty());

        // A caller-supplied memory resource is used for node storage.
        std::byte arena[4096];
        std::pmr::monotonic_buffer_resource resource(arena, sizeof(arena));
        {
            infra::containers::SkipList<int, int, std::less<int>, 8> custom(&resource);
            for (int i = 0; i < 50; ++i) INFRA_CHECK(custom.Insert(i, i * 10));
            INFRA_CHECK(custom.Find(27) == 270);
            INFRA_CHECK(custom.Snapshot().size() == 50);
        }

        // Concurrent insert/find/erase are serialized safely by the container.
        infra::containers::SkipList<int, int> concurrent;
        std::atomic<bool> failed{false};
        std::vector<std::jthread> workers;
        for (int t = 0; t < 4; ++t) {
            workers.emplace_back([&, t] {
                for (int i = 0; i < 500; ++i) {
                    const int key = t * 500 + i;
                    if (!concurrent.Insert(key, key + 1)) failed = true;
                    if (concurrent.Find(key) != key + 1) failed = true;
                }
            });
        }
        workers.clear();
        INFRA_CHECK(!failed.load());
        INFRA_CHECK(concurrent.Size() == 2000);
        for (int i = 0; i < 2000; i += 2) INFRA_CHECK(concurrent.Erase(i));
        INFRA_CHECK(concurrent.Size() == 1000);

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
        INFRA_CHECK(reentrant.Insert(2, value()));
        INFRA_CHECK(reentrant.Insert(3, value()));
        reentrant.Clear();
        INFRA_CHECK(destructor_calls.load(std::memory_order_relaxed) == 3);
        TestComparatorExceptionsPreserveStructure();
        TestMaxHeightOne();
        TestMemoryResourceCallsAreSerialized();
        std::cout << "infra_containers_tests: PASS\n";
        return 0;
    } catch (const std::exception& exception) {
        std::cerr << "infra_containers_tests: FAIL: " << exception.what() << '\n';
        return 1;
    }
}
