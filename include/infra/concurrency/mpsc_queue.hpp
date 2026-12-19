#pragma once

#include "infra/core/error.hpp"

#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <limits>
#include <new>
#include <optional>
#include <stdexcept>
#include <type_traits>
#include <utility>

namespace infra::concurrency {

// Bounded multi-producer/single-consumer ring.
// Producers reserve monotonically numbered slots and publish them with release
// ordering. The one consumer observes slots with acquire ordering and releases
// them for reuse. A later producer may publish before an earlier producer, but
// the consumer never skips the earlier reservation, preserving reservation FIFO.
//
// T must be nothrow movable/constructible/destructible: after a producer reserves
// a slot it must be able to publish it without abandoning a hole in the ring.
// Capacity must be a power of two >= 2. Destruction requires all producers and
// the consumer to have stopped. TryPop and ApproximateSize may be called by the
// consumer; ApproximateSize is safe for observation by other threads too.
template <class T>
class BoundedMpscQueue final {
    static_assert(std::is_nothrow_move_constructible_v<T>,
                  "MPSC queue values must be nothrow move constructible");
    static_assert(std::is_nothrow_destructible_v<T>,
                  "MPSC queue values must be nothrow destructible");

    struct Cell final {
        std::atomic<std::uint64_t> sequence{0};
        alignas(T) std::byte storage[sizeof(T)];

        [[nodiscard]] T* Value() noexcept {
            return std::launder(reinterpret_cast<T*>(storage));
        }
    };

    [[nodiscard]] static std::size_t CheckedCapacity(std::size_t capacity) {
        if (capacity < 2 || !std::has_single_bit(capacity))
            throw std::invalid_argument("MPSC queue capacity must be a power of two >= 2");
        return capacity;
    }

public:
    explicit BoundedMpscQueue(std::size_t capacity)
        : capacity_(CheckedCapacity(capacity)),
          mask_(capacity_ - 1),
          cells_(std::make_unique<Cell[]>(capacity_)) {
        for (std::size_t i = 0; i < capacity_; ++i)
            cells_[i].sequence.store(static_cast<std::uint64_t>(i),
                                     std::memory_order_relaxed);
    }

    ~BoundedMpscQueue() {
        // The owner must have joined every producer before destruction.
        while (TryPop().has_value()) {}
    }

    BoundedMpscQueue(const BoundedMpscQueue&) = delete;
    BoundedMpscQueue& operator=(const BoundedMpscQueue&) = delete;
    BoundedMpscQueue(BoundedMpscQueue&&) = delete;
    BoundedMpscQueue& operator=(BoundedMpscQueue&&) = delete;

    template <class... Args>
        requires std::is_nothrow_constructible_v<T, Args...>
    [[nodiscard]] Status TryEmplace(Args&&... args) {
        std::uint64_t position = enqueue_position_.load(std::memory_order_relaxed);
        Cell* cell = nullptr;

        for (;;) {
            if (position > std::numeric_limits<std::uint64_t>::max() -
                               static_cast<std::uint64_t>(capacity_)) {
                return Fail(Errc::resource_exhausted,
                            "MPSC queue sequence space exhausted");
            }
            cell = &cells_[static_cast<std::size_t>(position) & mask_];
            const std::uint64_t sequence =
                cell->sequence.load(std::memory_order_acquire);

            if (sequence == position) {
                if (enqueue_position_.compare_exchange_weak(
                        position, position + 1,
                        std::memory_order_relaxed,
                        std::memory_order_relaxed)) {
                    break;
                }
            } else if (sequence < position) {
                return Fail(Errc::queue_full);
            } else {
                position = enqueue_position_.load(std::memory_order_relaxed);
            }
        }

        std::construct_at(cell->Value(), std::forward<Args>(args)...);
        cell->sequence.store(position + 1, std::memory_order_release);
        return {};
    }

    // Failed full-queue attempts do not move from the supplied value.
    [[nodiscard]] Status TryPush(T&& value) {
        return TryEmplace(std::move(value));
    }

    [[nodiscard]] Status TryPush(const T& value)
        requires std::is_nothrow_copy_constructible_v<T> {
        return TryEmplace(value);
    }

    // Only one consumer may call TryPop at a time. Empty includes a head slot
    // reserved by a producer that has not yet published its value.
    [[nodiscard]] std::optional<T> TryPop() noexcept {
        const std::uint64_t position =
            dequeue_position_.load(std::memory_order_relaxed);
        Cell& cell = cells_[static_cast<std::size_t>(position) & mask_];
        const std::uint64_t sequence =
            cell.sequence.load(std::memory_order_acquire);
        if (sequence != position + 1) return std::nullopt;

        std::optional<T> result(std::in_place, std::move(*cell.Value()));
        std::destroy_at(cell.Value());
        cell.sequence.store(position + static_cast<std::uint64_t>(capacity_),
                            std::memory_order_release);
        dequeue_position_.store(position + 1, std::memory_order_release);
        return result;
    }

    // Includes producer reservations that are not yet visible to the consumer.
    [[nodiscard]] std::size_t ApproximateSize() const noexcept {
        const auto tail = enqueue_position_.load(std::memory_order_acquire);
        const auto head = dequeue_position_.load(std::memory_order_acquire);
        if (tail < head) return 0;
        const auto distance = tail - head;
        return distance > capacity_ ? capacity_ : static_cast<std::size_t>(distance);
    }

    [[nodiscard]] std::size_t Capacity() const noexcept { return capacity_; }

    // Reports only the underlying atomic primitives. It does not imply a
    // lock-free progress guarantee for the queue: a producer stalled after
    // reserving the head slot can temporarily prevent consumer progress.
    [[nodiscard]] bool AtomicsAreLockFree() const noexcept {
        return enqueue_position_.is_lock_free() &&
               dequeue_position_.is_lock_free() &&
               cells_[0].sequence.is_lock_free();
    }

private:
    // Keep producer and consumer counters on separate cache lines while
    // placing immutable metadata in the producer counter's line.
    alignas(64) std::atomic<std::uint64_t> enqueue_position_{0};
    const std::size_t capacity_;
    const std::size_t mask_;
    std::unique_ptr<Cell[]> cells_;
    alignas(64) std::atomic<std::uint64_t> dequeue_position_{0};
};

} // namespace infra::concurrency
