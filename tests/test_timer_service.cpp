#include "infra/time/timer_service.hpp"
#include "test_support.hpp"

#include <atomic>
#include <chrono>
#include <fstream>
#include <functional>
#include <iostream>
#include <latch>
#include <limits>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {
using Service = infra::time::TimerService;
using namespace std::chrono_literals;

bool WaitUntil(const std::atomic<int>& value, int expected, std::chrono::milliseconds budget) {
    const auto deadline = Service::Clock::now() + budget;
    while (value.load(std::memory_order_acquire) < expected) {
        if (Service::Clock::now() > deadline) return false;
        std::this_thread::sleep_for(1ms);
    }
    return true;
}

void TestOrderingCancelAndShutdown() {
    std::atomic<int> failures{0};
    Service::Options options;
    options.tick = 1ms;
    options.error_handler = [&](std::exception_ptr) {
        failures.fetch_add(1, std::memory_order_relaxed);
    };
    Service service(std::move(options));
    INFRA_CHECK(!service.OnDriverThread());

    std::atomic<int> phase{0};
    std::atomic<bool> long_fired{false};
    std::atomic<bool> off_driver{false};
    std::atomic<int> second{0};
    auto early = service.CreateTimer();
    auto late = service.CreateTimer();
    auto boom = service.CreateTimer();
    auto follow = service.CreateTimer();
    INFRA_CHECK(early.ArmAfter(20ms, [&] {
        off_driver.store(!service.OnDriverThread(), std::memory_order_relaxed);
        phase.store(1, std::memory_order_release);
    }));
    INFRA_CHECK(late.ArmAfter(5s, [&] { long_fired.store(true, std::memory_order_release); }));
    INFRA_CHECK(boom.ArmAfter(20ms, [&] { throw std::runtime_error("service timer"); }));
    INFRA_CHECK(follow.ArmAfter(20ms, [&] { second.store(1, std::memory_order_release); }));

    INFRA_CHECK(WaitUntil(phase, 1, 2s));
    INFRA_CHECK(!long_fired.load(std::memory_order_acquire));
    INFRA_CHECK(off_driver.load(std::memory_order_relaxed));
    INFRA_CHECK(WaitUntil(second, 1, 2s));
    INFRA_CHECK(WaitUntil(failures, 1, 2s));
    late.Cancel();
    std::this_thread::sleep_for(80ms);
    INFRA_CHECK(!long_fired.load(std::memory_order_acquire));

    auto shutdown_from_callback = service.CreateTimer();
    std::atomic<int> shutdown_code{0};
    INFRA_CHECK(shutdown_from_callback.ArmAfter(0ms, [&] {
        auto status = service.Shutdown();
        shutdown_code.store(status ? 1 : static_cast<int>(status.error().code),
                            std::memory_order_release);
    }));
    const auto code_deadline = Service::Clock::now() + 2s;
    while (shutdown_code.load(std::memory_order_acquire) == 0) {
        if (Service::Clock::now() > code_deadline)
            throw std::runtime_error("timed out waiting for callback shutdown");
        std::this_thread::sleep_for(1ms);
    }
    INFRA_CHECK(static_cast<infra::Errc>(shutdown_code.load(std::memory_order_acquire)) ==
                infra::Errc::would_deadlock);
    INFRA_CHECK(service.Shutdown());
    auto closed = service.CreateTimer().ArmAfter(1ms, [] {});
    INFRA_CHECK(!closed && closed.error().code == infra::Errc::closed);
    INFRA_CHECK(service.FailureCount() >= 1);
}

