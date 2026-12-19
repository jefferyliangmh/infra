#include "infra/concurrency/epoch_domain.hpp"
#include "test_support.hpp"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <latch>
#include <limits>
#include <memory>
#include <stdexcept>
#include <exception>
#include <thread>
#include <vector>

namespace {

void TestRetirementWaitsForOutermostGuard() {
    infra::concurrency::EpochDomain domain;
    auto participant_result = domain.RegisterParticipant();
    INFRA_CHECK(participant_result);
    auto participant = std::move(*participant_result);

    std::atomic<int> reclaimed{0};
    {
        auto outer_result = participant.Enter();
        INFRA_CHECK(outer_result);
        auto outer = std::move(*outer_result);
        {
            auto inner_result = participant.Enter();
            INFRA_CHECK(inner_result);
            auto inner = std::move(*inner_result);
            INFRA_CHECK(participant.Active());
            const auto still_active = participant.Quiescent();
            INFRA_CHECK(!still_active &&
                        still_active.error().code == infra::Errc::busy);

            INFRA_CHECK(domain.Retire([&reclaimed]() noexcept {
                reclaimed.fetch_add(1, std::memory_order_relaxed);
            }));
            INFRA_CHECK(domain.Collect() == 0);
            INFRA_CHECK(reclaimed.load(std::memory_order_relaxed) == 0);
        }
        INFRA_CHECK(participant.Active());
        INFRA_CHECK(domain.Collect() == 0);
    }

    INFRA_CHECK(!participant.Active());
    INFRA_CHECK(participant.Quiescent());
    INFRA_CHECK(reclaimed.load(std::memory_order_relaxed) == 1);
    INFRA_CHECK(domain.PendingRetirements() == 0);
}

void TestSynchronizeWaitsForPreexistingReader() {
    infra::concurrency::EpochDomain domain;
    auto participant_result = domain.RegisterParticipant();
    INFRA_CHECK(participant_result);
    auto participant = std::move(*participant_result);
    std::atomic<bool> synchronized{false};

    auto guard_result = participant.Enter();
    INFRA_CHECK(guard_result);
    auto guard = std::move(*guard_result);

    std::thread synchronizer([&] {
        const auto status = domain.Synchronize();
        synchronized.store(status.has_value(), std::memory_order_release);
    });

    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    INFRA_CHECK(!synchronized.load(std::memory_order_acquire));
    guard = {};
    synchronizer.join();
    INFRA_CHECK(synchronized.load(std::memory_order_acquire));
}

void TestSynchronizeTimeout() {
    infra::concurrency::EpochDomain domain;
    std::latch entered{1};
    std::latch release{1};
    std::thread reader([&] {
        auto participant_result = domain.RegisterParticipant();
        if (!participant_result) std::terminate();
        auto participant = std::move(*participant_result);
        auto guard_result = participant.Enter();
        if (!guard_result) std::terminate();
        auto guard = std::move(*guard_result);
        entered.count_down();
        release.wait();
    });
    entered.wait();

    const auto result = domain.SynchronizeFor(std::chrono::milliseconds(5));
    INFRA_CHECK(!result && result.error().code == infra::Errc::busy);
    release.count_down();
    reader.join();
    INFRA_CHECK(domain.Synchronize());
}

void TestSynchronizeRejectsSelfDeadlock() {
    infra::concurrency::EpochDomain domain;
    auto participant_result = domain.RegisterParticipant();
    INFRA_CHECK(participant_result);
    auto participant = std::move(*participant_result);
    auto guard_result = participant.Enter();
    INFRA_CHECK(guard_result);
    auto guard = std::move(*guard_result);

    const auto result = domain.SynchronizeFor(std::chrono::milliseconds(5));
    INFRA_CHECK(!result && result.error().code == infra::Errc::would_deadlock);
}

void TestParticipantThreadAffinity() {
    infra::concurrency::EpochDomain domain;
    auto participant_result = domain.RegisterParticipant();
    INFRA_CHECK(participant_result);
    auto participant = std::move(*participant_result);
    std::atomic<bool> rejected{false};

    std::thread other([&] {
        auto guard = participant.Enter();
        rejected.store(!guard &&
                           guard.error().code == infra::Errc::invalid_argument,
                       std::memory_order_release);
    });
    other.join();
    INFRA_CHECK(rejected.load(std::memory_order_acquire));
}

struct Node final {
    explicit Node(std::uint64_t current) noexcept : value(current) {}
    std::uint64_t value;
};

void TestConcurrentReadAndRetire() {
    infra::concurrency::EpochDomain domain;
    std::atomic<Node*> current{new Node(0)};
    std::atomic<bool> stop{false};
    std::atomic<bool> failed{false};
    std::atomic<std::uint64_t> reads{0};
    std::atomic<std::uint64_t> retired{0};

    constexpr std::size_t reader_count = 4;
    std::vector<std::thread> readers;
    readers.reserve(reader_count);
    std::latch readers_started(static_cast<std::ptrdiff_t>(reader_count));
    for (std::size_t index = 0; index < reader_count; ++index) {
        readers.emplace_back([&] {
            auto registered = domain.RegisterParticipant();
            if (!registered) {
                failed.store(true, std::memory_order_relaxed);
                readers_started.count_down();
                return;
            }
            auto participant = std::move(*registered);
            bool announced_start = false;
            while (!stop.load(std::memory_order_acquire)) {
                auto guard_result = participant.Enter();
                if (!guard_result) {
                    failed.store(true, std::memory_order_relaxed);
                    break;
                }
                auto guard = std::move(*guard_result);
                Node* node = current.load(std::memory_order_acquire);
                if (node == nullptr || node->value == (std::numeric_limits<std::uint64_t>::max)()) {
                    failed.store(true, std::memory_order_relaxed);
                    break;
                }
                reads.fetch_add(1, std::memory_order_relaxed);
                if (!announced_start) {
                    announced_start = true;
                    readers_started.count_down();
                }
            }
            if (!announced_start) readers_started.count_down();
        });
    }

    readers_started.wait();
    for (std::uint64_t value = 1; value <= 20000; ++value) {
        Node* replacement = new Node(value);
        Node* previous = current.exchange(replacement, std::memory_order_acq_rel);
        auto status = domain.Retire([previous, &retired]() noexcept {
            delete previous;
            retired.fetch_add(1, std::memory_order_relaxed);
        });
        INFRA_CHECK(status);
        if ((value & 31u) == 0u) (void)domain.Collect();
    }

    stop.store(true, std::memory_order_release);
    for (auto& reader : readers) reader.join();
    Node* last = current.exchange(nullptr, std::memory_order_acq_rel);
    INFRA_CHECK(domain.Retire([last, &retired]() noexcept {
        delete last;
        retired.fetch_add(1, std::memory_order_relaxed);
    }));
    INFRA_CHECK(domain.Synchronize());

    INFRA_CHECK(!failed.load(std::memory_order_relaxed));
    INFRA_CHECK(reads.load(std::memory_order_relaxed) > 0);
    INFRA_CHECK(retired.load(std::memory_order_relaxed) == 20001);
    INFRA_CHECK(domain.PendingRetirements() == 0);
}

} // namespace

int main() {
    try {
        TestRetirementWaitsForOutermostGuard();
        TestSynchronizeWaitsForPreexistingReader();
        TestSynchronizeTimeout();
        TestSynchronizeRejectsSelfDeadlock();
        TestParticipantThreadAffinity();
        TestConcurrentReadAndRetire();
        std::cout << "infra_epoch_domain_tests: PASS\n";
        return 0;
    } catch (const std::exception& exception) {
        std::cerr << "infra_epoch_domain_tests: FAIL: "
                  << exception.what() << '\n';
        return 1;
    }
}
