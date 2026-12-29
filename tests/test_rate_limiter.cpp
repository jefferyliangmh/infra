#include "infra/execution/rate_limiter.hpp"
#include "test_support.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <latch>
#include <limits>
#include <ratio>
#include <thread>
#include <vector>

namespace {
struct ManualClock final {
    using rep = std::int64_t;
    using period = std::ratio<1>;
    using duration = std::chrono::seconds;
    using time_point = std::chrono::time_point<ManualClock>;
    static constexpr bool is_steady = true;

    static time_point now() noexcept {
        return time_point{duration{ticks.load(std::memory_order_relaxed)}};
    }
    static void Advance(duration amount) noexcept {
        ticks.fetch_add(amount.count(), std::memory_order_relaxed);
    }
    inline static std::atomic<rep> ticks{0};
};

struct NanoClock final {
    using rep = std::int64_t;
    using period = std::nano;
    using duration = std::chrono::duration<rep, period>;
    using time_point = std::chrono::time_point<NanoClock>;
    static constexpr bool is_steady = true;

    static time_point now() noexcept {
        return time_point{duration{ticks.load(std::memory_order_relaxed)}};
    }
    static void Advance(duration amount) noexcept {
        ticks.fetch_add(amount.count(), std::memory_order_relaxed);
    }
    inline static std::atomic<rep> ticks{0};
};

void TestFractionalRefillAccumulates() {
    using infra::execution::BasicTokenBucket;
    NanoClock::ticks.store(0, std::memory_order_relaxed);
    BasicTokenBucket<NanoClock> bucket(100, NanoClock::now());
    for (int step = 0; step < 9; ++step) {
        NanoClock::Advance(std::chrono::milliseconds{1});
        INFRA_CHECK(bucket.ConsumeAvailable(100, NanoClock::now()) == 0);
    }
    NanoClock::Advance(std::chrono::milliseconds{1});
    INFRA_CHECK(bucket.ConsumeAvailable(100, NanoClock::now()) == 1);
}

void TestHugeRateDoesNotExceedBurst() {
    using infra::execution::BasicTokenBucket;
    const std::uint64_t rates[] = {
        ((1ull << 53) + 3) * 10,
        ((1ull << 53) + 1) * 10,
        (std::numeric_limits<std::uint64_t>::max)(),
    };
    for (const auto rate : rates) {
        ManualClock::ticks.store(0, std::memory_order_relaxed);
        BasicTokenBucket<ManualClock> bucket(rate, ManualClock::time_point{});
        const auto burst = bucket.BurstCapacity();
        INFRA_CHECK(burst == rate / 10);
        const auto later = ManualClock::time_point{std::chrono::seconds{1}};
        INFRA_CHECK(bucket.ConsumeAvailable(
                        (std::numeric_limits<std::uint64_t>::max)(), later) == burst);
        INFRA_CHECK(bucket.ConsumeAvailable(1, later) == 0);

        BasicTokenBucket<ManualClock> again(rate, ManualClock::time_point{});
        INFRA_CHECK(!again.TryAcquire(burst + 1, later));
        INFRA_CHECK(again.TryAcquire(burst, later));
        INFRA_CHECK(!again.TryAcquire(1, later));
    }
}

bool WaitForPendingExact(
    const infra::execution::RateLimiter& limiter, std::size_t expected) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (limiter.PendingRequests() != expected && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::yield();
    }
    return limiter.PendingRequests() == expected;
}

bool WaitForPending(
    const infra::execution::RateLimiter& limiter,
    std::size_t expected) {
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (limiter.PendingRequests() < expected &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::yield();
    }
    return limiter.PendingRequests() >= expected;
}

