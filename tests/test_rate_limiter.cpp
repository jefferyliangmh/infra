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

void TestFifoAndTryAcquireDoesNotBypass() {
    infra::execution::RateLimiter limiter(1);
    std::latch first_started{1};
    std::latch second_started{1};
    std::atomic<int> completion_order{0};
    std::atomic<int> first_order{0};
    std::atomic<int> second_order{0};

    std::thread first([&] {
        first_started.count_down();
        if (limiter.Acquire(100000)) {
            first_order.store(
                completion_order.fetch_add(1, std::memory_order_relaxed) + 1,
                std::memory_order_relaxed);
        }
    });
    first_started.wait();
    const bool first_enqueued = WaitForPending(limiter, 1);

    std::thread second([&] {
        second_started.count_down();
        if (limiter.Acquire(1)) {
            second_order.store(
                completion_order.fetch_add(1, std::memory_order_relaxed) + 1,
                std::memory_order_relaxed);
        }
    });
    second_started.wait();
    const bool second_enqueued = WaitForPending(limiter, 2);
    const bool try_bypassed = limiter.TryAcquire(1);

    limiter.SetRate(0);
    first.join();
    second.join();

    INFRA_CHECK(first_enqueued);
    INFRA_CHECK(second_enqueued);
    INFRA_CHECK(!try_bypassed);
    INFRA_CHECK(first_order.load(std::memory_order_relaxed) == 1);
    INFRA_CHECK(second_order.load(std::memory_order_relaxed) == 2);
}
} // namespace

int main() {
    try {
        TestTokenBucketWithManualClock();
        TestUnlimitedAndTryAcquire();
        TestDynamicRateUnblocksWaiter();
        TestCancellationRemovesWaiter();
        TestFifoAndTryAcquireDoesNotBypass();
        std::cout << "infra_execution_tests: PASS\n";
        return 0;
    } catch (const std::exception& exception) {
        std::cerr << "infra_execution_tests: FAIL: " << exception.what() << '\n';
        return 1;
    }
}