void TestDestructorCancelsAndProducers() {
    Service::Options options;
    options.tick = 1ms;
    options.queue_capacity = 1024;
    Service service(std::move(options));
    std::atomic<int> fired{0};
    {
        auto timer = service.CreateTimer();
        INFRA_CHECK(timer.ArmAfter(30ms, [&] { fired.fetch_add(1, std::memory_order_relaxed); }));
    }
    std::this_thread::sleep_for(80ms);
    INFRA_CHECK(fired.load(std::memory_order_acquire) == 0);

    constexpr int kProducers = 4;
    constexpr int kEach = 100;
    std::atomic<int> accepted{0};
    std::vector<Service::Timer> timers;
    std::mutex timers_mu;
    std::vector<std::thread> producers;
    for (int producer = 0; producer < kProducers; ++producer) {
        producers.emplace_back([&, producer] {
            for (int i = 0; i < kEach; ++i) {
                auto timer = service.CreateTimer();
                auto status = timer.ArmAfter(0ms, [&] {
                    fired.fetch_add(1, std::memory_order_relaxed);
                });
                if (!status) {
                    if (status.error().code != infra::Errc::queue_full)
                        throw std::runtime_error(status.error().ToString());
                    --i;
                    std::this_thread::yield();
                    continue;
                }
                accepted.fetch_add(1, std::memory_order_relaxed);
                std::lock_guard lock(timers_mu);
                timers.push_back(std::move(timer));
            }
            (void)producer;
        });
    }
    for (auto& producer : producers) producer.join();
    INFRA_CHECK(accepted.load(std::memory_order_relaxed) == kProducers * kEach);
    const auto deadline = Service::Clock::now() + 3s;
    while (fired.load(std::memory_order_acquire) < kProducers * kEach) {
        if (Service::Clock::now() > deadline)
            throw std::runtime_error("timed out waiting for multiplexed timers");
        std::this_thread::sleep_for(1ms);
    }
    timers.clear();
    INFRA_CHECK(service.Shutdown());
}

void TestQueueFullBurst() {
    bool saw = false;
    for (int attempt = 0; attempt < 40 && !saw; ++attempt) {
        Service::Options options;
        options.tick = 1ms;
        options.queue_capacity = 2;
        options.callback_workers = 1;
        Service service(std::move(options));
        constexpr int kThreads = 8;
        std::vector<Service::Timer> timers;
        timers.reserve(kThreads);
        for (int i = 0; i < kThreads; ++i) timers.push_back(service.CreateTimer());
        std::latch start(kThreads);
        std::atomic<int> full{0};
        std::atomic<int> ok{0};
        std::vector<std::thread> threads;
        for (int i = 0; i < kThreads; ++i) {
            threads.emplace_back([&, i] {
                start.arrive_and_wait();
                for (int n = 0; n < 40; ++n) {
                    auto status = timers[i].ArmAfter(1h, [] {});
                    if (status) {
                        ok.fetch_add(1, std::memory_order_relaxed);
                    } else if (status.error().code == infra::Errc::queue_full) {
                        full.fetch_add(1, std::memory_order_relaxed);
                    } else if (status.error().code != infra::Errc::closed) {
                        throw std::runtime_error(status.error().ToString());
                    }
                }
            });
        }
        for (auto& thread : threads) thread.join();
        saw = full.load(std::memory_order_relaxed) > 0 && ok.load(std::memory_order_relaxed) > 0;
        INFRA_CHECK(service.Shutdown());
    }
    INFRA_CHECK(saw);
}

// 用 on_allocate 把驱动线程停在“为新定时器分配轮上节点”处：驱动线程停在此时不再消费
// 命令队列，测试就能确定性地填满一个容量为 2 的队列，从而验证 queue_full 只丢弃新回调、
// 已经生效的旧登记原样保留。这取代了原先靠多线程赛跑“撞”queue_full 的概率性写法。
struct AllocationGate {
    std::atomic<bool> block{false};
    std::atomic<bool> entered{false};
    std::atomic<bool> release{false};
};

AllocationGate g_alloc_gate;

void GateAllocation() {
    if (!g_alloc_gate.block.load(std::memory_order_acquire)) return;
    g_alloc_gate.entered.store(true, std::memory_order_release);
    while (!g_alloc_gate.release.load(std::memory_order_acquire)) {
        std::this_thread::yield();
    }
}