void TestTokenBucketWithManualClock() {
    using infra::execution::BasicTokenBucket;
    ManualClock::ticks.store(0, std::memory_order_relaxed);

    BasicTokenBucket<ManualClock> bucket(100, ManualClock::now());
    auto now = ManualClock::now();
    INFRA_CHECK(bucket.Rate() == 100);
    INFRA_CHECK(bucket.BurstCapacity() == 4096);
    INFRA_CHECK(!bucket.TryAcquire(1, now)); // initial bucket starts empty

    ManualClock::Advance(std::chrono::seconds{10});
    now = ManualClock::now();
    INFRA_CHECK(bucket.TryAcquire(1000, now));
    INFRA_CHECK(!bucket.TryAcquire(501, now)); // exactly 1000 bytes were available

    ManualClock::Advance(std::chrono::seconds{60});
    now = ManualClock::now();
    INFRA_CHECK(bucket.TryAcquire(4096, now)); // refill is capped at burst capacity

    bucket.SetRate(200, now);
    INFRA_CHECK(bucket.Rate() == 200);
    ManualClock::Advance(std::chrono::seconds{10});
    now = ManualClock::now();
    INFRA_CHECK(bucket.TryAcquire(2000, now));

    bucket.SetRate(0, now);
    INFRA_CHECK(bucket.TryAcquire(
        (std::numeric_limits<std::uint64_t>::max)(), now));
}

void TestUnlimitedAndTryAcquire() {
    infra::execution::RateLimiter limiter(0);
    INFRA_CHECK(limiter.Rate() == 0);
    INFRA_CHECK(limiter.TryAcquire(4 * 1024 * 1024));
    INFRA_CHECK(limiter.Acquire(16 * 1024));
    INFRA_CHECK(limiter.PendingRequests() == 0);
}

void TestDynamicRateUnblocksWaiter() {
    infra::execution::RateLimiter limiter(1);
    std::latch started{1};
    infra::Status result;
    std::thread waiter([&] {
        started.count_down();
        result = limiter.Acquire(100000);
    });
    started.wait();

    const bool enqueued = WaitForPending(limiter, 1);
    limiter.SetRate(0);
    waiter.join();
    INFRA_CHECK(enqueued);
    INFRA_CHECK(result.has_value());
    INFRA_CHECK(limiter.PendingRequests() == 0);
}

void TestCancellationRemovesWaiter() {
    infra::execution::RateLimiter limiter(1);
    std::latch started{1};
    std::stop_source source;
    infra::Status result;
    std::thread waiter([&] {
        started.count_down();
        result = limiter.Acquire(100000, source.get_token());
    });
    started.wait();

    const bool enqueued = WaitForPending(limiter, 1);
    source.request_stop();
    waiter.join();

    INFRA_CHECK(enqueued);
    INFRA_CHECK(!result.has_value());
    INFRA_CHECK(result.error().code == infra::Errc::cancelled);
    INFRA_CHECK(limiter.PendingRequests() == 0);
}

 
void TestIncreasingRateWakesAndRefillsWaiter() {
    infra::execution::RateLimiter limiter(1);
    std::latch started{1};
    std::stop_source source;
    infra::Status result;
    std::atomic<bool> done{false};

    std::thread waiter([&] {
        started.count_down();
        result = limiter.Acquire(4096, source.get_token());
        done.store(true, std::memory_order_release);
    });
    started.wait();
    const bool enqueued = WaitForPending(limiter, 1);

    // At 1 byte/s this request would wait for a long time. Increasing the rate
    // must wake the current waiter and recalculate against the new rate.
    limiter.SetRate(100000);
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (!done.load(std::memory_order_acquire) &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::yield();
    }

    const bool completed_after_update = done.load(std::memory_order_acquire);
    if (!completed_after_update) source.request_stop();
    waiter.join();

    INFRA_CHECK(enqueued);
    INFRA_CHECK(completed_after_update);
    INFRA_CHECK(result.has_value());
    INFRA_CHECK(limiter.PendingRequests() == 0);
}

