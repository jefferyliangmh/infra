#include "infra/time/timer_service.hpp"
#include "infra/time/timing_wheel.hpp"
#include "test_support.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <latch>
#include <memory>
#include <optional>
#include <stdexcept>
#include <thread>
#include <vector>

namespace {
using namespace std::chrono_literals;
using Service = infra::time::TimerService;

std::atomic<int> g_alloc_budget{0};

void FailAllocation() {
    int left = g_alloc_budget.load(std::memory_order_relaxed);
    while (left > 0 && !g_alloc_budget.compare_exchange_weak(
                           left, left - 1, std::memory_order_relaxed)) {
    }
    if (left > 0) throw std::bad_alloc{};
}

struct ManualClock {
    using duration = std::chrono::nanoseconds;
    using rep = duration::rep;
    using period = duration::period;
    using time_point = std::chrono::time_point<ManualClock, duration>;
    static constexpr bool is_steady = true;
    static time_point now() noexcept { return time_point{}; }
};

using Wheel = infra::time::TimingWheel<ManualClock>;

Wheel::TimePoint At(std::uint64_t tick) {
    return Wheel::TimePoint{std::chrono::microseconds(tick)};
}

Wheel::Options WheelOptions() {
    Wheel::Options options;
    options.tick = std::chrono::microseconds(1);
    options.on_allocate = FailAllocation;
    return options;
}

void Require(infra::Status status) {
    if (!status) throw std::runtime_error(status.error().ToString());
}

bool WaitUntil(const std::atomic<int>& value, int expected, std::chrono::milliseconds budget) {
    const auto deadline = std::chrono::steady_clock::now() + budget;
    while (value.load(std::memory_order_acquire) < expected) {
        if (std::chrono::steady_clock::now() > deadline) return false;
        std::this_thread::sleep_for(1ms);
    }
    return true;
}

void TestCreateTimerAllocationFailureLeavesWheelUsable() {
    g_alloc_budget.store(1, std::memory_order_relaxed);
    Wheel wheel(WheelOptions(), At(0));
    bool threw = false;
    try {
        (void)wheel.CreateTimer();
    } catch (const std::bad_alloc&) {
        threw = true;
    }
    INFRA_CHECK(threw);
    INFRA_CHECK(wheel.Size() == 0);
    g_alloc_budget.store(0, std::memory_order_relaxed);
    auto timer = wheel.CreateTimer();
    int fired = 0;
    Require(timer.ArmAt(At(1), [&] { ++fired; }));
    wheel.AdvanceTo(At(1));
    INFRA_CHECK(fired == 1);
    INFRA_CHECK(wheel.Size() == 0);
}

void TestOverflowInsertFailureFiresAtCurrentTick() {
    g_alloc_budget.store(0, std::memory_order_relaxed);
    int handler_throws = 0;
    Wheel::Options options = WheelOptions();
    options.error_handler = [&](std::exception_ptr) {
        ++handler_throws;
        throw std::runtime_error("handler");
    };
    Wheel wheel(std::move(options), At(0));
    std::vector<int> fired;
    auto near = wheel.CreateTimer();
    auto far = wheel.CreateTimer();
    Require(near.ArmAt(At(10), [&] { fired.push_back(10); }));
    constexpr std::uint64_t kHorizon = std::uint64_t{1} << 32;
    g_alloc_budget.store(1, std::memory_order_relaxed);
    Require(far.ArmAt(At(kHorizon + 5), [&] { fired.push_back(1); }));
    INFRA_CHECK(wheel.FailureCount() == 1);
    INFRA_CHECK(handler_throws == 1);
    INFRA_CHECK(far.Armed());
    INFRA_CHECK(wheel.Size() == 2);
    g_alloc_budget.store(0, std::memory_order_relaxed);
    wheel.AdvanceTo(At(10));
    INFRA_CHECK((fired == std::vector<int>{1, 10}));
    INFRA_CHECK(wheel.Size() == 0);
}

void TestSnapshotAllocationFailureDoesNotStickTheWheel() {
    g_alloc_budget.store(0, std::memory_order_relaxed);
    Wheel wheel(WheelOptions(), At(0));
    constexpr std::uint64_t kHorizon = std::uint64_t{1} << 32;
    int fired = 0;
    int neighbor = 0;
    auto overflow = wheel.CreateTimer();
    auto soon = wheel.CreateTimer();
    Require(overflow.ArmAt(At(kHorizon + 100), [&] { ++fired; }));
    Require(soon.ArmAt(At(4), [&] { ++neighbor; }));
    wheel.AdvanceTo(At(4));
    INFRA_CHECK(neighbor == 1);
    INFRA_CHECK(overflow.Armed());
    INFRA_CHECK(wheel.Size() == 1);

    g_alloc_budget.store(1, std::memory_order_relaxed);
    bool threw = false;
    try {
        wheel.AdvanceTo(At(kHorizon - 10));
    } catch (const std::bad_alloc&) {
        threw = true;
    }
    INFRA_CHECK(threw);
    INFRA_CHECK(overflow.Armed());
    INFRA_CHECK(wheel.Size() == 1);
    INFRA_CHECK(fired == 0);
    g_alloc_budget.store(0, std::memory_order_relaxed);
    wheel.AdvanceTo(At(kHorizon + 100));
    INFRA_CHECK(fired == 1);
    INFRA_CHECK(!overflow.Armed());
    INFRA_CHECK(wheel.Size() == 0);

    int again = 0;
    auto follow = wheel.CreateTimer();
    Require(follow.ArmAt(At(kHorizon + 101), [&] { ++again; }));
    wheel.AdvanceTo(At(kHorizon + 101));
    INFRA_CHECK(again == 1);
}

void TestCallbackAndHandlerFaultsDoNotSkipNeighbors() {
    g_alloc_budget.store(0, std::memory_order_relaxed);
    int handler = 0;
    Wheel::Options options = WheelOptions();
    options.error_handler = [&](std::exception_ptr) {
        ++handler;
        throw std::runtime_error("handler");
    };
    Wheel wheel(std::move(options), At(0));
    std::vector<int> fired;
    auto first = wheel.CreateTimer();
    auto boom = wheel.CreateTimer();
    auto third = wheel.CreateTimer();
    Require(first.ArmAt(At(3), [&] { fired.push_back(1); }));
    Require(boom.ArmAt(At(3), [&] {
        fired.push_back(2);
        throw std::bad_alloc{};
    }));
    Require(third.ArmAt(At(3), [&] { fired.push_back(3); }));
    wheel.AdvanceTo(At(3));
    INFRA_CHECK((fired == std::vector<int>{1, 2, 3}));
    INFRA_CHECK(wheel.FailureCount() == 1);
    INFRA_CHECK(handler == 1);
    INFRA_CHECK(wheel.Size() == 0);
}

struct Gate {
    std::latch entered{1};
    std::latch release{1};
    std::latch finished{1};
};

Service::Options FaultServiceOptions() {
    Service::Options options;
    options.tick = 1ms;
    options.callback_workers = 1;
    options.max_callback_threads = 1;
    options.callback_queue_capacity = 1;
    options.callback_timeout = 40ms;
    options.max_slow_callbacks = 3;
    options.on_allocate = FailAllocation;
    return options;
}

void TestOverflowFailureCancelDoesNotLeakSize() {
    g_alloc_budget.store(0, std::memory_order_relaxed);
    Wheel::Timer* victim = nullptr;
    Wheel::Options options = WheelOptions();
    options.error_handler = [&](std::exception_ptr) {
        if (victim != nullptr) victim->Cancel();
    };
    Wheel wheel(std::move(options), At(0));
    auto timer = wheel.CreateTimer();
    victim = &timer;
    constexpr std::uint64_t kHorizon = std::uint64_t{1} << 32;
    g_alloc_budget.store(1, std::memory_order_relaxed);
    Require(timer.ArmAt(At(kHorizon + 5), [] {}));
    INFRA_CHECK(!timer.Armed());
    INFRA_CHECK(wheel.Size() == 0);
    g_alloc_budget.store(0, std::memory_order_relaxed);
    int fired = 0;
    auto other = wheel.CreateTimer();
    Require(other.ArmAt(At(1), [&] { ++fired; }));
    wheel.AdvanceTo(At(1));
    INFRA_CHECK(fired == 1);
    INFRA_CHECK(!other.Armed());
    INFRA_CHECK(wheel.Size() == 0);
}

void TestOverflowFailureAdvanceDoesNotLeakSize() {
    g_alloc_budget.store(0, std::memory_order_relaxed);
    Wheel* wheel_ptr = nullptr;
    int fired = 0;
    Wheel::Options options = WheelOptions();
    options.error_handler = [&](std::exception_ptr) {
        if (wheel_ptr != nullptr) wheel_ptr->AdvanceTo(At(0));
    };
    Wheel wheel(std::move(options), At(0));
    wheel_ptr = &wheel;
    auto timer = wheel.CreateTimer();
    constexpr std::uint64_t kHorizon = std::uint64_t{1} << 32;
    g_alloc_budget.store(1, std::memory_order_relaxed);
    Require(timer.ArmAt(At(kHorizon + 5), [&] { ++fired; }));
    INFRA_CHECK(fired == 1);
    INFRA_CHECK(!timer.Armed());
    INFRA_CHECK(wheel.Size() == 0);
    g_alloc_budget.store(0, std::memory_order_relaxed);
}

void TestDeferredTimerDestroyedOnDriverIsNotUsedAfterFree() {
    g_alloc_budget.store(0, std::memory_order_relaxed);
    auto gate = std::make_shared<Gate>();
    std::optional<Service::Timer> held;
    std::atomic<bool> dropped{false};
    Service::Options options = FaultServiceOptions();
    options.callback_timeout = 30s;
    options.max_slow_callbacks = 100;
    options.error_handler = [&](std::exception_ptr) {
        if (held) held.reset();
        dropped.store(true, std::memory_order_release);
    };
    Service service(std::move(options));
    auto blocker = service.CreateTimer();
    auto queued = service.CreateTimer();
    held = service.CreateTimer();
    INFRA_CHECK(blocker.ArmAfter(0ms, [gate] {
        gate->entered.count_down();
        gate->release.wait();
        gate->finished.count_down();
    }));
    gate->entered.wait();
    std::atomic<int> ran{0};
    INFRA_CHECK(queued.ArmAfter(0ms, [&] { ran.fetch_add(1, std::memory_order_relaxed); }));
    INFRA_CHECK(held->ArmAfter(0ms, [&] { ran.fetch_add(1, std::memory_order_relaxed); }));
    std::this_thread::sleep_for(80ms);
    g_alloc_budget.store(1, std::memory_order_relaxed);
    auto probe = service.CreateTimer();
    INFRA_CHECK(probe.ArmAfter(std::chrono::milliseconds(std::uint64_t{1} << 32), [] {}));
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (!dropped.load(std::memory_order_acquire)) {
        if (std::chrono::steady_clock::now() > deadline)
            throw std::runtime_error("driver did not report the allocation failure");
        std::this_thread::sleep_for(1ms);
    }
    INFRA_CHECK(!held.has_value());
    INFRA_CHECK(ran.load(std::memory_order_acquire) == 0);
    g_alloc_budget.store(0, std::memory_order_relaxed);
    gate->release.count_down();
    INFRA_CHECK(WaitUntil(ran, 1, 2s));
    std::this_thread::sleep_for(40ms);
    INFRA_CHECK(ran.load(std::memory_order_acquire) == 1);
    gate->finished.wait();
    INFRA_CHECK(service.Shutdown());
}

void TestCallbackQueueFullDefersThenRuns() {
    g_alloc_budget.store(0, std::memory_order_relaxed);
    auto gate = std::make_shared<Gate>();
    Service service(FaultServiceOptions());
    auto blocker = service.CreateTimer();
    INFRA_CHECK(blocker.ArmAfter(0ms, [gate] {
        gate->entered.count_down();
        gate->release.wait();
        gate->finished.count_down();
    }));
    gate->entered.wait();

    std::atomic<int> filler{0};
    std::atomic<int> victim{0};
    auto queued = service.CreateTimer();
    auto held = service.CreateTimer();
    INFRA_CHECK(queued.ArmAfter(0ms, [&] { filler.fetch_add(1, std::memory_order_relaxed); }));
    INFRA_CHECK(held.ArmAfter(0ms, [&] { victim.fetch_add(1, std::memory_order_relaxed); }));
    std::this_thread::sleep_for(40ms);
    INFRA_CHECK(filler.load(std::memory_order_acquire) == 0);
    INFRA_CHECK(victim.load(std::memory_order_acquire) == 0);

    gate->release.count_down();
    INFRA_CHECK(WaitUntil(filler, 1, 2s));
    INFRA_CHECK(WaitUntil(victim, 1, 2s));
    gate->finished.wait();
    INFRA_CHECK(service.Shutdown());
}

void TestCancelDropsDeferredCallback() {
    g_alloc_budget.store(0, std::memory_order_relaxed);
    auto gate = std::make_shared<Gate>();
    Service service(FaultServiceOptions());
    auto blocker = service.CreateTimer();
    INFRA_CHECK(blocker.ArmAfter(0ms, [gate] {
        gate->entered.count_down();
        gate->release.wait();
        gate->finished.count_down();
    }));
    gate->entered.wait();

    std::atomic<int> filler{0};
    std::atomic<int> victim{0};
    auto queued = service.CreateTimer();
    auto held = service.CreateTimer();
    INFRA_CHECK(queued.ArmAfter(0ms, [&] { filler.fetch_add(1, std::memory_order_relaxed); }));
    INFRA_CHECK(held.ArmAfter(0ms, [&] { victim.fetch_add(1, std::memory_order_relaxed); }));
    std::this_thread::sleep_for(40ms);
    held.Cancel();
    gate->release.count_down();
    INFRA_CHECK(WaitUntil(filler, 1, 2s));
    std::this_thread::sleep_for(40ms);
    INFRA_CHECK(victim.load(std::memory_order_acquire) == 0);
    gate->finished.wait();
    INFRA_CHECK(service.Shutdown());
}

void TestShutdownDropsDeferredAndReturnsWhileBlocked() {
    g_alloc_budget.store(0, std::memory_order_relaxed);
    auto gate = std::make_shared<Gate>();
    const auto started = std::chrono::steady_clock::now();
    {
        Service service(FaultServiceOptions());
        auto blocker = service.CreateTimer();
        INFRA_CHECK(blocker.ArmAfter(0ms, [gate] {
            gate->entered.count_down();
            gate->release.wait();
            gate->finished.count_down();
        }));
        gate->entered.wait();
        std::atomic<int> dropped{0};
        auto queued = service.CreateTimer();
        auto held = service.CreateTimer();
        INFRA_CHECK(queued.ArmAfter(0ms, [&] { dropped.fetch_add(1, std::memory_order_relaxed); }));
        INFRA_CHECK(held.ArmAfter(0ms, [&] { dropped.fetch_add(1, std::memory_order_relaxed); }));
        std::this_thread::sleep_for(40ms);
        const auto shutdown_at = std::chrono::steady_clock::now();
        INFRA_CHECK(service.Shutdown());
        INFRA_CHECK(std::chrono::steady_clock::now() - shutdown_at < 500ms);
        INFRA_CHECK(dropped.load(std::memory_order_acquire) == 0);
    }
    INFRA_CHECK(std::chrono::steady_clock::now() - started < 2s);
    gate->release.count_down();
    gate->finished.wait();
}

void TestAllocationFailureStillDeliversCallback() {
    g_alloc_budget.store(100000, std::memory_order_relaxed);
    Service::Options options;
    options.tick = 1ms;
    options.callback_workers = 2;
    options.on_allocate = FailAllocation;
    std::atomic<int> fired{0};
    Service service(std::move(options));
    std::vector<Service::Timer> timers;
    constexpr int kCount = 8;
    for (int i = 0; i < kCount; ++i) {
        timers.push_back(service.CreateTimer());
        INFRA_CHECK(timers.back().ArmAfter(1h, [&] { fired.fetch_add(1, std::memory_order_relaxed); }));
    }
    INFRA_CHECK(WaitUntil(fired, kCount, 2s));
    g_alloc_budget.store(0, std::memory_order_relaxed);
    auto later = service.CreateTimer();
    INFRA_CHECK(later.ArmAfter(0ms, [&] { fired.fetch_add(1, std::memory_order_relaxed); }));
    INFRA_CHECK(WaitUntil(fired, kCount + 1, 2s));
    INFRA_CHECK(service.Shutdown());
}

void TestThrowingCallbacksDoNotStopTheService() {
    g_alloc_budget.store(0, std::memory_order_relaxed);
    std::atomic<int> handler{0};
    Service::Options options;
    options.tick = 1ms;
    options.error_handler = [&](std::exception_ptr) {
        handler.fetch_add(1, std::memory_order_relaxed);
        throw std::runtime_error("handler");
    };
    Service service(std::move(options));
    std::atomic<int> fired{0};
    auto boom = service.CreateTimer();
    auto next = service.CreateTimer();
    INFRA_CHECK(boom.ArmAfter(0ms, [] { throw std::bad_alloc{}; }));
    INFRA_CHECK(next.ArmAfter(0ms, [&] { fired.fetch_add(1, std::memory_order_release); }));
    INFRA_CHECK(WaitUntil(fired, 1, 2s));
    INFRA_CHECK(WaitUntil(handler, 1, 2s));
    INFRA_CHECK(service.FailureCount() >= 1);
    INFRA_CHECK(service.Shutdown());
}

void TestZeroTimeoutDoesNotReclaimBlockedTimer() {
    g_alloc_budget.store(0, std::memory_order_relaxed);
    Service::Options options;
    options.tick = 1ms;
    options.callback_workers = 1;
    options.max_callback_threads = 4;
    options.callback_timeout = Service::Duration::zero();
    options.max_slow_callbacks = 1;
    Service service(std::move(options));
    auto gate = std::make_shared<Gate>();
    auto blocker = service.CreateTimer();
    INFRA_CHECK(blocker.ArmAfter(0ms, [gate] {
        gate->entered.count_down();
        gate->release.wait();
        gate->finished.count_down();
    }));
    gate->entered.wait();
    std::atomic<int> other{0};
    auto healthy = service.CreateTimer();
    INFRA_CHECK(healthy.ArmAfter(0ms, [&] { other.store(1, std::memory_order_release); }));
    INFRA_CHECK(WaitUntil(other, 1, 1s));
    auto again = blocker.ArmAfter(0ms, [] {});
    INFRA_CHECK(again);
    gate->release.count_down();
    gate->finished.wait();
    INFRA_CHECK(service.Shutdown());
}

void TestFaultStormShutsDownCleanly() {
    g_alloc_budget.store(0, std::memory_order_relaxed);
    Service::Options options;
    options.tick = 1ms;
    options.callback_workers = 2;
    options.max_callback_threads = 8;
    options.callback_timeout = 50ms;
    options.max_slow_callbacks = 4;
    options.queue_capacity = 1024;
    std::atomic<int> handler{0};
    options.error_handler = [&](std::exception_ptr) {
        handler.fetch_add(1, std::memory_order_relaxed);
        throw std::runtime_error("storm handler");
    };
    Service service(std::move(options));
    std::atomic<bool> run{true};
    std::atomic<int> fired{0};
    std::atomic<int> accepted{0};
    std::vector<std::thread> producers;
    struct JoinProducers {
        std::atomic<bool>* run;
        std::vector<std::thread>* threads;
        ~JoinProducers() {
            run->store(false, std::memory_order_relaxed);
            for (auto& thread : *threads)
                if (thread.joinable()) thread.join();
        }
    } join_producers{&run, &producers};
    for (int producer = 0; producer < 3; ++producer) {
        producers.emplace_back([&, producer] {
            std::vector<Service::Timer> timers;
            int index = 0;
            while (run.load(std::memory_order_relaxed)) {
                if (timers.size() < 32) timers.push_back(service.CreateTimer());
                auto& timer = timers[static_cast<std::size_t>(index % timers.size())];
                const bool crash = (index + producer) % 5 == 0;
                auto status = timer.ArmAfter(0ms, [&, crash] {
                    fired.fetch_add(1, std::memory_order_relaxed);
                    if (crash) throw std::runtime_error("storm");
                });
                if (status) accepted.fetch_add(1, std::memory_order_relaxed);
                else if (status.error().code != infra::Errc::queue_full &&
                         status.error().code != infra::Errc::cancelled &&
                         status.error().code != infra::Errc::closed) {
                    throw std::runtime_error(status.error().ToString());
                }
                if (index % 7 == 0) timer.Cancel();
                ++index;
            }
        });
    }
    INFRA_CHECK(WaitUntil(fired, 1, 5s));
    run.store(false, std::memory_order_relaxed);
    for (auto& producer : producers) producer.join();
    const auto shutdown_at = std::chrono::steady_clock::now();
    INFRA_CHECK(service.Shutdown());
    INFRA_CHECK(std::chrono::steady_clock::now() - shutdown_at < 5s);
    INFRA_CHECK(handler.load(std::memory_order_acquire) > 0);
}

void TestDestroyServiceWhileCallbackBlockedDoesNotTerminate() {
    g_alloc_budget.store(0, std::memory_order_relaxed);
    for (int i = 0; i < 8; ++i) {
        auto gate = std::make_shared<Gate>();
        {
            Service::Options options;
            options.tick = 1ms;
            options.callback_workers = 2;
            options.max_callback_threads = 2;
            options.callback_timeout = Service::Duration::zero();
            Service service(std::move(options));
            auto blocker = service.CreateTimer();
            INFRA_CHECK(blocker.ArmAfter(0ms, [gate] {
                gate->entered.count_down();
                gate->release.wait();
                gate->finished.count_down();
            }));
            gate->entered.wait();
            const auto shutdown_at = std::chrono::steady_clock::now();
            INFRA_CHECK(service.Shutdown());
            INFRA_CHECK(std::chrono::steady_clock::now() - shutdown_at < 500ms);
        }
        gate->release.count_down();
        gate->finished.wait();
    }
}

void TestRepeatedServiceShutdownDoesNotTerminate() {
    g_alloc_budget.store(0, std::memory_order_relaxed);
    for (int i = 0; i < 40; ++i) {
        Service::Options options;
        options.tick = 1ms;
        options.callback_workers = 2;
        options.callback_timeout = 20ms;
        Service service(std::move(options));
        std::atomic<int> fired{0};
        std::vector<Service::Timer> timers;
        for (int n = 0; n < 8; ++n) {
            timers.push_back(service.CreateTimer());
            INFRA_CHECK(timers.back().ArmAfter(0ms, [&] {
                fired.fetch_add(1, std::memory_order_relaxed);
            }));
        }
        INFRA_CHECK(WaitUntil(fired, 8, 2s));
        INFRA_CHECK(service.Shutdown());
    }
}

void TestFaultLoadFinishes() {
    g_alloc_budget.store(0, std::memory_order_relaxed);
    constexpr int kWheel = 20000;
    Wheel wheel(WheelOptions(), At(0));
    std::vector<Wheel::Timer> timers;
    timers.reserve(kWheel);
    std::atomic<int> wheel_failures{0};
    int ran = 0;
    for (int i = 0; i < kWheel; ++i) {
        timers.push_back(wheel.CreateTimer());
        const bool crash = i % 32 == 0;
        Require(timers.back().ArmAt(At(static_cast<std::uint64_t>(i % 1000)), [&, crash] {
            ++ran;
            if (crash) {
                wheel_failures.fetch_add(1, std::memory_order_relaxed);
                throw std::runtime_error("wheel fault");
            }
        }));
    }
    const auto wheel_begin = std::chrono::steady_clock::now();
    wheel.AdvanceTo(At(1000));
    const auto wheel_elapsed = std::chrono::steady_clock::now() - wheel_begin;
    INFRA_CHECK(ran == kWheel);
    INFRA_CHECK(wheel.FailureCount() == static_cast<std::uint64_t>(kWheel / 32));
    INFRA_CHECK(wheel_elapsed < 3s);
    const auto wheel_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(wheel_elapsed).count();
    std::cout << "fault_wheel_expire,1," << kWheel << ',' << wheel_ns << ','
              << (wheel_ns == 0 ? 0.0 : static_cast<double>(kWheel) * 1.0e9 / static_cast<double>(wheel_ns))
              << '\n';

    constexpr int kProducers = 4;
    constexpr int kEach = 500;
    Service::Options options;
    options.tick = 100us;
    options.queue_capacity = 8192;
    options.callback_workers = 4;
    Service service(std::move(options));
    std::atomic<int> fired{0};
    const auto service_begin = std::chrono::steady_clock::now();
    std::vector<std::thread> producers;
    for (int producer = 0; producer < kProducers; ++producer) {
        producers.emplace_back([&, producer] {
            std::vector<Service::Timer> held;
            held.reserve(kEach);
            for (int i = 0; i < kEach; ++i) {
                held.push_back(service.CreateTimer());
                const bool crash = (i + producer) % 16 == 0;
                for (;;) {
                    auto status = held.back().ArmAfter(0ms, [&, crash] {
                        fired.fetch_add(1, std::memory_order_relaxed);
                        if (crash) throw std::runtime_error("service fault");
                    });
                    if (status) break;
                    if (status.error().code != infra::Errc::queue_full)
                        throw std::runtime_error(status.error().ToString());
                    std::this_thread::yield();
                }
            }
            const auto deadline = service_begin + 5s;
            while (fired.load(std::memory_order_acquire) < kProducers * kEach) {
                if (std::chrono::steady_clock::now() > deadline)
                    throw std::runtime_error("service fault load timed out");
                std::this_thread::yield();
            }
        });
    }
    for (auto& producer : producers) producer.join();
    INFRA_CHECK(fired.load(std::memory_order_acquire) == kProducers * kEach);
    const auto service_elapsed = std::chrono::steady_clock::now() - service_begin;
    INFRA_CHECK(service_elapsed < 5s);
    const auto service_ns =
        std::chrono::duration_cast<std::chrono::nanoseconds>(service_elapsed).count();
    const int total = kProducers * kEach;
    std::cout << "fault_service_arm_fire,4," << total << ',' << service_ns << ','
              << (service_ns == 0 ? 0.0
                                  : static_cast<double>(total) * 1.0e9 / static_cast<double>(service_ns))
              << '\n';
    INFRA_CHECK(service.Shutdown());
}
} // namespace

