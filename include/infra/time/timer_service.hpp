#pragma once

// ============================================================================
// 文件: include/infra/time/timer_service.hpp
// 模块: 时间组件：多生产者定时服务
// 职责: 用一个驱动线程独占 TimingWheel，通过有界 MPSC 命令队列接收多线程登记和取消。
// 设计要点:
//   - 不为每个定时器创建线程、timerfd 或 IOCP 定时器。高频多路超时共享一个时间轮。
//   - 驱动线程只推进时间轮和命令队列，不执行用户回调。用户回调在 infra::concurrency::CallbackPool
//     的回调线程上跑。一条回调堵住时，驱动线程继续触发其它定时器；没有空闲回调线程就在上限内再补一条。
//   - 同一条定时器的回调连续多次超过 callback_timeout 仍不返回，就取消登记。之后 Arm 返回 cancelled，
//     直到调用方 Cancel 把句柄收回。回调线程的 std::thread 只由 CallbackPool 汇合或分离。
//   - Arm 不等待。队列满返回 queue_full，只丢弃这次新回调；已经入队或已在轮上的登记仍会触发。
//   - 回调线程的队列满时，已经到期的回调留在驱动线程上等待空位，不在驱动线程里执行，也不丢掉。
//     有回调线程返回后会继续投递。关闭时这些尚未开始的回调和命令队列里的一样被丢弃。
//   - 回调直接放在命令里，不额外堆分配。命令可无异常移动，满足 MPSC 约束。
//   - 时间轮上的到期钩子是函数指针加定时器地址，登记不再分配跳板对象。
//   - 每个定时器不再自带条件变量。取消和析构共用服务上的一把等待；没有等待者时只发布序号。
//   - 回调投递对象在 CallbackPool 内复用。满载反复触发不再按次向堆申请。
//   - 驱动线程已经记着未处理的唤醒时，不再为同一次唤醒重复 notify。
//   - Cancel/析构会作废尚未开始的回调。非回调、非驱动线程会等到驱动线程处理完这次取消；
//     已经在执行的回调不会被打断。
//   - 驱动线程上的 Arm/Cancel 直接操作时间轮。回调线程上的登记和取消走命令队列。
//   - 驱动循环和关闭收尾都吞掉意外异常，并仍然发布 stopped、唤醒等待取消的线程。
//     一个分配失败或回调外的异常不能让驱动线程终止，否则后续定时器再也不触发。
// 线程安全与生命周期: CreateTimer/Arm/Cancel 可并发。用户回调不在驱动线程上执行，可以并发，
//   调用方必须自己同步共享状态。回调不得调用 Shutdown，也不得析构 TimerService
//   （Shutdown 返回 would_deadlock）。回调里可以 Arm/Cancel 其它定时器，也可以重新登记自己。
//   回调抛出的异常只计入 FailureCount，其它定时器继续触发。error_handler 可能在驱动线程
//   或回调线程上被调用，必须线程安全。
//   不承诺硬实时、wait-free，到期粒度仍然是时间轮的一个 tick。
// ============================================================================

#include "infra/concurrency/callback_pool.hpp"
#include "infra/concurrency/mpsc_queue.hpp"
#include "infra/observability/metrics.hpp"
#include "infra/time/timing_wheel.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <exception>
#include <functional>
#include <iterator>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

namespace infra::time {

class TimerService final {
    struct Slot;
    struct Impl;

public:
    using Clock = std::chrono::steady_clock;
    using TimePoint = Clock::time_point;
    using Duration = Clock::duration;
    using Callback = std::move_only_function<void()>;

    struct Options final {
        Duration tick{std::chrono::microseconds(100)};
        std::size_t queue_capacity{4096};
        std::function<void(std::exception_ptr)> error_handler;
        // 平时保留的回调线程数。某条线程正卡在用户回调里时，其它定时器会改用空闲线程，
        // 没有空闲线程就再创建，直到 max_callback_threads。
        std::size_t callback_workers{2};
        std::size_t max_callback_threads{64};
        std::size_t callback_queue_capacity{8192};
        // 单次回调超过此时长记一次无响应。0 表示不判定超时、不回收，但仍隔离到回调线程。
        Duration callback_timeout{std::chrono::seconds(1)};
        // 同一条定时器连续超时达到此次数后取消登记。之后 Arm 返回 cancelled，直到 Cancel。
        std::uint32_t max_slow_callbacks{3};
        // 生产环境保持为空。转交给时间轮，在驱动线程上注入分配失败。
        void (*on_allocate)() = nullptr;
    };

    TimerService();
    explicit TimerService(Options options);
    ~TimerService();

