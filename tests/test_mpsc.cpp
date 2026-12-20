#include "infra/concurrency/mpsc_queue.hpp"
#include "test_support.hpp"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <latch>
#include <memory>
#include <stdexcept>
#include <thread>
#include <vector>

namespace {
struct Item final {
    std::uint32_t producer;
    std::uint32_t sequence;
};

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

struct GateValue final {
    int value;
    GateValue(int input, std::latch* entered = nullptr,
              std::latch* release = nullptr) noexcept : value(input) {
        if (entered != nullptr) entered->count_down();
        if (release != nullptr) release->wait();
    }
    GateValue(GateValue&& other) noexcept : value(other.value) {}
    GateValue& operator=(GateValue&& other) noexcept {
        value = other.value;
        return *this;
    }
    GateValue(const GateValue&) = delete;
    GateValue& operator=(const GateValue&) = delete;
};

void TestCapacityAndReuse() {
    bool rejected = false;
    try {
        infra::concurrency::BoundedMpscQueue<int> invalid(3);
    } catch (const std::invalid_argument&) {
        rejected = true;
    }
    INFRA_CHECK(rejected);

    infra::concurrency::BoundedMpscQueue<std::uint64_t> queue(2);
    INFRA_CHECK(queue.Capacity() == 2);
    INFRA_CHECK(queue.TryPush(std::uint64_t{10}));
    INFRA_CHECK(queue.TryPush(std::uint64_t{20}));
    const auto full = queue.TryPush(std::uint64_t{30});
    INFRA_CHECK(!full && full.error().code == infra::Errc::queue_full);

    infra::concurrency::BoundedMpscQueue<MoveProbe> move_probe_queue(2);
    const auto first_probe = std::make_shared<std::atomic<bool>>(false);
    const auto second_probe = std::make_shared<std::atomic<bool>>(false);
    INFRA_CHECK(move_probe_queue.TryEmplace(first_probe));
    INFRA_CHECK(move_probe_queue.TryEmplace(second_probe));
    const auto retained_was_moved = std::make_shared<std::atomic<bool>>(false);
    MoveProbe retained(retained_was_moved);
    const auto rejected_probe = move_probe_queue.TryPush(std::move(retained));
    INFRA_CHECK(!rejected_probe &&
                rejected_probe.error().code == infra::Errc::queue_full);
    INFRA_CHECK(!retained_was_moved->load(std::memory_order_relaxed));
    INFRA_CHECK(move_probe_queue.TryPop().has_value());
    INFRA_CHECK(move_probe_queue.TryPop().has_value());
    INFRA_CHECK(queue.ApproximateSize() == 2);
    auto first = queue.TryPop();
    auto second = queue.TryPop();
    INFRA_CHECK(first && *first == 10);
    INFRA_CHECK(second && *second == 20);
    INFRA_CHECK(!queue.TryPop());

    for (std::uint64_t i = 0; i < 5000; ++i) {
        INFRA_CHECK(queue.TryPush(i));
        auto value = queue.TryPop();
        INFRA_CHECK(value && *value == i);
    }
    INFRA_CHECK(queue.ApproximateSize() == 0);
}

void TestConsumerDoesNotSkipUnpublishedReservation() {
    infra::concurrency::BoundedMpscQueue<GateValue> queue(4);
    std::latch first_constructor_entered{1};
    std::latch release_first_constructor{1};
    infra::Status first_status;

    std::thread first_producer([&] {
        first_status = queue.TryEmplace(
            1, &first_constructor_entered, &release_first_constructor);
    });
    first_constructor_entered.wait();

    INFRA_CHECK(queue.TryPush(GateValue{2}));
    // Producer two has published slot 1, but slot 0 is still reserved.
    // The single consumer must not skip the unpublished head reservation.
    INFRA_CHECK(!queue.TryPop());

    release_first_constructor.count_down();
    first_producer.join();
    INFRA_CHECK(first_status);

    auto first = queue.TryPop();
    auto second = queue.TryPop();
    INFRA_CHECK(first && first->value == 1);
    INFRA_CHECK(second && second->value == 2);
}

void TestMultipleProducersSingleConsumer() {
    constexpr std::size_t producer_count = 4;
    constexpr std::size_t per_producer = 20000;
    constexpr std::size_t total = producer_count * per_producer;
    infra::concurrency::BoundedMpscQueue<Item> queue(1024);
    std::atomic<bool> failed{false};
    std::vector<std::thread> producers;
    producers.reserve(producer_count);
    std::atomic<bool> stop_producers{false};

    for (std::size_t producer = 0; producer < producer_count; ++producer) {
        producers.emplace_back([&, producer] {
            for (std::size_t sequence = 0; sequence < per_producer; ++sequence) {
                const Item item{static_cast<std::uint32_t>(producer),
                                static_cast<std::uint32_t>(sequence)};
                for (;;) {
                    if (stop_producers.load(std::memory_order_relaxed)) return;
                    auto pushed = queue.TryPush(item);
                    if (pushed) break;
                    if (pushed.error().code != infra::Errc::queue_full) {
                        failed.store(true, std::memory_order_relaxed);
                        return;
                    }
                    std::this_thread::yield();
                }
            }
        });
    }

    std::vector<std::uint32_t> next_sequence(producer_count, 0);
    std::size_t consumed = 0;
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::seconds(10);
    while (consumed < total &&
           std::chrono::steady_clock::now() < deadline) {
        auto item = queue.TryPop();
        if (!item) {
            std::this_thread::yield();
            continue;
        }
        if (item->producer >= producer_count ||
            item->sequence != next_sequence[item->producer]) {
            failed.store(true, std::memory_order_relaxed);
        } else {
            ++next_sequence[item->producer];
        }
        ++consumed;
    }

    if (consumed != total)
        stop_producers.store(true, std::memory_order_relaxed);
    for (auto& producer : producers) producer.join();
    INFRA_CHECK(consumed == total);
    INFRA_CHECK(!failed.load(std::memory_order_relaxed));
    for (const auto count : next_sequence) INFRA_CHECK(count == per_producer);
    INFRA_CHECK(queue.ApproximateSize() == 0);
    INFRA_CHECK(!queue.TryPop());
}
} // namespace

int main() {
    try {
        TestCapacityAndReuse();
        TestConsumerDoesNotSkipUnpublishedReservation();
        TestMultipleProducersSingleConsumer();
        std::cout << "infra_mpsc_tests: PASS\n";
        return 0;
    } catch (const std::exception& exception) {
        std::cerr << "infra_mpsc_tests: FAIL: " << exception.what() << '\n';
        return 1;
    }
}
