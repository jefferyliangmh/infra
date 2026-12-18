#include "infra/concurrency/thread_pool.hpp"
#include "infra/core/buffer.hpp"
#include "infra/memory/arena.hpp"
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <iostream>
#include <latch>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <vector>

namespace {
void Check(bool condition, std::string_view expression) {
    if (!condition) throw std::runtime_error(std::string("check failed: ") + std::string(expression));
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
    const auto bytes = infra::AsBytes(text);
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
    CHECK(first && reinterpret_cast<std::uintptr_t>(first->data()) % 64 == 0);
    auto second = arena.Allocate(512, 128);
    CHECK(second && reinterpret_cast<std::uintptr_t>(second->data()) % 128 == 0);
    CHECK(arena.BlockCount() >= 2);
    CHECK(arena.BytesReserved() >= 536);

    auto invalid = arena.Allocate(8, 3);
    CHECK(!invalid && invalid.error().code == infra::Errc::invalid_alignment);
    auto overflow = arena.Allocate(std::numeric_limits<std::size_t>::max(), 64);
    CHECK(!overflow && overflow.error().code == infra::Errc::resource_exhausted);

    auto object = arena.Create<SmallObject>(17);
    CHECK(object && (*object)->value == 17);
    arena.Reset();
    CHECK(arena.BlockCount() == 0);
    CHECK(arena.BytesReserved() == 0);
    auto empty = arena.Allocate(0);
    CHECK(empty && empty->empty());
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
    for (int i = 0; i < 400; ++i) {
        CHECK(pool.Submit([&count] { count.fetch_add(1, std::memory_order_relaxed); }));
    }
    CHECK(pool.Submit([] { throw std::runtime_error("expected task failure"); }));
    CHECK(pool.Shutdown());
    CHECK(count.load() == 400);
    CHECK(pool.Completed() == 400);
    CHECK(pool.Failed() == 1);
    CHECK(reported.load() == 1);
    CHECK(pool.Queued() == 0);
}

void TestBoundedQueue() {
    std::latch started{1}, release{1};
    infra::ThreadPoolOptions options;
    options.worker_count = 1;
    options.queue_capacity = 1;
    infra::ThreadPool pool(options);
    CHECK(pool.Submit([&] { started.count_down(); release.wait(); }));
    started.wait();
    CHECK(pool.TrySubmit([] {}));
    const auto full = pool.TrySubmit([] {});
    CHECK(!full && full.error().code == infra::Errc::queue_full);
    release.count_down();
    CHECK(pool.Shutdown());
    CHECK(pool.Completed() == 2);
}

void TestStopTokenCancelsSubmission() {
    std::latch started{1}, release{1};
    infra::ThreadPoolOptions options;
    options.worker_count = 1;
    options.queue_capacity = 1;
    infra::ThreadPool pool(options);
    CHECK(pool.Submit([&] { started.count_down(); release.wait(); }));
    started.wait();
    CHECK(pool.TrySubmit([] {}));
    std::stop_source source;
    infra::Status result;
    std::thread submitter([&] { result = pool.Submit([] {}, source.get_token()); });
    source.request_stop();
    submitter.join();
    CHECK(!result && result.error().code == infra::Errc::cancelled);
    release.count_down();
    CHECK(pool.Shutdown());
    CHECK(pool.Completed() == 2);
}

void TestWorkerCannotBlockOnOwnFullQueue() {
    std::latch started{1}, attempt{1};
    infra::Status nested;
    infra::ThreadPoolOptions options;
    options.worker_count = 1;
    options.queue_capacity = 1;
    infra::ThreadPool pool(options);
    CHECK(pool.Submit([&] {
        started.count_down();
        attempt.wait();
        nested = pool.Submit([] {});
    }));
    started.wait();
    CHECK(pool.TrySubmit([] {}));
    attempt.count_down();
    CHECK(pool.Shutdown());
    CHECK(!nested && nested.error().code == infra::Errc::would_deadlock);
}

void TestCancelPending() {
    std::latch started{1}, release{1};
    std::atomic<int> ran{0};
    infra::ThreadPoolOptions options;
    options.worker_count = 1;
    options.queue_capacity = 4;
    infra::ThreadPool pool(options);
    CHECK(pool.Submit([&] {
        started.count_down();
        release.wait();
        ran.fetch_add(1, std::memory_order_relaxed);
    }));
    started.wait();
    CHECK(pool.Submit([&] { ran.fetch_add(1, std::memory_order_relaxed); }));
    CHECK(pool.Submit([&] { ran.fetch_add(1, std::memory_order_relaxed); }));

    std::thread shutdown([&] {
        if (!pool.Shutdown(infra::ShutdownMode::cancel_pending)) std::terminate();
    });

    // The running task is blocked, so the two queued tasks cannot be consumed.
    // Wait until Shutdown has atomically detached them before releasing the worker.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (pool.Queued() != 0 && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::yield();
    }
    CHECK(pool.Queued() == 0);
    release.count_down();
    shutdown.join();

    CHECK(ran.load() == 1);
    CHECK(pool.Completed() == 1);
    CHECK(pool.Cancelled() == 2);
    CHECK(pool.Queued() == 0);
}

void TestConcurrentSubmitters() {
    constexpr int producers = 4, per_producer = 250;
    std::atomic<int> count{0}, errors{0};
    infra::ThreadPoolOptions options;
    options.worker_count = 4;
    options.queue_capacity = 16;
    infra::ThreadPool pool(options);
    std::vector<std::thread> writers;
    for (int i = 0; i < producers; ++i) {
        writers.emplace_back([&] {
            for (int j = 0; j < per_producer; ++j) {
                auto result = pool.Submit([&] { count.fetch_add(1, std::memory_order_relaxed); });
                if (!result) errors.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }
    for (auto& writer : writers) writer.join();
    CHECK(pool.Shutdown());
    CHECK(errors.load() == 0);
    CHECK(count.load() == producers * per_producer);
    CHECK(pool.Completed() == producers * per_producer);
}
} // namespace

int main() {
    try {
        TestCore();
        TestArena();
        TestThreadPoolDrainAndExceptions();
        TestBoundedQueue();
        TestStopTokenCancelsSubmission();
        TestWorkerCannotBlockOnOwnFullQueue();
        TestCancelPending();
        TestConcurrentSubmitters();
        std::cout << "infra_tests: PASS\n";
        return 0;
    } catch (const std::exception& exception) {
        std::cerr << "infra_tests: FAIL: " << exception.what() << '\n';
        return 1;
    }
}
