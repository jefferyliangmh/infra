#pragma once

// ============================================================================
// 文件: include/infra/concurrency/spsc_queue.hpp
// 模块: 并发组件：有界 SPSC 环形队列
// 职责: 提供单生产者、单消费者的固定容量队列，用一对缓存行分离的序号完成无锁交接。
// 设计要点:
//   - 只有一个生产者更新 enqueue，只有一个消费者更新 dequeue；因此不需要槽位 CAS。
//   - 生产者先在槽位中构造对象，再用 release 发布 enqueue；消费者 acquire 观察到发布后才移动对象。
//   - 容量至少为 1 且必须是 2 的幂。保留一个已发布序号差，不使用额外的空/满标志。
// 线程安全与生命周期: TryPush/TryEmplace 只能由唯一生产者调用；TryPop 只能由唯一消费者调用。
//   析构前必须停止并汇合生产者。多生产者或多消费者属于未定义行为。队列在双方各自单线程时是 lock-free 的，
//   但不承诺 wait-free，也不承诺在队列已满或为空时继续取得进展。
// ============================================================================

#include "infra/core/error.hpp"

#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <stdexcept>
#include <type_traits>
#include <utility>

namespace infra::concurrency {

// 有界单生产者单消费者（SPSC）环形队列。
// 生产者用 relaxed 读取自己的 enqueue 序号，用 acquire 观察消费者的 dequeue 序号，
// 构造成功后以 release 发布新的 enqueue。消费者对称地发布 dequeue。
// 满队列返回 queue_full，并且在确认有空位之前不会移动或构造调用方参数。
//
// T 的构造、移动和析构必须是 noexcept。生产者一旦开始构造就必须能发布槽位；
// 构造失败不允许留下“已占用但未发布”的空洞，因为本队列没有单独的回滚协议。
// 析构前必须停止并汇合唯一生产者；析构线程随后作为唯一消费者排空剩余元素。
template <class T>
class BoundedSpscQueue final {
    static_assert(std::is_nothrow_move_constructible_v<T>,
                  "SPSC queue values must be nothrow move constructible");
    static_assert(std::is_nothrow_destructible_v<T>,
                  "SPSC queue values must be nothrow destructible");

    struct Cell final {
        alignas(T) std::byte storage[sizeof(T)];

        [[nodiscard]] T* Storage() noexcept {
            return reinterpret_cast<T*>(storage);
        }

        [[nodiscard]] T* Value() noexcept {
            return std::launder(Storage());
        }
    };

    [[nodiscard]] static std::size_t CheckedCapacity(std::size_t capacity) {
        if (capacity < 1 || !std::has_single_bit(capacity)) {
            throw std::invalid_argument(
                "SPSC queue capacity must be a power of two >= 1");
        }
        return capacity;
    }

public:
    explicit BoundedSpscQueue(std::size_t capacity)
        : capacity_(CheckedCapacity(capacity)),
          mask_(capacity_ - 1),
          cells_(std::make_unique<Cell[]>(capacity_)) {}

    ~BoundedSpscQueue() {
        while (TryPop().has_value()) {}
    }

    BoundedSpscQueue(const BoundedSpscQueue&) = delete;
    BoundedSpscQueue& operator=(const BoundedSpscQueue&) = delete;
    BoundedSpscQueue(BoundedSpscQueue&&) = delete;
    BoundedSpscQueue& operator=(BoundedSpscQueue&&) = delete;

    // 在队尾原位构造。队列已满时返回 queue_full，且不会构造或移动参数。
    template <class... Args>
        requires std::is_nothrow_constructible_v<T, Args...>
    [[nodiscard]] Status TryEmplace(Args&&... args) {
        const std::uint64_t head = enqueue_.load(std::memory_order_relaxed);
        const std::uint64_t tail = dequeue_.load(std::memory_order_acquire);
        if (head - tail >= static_cast<std::uint64_t>(capacity_)) {
            return Fail(Errc::queue_full, "SPSC queue is full");
        }
        if (head == std::numeric_limits<std::uint64_t>::max()) {
            return Fail(Errc::resource_exhausted,
                        "SPSC queue sequence space exhausted");
        }

        std::construct_at(cells_[static_cast<std::size_t>(head) & mask_].Storage(),
                          std::forward<Args>(args)...);
        enqueue_.store(head + 1, std::memory_order_release);
        return {};
    }

    [[nodiscard]] Status TryPush(T&& value) {
        return TryEmplace(std::move(value));
    }

    [[nodiscard]] Status TryPush(const T& value)
        requires std::is_nothrow_copy_constructible_v<T> {
        return TryEmplace(value);
    }

    // 由唯一消费者取出队首。队列为空时返回空 optional，不会等待生产者。
    [[nodiscard]] std::optional<T> TryPop() noexcept {
        const std::uint64_t tail = dequeue_.load(std::memory_order_relaxed);
        const std::uint64_t head = enqueue_.load(std::memory_order_acquire);
        if (tail == head) return std::nullopt;

        Cell& cell = cells_[static_cast<std::size_t>(tail) & mask_];
        std::optional<T> result(std::in_place, std::move(*cell.Value()));
        std::destroy_at(cell.Value());
        dequeue_.store(tail + 1, std::memory_order_release);
        return result;
    }

    // 近似排队长度。并发读取时只是观测值，不能当作同步条件。
    [[nodiscard]] std::size_t ApproximateSize() const noexcept {
        const auto head = enqueue_.load(std::memory_order_acquire);
        const auto tail = dequeue_.load(std::memory_order_acquire);
        if (head < tail) return 0;
        const auto distance = head - tail;
        return distance > capacity_ ? capacity_
                                    : static_cast<std::size_t>(distance);
    }

    [[nodiscard]] std::size_t Capacity() const noexcept { return capacity_; }

    // 只报告底层 atomic 是否 lock-free，不把“队列已满时的失败返回”说成 wait-free 进展。
    [[nodiscard]] bool AtomicsAreLockFree() const noexcept {
        return enqueue_.is_lock_free() && dequeue_.is_lock_free();
    }

private:
    alignas(64) std::atomic<std::uint64_t> enqueue_{0};
    const std::size_t capacity_;
    const std::size_t mask_;
    std::unique_ptr<Cell[]> cells_;
    alignas(64) std::atomic<std::uint64_t> dequeue_{0};
};

} // namespace infra::concurrency