void TestQueueFullKeepsPreviousArm() {
    g_alloc_gate.block.store(false, std::memory_order_relaxed);
    g_alloc_gate.entered.store(false, std::memory_order_relaxed);
    g_alloc_gate.release.store(false, std::memory_order_relaxed);

    Service::Options options;
    options.tick = 1ms;
    options.queue_capacity = 2;
    options.callback_workers = 1;
    options.on_allocate = &GateAllocation;
    Service service(std::move(options));

    auto kept = service.CreateTimer();
    std::atomic<int> fired{0};
    INFRA_CHECK(kept.ArmAfter(1h, [] {}));
    const auto armed_deadline = Service::Clock::now() + 2s;
    while (!kept.Armed()) {
        if (Service::Clock::now() > armed_deadline)
            throw std::runtime_error("previous arm was not published");
        std::this_thread::sleep_for(100us);
    }

    // 卡住驱动线程：下一条“新定时器”登记时 freelist 为空，会在 on_allocate 里停下。
    // 此时命令队列不再被消费。
    g_alloc_gate.block.store(true, std::memory_order_release);
    auto blocker = service.CreateTimer();
    INFRA_CHECK(blocker.ArmAfter(1h, [] {}));
    const auto blocked_deadline = Service::Clock::now() + 2s;
    while (!g_alloc_gate.entered.load(std::memory_order_acquire)) {
        if (Service::Clock::now() > blocked_deadline)
            throw std::runtime_error("driver thread did not reach the allocation gate");
        std::this_thread::sleep_for(100us);
    }

    // 队列无人消费，确定性填满容量为 2 的队列。
    auto filler_a = service.CreateTimer();
    auto filler_b = service.CreateTimer();
    INFRA_CHECK(filler_a.ArmAfter(1h, [] {}));
    INFRA_CHECK(filler_b.ArmAfter(1h, [] {}));

    // 队列已满：重登记 kept 必须得到 queue_full，且 1h 的旧登记原样保留。
    auto status = kept.ArmAfter(0ms, [&] { fired.fetch_add(1, std::memory_order_relaxed); });
    INFRA_CHECK(!status && status.error().code == infra::Errc::queue_full);
    INFRA_CHECK(kept.Armed());
    INFRA_CHECK(fired.load(std::memory_order_acquire) == 0);

    // 先放行驱动线程，再 Shutdown（Shutdown 会 join 驱动线程，顺序不能反）。
    g_alloc_gate.block.store(false, std::memory_order_release);
    g_alloc_gate.release.store(true, std::memory_order_release);
    INFRA_CHECK(service.Shutdown());
}

void TestBlockedCallbackDoesNotStallOtherTimers() {
    Service::Options options;
    options.tick = 1ms;
    options.callback_workers = 1;
    options.max_callback_threads = 4;
    options.callback_timeout = 5s;
    options.max_slow_callbacks = 8;
    Service service(std::move(options));
    std::latch entered(1);
    std::latch release(1);
    struct ReleaseGuard {
        std::latch& release;
        bool armed{true};
        ~ReleaseGuard() {
            if (armed) release.count_down();
        }
    } guard{release};
    auto blocker = service.CreateTimer();
    INFRA_CHECK(blocker.ArmAfter(0ms, [&] {
        entered.count_down();
        release.wait();
    }));
    entered.wait();
    std::atomic<int> other{0};
    auto healthy = service.CreateTimer();
    const auto started = Service::Clock::now();
    INFRA_CHECK(healthy.ArmAfter(10ms, [&] { other.store(1, std::memory_order_release); }));
    INFRA_CHECK(WaitUntil(other, 1, 500ms));
    INFRA_CHECK(Service::Clock::now() - started < 400ms);
    guard.armed = false;
    release.count_down();
    INFRA_CHECK(service.Shutdown());
}

