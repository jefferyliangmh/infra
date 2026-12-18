#include <atomic>
#include <cstddef>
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
        std::cout << "infra_containers_tests: PASS\n";
        return 0;
    } catch (const std::exception& exception) {
        std::cerr << "infra_containers_tests: FAIL: " << exception.what() << '\n';
        return 1;
    }
}