    TimerService(const TimerService&) = delete;
    TimerService& operator=(const TimerService&) = delete;
    TimerService(TimerService&&) = delete;
    TimerService& operator=(TimerService&&) = delete;

    class Timer final {
    public:
        Timer() = default;
        Timer(const Timer&) = delete;
        Timer& operator=(const Timer&) = delete;
        Timer(Timer&& other) noexcept;
        Timer& operator=(Timer&& other) noexcept;
        ~Timer();

        // delay 相对 Clock::now()，不是时间轮里可能滞后的逻辑时间。
        // 失败（closed / queue_full / cancelled / invalid_argument）时回调不运行。
        // cancelled 表示这条定时器因连续无响应已被回收，需要先 Cancel 才能再次登记。
        [[nodiscard]] Status ArmAfter(Duration delay, Callback callback);
        [[nodiscard]] Status ArmAt(TimePoint when, Callback callback);

        // 非驱动线程会等待驱动线程丢掉这次登记。不会中断正在运行的回调。
        void Cancel();

        [[nodiscard]] bool Armed() const noexcept;

    private:
        friend class TimerService;
        Timer(std::shared_ptr<Impl> impl, std::shared_ptr<Slot> slot) noexcept;
        void Reset();

        std::shared_ptr<Impl> impl_;
        std::shared_ptr<struct Slot> slot_;
    };

    [[nodiscard]] Timer CreateTimer();

    // 停止驱动线程并丢弃尚未开始的回调。可重复调用。
    // 在驱动线程或用户回调里调用返回 would_deadlock，且不会开始停止。
    // 已经堵在用户回调里的线程不会被强行终止。关闭最多再等一个 callback_timeout
    //（为 0 时等 50ms）。已经返回的回调线程由 CallbackPool 汇合；仍未返回的分离。
    [[nodiscard]] Status Shutdown();

    [[nodiscard]] bool OnDriverThread() const noexcept;

    [[nodiscard]] std::uint64_t FailureCount() const noexcept;

private:
    struct Slot final {
        static constexpr std::uint32_t kNoIndex = std::numeric_limits<std::uint32_t>::max();

        std::mutex api_mu;
        Impl* service{nullptr};
        std::atomic<std::uint64_t> epoch{0};
        std::uint64_t published{0};
        // 下面两个字段只由驱动线程写。钩子通过槽地址找回这次登记，向量扩容也不会碰到它。
        std::uint64_t driver_epoch{0};
        std::uint32_t index{kNoIndex};
        std::atomic<bool> armed{false};
        std::atomic<bool> retired{false};
        std::atomic<bool> quarantined{false};
        std::atomic<std::uint32_t> slow_strikes{0};
        std::atomic<std::uint64_t> slate{0};
        std::atomic<std::uint64_t> settled{0};
    };

    struct Command final {
        enum class Kind : std::uint8_t { Arm, Cancel, Retire };

        Kind kind{Kind::Cancel};
        std::shared_ptr<Slot> slot;
        std::uint64_t epoch{0};
        TimePoint when{};
        Callback callback;

        Command() = default;
        Command(Kind kind_in, std::shared_ptr<Slot> slot_in, std::uint64_t epoch_in,
                TimePoint when_in, Callback callback_in) noexcept
            : kind(kind_in),
              slot(std::move(slot_in)),
              epoch(epoch_in),
              when(when_in),
              callback(std::move(callback_in)) {}
        Command(Command&&) noexcept = default;
        Command& operator=(Command&&) noexcept = default;
        Command(const Command&) = delete;
        Command& operator=(const Command&) = delete;
    };

    static_assert(std::is_nothrow_move_constructible_v<Command>);
    static_assert(std::is_nothrow_destructible_v<Command>);

    struct DriverTimer final {
        std::shared_ptr<Slot> slot;
        TimingWheel<Clock>::Timer timer;
        std::uint64_t epoch{0};
        Callback callback;
        bool awaiting_dispatch{false};
    };

    struct Impl final : std::enable_shared_from_this<Impl> {
        explicit Impl(Options options)
            : tick(options.tick),
              handler(std::move(options.error_handler)),
              queue(options.queue_capacity),
              callback_workers_target(options.callback_workers),
              callback_workers_max(options.max_callback_threads),
              callback_queue_capacity(options.callback_queue_capacity),
              callback_timeout(options.callback_timeout),
              max_slow(options.max_slow_callbacks) {
            const auto nanos = std::chrono::duration_cast<std::chrono::nanoseconds>(tick);
            if (nanos < std::chrono::microseconds(1)) {
                throw std::invalid_argument("timer service tick must be at least 1us");
            }
            if (callback_workers_target == 0) {
                throw std::invalid_argument("timer callback_workers must be positive");
            }
            if (callback_workers_max < callback_workers_target) {
                throw std::invalid_argument(
                    "timer max_callback_threads must cover callback_workers");
            }
            if (callback_queue_capacity == 0) {
                throw std::invalid_argument("timer callback_queue_capacity must be positive");
            }
            if (max_slow == 0) {
                throw std::invalid_argument("timer max_slow_callbacks must be positive");
            }
            if (callback_timeout < Duration::zero()) {
                throw std::invalid_argument("timer callback_timeout must not be negative");
            }
            on_allocate = options.on_allocate;
        }

