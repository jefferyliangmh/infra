#include "infra/time/timer_service.hpp"
#include "test_support.hpp"

#include <atomic>
#include <chrono>
#include <functional>
#include <iostream>
#include <latch>
#include <memory>
#include <mutex>
#include <stdexcept>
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
    std::atomic<bool> saw_driver{false};
    std::atomic<int> second{0};
    auto early = service.CreateTimer();
    auto late = service.CreateTimer();
    auto boom = service.CreateTimer();
    auto follow = service.CreateTimer();
    INFRA_CHECK(early.ArmAfter(20ms, [&] {
        saw_driver.store(service.OnDriverThread(), std::memory_order_relaxed);
        phase.store(1, std::memory_order_release);
    }));
    INFRA_CHECK(late.ArmAfter(5s, [&] { long_fired.store(true, std::memory_order_release); }));
    INFRA_CHECK(boom.ArmAfter(20ms, [&] { throw std::runtime_error("service timer"); }));
    INFRA_CHECK(follow.ArmAfter(20ms, [&] { second.store(1, std::memory_order_release); }));

    INFRA_CHECK(WaitUntil(phase, 1, 2s));
    INFRA_CHECK(!long_fired.load(std::memory_order_acquire));
    INFRA_CHECK(saw_driver.load(std::memory_order_relaxed));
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

void TestQueueFullWhileDriverBlocked() {
    Service::Options options;
    options.tick = 1ms;
    options.queue_capacity = 2;
    Service service(std::move(options));
    std::latch entered(1);
    std::latch release(1);
    std::atomic<int> fired{0};
    auto blocking = service.CreateTimer();
    struct ReleaseGuard {
        std::latch& release;
        bool armed{true};
        ~ReleaseGuard() {
            if (armed) release.count_down();
        }
    } guard{release};
    INFRA_CHECK(blocking.ArmAfter(0ms, [&] {
        entered.count_down();
        release.wait();
        fired.fetch_add(1, std::memory_order_relaxed);
    }));
    entered.wait();

    std::vector<Service::Timer> held;
    int accepted = 0;
    int rejected = 0;
    for (int i = 0; i < 6; ++i) {
        auto timer = service.CreateTimer();
        auto status = timer.ArmAfter(0ms, [&] { fired.fetch_add(1, std::memory_order_relaxed); });
        if (status) {
            ++accepted;
            held.push_back(std::move(timer));
        } else {
            INFRA_CHECK(status.error().code == infra::Errc::queue_full);
            ++rejected;
            held.push_back(std::move(timer));
        }
    }
    INFRA_CHECK(accepted == 2);
    INFRA_CHECK(rejected == 4);
    guard.armed = false;
    release.count_down();
    INFRA_CHECK(WaitUntil(fired, 1 + accepted, 2s));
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
    INFRA_CHECK(!timer.Armed());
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

void TestQueueFullKeepsPreviousArm() {
    Service::Options options;
    options.tick = 1ms;
    options.queue_capacity = 2;
    Service service(std::move(options));
    std::latch entered(1);
    std::latch release(1);
    std::atomic<int> fired_a{0};
    std::atomic<int> fired_b{0};
    auto blocking = service.CreateTimer();
    struct ReleaseGuard {
        std::latch& release;
        bool armed{true};
        ~ReleaseGuard() {
            if (armed) release.count_down();
        }
    } guard{release};
    INFRA_CHECK(blocking.ArmAfter(0ms, [&] {
        entered.count_down();
        release.wait();
    }));
    entered.wait();

    auto kept = service.CreateTimer();
    bool kept_ok = false;
    int accepted = 0;
    std::vector<Service::Timer> held;
    bool rearm_ok = false;
    bool have_rearm_code = false;
    infra::Errc rearm_code = infra::Errc::queue_full;
    kept_ok = static_cast<bool>(kept.ArmAfter(0ms, [&] {
        fired_a.fetch_add(1, std::memory_order_release);
    }));
    if (kept_ok) ++accepted;
    for (int i = 0; i < 4; ++i) {
        auto timer = service.CreateTimer();
        auto status = timer.ArmAfter(0ms, [&] { fired_a.fetch_add(1, std::memory_order_relaxed); });
        if (status) ++accepted;
        held.push_back(std::move(timer));
    }
    auto rearm = kept.ArmAfter(0ms, [&] { fired_b.fetch_add(1, std::memory_order_release); });
    rearm_ok = static_cast<bool>(rearm);
    if (!rearm) {
        rearm_code = rearm.error().code;
        have_rearm_code = true;
    }

    guard.armed = false;
    release.count_down();
    const bool a_done = WaitUntil(fired_a, accepted, 2s);
    std::this_thread::sleep_for(50ms);
    const int b = fired_b.load(std::memory_order_acquire);
    INFRA_CHECK(kept_ok);
    INFRA_CHECK(!rearm_ok);
    INFRA_CHECK(have_rearm_code);
    INFRA_CHECK(rearm_code == infra::Errc::queue_full);
    INFRA_CHECK(accepted == 2);
    INFRA_CHECK(a_done);
    INFRA_CHECK(b == 0);
    INFRA_CHECK(service.Shutdown());
}
} // namespace

int main() {
    try {
        TestOrderingCancelAndShutdown();
        TestDestructorCancelsAndProducers();
        TestQueueFullWhileDriverBlocked();
        TestInvalidDelayAndMove();
        TestHandlerThrowStillFiresNextAndPastDeadline();
        TestManyShortTimersAndPeriodicRearm();
        TestQueueFullKeepsPreviousArm();
        std::cout << "infra_timer_service_tests: PASS\n";
        return 0;
    } catch (const std::exception& exception) {
        std::cerr << "infra_timer_service_tests: FAIL: " << exception.what() << '\n';
        return 1;
    }
}
