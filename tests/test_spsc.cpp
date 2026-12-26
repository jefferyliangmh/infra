#include "infra/concurrency/spsc_queue.hpp"
#include "test_support.hpp"

#include <atomic>
#include <cstdint>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <thread>
#include <vector>

namespace {
struct MoveProbe final {
    explicit MoveProbe(std::shared_ptr<std::atomic<bool>> moved) noexcept
        : moved_(std::move(moved)) {}
    MoveProbe(const MoveProbe&) = delete;
    MoveProbe& operator=(const MoveProbe&) = delete;
    MoveProbe(MoveProbe&& other) noexcept : moved_(std::move(other.moved_)) {
        if (moved_) moved_->store(true, std::memory_order_relaxed);
    }
    MoveProbe& operator=(MoveProbe&&) = delete;

private:
    std::shared_ptr<std::atomic<bool>> moved_;
};

void TestCapacityFifoAndReuse() {
    bool rejected = false;
    try {
        infra::concurrency::BoundedSpscQueue<int> invalid(3);
    } catch (const std::invalid_argument&) {
        rejected = true;
    }
    INFRA_CHECK(rejected);

    bool rejected_zero = false;
    try {
        infra::concurrency::BoundedSpscQueue<int> invalid(0);
    } catch (const std::invalid_argument&) {
        rejected_zero = true;
    }
    INFRA_CHECK(rejected_zero);

    infra::concurrency::BoundedSpscQueue<std::uint64_t> queue(1);
    INFRA_CHECK(queue.Capacity() == 1);
    INFRA_CHECK(queue.AtomicsAreLockFree() || !queue.AtomicsAreLockFree());
    INFRA_CHECK(!queue.TryPop().has_value());
    INFRA_CHECK(queue.TryPush(std::uint64_t{7}));
    INFRA_CHECK(queue.ApproximateSize() == 1);
    const auto full = queue.TryPush(std::uint64_t{8});
    INFRA_CHECK(!full && full.error().code == infra::Errc::queue_full);
    const auto first = queue.TryPop();
    INFRA_CHECK(first && *first == 7);
    INFRA_CHECK(queue.TryPush(std::uint64_t{9}));
    const auto second = queue.TryPop();
    INFRA_CHECK(second && *second == 9);
    INFRA_CHECK(!queue.TryPop().has_value());

    infra::concurrency::BoundedSpscQueue<std::uint64_t> wrapped(4);
    for (std::uint64_t value = 1; value <= 20; ++value) {
        INFRA_CHECK(wrapped.TryPush(value));
        const auto popped = wrapped.TryPop();
        INFRA_CHECK(popped && *popped == value);
    }
    for (std::uint64_t value = 1; value <= 4; ++value) INFRA_CHECK(wrapped.TryPush(value));
    INFRA_CHECK(!wrapped.TryPush(std::uint64_t{5}));
    for (std::uint64_t value = 1; value <= 4; ++value) {
        const auto popped = wrapped.TryPop();
        INFRA_CHECK(popped && *popped == value);
    }
}

void TestFullPushDoesNotMove() {
    infra::concurrency::BoundedSpscQueue<MoveProbe> queue(1);
    const auto occupied = std::make_shared<std::atomic<bool>>(false);
    INFRA_CHECK(queue.TryEmplace(occupied));
    const auto retained_was_moved = std::make_shared<std::atomic<bool>>(false);
    MoveProbe retained(retained_was_moved);
    const auto rejected = queue.TryPush(std::move(retained));
    INFRA_CHECK(!rejected && rejected.error().code == infra::Errc::queue_full);
    INFRA_CHECK(!retained_was_moved->load(std::memory_order_relaxed));
    INFRA_CHECK(queue.TryPop().has_value());
}

void TestConcurrentProducerAndConsumer() {
    constexpr int item_count = 200000;
    infra::concurrency::BoundedSpscQueue<std::uint64_t> queue(64);
    std::uint64_t received_sum = 0;
    std::thread consumer([&] {
        int seen = 0;
        std::uint64_t previous = 0;
        while (seen < item_count) {
            auto value = queue.TryPop();
            if (!value) continue;
            INFRA_CHECK(*value == previous + 1);
            previous = *value;
            received_sum += *value;
            ++seen;
        }
    });
    std::thread producer([&] {
        for (std::uint64_t value = 1; value <= item_count; ++value) {
            while (!queue.TryPush(value)) {}
        }
    });
    producer.join();
    consumer.join();
    const auto expected = static_cast<std::uint64_t>(item_count) *
                          static_cast<std::uint64_t>(item_count + 1) / 2;
    INFRA_CHECK(received_sum == expected);
    INFRA_CHECK(queue.ApproximateSize() == 0);
}

void TestDestructorDrains() {
    auto queue = std::make_unique<infra::concurrency::BoundedSpscQueue<MoveProbe>>(2);
    const auto moved = std::make_shared<std::atomic<bool>>(false);
    INFRA_CHECK(queue->TryEmplace(moved));
    queue.reset();
}
} // namespace

int main() {
    try {
        TestCapacityFifoAndReuse();
        TestFullPushDoesNotMove();
        TestConcurrentProducerAndConsumer();
        TestDestructorDrains();
        std::cout << "infra_spsc_tests: PASS\n";
        return 0;
    } catch (const std::exception& exception) {
        std::cerr << "infra_spsc_tests: FAIL: " << exception.what() << '\n';
        return 1;
    }
}