        Duration tick;
        std::function<void(std::exception_ptr)> handler;
        concurrency::BoundedMpscQueue<Command> queue;
        std::mutex admit_mu;
        std::mutex mu;
        std::condition_variable cv;
        std::mutex settle_mu;
        std::condition_variable settle_cv;
        std::atomic<int> settle_waiters{0};
        std::vector<DriverTimer> active;
        std::vector<std::uint32_t> free_ids;
        // 推迟投递的槽。析构或取消必须先把这里的指针清掉，再释放槽，FlushHeld 不能再碰它。
        std::vector<Slot*> held_;
        bool scan_held{false};
        std::unique_ptr<TimingWheel<Clock>> wheel;
        std::size_t callback_workers_target;
        std::size_t callback_workers_max;
        std::size_t callback_queue_capacity;
        Duration callback_timeout;
        std::uint32_t max_slow;
        std::unique_ptr<concurrency::CallbackPool> pool;
        std::thread::id driver_id{};
        std::atomic<bool> ready{false};
        std::atomic<bool> stopping{false};
        std::atomic<bool> closed{false};
        std::atomic<bool> stopped{false};
        bool work{false};
        observability::Counter failures;
        std::exception_ptr init_error;
        void (*on_allocate)() = nullptr;

        void NoteFailure(std::exception_ptr error) noexcept {
            failures.Increment();
            if (!handler) return;
            try {
                handler(std::move(error));
            } catch (...) {
            }
        }

        [[nodiscard]] bool InCallback() const noexcept {
            return pool && pool->InCallback();
        }

        void WakeDriver() {
            // 已经有一次未消化的唤醒时不要再 notify。标志仍在 mu 下发布，避免丢掉等待。
            std::lock_guard lock(mu);
            if (work) return;
            work = true;
            cv.notify_one();
        }

        [[nodiscard]] DriverTimer* Find(Slot* slot) noexcept {
            if (slot == nullptr || slot->index == Slot::kNoIndex || slot->index >= active.size())
                return nullptr;
            auto& entry = active[slot->index];
            if (entry.slot.get() != slot) return nullptr;
            return &entry;
        }

        [[nodiscard]] std::uint32_t AllocateIndex() {
            if (!free_ids.empty()) {
                const auto id = free_ids.back();
                free_ids.pop_back();
                return id;
            }
            if (active.size() >= static_cast<std::size_t>(Slot::kNoIndex)) throw std::bad_alloc();
            active.emplace_back();
            return static_cast<std::uint32_t>(active.size() - 1);
        }

        void ReleaseIndex(const std::shared_ptr<Slot>& slot) {
            // held_ 里是裸指针。先摘掉再丢掉最后一份 shared_ptr，否则本轮 Drain 之后的
            // FlushHeld 会读到已经释放的槽。
            ForgetHeld(slot.get());
            const auto index = slot->index;
            if (index == Slot::kNoIndex) return;
            slot->index = Slot::kNoIndex;
            if (index >= active.size()) return;
            active[index] = DriverTimer{};
            try {
                free_ids.push_back(index);
            } catch (...) {
                NoteFailure(std::current_exception());
            }
        }

        static void FireHook(void* arg) {
            auto* slot = static_cast<Slot*>(arg);
            slot->service->OnFire(slot, slot->driver_epoch);
        }

        // 回调已到期，但回调队列满或补线程失败时，把回调留在驱动侧，等回调线程腾出空位后再投递。
        void OfferCallback(const std::shared_ptr<Slot>& slot, std::uint64_t epoch,
                           Callback callback) {
            if (!callback || !slot) return;
            if (slot->retired.load(std::memory_order_acquire) ||
                slot->quarantined.load(std::memory_order_acquire) ||
                slot->epoch.load(std::memory_order_acquire) > epoch) {
                return;
            }
            if (pool->Submit(slot, epoch, callback)) return;
            if (!callback) return;
            try {
                if (slot->index != Slot::kNoIndex && slot->index < active.size()) {
                    auto& existing = active[slot->index];
                    if (existing.slot && existing.slot.get() != slot.get())
                        slot->index = Slot::kNoIndex;
                }
                if (slot->index == Slot::kNoIndex) slot->index = AllocateIndex();
                auto& entry = active[slot->index];
                if (!entry.slot) entry.slot = slot;
                entry.epoch = epoch;
                entry.callback = std::move(callback);
                entry.awaiting_dispatch = true;
                RememberHeld(slot.get());
            } catch (...) {
                NoteFailure(std::current_exception());
            }
        }

