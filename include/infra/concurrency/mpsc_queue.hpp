#pragma once

// ============================================================================
// 文件: include/infra/concurrency/mpsc_queue.hpp
// 模块: 并发组件：有界 MPSC 环形队列
// 职责: 提供多生产者、单消费者的固定容量队列；生产者以序号 CAS 预留槽位，消费者按发布序号读取。
// 设计要点:
//   - 每个槽位的 sequence 区分空闲、已预留/发布和下一轮可复用状态，避免只靠 head/tail 指针产生 ABA。
//   - 生产者先取得唯一位置，再构造对象，最后用 release 发布；消费者 acquire 观察发布后才移动对象。
//   - 预留成功不等于立即可见：较早生产者若暂停在构造/发布之间，消费者不能越过队首空洞。
//   - 缓存行分离生产者与消费者计数器，降低伪共享；容量必须为不小于 2 的 2 的幂。
// 线程安全与生命周期: Push/TryEmplace 可由多个生产者并发调用；TryPop/析构只允许一个消费者。析构前必须停止并汇合所有生产者。队列不承诺 lock-free/wait-free 进展。
// ============================================================================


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

// 有界多生产者单消费者（MPSC）环形队列。
// 生产者通过单调递增位置预留槽位，构造完成后以 release 发布；唯一消费者用 acquire
// 观察发布并移动对象，随后以 release 标记槽位可供下一轮复用。后到生产者可能先发布，
// 但消费者必须按队首顺序消费，不能越过尚未完成发布的前序槽位。
// 消费者不会跳过较早的 reservation，因此消费顺序遵循预留位置的 FIFO 顺序。
//
// T 的构造、移动和析构必须满足 noexcept：生产者一旦预留槽位，就必须能够完成发布，不能留下永久队首空洞。
// 容量必须是不小于 2 的 2 的幂。析构前必须停止并汇合所有生产者与唯一消费者。
// TryPop 只允许消费者调用；ApproximateSize 可由其他线程读取，但只能作为观测值。
template <class T>
class BoundedMpscQueue final {
    static_assert(std::is_nothrow_move_constructible_v<T>,
                  "MPSC queue values must be nothrow move constructible");
    static_assert(std::is_nothrow_destructible_v<T>,
                  "MPSC queue values must be nothrow destructible");

    struct Cell final {
        std::atomic<std::uint64_t> sequence{0};
        alignas(T) std::byte storage[sizeof(T)];

        // 仅提供原始未构造存储的地址，专供 placement construction 使用；此时不能调用 std::launder。
        [[nodiscard]] T* Storage() noexcept {
            return reinterpret_cast<T*>(storage);
        }

        // 只有 sequence 已发布或由唯一消费者确认对象存活后才调用，满足 std::launder 的对象生命周期前提。
        [[nodiscard]] T* Value() noexcept {
            return std::launder(Storage());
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
        // 容器所有者必须先停止并 join 所有生产者，再销毁队列；否则仍可能有线程访问已释放的槽位数组。
        while (TryPop().has_value()) {}
    }

    BoundedMpscQueue(const BoundedMpscQueue&) = delete;
    BoundedMpscQueue& operator=(const BoundedMpscQueue&) = delete;
    BoundedMpscQueue(BoundedMpscQueue&&) = delete;
    BoundedMpscQueue& operator=(BoundedMpscQueue&&) = delete;

    template <class... Args>
        requires std::is_nothrow_constructible_v<T, Args...>
    // 功能：在队尾尝试原位构造一个元素，不等待空间。
    // 原理：CAS 只负责分配唯一逻辑位置；对象构造成功后才 release 写入 sequence。
    //        sequence 的 acquire/release 配对同时承担“对象已构造可读”和“对象已析构可复用”两种交接。
    // 失败：队列满时返回 queue_full，且尚未取得槽位，不会消费/移动调用方参数。
    // 注意：T 必须可无异常移动和析构；预留成功后构造阶段不得抛出，否则会留下永久队首空洞。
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

        std::construct_at(cell->Storage(), std::forward<Args>(args)...);
        cell->sequence.store(position + 1, std::memory_order_release);
        return {};
    }

    // 右值入队。若因队列已满返回失败，TryEmplace 尚未取得槽位，因此不会移动 value。
    [[nodiscard]] Status TryPush(T&& value) {
        return TryEmplace(std::move(value));
    }

    // 左值入队；仅允许 T 的复制构造为 noexcept，避免预留槽位后复制抛异常形成发布空洞。
    [[nodiscard]] Status TryPush(const T& value)
        requires std::is_nothrow_copy_constructible_v<T> {
        return TryEmplace(value);
    }

    // 功能：由唯一消费者尝试取出队首元素。
    // 原理：只有 sequence == position + 1 才表示该位置已发布；若不相等即返回空，
    //        包括“生产者已预留但尚未发布”的短暂窗口，绝不会越过该位置读取后续元素。
    // 取出后先析构槽位中的对象，再把 sequence 推进 capacity，最后推进消费者位置。
    // 线程安全：只能有一个线程调用 TryPop；与多个 TryEmplace/TryPush 并发安全。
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

    // 近似排队数包含已预留但尚未发布的槽位；并发变化时只是观测值，不可用于同步判断。
    [[nodiscard]] std::size_t ApproximateSize() const noexcept {
        const auto tail = enqueue_position_.load(std::memory_order_acquire);
        const auto head = dequeue_position_.load(std::memory_order_acquire);
        if (tail < head) return 0;
        const auto distance = tail - head;
        return distance > capacity_ ? capacity_ : static_cast<std::size_t>(distance);
    }

    [[nodiscard]] std::size_t Capacity() const noexcept { return capacity_; }

    // 仅报告底层 atomic 是否 lock-free，不代表整个队列具有 lock-free 进展保证。
    // 若生产者在预留队首位置后长时间停顿，消费者必须等待该位置发布，队列会暂时停滞。
    [[nodiscard]] bool AtomicsAreLockFree() const noexcept {
        return enqueue_position_.is_lock_free() &&
               dequeue_position_.is_lock_free() &&
               cells_[0].sequence.is_lock_free();
    }

private:
    // 将生产者和消费者位置计数器放在不同缓存行，降低多核更新时的伪共享。
    // 只读元数据与生产者计数器放在同一缓存行，避免额外占用独立缓存行。
    alignas(64) std::atomic<std::uint64_t> enqueue_position_{0};
    const std::size_t capacity_;
    const std::size_t mask_;
    std::unique_ptr<Cell[]> cells_;
    alignas(64) std::atomic<std::uint64_t> dequeue_position_{0};
};

} // namespace infra::concurrency