void TestRepeatedUnresponsiveCallbackIsReclaimed() {
    Service::Options options;
    options.tick = 1ms;
    options.callback_workers = 2;
    options.max_callback_threads = 4;
    options.callback_timeout = 25ms;
    options.max_slow_callbacks = 3;
    std::atomic<int> reclaimed{0};
    options.error_handler = [&](std::exception_ptr) {
        reclaimed.fetch_add(1, std::memory_order_relaxed);
    };
    Service service(std::move(options));
    std::atomic<int> other{0};
    auto side = service.CreateTimer();
    INFRA_CHECK(side.ArmAfter(20ms, [&] { other.store(1, std::memory_order_release); }));

    auto timer = std::make_shared<Service::Timer>(service.CreateTimer());
    std::atomic<int> runs{0};
    std::function<void()> body;
    body = [&, timer] {
        runs.fetch_add(1, std::memory_order_relaxed);
        std::this_thread::sleep_for(80ms);
        (void)timer->ArmAfter(0ms, body);
    };
    INFRA_CHECK(timer->ArmAfter(0ms, body));
    INFRA_CHECK(WaitUntil(other, 1, 1s));

    const auto deadline = Service::Clock::now() + 3s;
    int stable = 0;
    int last = -1;
    while (Service::Clock::now() < deadline) {
        const int now_runs = runs.load(std::memory_order_acquire);
        if (now_runs >= 3 && now_runs == last) {
            if (++stable >= 8) break;
        } else {
            stable = 0;
        }
        last = now_runs;
        std::this_thread::sleep_for(20ms);
    }
    const int fired = runs.load(std::memory_order_acquire);
    INFRA_CHECK(fired == 3);
    std::this_thread::sleep_for(120ms);
    INFRA_CHECK(runs.load(std::memory_order_acquire) == 3);
    auto rejected = timer->ArmAfter(0ms, [] {});
    INFRA_CHECK(!rejected && rejected.error().code == infra::Errc::cancelled);
    INFRA_CHECK(reclaimed.load(std::memory_order_acquire) >= 1);
    timer->Cancel();
    std::atomic<int> after{0};
    INFRA_CHECK(timer->ArmAfter(0ms, [&] { after.store(1, std::memory_order_release); }));
    INFRA_CHECK(WaitUntil(after, 1, 1s));
    INFRA_CHECK(service.Shutdown());
}

void TestCancelledInvocationDoesNotClearSlowStrikes() {
    // 不调用 Cancel：Cancel 会主动把 slow 计数清零，测不到“跳过的调用被当成 healthy”。
    // 唯一回调线程先被堵住并记一次超时；下一次登记先进入回调队列，再被更新的登记盖过纪元。
    // 旧实现会把这次跳过报成 healthy，把计数清零，于是后面只再超时一次还不够回收。
    Service::Options options;
    options.tick = 1ms;
    options.callback_workers = 1;
    options.max_callback_threads = 1;
    options.callback_queue_capacity = 8;
    options.callback_timeout = 20ms;
    options.max_slow_callbacks = 2;
    std::atomic<int> reclaimed{0};
    options.error_handler = [&](std::exception_ptr) {
        reclaimed.fetch_add(1, std::memory_order_relaxed);
    };
    Service service(std::move(options));

    std::latch entered(1);
    std::latch release(1);
    auto timer = service.CreateTimer();
    INFRA_CHECK(timer.ArmAfter(0ms, [&] {
        entered.count_down();
        release.wait();
    }));
    entered.wait();
    std::this_thread::sleep_for(80ms);

    std::atomic<int> stale_ran{0};
    INFRA_CHECK(timer.ArmAfter(0ms, [&] { stale_ran.fetch_add(1, std::memory_order_relaxed); }));
    // 等驱动线程把这次登记提交进回调队列，再盖过它的纪元。两条命令不能同一轮 Drain 里合并。
    std::this_thread::sleep_for(50ms);
    std::latch slow_done(1);
    INFRA_CHECK(timer.ArmAfter(0ms, [&] {
        std::this_thread::sleep_for(80ms);
        slow_done.count_down();
    }));
    release.count_down();
    slow_done.wait();
    std::this_thread::sleep_for(40ms);
    INFRA_CHECK(stale_ran.load(std::memory_order_acquire) == 0);
    auto rejected = timer.ArmAfter(0ms, [] {});
    INFRA_CHECK(!rejected && rejected.error().code == infra::Errc::cancelled);
    INFRA_CHECK(reclaimed.load(std::memory_order_acquire) >= 1);
    INFRA_CHECK(service.Shutdown());
}