        void ForgetHeld(Slot* slot) noexcept {
            if (slot == nullptr) return;
            for (Slot*& existing : held_) {
                if (existing == slot) existing = nullptr;
            }
        }

        void RememberHeld(Slot* slot) {
            try {
                for (Slot* existing : held_) {
                    if (existing == slot) return;
                }
                held_.push_back(slot);
            } catch (...) {
                scan_held = true;
                NoteFailure(std::current_exception());
            }
        }

        void FlushHeld() {
            if (scan_held) {
                try {
                    held_.clear();
                    for (auto& entry : active) {
                        if (entry.awaiting_dispatch && entry.slot)
                            held_.push_back(entry.slot.get());
                    }
                    scan_held = false;
                } catch (...) {
                    NoteFailure(std::current_exception());
                    return;
                }
            }
            std::size_t keep = 0;
            for (std::size_t index = 0; index < held_.size(); ++index) {
                Slot* key = held_[index];
                if (key == nullptr) continue;
                auto* found = Find(key);
                if (found == nullptr || !found->awaiting_dispatch || !found->callback) {
                    if (found != nullptr) found->awaiting_dispatch = false;
                    continue;
                }
                auto& entry = *found;
                if (entry.slot->quarantined.load(std::memory_order_acquire) ||
                    entry.slot->retired.load(std::memory_order_acquire) ||
                    entry.slot->epoch.load(std::memory_order_acquire) > entry.epoch) {
                    entry.callback = nullptr;
                    entry.awaiting_dispatch = false;
                    continue;
                }
                Callback moving = std::move(entry.callback);
                if (pool->Submit(entry.slot, entry.epoch, moving)) {
                    entry.awaiting_dispatch = false;
                    continue;
                }
                if (moving) entry.callback = std::move(moving);
                else entry.awaiting_dispatch = false;
                if (entry.awaiting_dispatch) held_[keep++] = key;
            }
            held_.resize(keep);
        }

        void Disarm(Slot* slot) {
            slot->armed.store(false, std::memory_order_release);
            if (auto* found = Find(slot)) {
                found->timer.Cancel();
                found->callback = nullptr;
                found->awaiting_dispatch = false;
            }
        }

        void StrikeSlot(Slot* slot) {
            const auto ticket = slot->slate.load(std::memory_order_acquire);
            if (slot->quarantined.load(std::memory_order_acquire)) return;
            const auto strikes = slot->slow_strikes.fetch_add(1, std::memory_order_relaxed) + 1;
            if (slot->slate.load(std::memory_order_acquire) != ticket) return;
            if (strikes >= max_slow) Quarantine(slot, ticket);
        }

        void Quarantine(Slot* slot, std::uint64_t ticket) {
            if (slot->slate.load(std::memory_order_acquire) != ticket) return;
            const bool already = slot->quarantined.exchange(true, std::memory_order_acq_rel);
            if (slot->slate.load(std::memory_order_acquire) != ticket) {
                slot->quarantined.store(false, std::memory_order_release);
                return;
            }
            Disarm(slot);
            if (slot->slate.load(std::memory_order_acquire) != ticket) {
                slot->quarantined.store(false, std::memory_order_release);
                return;
            }
            if (already) return;
            try {
                NoteFailure(std::make_exception_ptr(
                    std::runtime_error("timer reclaimed after unresponsive callbacks")));
            } catch (...) {
                failures.Increment();
            }
        }

        [[nodiscard]] bool OnDriverThread() const noexcept {
            return ready.load(std::memory_order_acquire) &&
                   std::this_thread::get_id() == driver_id;
        }

        void PublishSettled(Slot& slot, std::uint64_t epoch) noexcept {
            auto current = slot.settled.load(std::memory_order_relaxed);
            while (epoch > current &&
                   !slot.settled.compare_exchange_weak(current, epoch, std::memory_order_release,
                                                       std::memory_order_relaxed)) {
            }
        }

        void WakeWaiters() noexcept {
            try {
                std::lock_guard lock(settle_mu);
                settle_cv.notify_all();
            } catch (...) {
            }
        }

