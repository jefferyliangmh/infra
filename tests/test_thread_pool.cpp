#include "infra/concurrency/thread_pool.hpp"
#include "test_support.hpp"

#include <atomic>
#include <chrono>
#include <exception>
#include <functional>
#include <iostream>
#include <latch>
#include <stdexcept>
#include <stop_token>
#include <thread>
#include <vector>

namespace {
void TestDrainAndExceptions() {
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
        INFRA_CHECK(pool.Submit([&count] { count.fetch_add(1, std::memory_order_relaxed); }));
    }
    INFRA_CHECK(pool.Submit([] { throw std::runtime_error("expected task failure"); }));
    INFRA_CHECK(pool.Shutdown());
    INFRA_CHECK(count.load() == 400);
    INFRA_CHECK(pool.Completed() == 400);
    INFRA_CHECK(pool.Failed() == 1);
    INFRA_CHECK(reported.load() == 1);
    INFRA_CHECK(pool.Queued() == 0);
}

void TestBoundedQueue() {
    std::latch started{1}, release{1};
    infra::ThreadPoolOptions options;
    options.worker_count = 1;
    options.queue_capacity = 1;
    infra::ThreadPool pool(options);
    INFRA_CHECK(pool.Submit([&] { started.count_down(); release.wait(); }));
    started.wait();
    INFRA_CHECK(pool.TrySubmit([] {}));
    const auto full = pool.TrySubmit([] {});
    INFRA_CHECK(!full && full.error().code == infra::Errc::queue_full);
    release.count_down();
    INFRA_CHECK(pool.Shutdown());
    INFRA_CHECK(pool.Completed() == 2);
}

void TestStopTokenCancelsSubmission() {
    std::latch started{1}, release{1};
    infra::ThreadPoolOptions options;
    options.worker_count = 1;
    options.queue_capacity = 1;
    infra::ThreadPool pool(options);
    INFRA_CHECK(pool.Submit([&] { started.count_down(); release.wait(); }));
    started.wait();
    INFRA_CHECK(pool.TrySubmit([] {}));

    std::stop_source source;
    infra::Status result;
    std::thread submitter([&] { result = pool.Submit([] {}, source.get_token()); });
    source.request_stop();
    submitter.join();
    INFRA_CHECK(!result && result.error().code == infra::Errc::cancelled);

    release.count_down();
    INFRA_CHECK(pool.Shutdown());
    INFRA_CHECK(pool.Completed() == 2);
}

void TestWorkerCannotBlockOnOwnFullQueue() {
    std::latch started{1}, attempt{1};
    infra::Status nested;
    infra::ThreadPoolOptions options;
    options.worker_count = 1;
    options.queue_capacity = 1;
    infra::ThreadPool pool(options);
    INFRA_CHECK(pool.Submit([&] {
        started.count_down();
        attempt.wait();
        nested = pool.Submit([] {});
    }));
    started.wait();
    INFRA_CHECK(pool.TrySubmit([] {}));
    attempt.count_down();
    INFRA_CHECK(pool.Shutdown());
    INFRA_CHECK(!nested && nested.error().code == infra::Errc::would_deadlock);
}

void TestDiscardedTaskDestructionCanReenterShutdown() {
    std::latch started{1}, release{1};
    std::atomic<int> reentered{0};
    std::latch destructor_started{1}, allow_destructor{1};
    infra::ThreadPoolOptions options;
    options.worker_count = 1;
    options.queue_capacity = 2;
    infra::ThreadPool pool(options);

    INFRA_CHECK(pool.Submit([&] {
        started.count_down();
        release.wait();
    }));
    started.wait();

    struct ReentrantCapture final {
        std::function<void()> callback;
        ~ReentrantCapture() {
            if (callback) callback();
        }
    };
    auto capture = std::make_shared<ReentrantCapture>();
    capture->callback = [&] {
        destructor_started.count_down();
        allow_destructor.wait();
        const auto nested = pool.Shutdown();
        if (nested) reentered.fetch_add(1, std::memory_order_relaxed);
    };
    INFRA_CHECK(pool.Submit([capture] {}));
    capture.reset();

    std::thread shutdown([&] {
        if (!pool.Shutdown(infra::ShutdownMode::cancel_pending)) std::terminate();
    });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (pool.Queued() != 0 && std::chrono::steady_clock::now() < deadline)
        std::this_thread::yield();
    INFRA_CHECK(pool.Queued() == 0);
    release.count_down();
    destructor_started.wait();

    std::atomic<bool> second_shutdown_returned{false};
    std::latch second_shutdown_started{1};
    std::thread second_shutdown([&] {
        second_shutdown_started.count_down();
        if (!pool.Shutdown()) std::terminate();
        second_shutdown_returned.store(true, std::memory_order_release);
    });
    second_shutdown_started.wait();
    std::this_thread::sleep_for(std::chrono::milliseconds{20});
    const bool returned_before_cleanup =
        second_shutdown_returned.load(std::memory_order_acquire);
    allow_destructor.count_down();
    shutdown.join();
    second_shutdown.join();

    INFRA_CHECK(!returned_before_cleanup);
    INFRA_CHECK(reentered.load(std::memory_order_relaxed) == 1);
    INFRA_CHECK(pool.Cancelled() == 1);
}

void TestCancelPending() {
    std::latch started{1}, release{1};
    std::atomic<int> ran{0};
    infra::ThreadPoolOptions options;
    options.worker_count = 1;
    options.queue_capacity = 4;
    infra::ThreadPool pool(options);
    INFRA_CHECK(pool.Submit([&] {
        started.count_down();
        release.wait();
        ran.fetch_add(1, std::memory_order_relaxed);
    }));
    started.wait();
    INFRA_CHECK(pool.Submit([&] { ran.fetch_add(1, std::memory_order_relaxed); }));
    INFRA_CHECK(pool.Submit([&] { ran.fetch_add(1, std::memory_order_relaxed); }));

    std::thread shutdown([&] {
        if (!pool.Shutdown(infra::ShutdownMode::cancel_pending)) std::terminate();
    });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (pool.Queued() != 0 && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::yield();
    }
    INFRA_CHECK(pool.Queued() == 0);
    release.count_down();
    shutdown.join();

    INFRA_CHECK(ran.load() == 1);
    INFRA_CHECK(pool.Completed() == 1);
    INFRA_CHECK(pool.Cancelled() == 2);
    INFRA_CHECK(pool.Queued() == 0);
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
    INFRA_CHECK(pool.Shutdown());
    INFRA_CHECK(errors.load() == 0);
    INFRA_CHECK(count.load() == producers * per_producer);
    INFRA_CHECK(pool.Completed() == producers * per_producer);
}
} // namespace

int main() {
    try {
        TestDrainAndExceptions();
        TestBoundedQueue();
        TestStopTokenCancelsSubmission();
        TestWorkerCannotBlockOnOwnFullQueue();
        TestCancelPending();
        TestDiscardedTaskDestructionCanReenterShutdown();
        TestConcurrentSubmitters();
        std::cout << "infra_concurrency_tests: PASS\n";
        return 0;
    } catch (const std::exception& exception) {
        std::cerr << "infra_concurrency_tests: FAIL: " << exception.what() << '\n';
        return 1;
    }
}
