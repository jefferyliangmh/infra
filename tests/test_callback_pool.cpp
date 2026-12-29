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
        TestBlockedCallbackDoesNotStallOthers();
        TestQueueFullDoesNotConsumeCallback();
        TestCallbackExceptionIsolated();
        TestShutdownWhileBlockedDoesNotTerminate();
        std::cout << "infra_callback_pool_tests: PASS\n";
        return 0;
    } catch (const std::exception& exception) {
        std::cerr << "infra_callback_pool_tests: FAIL: " << exception.what() << '\n';
        return 1;
    }
}