        void Settle(const std::shared_ptr<Slot>& slot, std::uint64_t epoch) noexcept {
            PublishSettled(*slot, epoch);
            // 等待者先增加计数再检查序号。这里看到 0 就可以不唤醒。
            if (settle_waiters.load(std::memory_order_acquire) == 0) return;
            WakeWaiters();
        }

        void Wait(const std::shared_ptr<Slot>& slot, std::uint64_t epoch) {
            settle_waiters.fetch_add(1, std::memory_order_acq_rel);
            struct Leave {
                std::atomic<int>& waiters;
                ~Leave() { waiters.fetch_sub(1, std::memory_order_acq_rel); }
            } leave{settle_waiters};
            std::unique_lock lock(settle_mu);
            settle_cv.wait(lock, [&] {
                return slot->settled.load(std::memory_order_acquire) >= epoch ||
                       stopped.load(std::memory_order_acquire);
            });
        }

        [[nodiscard]] bool Enqueue(Command cmd, bool retry_until_queued) {
            for (;;) {
                bool queued = false;
                {
                    std::lock_guard lock(admit_mu);
                    if (closed.load(std::memory_order_acquire)) return false;
                    // 队列满时 TryEmplace 不取走 cmd，下一轮重试仍使用它。
                    auto status = queue.TryEmplace(std::move(cmd)); // NOLINT(bugprone-use-after-move)
                    if (!status) {
                        if (!retry_until_queued) return false;
                    } else {
                        queued = true;
                    }
                }
                if (queued) {
                    {
                        std::lock_guard lock(mu);
                        work = true;
                    }
                    cv.notify_one();
                    return true;
                }
                std::unique_lock lock(mu);
                cv.wait_for(lock, std::chrono::milliseconds(1), [&] {
                    return closed.load(std::memory_order_acquire);
                });
            }
        }

        void ArmOnDriver(const std::shared_ptr<Slot>& slot, std::uint64_t epoch, TimePoint when,
                         Callback callback) {
            if (!wheel || slot->retired.load(std::memory_order_acquire) ||
                slot->quarantined.load(std::memory_order_acquire) ||
                slot->epoch.load(std::memory_order_acquire) > epoch) {
                return;
            }
            try {
                if (slot->index == Slot::kNoIndex) slot->index = AllocateIndex();
                auto& entry = active[slot->index];
                if (!entry.slot) {
                    entry.slot = slot;
                    try {
                        entry.timer = wheel->CreateTimer();
                    } catch (...) {
                        entry.slot.reset();
                        throw;
                    }
                }
                entry.epoch = epoch;
                entry.awaiting_dispatch = false;
                entry.callback = std::move(callback);
                slot->driver_epoch = epoch;
                auto status = entry.timer.ArmAt(when, &Impl::FireHook, slot.get());
                if (!status) {
                    Callback dropped = std::move(entry.callback);
                    slot->armed.store(false, std::memory_order_release);
                    failures.Increment();
                    OfferCallback(slot, epoch, std::move(dropped));
                    return;
                }
                slot->armed.store(true, std::memory_order_release);
            } catch (...) {
                NoteFailure(std::current_exception());
                Callback dropped = std::move(callback);
                if (!dropped) {
                    if (auto* found = Find(slot.get())) {
                        dropped = std::move(found->callback);
                        found->awaiting_dispatch = false;
                    }
                }
                slot->armed.store(false, std::memory_order_release);
                OfferCallback(slot, epoch, std::move(dropped));
            }
        }

        void OnFire(Slot* slot, std::uint64_t epoch) {
            if (slot->quarantined.load(std::memory_order_acquire) ||
                slot->epoch.load(std::memory_order_acquire) > epoch) {
                slot->armed.store(false, std::memory_order_release);
                return;
            }
            std::shared_ptr<Slot> held;
            Callback callback;
            if (auto* found = Find(slot)) {
                held = found->slot;
                callback = std::move(found->callback);
                found->awaiting_dispatch = false;
            }
            if (!held || slot->epoch.load(std::memory_order_acquire) > epoch ||
                slot->quarantined.load(std::memory_order_acquire)) {
                slot->armed.store(false, std::memory_order_release);
                return;
            }
            slot->armed.store(false, std::memory_order_release);
            OfferCallback(held, epoch, std::move(callback));
        }

        void RetireOnDriver(const std::shared_ptr<Slot>& slot, std::uint64_t epoch) {
            Disarm(slot.get());
            ReleaseIndex(slot);
            Settle(slot, epoch);
        }