void TestCancellationRemovesNonHeadWaiter() {
    infra::execution::RateLimiter limiter(1);
    std::stop_source middle_stop;
    infra::Status first_result;
    infra::Status middle_result;
    infra::Status last_result;

    // Enqueue in a controlled order so the stopped waiter is guaranteed to be
    // between two live requests (FIFO order is enqueue order, not thread start).
    std::thread first([&] {
        first_result = limiter.Acquire(100000, {});
    });
    const bool first_enqueued = WaitForPendingExact(limiter, 1);

    std::thread middle([&] {
        middle_result = limiter.Acquire(100000, middle_stop.get_token());
    });
    const bool middle_enqueued = WaitForPendingExact(limiter, 2);

    std::thread last([&] {
        last_result = limiter.Acquire(100000, {});
    });
    const bool last_enqueued = WaitForPendingExact(limiter, 3);

    middle_stop.request_stop();
    const bool middle_removed = WaitForPendingExact(limiter, 2);
    limiter.SetRate(0);

    first.join();
    middle.join();
    last.join();

    INFRA_CHECK(first_enqueued);
    INFRA_CHECK(middle_enqueued);
    INFRA_CHECK(last_enqueued);
    INFRA_CHECK(middle_removed);
    INFRA_CHECK(first_result.has_value());
    INFRA_CHECK(!middle_result.has_value());
    INFRA_CHECK(middle_result.error().code == infra::Errc::cancelled);
    INFRA_CHECK(last_result.has_value());
    INFRA_CHECK(limiter.PendingRequests() == 0);
}

void TestFifoAndTryAcquireDoesNotBypass() {
    // The head request needs many more tokens. A later one-byte request must not
    // use the partially replenished budget while the head request is still queued.
    infra::execution::RateLimiter limiter(1000);
    std::latch first_started{1};
    std::latch second_started{1};
    std::stop_source first_stop;
    infra::Status first_result;
    infra::Status second_result;
    std::atomic<bool> second_done{false};

    std::thread first([&] {
        first_started.count_down();
        first_result = limiter.Acquire(100000, first_stop.get_token());
    });
    first_started.wait();
    const bool first_enqueued = WaitForPending(limiter, 1);

    std::thread second([&] {
        second_started.count_down();
        second_result = limiter.Acquire(1);
        second_done.store(true, std::memory_order_release);
    });
    second_started.wait();
    const bool second_enqueued = WaitForPending(limiter, 2);

    // Refill at 1000 bytes/s. After 150ms the one-byte waiter has ample budget
    // if it were allowed to bypass the FIFO head; the head still needs a large burst.
    std::this_thread::sleep_for(std::chrono::milliseconds{150});
    const bool bypassed = second_done.load(std::memory_order_acquire);
    const bool try_bypassed = limiter.TryAcquire(1);

    first_stop.request_stop();
    first.join();
    second.join();

    INFRA_CHECK(first_enqueued);
    INFRA_CHECK(second_enqueued);
    INFRA_CHECK(!bypassed);
    INFRA_CHECK(!try_bypassed);
    INFRA_CHECK(!first_result.has_value());
    INFRA_CHECK(first_result.error().code == infra::Errc::cancelled);
    INFRA_CHECK(second_result.has_value());
    INFRA_CHECK(second_done.load(std::memory_order_acquire));
    INFRA_CHECK(limiter.PendingRequests() == 0);
}
} // namespace

int main() {
    try {
        TestTokenBucketWithManualClock();
        TestFractionalRefillAccumulates();
        TestHugeRateDoesNotExceedBurst();
        TestUnlimitedAndTryAcquire();
        TestDynamicRateUnblocksWaiter();
        TestIncreasingRateWakesAndRefillsWaiter();
        TestCancellationRemovesWaiter();
        TestCancellationRemovesNonHeadWaiter();
        TestFifoAndTryAcquireDoesNotBypass();
        std::cout << "infra_execution_tests: PASS\n";
        return 0;
    } catch (const std::exception& exception) {
        std::cerr << "infra_execution_tests: FAIL: " << exception.what() << '\n';
        return 1;
    }
}