void TestInvalidDelayAndMove() {
    Service service;
    auto timer = service.CreateTimer();
    auto negative = timer.ArmAfter(-1ms, [] {});
    INFRA_CHECK(!negative && negative.error().code == infra::Errc::invalid_argument);
    auto empty = timer.ArmAfter(1ms, {});
    INFRA_CHECK(!empty && empty.error().code == infra::Errc::invalid_argument);
    std::atomic<int> fired{0};
    auto moved = std::move(timer);
    INFRA_CHECK(moved.ArmAfter(0ms, [&] { fired.fetch_add(1, std::memory_order_relaxed); }));
    INFRA_CHECK(WaitUntil(fired, 1, 2s));
    INFRA_CHECK(!timer.Armed()); // NOLINT(bugprone-use-after-move)
    INFRA_CHECK(service.Shutdown());
}

void TestHandlerThrowStillFiresNextAndPastDeadline() {
    std::atomic<int> handler_calls{0};
    std::atomic<int> fired{0};
    Service::Options options;
    options.tick = 1ms;
    options.error_handler = [&](std::exception_ptr) {
        handler_calls.fetch_add(1, std::memory_order_relaxed);
        throw std::runtime_error("handler");
    };
    Service service(std::move(options));
    auto boom = service.CreateTimer();
    auto next = service.CreateTimer();
    auto past = service.CreateTimer();
    INFRA_CHECK(boom.ArmAfter(0ms, [] { throw std::runtime_error("boom"); }));
    INFRA_CHECK(next.ArmAfter(0ms, [&] { fired.fetch_add(1, std::memory_order_release); }));
    INFRA_CHECK(past.ArmAt(Service::Clock::now() - 1s, [&] {
        fired.fetch_add(1, std::memory_order_release);
    }));
    INFRA_CHECK(WaitUntil(fired, 2, 2s));
    INFRA_CHECK(WaitUntil(handler_calls, 1, 2s));
    INFRA_CHECK(service.FailureCount() >= 1);
    INFRA_CHECK(service.Shutdown());
}

void TestManyShortTimersAndPeriodicRearm() {
    Service::Options options;
    options.tick = 1ms;
    options.queue_capacity = 4096;
    Service service(std::move(options));
    constexpr int kCount = 1000;
    std::atomic<int> fired{0};
    std::vector<Service::Timer> timers;
    timers.reserve(kCount);
    for (int i = 0; i < kCount; ++i) {
        timers.push_back(service.CreateTimer());
        INFRA_CHECK(timers.back().ArmAfter(30ms, [&] {
            fired.fetch_add(1, std::memory_order_relaxed);
        }));
    }
    INFRA_CHECK(WaitUntil(fired, kCount, 2s));

    auto timer = std::make_shared<Service::Timer>(service.CreateTimer());
    std::atomic<int> periodic{0};
    std::function<void()> again;
    again = [&, timer] {
        const int n = periodic.fetch_add(1, std::memory_order_relaxed) + 1;
        if (n < 50) {
            auto status = timer->ArmAfter(0ms, again);
            if (!status) throw std::runtime_error(status.error().ToString());
        }
    };
    INFRA_CHECK(timer->ArmAfter(0ms, again));
    INFRA_CHECK(WaitUntil(periodic, 50, 2s));
    INFRA_CHECK(service.Shutdown());
}

std::size_t StatusValue(const char* name) {
#if defined(__linux__)
    std::ifstream input("/proc/self/status");
    std::string key;
    while (input >> key) {
        if (key == name) {
            std::size_t value = 0;
            input >> value;
            return value;
        }
        input.ignore(std::numeric_limits<std::streamsize>::max(), '\n');
    }
#else
    (void)name;
#endif
    return 0;
}