        void Apply(Command cmd) {
            try {
                if (!cmd.slot) return;
                if (cmd.kind == Command::Kind::Arm) {
                    ArmOnDriver(cmd.slot, cmd.epoch, cmd.when, std::move(cmd.callback));
                    Settle(cmd.slot, cmd.epoch);
                    return;
                }
                Disarm(cmd.slot.get());
                if (cmd.kind == Command::Kind::Retire) ReleaseIndex(cmd.slot);
                Settle(cmd.slot, cmd.epoch);
            } catch (...) {
                NoteFailure(std::current_exception());
                if (cmd.slot) {
                    OfferCallback(cmd.slot, cmd.epoch, std::move(cmd.callback));
                    try {
                        Settle(cmd.slot, cmd.epoch);
                    } catch (...) {
                    }
                }
            }
        }

        // 返回 true 表示这一批已经到上限，队列里可能还有命令。调用方不能因此去睡觉，
        // 否则本轮没排完的登记会一直留在队列里，直到下一次无关的唤醒。
        [[nodiscard]] bool Drain() {
            // 有界批处理：若生产者持续入队，一次把命令队列排空会让驱动线程被新命令
            // 一直牵住、到不了 AdvanceTo，到期定时器永不触发（回调 never fire）。每轮
            // 只处理一批，把推进时间轮的机会留出来。
            constexpr std::size_t kDrainBatch = 256;
            for (std::size_t i = 0; i < kDrainBatch; ++i) {
                auto command = queue.TryPop();
                if (!command) return false;
                Apply(std::move(*command));
            }
            return true;
        }

        void ReleaseAll() {
            held_.clear();
            scan_held = false;
            std::vector<std::shared_ptr<Slot>> slots;
            slots.reserve(active.size());
            for (auto& entry : active) {
                if (!entry.slot) continue;
                entry.timer.Cancel();
                entry.callback = nullptr;
                entry.awaiting_dispatch = false;
                entry.slot->armed.store(false, std::memory_order_release);
                entry.slot->index = Slot::kNoIndex;
                slots.push_back(std::move(entry.slot));
            }
            active.clear();
            free_ids.clear();
            for (auto& slot : slots)
                PublishSettled(*slot, std::numeric_limits<std::uint64_t>::max());
            WakeWaiters();
        }

        void Run() {
            try {
                TimingWheel<Clock>::Options wheel_options;
                wheel_options.tick = tick;
                wheel_options.on_allocate = on_allocate;
                wheel_options.error_handler = [this](std::exception_ptr error) {
                    NoteFailure(std::move(error));
                };
                wheel = std::make_unique<TimingWheel<Clock>>(std::move(wheel_options), Clock::now());

                auto self = shared_from_this();
                concurrency::CallbackPool::Options pool_options;
                pool_options.target_workers = callback_workers_target;
                pool_options.max_workers = callback_workers_max;
                pool_options.queue_capacity = callback_queue_capacity;
                pool_options.timeout = callback_timeout;
                pool_options.error_handler = [this](std::exception_ptr error) {
                    NoteFailure(std::move(error));
                };
                concurrency::CallbackPool::Hooks pool_hooks;
                pool_hooks.owner = self;
                pool_hooks.validate = [](void* owner, std::uint64_t tag) {
                    auto* slot = static_cast<Slot*>(owner);
                    return !slot->quarantined.load(std::memory_order_acquire) &&
                           slot->epoch.load(std::memory_order_acquire) <= tag;
                };
                pool_hooks.on_healthy = [](void* owner) {
                    // 只有真正在时限内跑完的调用会走到这里。被 validate 跳过的调用不是 healthy，
                    // 不能把这条定时器已经累计的无响应次数清掉。
                    static_cast<Slot*>(owner)->slow_strikes.store(0, std::memory_order_relaxed);
                };
                pool_hooks.on_slow = [this](void* owner) {
                    StrikeSlot(static_cast<Slot*>(owner));
                };
                pool_hooks.on_activity = [this] {
                    WakeDriver();
                };
                pool = std::make_unique<concurrency::CallbackPool>(std::move(pool_options),
                                                                   std::move(pool_hooks));
            } catch (...) {
                init_error = std::current_exception();
                if (pool) {
                    try {
                        pool->Shutdown();
                    } catch (...) {
                    }
                }
                {
                    std::lock_guard lock(mu);
                    ready.store(true, std::memory_order_release);
                    closed.store(true, std::memory_order_release);
                    stopped.store(true, std::memory_order_release);
                }
                cv.notify_all();
                return;
            }

            {
                std::lock_guard lock(mu);
                driver_id = std::this_thread::get_id();
                ready.store(true, std::memory_order_release);
            }
            cv.notify_all();

            struct Exit {
                Impl* self;
                ~Exit() {
                    try {
                        for (;;) {
                            (void)self->Drain();
                            std::lock_guard lock(self->admit_mu);
                            if (self->queue.ApproximateSize() == 0) {
                                self->closed.store(true, std::memory_order_release);
                                break;
                            }
                        }
                        self->ReleaseAll();
                    } catch (...) {
                        self->closed.store(true, std::memory_order_release);
                        try {
                            self->NoteFailure(std::current_exception());
                        } catch (...) {
                        }
                        try {
                            self->ReleaseAll();
                        } catch (...) {
                        }
                    }
                    self->wheel.reset();
                    self->closed.store(true, std::memory_order_release);
                    self->stopped.store(true, std::memory_order_release);
                    self->WakeWaiters();
                    self->cv.notify_all();
                    if (self->pool) self->pool->Shutdown();
                }
            } exit{this};

            while (!stopping.load(std::memory_order_acquire)) {
                try {
                    const auto now = Clock::now();
                    pool->Poll(now);
                    const bool backlog = Drain();
                    FlushHeld();
                    const auto next = wheel->NextDeadline();
                    if (next && *next <= now) {
                        wheel->AdvanceTo(now);
                        continue;
                    }
                    const auto callback_wake = pool->NextWake(now);
                    if (callback_wake && *callback_wake <= now) continue;
                    if (backlog) continue;
                    std::unique_lock lock(mu);
                    if (work || stopping.load(std::memory_order_acquire)) {
                        work = false;
                        continue;
                    }
                    std::optional<TimePoint> wake_at = next;
                    if (callback_wake && (!wake_at || *callback_wake < *wake_at))
                        wake_at = callback_wake;
                    if (wake_at) {
                        cv.wait_until(lock, *wake_at, [&] {
                            return work || stopping.load(std::memory_order_acquire);
                        });
                    } else {
                        cv.wait(lock, [&] {
                            return work || stopping.load(std::memory_order_acquire);
                        });
                    }
                    work = false;
                } catch (...) {
                    NoteFailure(std::current_exception());
                }
            }
        }
    };