int main() {
    try {
        TestCreateTimerAllocationFailureLeavesWheelUsable();
        TestOverflowInsertFailureFiresAtCurrentTick();
        TestOverflowFailureCancelDoesNotLeakSize();
        TestOverflowFailureAdvanceDoesNotLeakSize();
        TestSnapshotAllocationFailureDoesNotStickTheWheel();
        TestCallbackAndHandlerFaultsDoNotSkipNeighbors();
        TestCallbackQueueFullDefersThenRuns();
        TestDeferredTimerDestroyedOnDriverIsNotUsedAfterFree();
        TestCancelDropsDeferredCallback();
        TestShutdownDropsDeferredAndReturnsWhileBlocked();
        TestAllocationFailureStillDeliversCallback();
        TestThrowingCallbacksDoNotStopTheService();
        TestZeroTimeoutDoesNotReclaimBlockedTimer();
        TestDestroyServiceWhileCallbackBlockedDoesNotTerminate();
        TestRepeatedServiceShutdownDoesNotTerminate();
        TestFaultStormShutsDownCleanly();
        TestFaultLoadFinishes();
        std::cout << "infra_timer_fault_tests: PASS\n";
        return 0;
    } catch (const std::exception& exception) {
        std::cerr << "infra_timer_fault_tests: FAIL: " << exception.what() << '\n';
        return 1;
    }
}
