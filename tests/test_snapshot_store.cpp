#include "infra/concurrency/snapshot_store.hpp"
#include "test_support.hpp"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {
void TestPinnedSnapshotSurvivesPublication() {
    using Value = std::shared_ptr<const std::string>;
    auto initial = std::make_shared<const std::string>("first");
    std::weak_ptr<const std::string> old_value = initial;
    infra::concurrency::SnapshotStore<Value> store(initial);
    initial.reset();

    {
        auto old_snapshot = store.Read();
        INFRA_CHECK(old_snapshot.Version() == 1);
        INFRA_CHECK(**old_snapshot == "first");

        auto next = std::make_shared<const std::string>("second");
        auto published = store.Publish(next);
        INFRA_CHECK(published && *published == 2);
        next.reset();

        auto current = store.Read();
        INFRA_CHECK(current.Version() == 2);
        INFRA_CHECK(**current == "second");
        INFRA_CHECK(**old_snapshot == "first");
        INFRA_CHECK(!old_value.expired());
    }
    INFRA_CHECK(old_value.expired());
}

void TestConcurrentReadersAndSingleWriter() {
    infra::concurrency::SnapshotStore<std::uint64_t> store(0);
    std::atomic<bool> stop{false};
    std::atomic<bool> failed{false};
    std::vector<std::jthread> readers;
    readers.reserve(4);

    for (std::size_t i = 0; i < 4; ++i) {
        readers.emplace_back([&] {
            std::uint64_t last_version = 0;
            while (!stop.load(std::memory_order_acquire)) {
                const auto snapshot = store.Read();
                if (snapshot.Version() < last_version ||
                    snapshot.Version() != snapshot.Value() + 1) {
                    failed.store(true, std::memory_order_relaxed);
                }
                last_version = snapshot.Version();
            }
        });
    }

    for (std::uint64_t value = 1; value <= 10000; ++value) {
        auto published = store.Publish(value);
        INFRA_CHECK(published && *published == value + 1);
    }
    stop.store(true, std::memory_order_release);
    readers.clear();

    INFRA_CHECK(!failed.load(std::memory_order_relaxed));
    const auto final = store.Read();
    INFRA_CHECK(final.Version() == 10001);
    INFRA_CHECK(final.Value() == 10000);
}

void TestConcurrentWritersDoNotLoseVersions() {
    infra::concurrency::SnapshotStore<std::uint64_t> store(0);
    constexpr std::size_t writers_count = 4;
    constexpr std::size_t writes_per_thread = 1000;
    std::mutex versions_mutex;
    std::vector<std::uint64_t> versions;
    versions.reserve(writers_count * writes_per_thread);
    std::atomic<bool> failed{false};
    std::vector<std::thread> writers;

    for (std::size_t writer = 0; writer < writers_count; ++writer) {
        writers.emplace_back([&, writer] {
            std::vector<std::uint64_t> local;
            local.reserve(writes_per_thread);
            for (std::size_t i = 0; i < writes_per_thread; ++i) {
                auto result = store.Publish(
                    static_cast<std::uint64_t>(writer * writes_per_thread + i + 1));
                if (!result) {
                    failed.store(true, std::memory_order_relaxed);
                    break;
                }
                local.push_back(*result);
            }
            std::lock_guard lock(versions_mutex);
            versions.insert(versions.end(), local.begin(), local.end());
        });
    }
    for (auto& writer : writers) writer.join();

    std::sort(versions.begin(), versions.end());
    INFRA_CHECK(!failed.load(std::memory_order_relaxed));
    INFRA_CHECK(versions.size() == writers_count * writes_per_thread);
    for (std::size_t i = 0; i < versions.size(); ++i)
        INFRA_CHECK(versions[i] == i + 2);
    INFRA_CHECK(store.CurrentVersion() == writers_count * writes_per_thread + 1);
}
} // namespace

int main() {
    try {
        TestPinnedSnapshotSurvivesPublication();
        TestConcurrentReadersAndSingleWriter();
        TestConcurrentWritersDoNotLoseVersions();
        std::cout << "infra_snapshot_tests: PASS\n";
        return 0;
    } catch (const std::exception& exception) {
        std::cerr << "infra_snapshot_tests: FAIL: " << exception.what() << '\n';
        return 1;
    }
}