    std::shared_ptr<Impl> impl_;
    std::thread thread_;
    std::mutex join_mu_;
};

inline TimerService::Timer::Timer(std::shared_ptr<Impl> impl, std::shared_ptr<Slot> slot) noexcept
    : impl_(std::move(impl)), slot_(std::move(slot)) {}

inline TimerService::Timer::Timer(Timer&& other) noexcept
    : impl_(std::move(other.impl_)), slot_(std::move(other.slot_)) {}

inline TimerService::Timer& TimerService::Timer::operator=(Timer&& other) noexcept {
    if (this != &other) {
        Reset();
        impl_ = std::move(other.impl_);
        slot_ = std::move(other.slot_);
    }
    return *this;
}

inline TimerService::Timer::~Timer() {
    Reset();
}

inline void TimerService::Timer::Reset() {
    if (!slot_ || !impl_) {
        slot_.reset();
        impl_.reset();
        return;
    }
    auto slot = std::move(slot_);
    auto impl = std::move(impl_);
    std::uint64_t epoch = 0;
    {
        std::lock_guard lock(slot->api_mu);
        slot->retired.store(true, std::memory_order_release);
        // 从未成功入队的句柄没有驱动线程状态，不能在回调仍占用驱动线程时等待它。
        if (slot->published == 0 && !slot->armed.load(std::memory_order_acquire)) return;
        epoch = ++slot->published;
        slot->epoch.store(epoch, std::memory_order_release);
        if (impl->OnDriverThread()) {
            impl->RetireOnDriver(slot, epoch);
            return;
        }
    }
    if (!impl->Enqueue(Command(Command::Kind::Retire, slot, epoch, TimePoint{}, Callback{}), true))
        return;
    impl->Wait(slot, epoch);
}

inline Status TimerService::Timer::ArmAfter(Duration delay, Callback callback) {
    if (delay < Duration::zero())
        return Fail(Errc::invalid_argument, "timer delay must not be negative");
    return ArmAt(Clock::now() + delay, std::move(callback));
}

inline Status TimerService::Timer::ArmAt(TimePoint when, Callback callback) {
    if (!impl_ || !slot_) return Fail(Errc::closed, "timer service is closed");
    if (!callback) return Fail(Errc::invalid_argument, "timer callback is empty");
    Callback owned = std::move(callback);
    std::uint64_t epoch = 0;
    {
        std::lock_guard lock(slot_->api_mu);
        if (slot_->retired.load(std::memory_order_acquire) ||
            impl_->closed.load(std::memory_order_acquire) ||
            impl_->stopped.load(std::memory_order_acquire)) {
            return Fail(Errc::closed, "timer service is closed");
        }
        if (slot_->quarantined.load(std::memory_order_acquire)) {
            return Fail(Errc::cancelled, "timer reclaimed after unresponsive callbacks");
        }
        epoch = slot_->published + 1;
        if (impl_->OnDriverThread()) {
            impl_->ArmOnDriver(slot_, epoch, when, std::move(owned));
            slot_->published = epoch;
            slot_->epoch.store(epoch, std::memory_order_release);
            return {};
        }
        Command command(Command::Kind::Arm, slot_, epoch, when, std::move(owned));
        if (!impl_->Enqueue(std::move(command), false)) {
            if (impl_->closed.load(std::memory_order_acquire) ||
                impl_->stopped.load(std::memory_order_acquire)) {
                return Fail(Errc::closed, "timer service is closed");
            }
            return Fail(Errc::queue_full, "timer service command queue is full");
        }
        slot_->published = epoch;
        slot_->epoch.store(epoch, std::memory_order_release);
    }
    return {};
}

inline void TimerService::Timer::Cancel() {
    if (!impl_ || !slot_) return;
    std::uint64_t epoch = 0;
    {
        std::lock_guard lock(slot_->api_mu);
        slot_->slate.fetch_add(1, std::memory_order_acq_rel);
        slot_->slow_strikes.store(0, std::memory_order_relaxed);
        slot_->quarantined.store(false, std::memory_order_release);
        if (slot_->retired.load(std::memory_order_acquire)) return;
        if (slot_->published == 0 && !slot_->armed.load(std::memory_order_acquire)) return;
        epoch = ++slot_->published;
        slot_->epoch.store(epoch, std::memory_order_release);
        if (impl_->OnDriverThread()) {
            impl_->Disarm(slot_.get());
            impl_->Settle(slot_, epoch);
            return;
        }
    }
    if (!impl_->Enqueue(Command(Command::Kind::Cancel, slot_, epoch, TimePoint{}, Callback{}), true))
        return;
    impl_->Wait(slot_, epoch);
}

inline bool TimerService::Timer::Armed() const noexcept {
    return slot_ && slot_->armed.load(std::memory_order_acquire);
}

inline TimerService::TimerService() : TimerService(Options{}) {}

inline TimerService::TimerService(Options options)
    : impl_(std::make_shared<Impl>(std::move(options))) {
    thread_ = std::thread([impl = impl_] { impl->Run(); });
    std::exception_ptr error;
    {
        std::unique_lock lock(impl_->mu);
        impl_->cv.wait(lock, [&] { return impl_->ready.load(std::memory_order_acquire); });
        error = impl_->init_error;
    }
    if (error) {
        if (thread_.joinable()) thread_.join();
        std::rethrow_exception(error);
    }
}

inline TimerService::~TimerService() {
    if (!impl_) return;
    // stopping 必须在 mu 下发布。驱动线程在持有 mu 时检查谓词再等待，
    // 锁外写标志会丢掉这次唤醒，join 永久堵住。TSan 把这个窗口拉得很宽。
    if (impl_->OnDriverThread() || impl_->InCallback()) {
        {
            std::lock_guard lock(impl_->mu);
            impl_->stopping.store(true, std::memory_order_release);
        }
        impl_->cv.notify_all();
        if (thread_.joinable()) thread_.detach();
        return;
    }
    {
        std::lock_guard lock(impl_->mu);
        impl_->stopping.store(true, std::memory_order_release);
    }
    impl_->cv.notify_all();
    std::lock_guard lock(join_mu_);
    if (thread_.joinable()) thread_.join();
}

inline TimerService::Timer TimerService::CreateTimer() {
    auto slot = std::make_shared<Slot>();
    slot->service = impl_.get();
    return Timer(impl_, std::move(slot));
}

inline Status TimerService::Shutdown() {
    if (!impl_) return {};
    if (impl_->OnDriverThread() || impl_->InCallback()) {
        return Fail(Errc::would_deadlock,
                    "cannot shut down timer service from its driver or callback thread");
    }
    {
        std::lock_guard lock(impl_->mu);
        impl_->stopping.store(true, std::memory_order_release);
    }
    impl_->cv.notify_all();
    std::lock_guard lock(join_mu_);
    if (thread_.joinable()) thread_.join();
    return {};
}

inline bool TimerService::OnDriverThread() const noexcept {
    return impl_ && impl_->OnDriverThread();
}

inline std::uint64_t TimerService::FailureCount() const noexcept {
    return impl_ ? impl_->failures.Value() : 0;
}

} // namespace infra::time
