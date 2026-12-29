#include "infra/concurrency/callback_pool.hpp"
#include "test_support.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <latch>
#include <memory>
#include <stdexcept>
#include <thread>
#include <vector>

namespace {
using Pool = infra::concurrency::CallbackPool;
using namespace std::chrono_literals;

bool WaitUntil(const std::atomic<int>& value, int expected, std::chrono::milliseconds budget) {
    const auto deadline = Pool::Clock::now() + budget;
    while (value.load(std::memory_order_acquire) < expected) {
        if (Pool::Clock::now() > deadline) return false;
        std::this_thread::sleep_for(1ms);
    }
    return true;
}

Pool::Owner MakeOwner() { return std::make_shared<int>(0); }

void TestExecuteOffCallerThread() {
    Pool::Options options;
    options.target_workers = 2;
    options.timeout = Pool::Duration::zero();
    Pool pool(std::move(options));

    std::atomic<int> fired{0};
    std::atomic<bool> on_worker{false};
    Pool::Callback callback = [&] {
        on_worker.store(pool.InCallback(), std::memory_order_relaxed);
        fired.fetch_add(1, std::memory_order_relaxed);
    };
    INFRA_CHECK(pool.Submit(MakeOwner(), 0, callback));
    INFRA_CHECK(WaitUntil(fired, 1, 2s));
    INFRA_CHECK(on_worker.load(std::memory_order_relaxed));
    INFRA_CHECK(!pool.InCallback());

    Pool::Callback empty;
    auto bad = pool.Submit(MakeOwner(), 0, empty);
    INFRA_CHECK(!bad && bad.error().code == infra::Errc::invalid_argument);

    pool.Shutdown();
}

void TestValidateSkipsStaleInvocation() {
    Pool::Options options;
    options.target_workers = 1;
    options.timeout = Pool::Duration::zero();
    Pool::Hooks hooks;
    std::atomic<std::uint64_t> current{0};
    std::atomic<int> ran{0};
    hooks.validate = [&](void*, std::uint64_t tag) {
        return tag == current.load(std::memory_order_acquire);
    };
    Pool pool(std::move(options), std::move(hooks));

    Pool::Callback stale = [&] { ran.fetch_add(1, std::memory_order_relaxed); };
    Pool::Callback fresh = [&] { ran.fetch_add(1, std::memory_order_relaxed); };
    // 过期 tag 应被跳过。
    INFRA_CHECK(pool.Submit(MakeOwner(), 1, stale));
    std::this_thread::sleep_for(30ms);
    INFRA_CHECK(ran.load(std::memory_order_acquire) == 0);
    // 当前 tag 应执行。
    INFRA_CHECK(pool.Submit(MakeOwner(), 0, fresh));
    INFRA_CHECK(WaitUntil(ran, 1, 2s));
    pool.Shutdown();
}

void TestSlowAndHealthyHooks() {
    Pool::Options options;
    options.target_workers = 1;
    options.max_workers = 2;
    options.timeout = 20ms;
    Pool::Hooks hooks;
    std::atomic<int> healthy{0};
    std::atomic<int> slow{0};
    hooks.on_healthy = [&](void*) { healthy.fetch_add(1, std::memory_order_relaxed); };
    hooks.on_slow = [&](void*) { slow.fetch_add(1, std::memory_order_relaxed); };
    Pool pool(std::move(options), std::move(hooks));

    auto gate = std::make_shared<std::latch>(1);
    Pool::Callback fast = [] {};
    Pool::Callback blocked = [gate] { gate->wait(); };
    INFRA_CHECK(pool.Submit(MakeOwner(), 0, fast));    // 快速完成 → healthy
    INFRA_CHECK(pool.Submit(MakeOwner(), 0, blocked)); // 阻塞 → slow

    const auto deadline = Pool::Clock::now() + 2s;
    while (slow.load(std::memory_order_acquire) == 0 && Pool::Clock::now() < deadline) {
        pool.Poll(Pool::Clock::now());
        std::this_thread::sleep_for(5ms);
    }
    INFRA_CHECK(slow.load(std::memory_order_acquire) >= 1);
    INFRA_CHECK(healthy.load(std::memory_order_acquire) >= 1);

    gate->count_down();
    pool.Shutdown();
}

void TestLatePollKeepsFastCallbackHealthy() {
    // 回调立刻返回。等过了 timeout 再 Poll，仍应按完成时刻记 healthy，不能记 slow。
    Pool::Options options;
    options.target_workers = 1;
    options.max_workers = 1;
    options.timeout = 40ms;
    std::atomic<int> healthy{0};
    std::atomic<int> slow{0};
    Pool::Hooks hooks;
    hooks.on_healthy = [&](void*) { healthy.fetch_add(1, std::memory_order_relaxed); };
    hooks.on_slow = [&](void*) { slow.fetch_add(1, std::memory_order_relaxed); };
    Pool pool(std::move(options), std::move(hooks));

    std::atomic<int> ran{0};
    Pool::Callback callback = [&] { ran.store(1, std::memory_order_release); };
    INFRA_CHECK(pool.Submit(MakeOwner(), 1, callback));
    INFRA_CHECK(WaitUntil(ran, 1, 1s));
    std::this_thread::sleep_for(80ms);
    pool.Poll(Pool::Clock::now());
    INFRA_CHECK(healthy.load(std::memory_order_acquire) == 1);
    INFRA_CHECK(slow.load(std::memory_order_acquire) == 0);
    pool.Shutdown();
}

void TestOverrunStaysSlowAfterItReturns() {
    Pool::Options options;
    options.target_workers = 1;
    options.max_workers = 1;
    options.timeout = 20ms;
    std::atomic<int> healthy{0};
    std::atomic<int> slow{0};
    Pool::Hooks hooks;
    hooks.on_healthy = [&](void*) { healthy.fetch_add(1, std::memory_order_relaxed); };
    hooks.on_slow = [&](void*) { slow.fetch_add(1, std::memory_order_relaxed); };
    Pool pool(std::move(options), std::move(hooks));

    std::atomic<int> ran{0};
    Pool::Callback callback = [&] {
        std::this_thread::sleep_for(80ms);
        ran.store(1, std::memory_order_release);
    };
    INFRA_CHECK(pool.Submit(MakeOwner(), 1, callback));
    INFRA_CHECK(WaitUntil(ran, 1, 1s));
    pool.Poll(Pool::Clock::now());
    INFRA_CHECK(slow.load(std::memory_order_acquire) == 1);
    INFRA_CHECK(healthy.load(std::memory_order_acquire) == 0);
    pool.Shutdown();
}

void TestBlockedCallbackDoesNotStallOthers() {
    Pool::Options options;
    options.target_workers = 1;
    options.max_workers = 2;
    options.timeout = Pool::Duration::zero();
    Pool pool(std::move(options));

    auto gate = std::make_shared<std::latch>(1);
    Pool::Callback blocked = [gate] { gate->wait(); };
    INFRA_CHECK(pool.Submit(MakeOwner(), 0, blocked));

    std::atomic<int> other{0};
    Pool::Callback healthy = [&] { other.store(1, std::memory_order_release); };
    INFRA_CHECK(pool.Submit(MakeOwner(), 0, healthy));
    INFRA_CHECK(WaitUntil(other, 1, 1s));

    gate->count_down();
    pool.Shutdown();
}

void TestQueueFullDoesNotConsumeCallback() {
    Pool::Options options;
    options.target_workers = 1;
    options.max_workers = 1;
    options.queue_capacity = 1;
    options.timeout = Pool::Duration::zero();
    Pool pool(std::move(options));

    auto entered = std::make_shared<std::latch>(1);
    auto gate = std::make_shared<std::latch>(1);
    Pool::Callback blocked = [entered, gate] {
        entered->count_down();
        gate->wait();
    };
    Pool::Callback queued = [] {};
    INFRA_CHECK(pool.Submit(MakeOwner(), 0, blocked));
    entered->wait(); // 工作线程已取走 blocked 并阻塞在回调里，队列已空

    INFRA_CHECK(pool.Submit(MakeOwner(), 0, queued)); // 填满唯一的队列槽位

    std::atomic<int> victim{0};
    Pool::Callback candidate = [&] { victim.fetch_add(1, std::memory_order_relaxed); };
    auto status = pool.Submit(MakeOwner(), 0, candidate);
    INFRA_CHECK(!status && status.error().code == infra::Errc::queue_full);
    INFRA_CHECK(static_cast<bool>(candidate)); // 回调未被消费
    candidate();                               // 调用方仍可自行执行
    INFRA_CHECK(victim.load(std::memory_order_relaxed) == 1);

    gate->count_down();
    pool.Shutdown();
}

void TestCallbackExceptionIsolated() {
    Pool::Options options;
    options.target_workers = 2;
    options.timeout = Pool::Duration::zero();
    std::atomic<int> handler{0};
    options.error_handler = [&](std::exception_ptr) {
        handler.fetch_add(1, std::memory_order_relaxed);
    };
    Pool pool(std::move(options));

    std::atomic<int> fired{0};
    Pool::Callback boom = [] { throw std::runtime_error("boom"); };
    Pool::Callback next = [&] { fired.store(1, std::memory_order_release); };
    INFRA_CHECK(pool.Submit(MakeOwner(), 0, boom));
    INFRA_CHECK(pool.Submit(MakeOwner(), 0, next));
    INFRA_CHECK(WaitUntil(fired, 1, 2s));
    INFRA_CHECK(WaitUntil(handler, 1, 2s));
    INFRA_CHECK(pool.FailureCount() >= 1);
    pool.Shutdown();
}

void TestSkippedInvocationIsNotHealthy() {
    Pool::Options options;
    options.target_workers = 1;
    options.timeout = 15ms;
    Pool::Hooks hooks;
    std::atomic<int> healthy{0};
    std::atomic<int> slow{0};
    std::atomic<int> ran{0};
    hooks.validate = [](void*, std::uint64_t tag) { return tag == 1; };
    hooks.on_healthy = [&](void*) { healthy.fetch_add(1, std::memory_order_relaxed); };
    hooks.on_slow = [&](void*) { slow.fetch_add(1, std::memory_order_relaxed); };
    Pool pool(std::move(options), std::move(hooks));

    Pool::Callback skipped = [&] { ran.fetch_add(1, std::memory_order_relaxed); };
    INFRA_CHECK(pool.Submit(MakeOwner(), 0, skipped));
    const auto deadline = Pool::Clock::now() + 2s;
    while (pool.Inflight() != 0 && Pool::Clock::now() < deadline) {
        pool.Poll(Pool::Clock::now());
        std::this_thread::sleep_for(2ms);
    }
    pool.Poll(Pool::Clock::now());
    INFRA_CHECK(pool.Inflight() == 0);
    INFRA_CHECK(ran.load(std::memory_order_acquire) == 0);
    INFRA_CHECK(healthy.load(std::memory_order_acquire) == 0);
    INFRA_CHECK(slow.load(std::memory_order_acquire) == 0);
    pool.Shutdown();
}

void TestValidateThrowDoesNotTerminate() {
    Pool::Options options;
    options.target_workers = 1;
    options.timeout = Pool::Duration::zero();
    std::atomic<int> handler{0};
    options.error_handler = [&](std::exception_ptr) {
        handler.fetch_add(1, std::memory_order_relaxed);
    };
    Pool::Hooks hooks;
    std::atomic<int> checks{0};
    hooks.validate = [&](void*, std::uint64_t) -> bool {
        if (checks.fetch_add(1, std::memory_order_relaxed) == 0)
            throw std::runtime_error("validate");
        return true;
    };
    Pool pool(std::move(options), std::move(hooks));

    std::atomic<int> ran{0};
    Pool::Callback boom = [&] { ran.fetch_add(1, std::memory_order_relaxed); };
    Pool::Callback next = [&] { ran.fetch_add(10, std::memory_order_relaxed); };
    INFRA_CHECK(pool.Submit(MakeOwner(), 0, boom));
    INFRA_CHECK(WaitUntil(handler, 1, 2s));
    INFRA_CHECK(pool.Submit(MakeOwner(), 0, next));
    INFRA_CHECK(WaitUntil(ran, 10, 2s));
    INFRA_CHECK(ran.load(std::memory_order_acquire) == 10);
    INFRA_CHECK(pool.FailureCount() >= 1);
    pool.Shutdown();
}

void TestHookThrowDoesNotSkipOtherClassifications() {
    Pool::Options options;
    options.target_workers = 2;
    options.timeout = 20ms;
    std::atomic<int> healthy{0};
    std::atomic<int> slow{0};
    Pool::Hooks hooks;
    hooks.on_healthy = [&](void*) {
        healthy.fetch_add(1, std::memory_order_relaxed);
        throw std::runtime_error("healthy");
    };
    hooks.on_slow = [&](void*) {
        slow.fetch_add(1, std::memory_order_relaxed);
        throw std::runtime_error("slow");
    };
    Pool pool(std::move(options), std::move(hooks));

    auto gate = std::make_shared<std::latch>(1);
    Pool::Callback fast_a = [] {};
    Pool::Callback fast_b = [] {};
    Pool::Callback blocked = [gate] { gate->wait(); };
    INFRA_CHECK(pool.Submit(MakeOwner(), 0, fast_a));
    INFRA_CHECK(pool.Submit(MakeOwner(), 0, fast_b));
    INFRA_CHECK(pool.Submit(MakeOwner(), 0, blocked));

    const auto deadline = Pool::Clock::now() + 2s;
    while ((healthy.load(std::memory_order_acquire) < 2 || slow.load(std::memory_order_acquire) < 1) &&
           Pool::Clock::now() < deadline) {
        pool.Poll(Pool::Clock::now());
        std::this_thread::sleep_for(5ms);
    }
    INFRA_CHECK(healthy.load(std::memory_order_acquire) >= 2);
    INFRA_CHECK(slow.load(std::memory_order_acquire) >= 1);
    INFRA_CHECK(pool.FailureCount() >= 2);
    gate->count_down();
    pool.Shutdown();
}

void TestConcurrentSubmitReusesJobs() {
    Pool::Options options;
    options.target_workers = 4;
    options.max_workers = 4;
    options.queue_capacity = 256;
    options.timeout = Pool::Duration::zero();
    Pool pool(std::move(options));

    constexpr int kThreads = 8;
    constexpr int kEach = 200;
    std::atomic<int> ran{0};
    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (int i = 0; i < kThreads; ++i) {
        threads.emplace_back([&, i] {
            for (int n = 0; n < kEach; ++n) {
                Pool::Callback callback = [&] { ran.fetch_add(1, std::memory_order_relaxed); };
                for (;;) {
                    auto status = pool.Submit(MakeOwner(), static_cast<std::uint64_t>(i), callback);
                    if (status) break;
                    INFRA_CHECK(status.error().code == infra::Errc::queue_full);
                    INFRA_CHECK(static_cast<bool>(callback));
                    std::this_thread::yield();
                }
            }
        });
    }
    for (auto& thread : threads) thread.join();
    INFRA_CHECK(WaitUntil(ran, kThreads * kEach, 5s));
    pool.Shutdown();
}

void TestQueuedBehindIdleWorkerStillRuns() {
    // 唯一工作线程还在等待时，连续放进一条不返回的回调和一条普通回调。
    // 旧实现只在 Submit 当时 idle==0 才补线程，两条都会看到 idle==1，于是只跑第一条。
    // 200 次里 Release 卡住 17 次、TSan 卡住 44 次。这里重复足够多次，让回归稳定失败。
    for (int attempt = 0; attempt < 100; ++attempt) {
        Pool::Options options;
        options.target_workers = 1;
        options.max_workers = 2;
        options.timeout = Pool::Duration::zero();
        Pool pool(std::move(options));

        std::atomic<int> primed{0};
        Pool::Callback prime = [&] { primed.store(1, std::memory_order_release); };
        INFRA_CHECK(pool.Submit(MakeOwner(), 0, prime));
        INFRA_CHECK(WaitUntil(primed, 1, 1s));

        auto gate = std::make_shared<std::latch>(1);
        std::atomic<int> other{0};
        Pool::Callback blocked = [gate] { gate->wait(); };
        Pool::Callback next = [&] { other.store(1, std::memory_order_release); };
        INFRA_CHECK(pool.Submit(MakeOwner(), 0, blocked));
        INFRA_CHECK(pool.Submit(MakeOwner(), 0, next));
        INFRA_CHECK(WaitUntil(other, 1, 200ms));
        gate->count_down();
        pool.Shutdown();
    }
}

void TestShutdownWhileBlockedDoesNotTerminate() {
    for (int i = 0; i < 4; ++i) {
        auto gate = std::make_shared<std::latch>(1);
        {
            Pool::Options options;
            options.target_workers = 1;
            options.timeout = Pool::Duration::zero();
            Pool pool(std::move(options));
            Pool::Callback blocked = [gate] { gate->wait(); };
            INFRA_CHECK(pool.Submit(MakeOwner(), 0, blocked));
            std::this_thread::sleep_for(20ms); // 让回调线程取走并阻塞在回调里
            const auto start = Pool::Clock::now();
            pool.Shutdown();
            INFRA_CHECK(Pool::Clock::now() - start < 500ms);
        }
        gate->count_down();
        std::this_thread::sleep_for(10ms); // 给被分离的线程时间退出
    }
}
} // namespace

int main() {
    try {
        TestExecuteOffCallerThread();
        TestValidateSkipsStaleInvocation();
        TestSlowAndHealthyHooks();
        TestLatePollKeepsFastCallbackHealthy();
        TestOverrunStaysSlowAfterItReturns();
        TestBlockedCallbackDoesNotStallOthers();
        TestQueueFullDoesNotConsumeCallback();
        TestCallbackExceptionIsolated();
        TestSkippedInvocationIsNotHealthy();
        TestValidateThrowDoesNotTerminate();
        TestHookThrowDoesNotSkipOtherClassifications();
        TestConcurrentSubmitReusesJobs();
        TestQueuedBehindIdleWorkerStillRuns();
        TestShutdownWhileBlockedDoesNotTerminate();
        std::cout << "infra_callback_pool_tests: PASS\n";
        return 0;
    } catch (const std::exception& exception) {
        std::cerr << "infra_callback_pool_tests: FAIL: " << exception.what() << '\n';
        return 1;
    }
}
