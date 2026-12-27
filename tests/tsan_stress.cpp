// 无锁跳表并发压力测试：验证并发插入/删除/查找/快照下无数据丢失、Size 一致。
// 作为普通测试由 CMake 构建（infra_tsan_stress）；在 Linux/WSL 下可用 ThreadSanitizer 单独编译验证无数据竞争：
//   g++ -std=c++23 -fsanitize=thread -O1 -g -pthread -I include tests/tsan_stress.cpp
#include "infra/containers/skip_list.hpp"

#include <atomic>
#include <cstdio>
#include <cstddef>
#include <cstdint>
#include <thread>
#include <vector>

int main() {
    setvbuf(stdout, nullptr, _IONBF, 0);
    std::printf("tsan stress start\n");

    // 阶段 1：写线程并发插入+删除（各线程键域不相交），触发回收。
    {
        infra::containers::SkipList<std::uint32_t, std::uint32_t> list;
        std::atomic<bool> failed{false};
        std::vector<std::thread> workers;
        constexpr std::size_t kThreads = 4;
        constexpr std::size_t kIterations = 500;
        for (std::size_t t = 0; t < kThreads; ++t) {
            workers.emplace_back([&, t] {
                for (std::size_t i = 0; i < kIterations; ++i) {
                    const std::uint32_t key =
                        static_cast<std::uint32_t>(t * 1000000 + i);
                    if (!list.Insert(key, key + 1)) failed = true;
                    if (list.Find(key) != key + 1) failed = true;
                    if (!list.Contains(key)) failed = true;
                    if (!list.Erase(key)) failed = true;
                    if (list.Find(key).has_value()) failed = true;
                }
            });
        }
        for (auto& w : workers) w.join();
        if (failed.load() || !list.Empty() || list.Size() != 0) {
            std::printf("phase1 FAILED failed=%d size=%zu\n",
                        failed.load(), list.Size());
            return 1;
        }
        std::printf("phase1 ok\n");
    }

    // 阶段 2：写线程并发插入，读线程并发查找+快照。
    {
        infra::containers::SkipList<std::uint32_t, std::uint32_t> list;
        std::atomic<bool> failed{false};
        std::atomic<bool> stop{false};
        constexpr std::size_t kWriters = 4;
        constexpr std::size_t kReaders = 2;
        constexpr std::size_t kPerWriter = 500;

        std::vector<std::uint32_t> read_keys;
        for (std::uint32_t i = 0; i < 256; ++i) {
            read_keys.push_back(i + 500000);
            if (!list.Insert(read_keys.back(), read_keys.back())) {
                std::printf("phase2 preload failed\n");
                return 1;
            }
        }

        std::vector<std::thread> readers;
        for (std::size_t r = 0; r < kReaders; ++r) {
            readers.emplace_back([&, r] {
                std::uint64_t sink = 0;
                while (!stop.load(std::memory_order_acquire)) {
                    for (std::size_t i = 0; i < 32; ++i) {
                        const std::uint32_t key =
                            read_keys[(i * 37u + r * 101u) % read_keys.size()];
                        if (!list.Contains(key)) failed = true;
                        sink += list.Find(key).value_or(0);
                    }
                    (void)list.Snapshot();
                }
                (void)sink;
            });
        }

        std::vector<std::thread> writers;
        for (std::size_t w = 0; w < kWriters; ++w) {
            writers.emplace_back([&, w] {
                for (std::size_t i = 0; i < kPerWriter; ++i) {
                    const std::uint32_t key =
                        static_cast<std::uint32_t>(w * 100000 + i);
                    if (!list.Insert(key, key)) failed = true;
                }
            });
        }
        for (auto& w : writers) w.join();
        stop.store(true, std::memory_order_release);
        for (auto& r : readers) r.join();

        if (failed.load() ||
            list.Size() != read_keys.size() + kWriters * kPerWriter) {
            std::printf("phase2 FAILED failed=%d size=%zu expected=%zu\n",
                        failed.load(), list.Size(),
                        read_keys.size() + kWriters * kPerWriter);
            return 1;
        }
        std::printf("phase2 ok\n");
    }

    // 阶段 3：并发插入 + 原子 Clear，验证无孤儿节点、Size 与快照一致。
    {
        infra::containers::SkipList<std::uint32_t, std::uint32_t> list;
        std::atomic<bool> failed{false};
        std::vector<std::thread> inserters;
        for (std::size_t t = 0; t < 4; ++t) {
            inserters.emplace_back([&, t] {
                for (std::size_t i = 0; i < 300; ++i) {
                    const std::uint32_t key =
                        static_cast<std::uint32_t>(t * 100000 + i);
                    (void)list.Insert(key, key);
                }
            });
        }
        std::thread clearer([&] {
            for (int i = 0; i < 5; ++i) list.Clear();
        });
        for (auto& w : inserters) w.join();
        clearer.join();

        const auto snapshot = list.Snapshot();
        if (snapshot.size() != list.Size()) {
            std::printf("phase3 FAILED size=%zu snapshot=%zu\n", list.Size(),
                        snapshot.size());
            return 1;
        }
        for (std::size_t i = 1; i < snapshot.size(); ++i) {
            if (!(snapshot[i - 1].first < snapshot[i].first)) {
                std::printf("phase3 FAILED unsorted\n");
                return 1;
            }
        }
        for (const auto& [key, value] : snapshot) {
            if (value != key) {
                std::printf("phase3 FAILED value mismatch\n");
                return 1;
            }
        }
        std::printf("phase3 ok\n");
    }

    std::printf("tsan stress PASS\n");
    return 0;
}
