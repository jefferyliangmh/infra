#include "infra/concurrency/thread_pool.hpp"
#include "infra/core/buffer.hpp"
#include "infra/memory/arena.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <iostream>
#include <latch>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <vector>

namespace {

void Check(bool condition, std::string_view expression) {
    if (!condition) {
        throw std::runtime_error(std::string("check failed: ") + std::string(expression));
    }
}
#define CHECK(expression) Check(static_cast<bool>(expression), #expression)

struct SmallObject final {
    explicit SmallObject(int initial) : value(initial) {}
    int value{};
};
static_assert(std::is_trivially_destructible_v<SmallObject>);

void TestCore() {
    infra::Result<int> successful{42};
    CHECK(successful.has_value());
    CHECK(*successful == 42);

    infra::Result<int> failed{infra::Fail(infra::Errc::invalid_argument, "bad input")};
    CHECK(!failed.has_value());
    CHECK(failed.error().code == infra::Errc::invalid_argument);
    CHECK(failed.error().ToString() == "bad input");

    const std::string text = "infra";
    const infra::ByteView bytes = infra::AsBytes(text);
    CHECK(bytes.size() == text.size());
    CHECK(infra::AsStringView(bytes) == text);
    CHECK(infra::AsStringView({}).empty());

    infra::Buffer buffer;
    buffer.Resize(3);
    buffer.mutable_view()[0] = std::byte{0x11};
    buffer.mutable_view()[1] = std::byte{0x22};
    buffer.mutable_view()[2] = std::byte{0x33};
    CHECK(buffer.size() == 3);
    CHECK(buffer.view()[1] == std::byte{0x22});
    buffer.Clear();
    CHECK(buffer.empty());
}

void TestArena() {
    infra::Arena arena(128);
    auto first = arena.Allocate(24, 64);
    CHECK(first.has_value());
    CHECK(reinterpret_cast<std::uintptr_t>(first->data()) % 64 == 0);

    auto second = arena.Allocate(512, 128);
    CHECK(second.has_value());
    CHECK(reinterpret_cast<std::uintptr_t>(second->data()) % 128 == 0);
    CHECK(arena.BlockCount() >= 2);
    CHECK(arena.BytesReserved() >= 536);

    auto invalid = arena.Allocate(8, 3);
    CHECK(!invalid.has_value());
    CHECK(invalid.error().code == infra::Errc::invalid_alignment);

    auto object = arena.Create<SmallObject>(17);
    CHECK(object.has_value());
    CHECK((*object)->value == 17);

    arena.Reset();
    CHECK(arena.BlockCount() == 0);
    CHECK(arena.BytesReserved() == 0);

    auto empty = arena.Allocate(0);
    CHECK(empty.has_value());
    CHECK(empty->empty());
}

void TestThreadPoolDrainAndExceptions() {
    std::atomic<int> count{0};
    std::atomic<int> reported{0};

    infra::ThreadPoolOptions options;
    options.worker_count = 4;
    options.queue_capacity = 32;
    options.error_handler = [&reported](std::exception_ptr exception) {
        try {
            std::rethrow_exception(exception);
        } catch (const std::runtime_error&) {
            reported.fetch_add(1, std::memory_order_relaxed);
        }
    };

    infra::ThreadPool pool(std::move(options));
    for (int index = 0; index < 400; ++index) {
        const auto status = pool.Submit([&count] {
            count.fetch_add(1, std::memory_order_relaxed);
        });
        CHECK(status.has_value());
    }
    CHECK(pool.Submit([] { throw std::runtime_error("expected task failure"); }).has_value());

    CHECK(pool.Shutdown().has_value());
    CHECK(count.load(std::memory_order_relaxed) == 400);
    CHECK(pool.Completed() == 400);
    CHECK(pool.Failed() == 1);
    CHECK(reported.load(std::memory_order_relaxed) == 1);
    CHECK(pool.Queued() == 0);
}

void TestThreadPoolBoundedQueue() {
    std::latch task_started{1};
    std::latch release_task{1};

    infra::ThreadPoolOptions options;
    options.worker_count = 1;
    options.queue_capacity = 1;
    infra::ThreadPool pool(options);

    CHECK(pool.Submit([&] {
        task_started.count_down();
        release_task.wait();
    }).has_value());
    task_started.wait();

    CHECK(pool.TrySubmit([] {}).has_value());
    const auto full = pool.TrySubmit([] {});
    CHECK(!full.has_value());
    CHECK(full.error().code == infra::Errc::queue_full);

    release_task.count_down();
    CHECK(pool.Shutdown().has_value());
    CHECK(pool.Completed() == 2);
}

void TestConcurrentSubmitters() {
    constexpr int producer_count = 4;
    constexpr int tasks_per_producer = 250;
    std::atomic<int> count{0};
    std::atomic<int> failed_submissions{0};

    infra::ThreadPoolOptions options;
    options.worker_count = 4;
    options.queue_capacity = 16;
    infra::ThreadPool pool(options);

    std::vector<std::thread> producers;
    producers.reserve(producer_count);
    for (int producer = 0; producer < producer_count; ++producer) {
        producers.emplace_back([&pool, &count, &failed_submissions] {
            for (int task = 0; task < tasks_per_producer; ++task) {
                const auto status = pool.Submit([&count] {
                    count.fetch_add(1, std::memory_order_relaxed);
                });
                if (!status) failed_submissions.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }
    for (auto& producer : producers) producer.join();

    CHECK(pool.Shutdown().has_value());
    CHECK(failed_submissions.load(std::memory_order_relaxed) == 0);
    CHECK(count.load(std::memory_order_relaxed) == producer_count * tasks_per_producer);
    CHECK(pool.Completed() == producer_count * tasks_per_producer);
}

} // namespace

int main() {
    try {
        TestCore();
        TestArena();
        TestThreadPoolDrainAndExceptions();
        TestThreadPoolBoundedQueue();
        TestConcurrentSubmitters();
        std::cout << "infra_tests: PASS\n";
        return 0;
    } catch (const std::exception& exception) {
        std::cerr << "infra_tests: FAIL: " << exception.what() << '\n';
        return 1;
    }
}