void TestManyCancelsShareOneWait() {
    Service::Options options;
    options.tick = 1ms;
    options.queue_capacity = 8192;
    options.callback_workers = 1;
    options.max_callback_threads = 2;
    Service service(std::move(options));
    constexpr int kCount = 2048;
    constexpr int kWaiters = 8;
    std::vector<Service::Timer> timers;
    timers.reserve(kCount);
    for (int i = 0; i < kCount; ++i) {
        timers.push_back(service.CreateTimer());
        INFRA_CHECK(timers.back().ArmAfter(1h, [] {}));
    }
    std::vector<std::thread> waiters;
    waiters.reserve(kWaiters);
    for (int worker = 0; worker < kWaiters; ++worker) {
        waiters.emplace_back([&, worker] {
            for (int i = worker; i < kCount; i += kWaiters)
                timers[static_cast<std::size_t>(i)].Cancel();
        });
    }
    for (auto& waiter : waiters) waiter.join();
    for (auto& timer : timers) INFRA_CHECK(!timer.Armed());
    INFRA_CHECK(service.Shutdown());
}

// 同一批句柄多轮打满。回调对象复用后，第二轮之后的常驻内存和线程数都不应跟着轮次涨。
void TestFullLoadReusesCallbacks() {
    constexpr int kProducers = 4;
    constexpr int kEach = 2000;
    constexpr int kTotal = kProducers * kEach;
    Service::Options options;
    options.tick = 100us;
    options.queue_capacity = 8192;
    options.callback_workers = 2;
    options.max_callback_threads = 4;
    options.callback_queue_capacity = 4096;
    Service service(std::move(options));
    std::vector<std::vector<Service::Timer>> timers(kProducers);
    std::atomic<int> fired{0};
    std::size_t baseline = 0;
    for (int round = 0; round < 3; ++round) {
        const int target = (round + 1) * kTotal;
        std::vector<std::thread> producers;
        const auto begin = std::chrono::steady_clock::now();
        for (int producer = 0; producer < kProducers; ++producer) {
            producers.emplace_back([&, producer] {
                auto& mine = timers[static_cast<std::size_t>(producer)];
                if (mine.empty()) {
                    mine.reserve(kEach);
                    for (int i = 0; i < kEach; ++i) mine.push_back(service.CreateTimer());
                }
                for (auto& timer : mine) {
                    for (;;) {
                        auto status = timer.ArmAfter(0ms, [&] {
                            fired.fetch_add(1, std::memory_order_relaxed);
                        });
                        if (status) break;
                        if (status.error().code != infra::Errc::queue_full)
                            throw std::runtime_error(status.error().ToString());
                        std::this_thread::yield();
                    }
                }
            });
        }
        for (auto& producer : producers) producer.join();
        const auto deadline = begin + 30s;
        while (fired.load(std::memory_order_acquire) < target) {
            if (std::chrono::steady_clock::now() > deadline)
                throw std::runtime_error("timer full load timed out");
            std::this_thread::yield();
        }
        const auto rss = StatusValue("VmRSS:");
        const auto threads = StatusValue("Threads:");
        if (round == 0) baseline = rss;
        else if (baseline > 0 && rss > baseline) {
#if !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__)
            INFRA_CHECK(rss - baseline < 16384);
#endif
        }
        if (threads > 0) INFRA_CHECK(threads < 32);
        std::cout << "service_full_load," << kTotal << ',' << round << ',' << rss << ','
                  << threads << '\n';
    }
    INFRA_CHECK(service.Shutdown());
}
} // namespace

int main() {
    try {
        TestOrderingCancelAndShutdown();
        TestDestructorCancelsAndProducers();
        TestQueueFullBurst();
        TestInvalidDelayAndMove();
        TestHandlerThrowStillFiresNextAndPastDeadline();
        TestManyShortTimersAndPeriodicRearm();
        TestQueueFullKeepsPreviousArm();
        TestBlockedCallbackDoesNotStallOtherTimers();
        TestRepeatedUnresponsiveCallbackIsReclaimed();
        TestCancelledInvocationDoesNotClearSlowStrikes();
        TestManyCancelsShareOneWait();
        TestFullLoadReusesCallbacks();
        std::cout << "infra_timer_service_tests: PASS\n";
        return 0;
    } catch (const std::exception& exception) {
        std::cerr << "infra_timer_service_tests: FAIL: " << exception.what() << '\n';
        return 1;
    }
}
