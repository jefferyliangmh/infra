#include <atomic>
#include <cassert>
#include <cstddef>
#include <memory_resource>
#include <string>
#include <thread>
#include <vector>

#include "infra/containers/skip_list.hpp"

int main() {
    infra::containers::SkipList<int, std::string> list;
    assert(list.Empty());
    assert(list.Insert(4, "four"));
    assert(list.Insert(1, "one"));
    assert(list.Insert(9, "nine"));
    assert(!list.Insert(4, "duplicate"));
    assert(list.Size() == 3);
    assert(list.Find(4) == std::optional<std::string>{"four"});
    assert(!list.Find(7));

    const auto ordered = list.Snapshot();
    assert(ordered.size() == 3);
    assert(ordered[0].first == 1 && ordered[1].first == 4 &&
           ordered[2].first == 9);

    assert(list.Erase(4));
    assert(!list.Erase(4));
    assert(!list.Find(4));
    assert(list.Size() == 2);
    list.Clear();
    assert(list.Empty());

    // A caller-supplied memory resource is used for node storage.
    std::byte arena[4096];
    std::pmr::monotonic_buffer_resource resource(arena, sizeof(arena));
    {
        infra::containers::SkipList<int, int, std::less<int>, 8> custom(&resource);
        for (int i = 0; i < 50; ++i) assert(custom.Insert(i, i * 10));
        assert(custom.Find(27) == 270);
        assert(custom.Snapshot().size() == 50);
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
    assert(!failed.load());
    assert(concurrent.Size() == 2000);
    for (int i = 0; i < 2000; i += 2) assert(concurrent.Erase(i));
    assert(concurrent.Size() == 1000);
}
