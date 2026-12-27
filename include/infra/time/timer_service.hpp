#pragma once

// ============================================================================
// 文件: include/infra/time/timer_service.hpp
// 模块: 时间组件：多生产者定时服务
// 职责: 用一个驱动线程独占 TimingWheel，通过有界 MPSC 命令队列接收多线程登记和取消。
// 设计要点:
//   - 不为每个定时器创建线程、timerfd 或 IOCP 定时器。高频多路超时共享一个时间轮。
//   - 驱动线程只推进时间轮和命令队列，不执行用户回调。用户回调在回调线程上跑。
//     一条回调堵住时，驱动线程继续触发其它定时器；没有空闲回调线程就在上限内再补一条。
//   - 同一条定时器的回调连续多次超过 callback_timeout 仍不返回，就取消登记。
//     之后 Arm 返回 cancelled，直到调用方 Cancel 把句柄收回。永远不返回的那一次无法安全杀掉。
//     回调线程的 std::thread 只由驱动线程汇合或分离；回调线程自己不销毁它，
//     否则 libstdc++ 和 MSVC 都会 std::terminate。仍堵在回调里的线程过宽限后分离。
//   - Arm 不等待。队列满返回 queue_full，只丢弃这次新回调；已经入队或已在轮上的登记仍会触发。
//   - 回调线程的队列满时，已经到期的回调留在驱动线程上等待空位，不在驱动线程里执行，也不丢掉。
//     有回调线程返回后会继续投递。关闭时这些尚未开始的回调和命令队列里的一样被丢弃。
//   - 回调直接放在命令里，不额外堆分配。命令可无异常移动，满足 MPSC 约束。
//   - 时间轮上的到期钩子是函数指针加定时器地址，登记不再分配跳板对象。
//   - 每个定时器不再自带条件变量。取消和析构共用服务上的一把等待；没有等待者时只发布序号。
//   - 回调投递对象在驱动线程上复用。满载反复触发不再按次向堆申请。
//   - 驱动线程已经记着未处理的唤醒时，不再为同一次唤醒重复 notify。
//   - Cancel/析构会作废尚未开始的回调。非回调、非驱动线程会等到驱动线程处理完这次取消；
//     已经在执行的回调不会被打断。
//   - 驱动线程上的 Arm/Cancel 直接操作时间轮。回调线程上的登记和取消走命令队列。
//   - 驱动循环和关闭收尾都吞掉意外异常，并仍然发布 stopped、唤醒等待取消的线程。
//     一个分配失败或回调外的异常不能让驱动线程终止，否则后续定时器再也不触发。
// 线程安全与生命周期: CreateTimer/Arm/Cancel 可并发。用户回调不在驱动线程上执行，
//   可以并发，调用方必须自己同步共享状态。回调不得调用 Shutdown，也不得析构 TimerService
//   （Shutdown 返回 would_deadlock）。回调里可以 Arm/Cancel 其它定时器，也可以重新登记自己。
//   回调抛出的异常只计入 FailureCount，其它定时器继续触发。error_handler 可能在驱动线程
//   或回调线程上被调用，必须线程安全。
//   不承诺硬实时、wait-free，到期粒度仍然是时间轮的一个 tick。
// ============================================================================

#include "infra/concurrency/mpsc_queue.hpp"
#include "infra/time/timing_wheel.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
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
    //（为 0 时等 50ms）。已经返回的回调线程由驱动线程汇合；仍未返回的分离，
    // 并且不在回调线程上析构 joinable 的 std::thread。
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
        struct Invocation {
            std::shared_ptr<Slot> slot;
            std::uint64_t epoch{0};
            Callback callback;
            std::atomic<std::int64_t> started_ns{-1};
            std::atomic<std::uint8_t> account{0};
            std::atomic<bool> finished{false};
            // 回调线程不再碰这个对象之后置位。驱动线程 acquire 到它，才能把对象放回空闲链。
            std::atomic<bool> released{false};
        };

        struct CallbackThread {
            // 离开 WorkerMain 之前置位。驱动线程用它决定汇合还是分离，回调线程不碰 std::thread。
            std::shared_ptr<std::atomic<bool>> left;
            std::thread thread;
        };

        struct Lane {
            std::mutex mu;
            std::condition_variable cv;
            std::deque<std::shared_ptr<Invocation>> queue;
            std::vector<std::shared_ptr<Invocation>> inflight;
            std::vector<CallbackThread> threads;
            std::size_t target{2};
            std::size_t max_threads{64};
            std::size_t queue_capacity{8192};
            Duration timeout{std::chrono::seconds(1)};
            std::uint32_t max_slow{3};
            // 已启动且尚未离开 WorkerMain 的回调线程数。由 mu 保护。
            std::size_t live{0};
            std::size_t idle{0};
            // 正在 pthread_create、尚未把句柄放进 threads 的次数。关闭要等它归零。
            std::size_t starting{0};
            bool stopping{false};
        };

        explicit Impl(Options options)
            : tick(options.tick),
              handler(std::move(options.error_handler)),
              queue(options.queue_capacity) {
            const auto nanos = std::chrono::duration_cast<std::chrono::nanoseconds>(tick);
            if (nanos < std::chrono::microseconds(1)) {
                throw std::invalid_argument("timer service tick must be at least 1us");
            }
            if (options.callback_workers == 0) {
                throw std::invalid_argument("timer callback_workers must be positive");
            }
            if (options.max_callback_threads < options.callback_workers) {
                throw std::invalid_argument(
                    "timer max_callback_threads must cover callback_workers");
            }
            if (options.callback_queue_capacity == 0) {
                throw std::invalid_argument("timer callback_queue_capacity must be positive");
            }
            if (options.max_slow_callbacks == 0) {
                throw std::invalid_argument("timer max_slow_callbacks must be positive");
            }
            if (options.callback_timeout < Duration::zero()) {
                throw std::invalid_argument("timer callback_timeout must not be negative");
            }
            lane.target = options.callback_workers;
            lane.max_threads = options.max_callback_threads;
            lane.queue_capacity = options.callback_queue_capacity;
            lane.timeout = options.callback_timeout;
            lane.max_slow = options.max_slow_callbacks;
            lane.threads.reserve(options.max_callback_threads);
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
        std::vector<Slot*> held_;
        bool scan_held{false};
        std::unique_ptr<TimingWheel<Clock>> wheel;
        Lane lane;
        std::vector<std::shared_ptr<Invocation>> job_pool;
        std::vector<std::shared_ptr<Invocation>> poll_slow;
        std::vector<std::shared_ptr<Invocation>> poll_healthy;
        std::vector<std::shared_ptr<Invocation>> poll_keep;
        std::vector<std::shared_ptr<Invocation>> poll_done;
        // 回调线程还握着 shared_ptr 时不能复用。先搁一轮，等它放开再进空闲链。
        std::vector<std::shared_ptr<Invocation>> quarantine;
        std::thread::id driver_id{};
        std::atomic<bool> ready{false};
        std::atomic<bool> stopping{false};
        std::atomic<bool> closed{false};
        std::atomic<bool> stopped{false};
        bool work{false};
        std::atomic<std::uint64_t> failures{0};
        std::exception_ptr init_error;
        void (*on_allocate)() = nullptr;
        static thread_local const Impl* callback_owner;

        void NoteFailure(std::exception_ptr error) noexcept {
            failures.fetch_add(1, std::memory_order_relaxed);
            if (!handler) return;
            try {
                handler(std::move(error));
            } catch (...) {
            }
        }

        [[nodiscard]] bool InCallback() const noexcept { return callback_owner == this; }

        void WakeDriver() {
            // 已经有一次未消化的唤醒时不要再 notify。标志仍在 mu 下发布，避免丢掉等待。
            std::lock_guard lock(mu);
            if (work) return;
            work = true;
            cv.notify_one();
        }

        // 先把句柄移到堆上再分离。TSan 会把“分离后立刻析构”看成仍可 join。
        // 生产构建分离后正常释放；TSan 把堆上的句柄留到进程结束。
        static void AbandonDetached(std::thread thread) noexcept {
            if (!thread.joinable()) return;
            try {
                auto* heap = new std::thread(std::move(thread));
                heap->detach();
#if !defined(__SANITIZE_THREAD__)
                delete heap;
#endif
            } catch (...) {
                if (thread.joinable()) thread.detach();
            }
        }

        // 调用方必须已经把 lane.live 加一，且此时不能持有 lane.mu。
        // 不能在持有 lane.mu 时创建线程：新线程要拿这把锁，TSan 的 pthread_create 会和它对死。
        // std::thread 放进 lane.threads，只由驱动线程在 ShutdownLane 里汇合或分离。
        // 关闭已经开始时，句柄不能再留在 lane.threads 里等析构，否则回调线程会析构到自己。
        void StartReservedWorker() {
            {
                std::lock_guard lock(lane.mu);
                if (lane.stopping) {
                    if (lane.live > 0) --lane.live;
                    return;
                }
                ++lane.starting;
            }
            auto self = shared_from_this();
            auto left = std::make_shared<std::atomic<bool>>(false);
            bool started = false;
            try {
                std::thread spawned([self, left] { self->WorkerMain(*left); });
                started = true;
                struct ReleaseIfOwned {
                    std::thread& thread;
                    bool owned{true};
                    ~ReleaseIfOwned() {
                        if (owned) AbandonDetached(std::move(thread));
                    }
                } release{spawned};
                std::lock_guard lock(lane.mu);
                if (!lane.stopping) {
                    lane.threads.push_back(CallbackThread{std::move(left), std::move(spawned)});
                    release.owned = false;
                }
                if (lane.starting > 0) --lane.starting;
                lane.cv.notify_all();
            } catch (...) {
                std::lock_guard lock(lane.mu);
                if (lane.starting > 0) --lane.starting;
                if (!started && lane.live > 0) --lane.live;
                lane.cv.notify_all();
                throw;
            }
        }

        void StartLane() {
            const std::size_t reserved = lane.target;
            {
                std::lock_guard lock(lane.mu);
                lane.live += reserved;
            }
            std::size_t started = 0;
            try {
                for (; started < reserved; ++started) StartReservedWorker();
            } catch (...) {
                std::lock_guard lock(lane.mu);
                const std::size_t leftover = reserved - started - 1;
                if (lane.live >= leftover) lane.live -= leftover;
                else lane.live = 0;
                throw;
            }
        }

        // 队列里有回调但没有空闲线程时补一条。创建失败只记账，下一轮驱动循环再试。
        void RepairLane() noexcept {
            bool spawn = false;
            {
                std::lock_guard lock(lane.mu);
                if (!lane.stopping && lane.idle == 0 && !lane.queue.empty() &&
                    lane.live < lane.max_threads) {
                    ++lane.live;
                    spawn = true;
                }
            }
            if (!spawn) return;
            try {
                StartReservedWorker();
            } catch (...) {
                NoteFailure(std::current_exception());
            }
        }

        // 必须在持有 lane.mu 时调用。
        void RetireWorkerLocked(std::atomic<bool>& left) noexcept {
            if (lane.live > 0) --lane.live;
            left.store(true, std::memory_order_release);
            lane.cv.notify_all();
        }

        void WorkerMain(std::atomic<bool>& left) noexcept {
            // 正常退出路径在持有 lane.mu 时退休。异常路径由 guard 补上，且那时锁已经放开。
            bool retired = false;
            struct Guard {
                Impl* self;
                std::atomic<bool>& left;
                bool& retired;
                ~Guard() noexcept {
                    if (retired) return;
                    try {
                        std::lock_guard lock(self->lane.mu);
                        self->RetireWorkerLocked(left);
                    } catch (...) {
                    }
                }
            } guard{this, left, retired};
            try {
                for (;;) {
                    std::shared_ptr<Invocation> job;
                    bool stop = false;
                    {
                        std::unique_lock lock(lane.mu);
                        ++lane.idle;
                        lane.cv.notify_all();
                        struct DecIdle {
                            std::size_t& idle;
                            ~DecIdle() { --idle; }
                        } dec_idle{lane.idle};
                        lane.cv.wait(lock, [&] { return lane.stopping || !lane.queue.empty(); });
                        if (lane.queue.empty()) {
                            RetireWorkerLocked(left);
                            retired = true;
                            stop = true;
                        } else {
                            job = std::move(lane.queue.front());
                            lane.queue.pop_front();
                        }
                    }
                    if (stop) return;
                    RunInvocation(job);
                    {
                        std::lock_guard lock(lane.mu);
                        if (lane.stopping || (lane.live > lane.target && lane.queue.empty())) {
                            RetireWorkerLocked(left);
                            retired = true;
                            stop = true;
                        }
                    }
                    if (stop) return;
                }
            } catch (...) {
                NoteFailure(std::current_exception());
            }
        }

        void RunInvocation(const std::shared_ptr<Invocation>& job) noexcept {
            struct Owner {
                const Impl* previous;
                explicit Owner(const Impl* self) : previous(callback_owner) { callback_owner = self; }
                ~Owner() { callback_owner = previous; }
            } owner{this};
            if (job->slot->quarantined.load(std::memory_order_acquire) ||
                job->slot->epoch.load(std::memory_order_acquire) > job->epoch) {
                job->finished.store(true, std::memory_order_release);
                job->released.store(true, std::memory_order_release);
                WakeDriver();
                return;
            }
            job->started_ns.store(Clock::now().time_since_epoch().count(), std::memory_order_release);
            WakeDriver();
            Callback callback = std::move(job->callback);
            try {
                if (callback) callback();
            } catch (...) {
                NoteFailure(std::current_exception());
            }
            job->finished.store(true, std::memory_order_release);
            job->released.store(true, std::memory_order_release);
            WakeDriver();
        }

        [[nodiscard]] std::shared_ptr<Invocation> AcquireInvocation() {
            if (!job_pool.empty()) {
                auto job = std::move(job_pool.back());
                job_pool.pop_back();
                job->slot.reset();
                job->callback = nullptr;
                job->epoch = 0;
                job->started_ns.store(-1, std::memory_order_relaxed);
                job->account.store(0, std::memory_order_relaxed);
                job->finished.store(false, std::memory_order_relaxed);
                job->released.store(false, std::memory_order_relaxed);
                return job;
            }
            return std::make_shared<Invocation>();
        }

        // 只在驱动线程调用。from_worker 时必须先看到回调线程的 release，且自己是最后一个 shared_ptr。
        void RecycleInvocation(std::shared_ptr<Invocation> job, bool from_worker) noexcept {
            if (!job) return;
            if (from_worker && !job->released.load(std::memory_order_acquire)) return;
            if (job.use_count() != 1) return;
            const std::size_t limit = lane.queue_capacity + lane.max_threads;
            if (job_pool.size() >= limit) return;
            job->callback = nullptr;
            job->slot.reset();
            try {
                job_pool.push_back(std::move(job));
            } catch (...) {
            }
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

        [[nodiscard]] bool SubmitCallback(Callback& callback, const std::shared_ptr<Slot>& slot,
                                          std::uint64_t epoch) {
            if (!callback) return false;
            if (slot->quarantined.load(std::memory_order_acquire) ||
                slot->retired.load(std::memory_order_acquire) ||
                slot->epoch.load(std::memory_order_acquire) > epoch) {
                return false;
            }
            auto job = AcquireInvocation();
            job->slot = slot;
            job->epoch = epoch;
            bool queued = false;
            bool spawn = false;
            {
                std::lock_guard lock(lane.mu);
                if (lane.stopping || lane.queue.size() >= lane.queue_capacity) {
                    // 锁内不能回收：回收不拿这把锁，但这里先把回调交还调用方。
                    if (!callback) callback = std::move(job->callback);
                    job->slot.reset();
                    queued = false;
                } else {
                    try {
                        job->callback = std::move(callback);
                        lane.inflight.push_back(job);
                        lane.queue.push_back(job);
                        queued = true;
                        if (lane.idle == 0 && lane.live < lane.max_threads) {
                            ++lane.live;
                            spawn = true;
                        }
                    } catch (...) {
                        if (!callback && job->callback) callback = std::move(job->callback);
                        if (!lane.queue.empty() && lane.queue.back() == job) lane.queue.pop_back();
                        if (!lane.inflight.empty() && lane.inflight.back() == job)
                            lane.inflight.pop_back();
                        queued = false;
                    }
                }
            }
            if (!queued) {
                RecycleInvocation(std::move(job), false);
                return false;
            }
            if (spawn) {
                try {
                    StartReservedWorker();
                } catch (...) {
                    NoteFailure(std::current_exception());
                }
            }
            lane.cv.notify_one();
            return true;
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

        // 队列满或补线程失败时把回调留在驱动侧，等回调线程腾出空位后再投递。
        void OfferCallback(const std::shared_ptr<Slot>& slot, std::uint64_t epoch, Callback callback) {
            if (!callback || !slot) return;
            if (slot->retired.load(std::memory_order_acquire) ||
                slot->quarantined.load(std::memory_order_acquire) ||
                slot->epoch.load(std::memory_order_acquire) > epoch) {
                return;
            }
            if (SubmitCallback(callback, slot, epoch)) return;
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
                if (SubmitCallback(moving, entry.slot, entry.epoch)) {
                    entry.awaiting_dispatch = false;
                    continue;
                }
                if (moving) entry.callback = std::move(moving);
                else entry.awaiting_dispatch = false;
                if (entry.awaiting_dispatch) held_[keep++] = key;
            }
            held_.resize(keep);
        }

        void NoteHealthy(const std::shared_ptr<Invocation>& job) noexcept {
            std::uint8_t expected = 0;
            if (!job->account.compare_exchange_strong(expected, 2, std::memory_order_acq_rel)) return;
            job->slot->slow_strikes.store(0, std::memory_order_relaxed);
        }

        void Quarantine(const std::shared_ptr<Slot>& slot, std::uint64_t ticket) {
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
                failures.fetch_add(1, std::memory_order_relaxed);
            }
        }

        void Strike(const std::shared_ptr<Invocation>& job) {
            std::uint8_t expected = 0;
            if (!job->account.compare_exchange_strong(expected, 1, std::memory_order_acq_rel)) return;
            const auto ticket = job->slot->slate.load(std::memory_order_acquire);
            if (job->slot->quarantined.load(std::memory_order_acquire)) return;
            const auto strikes = job->slot->slow_strikes.fetch_add(1, std::memory_order_relaxed) + 1;
            if (job->slot->slate.load(std::memory_order_acquire) != ticket) return;
            if (strikes >= lane.max_slow) Quarantine(job->slot, ticket);
        }

        void PollCallbacks(TimePoint now) {
            std::size_t kept = 0;
            for (auto& job : quarantine) {
                if (!job) continue;
                if (job->released.load(std::memory_order_acquire) && job.use_count() == 1) {
                    RecycleInvocation(std::move(job), true);
                    continue;
                }
                quarantine[kept++] = std::move(job);
            }
            quarantine.resize(kept);

            poll_slow.clear();
            poll_healthy.clear();
            poll_keep.clear();
            poll_done.clear();
            {
                std::lock_guard lock(lane.mu);
                const auto inflight = lane.inflight.size();
                poll_keep.reserve(inflight);
                poll_done.reserve(inflight);
                poll_slow.reserve(inflight);
                poll_healthy.reserve(inflight);
                const bool timing = lane.timeout > Duration::zero();
                for (auto& job : lane.inflight) {
                    const bool done = job->finished.load(std::memory_order_acquire);
                    const auto started = job->started_ns.load(std::memory_order_acquire);
                    const bool timed =
                        timing && started >= 0 &&
                        now >= TimePoint{Duration{started}} + lane.timeout;
                    const auto account = job->account.load(std::memory_order_acquire);
                    if (timed && account == 0) poll_slow.push_back(job);
                    else if (done && account == 0) poll_healthy.push_back(job);
                    if (done) {
                        poll_done.push_back(std::move(job));
                        continue;
                    }
                    poll_keep.push_back(std::move(job));
                }
                lane.inflight.swap(poll_keep);
            }
            poll_keep.clear();
            for (auto& job : poll_healthy) NoteHealthy(job);
            for (auto& job : poll_slow) Strike(job);
            poll_healthy.clear();
            poll_slow.clear();
            try {
                quarantine.insert(quarantine.end(), std::make_move_iterator(poll_done.begin()),
                                  std::make_move_iterator(poll_done.end()));
            } catch (...) {
                NoteFailure(std::current_exception());
            }
            poll_done.clear();
        }

        [[nodiscard]] std::optional<TimePoint> NextCallbackWake(TimePoint now) {
            std::lock_guard lock(lane.mu);
            if (lane.timeout <= Duration::zero()) return std::nullopt;
            std::optional<TimePoint> best;
            for (const auto& job : lane.inflight) {
                if (job->finished.load(std::memory_order_acquire)) return now;
                if (job->account.load(std::memory_order_acquire) != 0) continue;
                const auto started = job->started_ns.load(std::memory_order_acquire);
                if (started < 0) continue;
                const TimePoint due = TimePoint{Duration{started}} + lane.timeout;
                if (!best || due < *best) best = due;
            }
            return best;
        }

        void ShutdownLane() noexcept {
            {
                std::lock_guard lock(lane.mu);
                lane.stopping = true;
                lane.queue.clear();
            }
            lane.cv.notify_all();
            const auto grace = lane.timeout > Duration::zero() ? lane.timeout
                                                              : Duration{std::chrono::milliseconds(50)};
            const auto deadline = Clock::now() + grace;
            std::vector<std::thread> abandoning;
            for (;;) {
                std::vector<CallbackThread> mine;
                bool starting = false;
                bool pending = false;
                {
                    std::lock_guard lock(lane.mu);
                    mine.swap(lane.threads);
                    starting = lane.starting > 0;
                    pending = lane.live > 0;
                }
                for (auto& worker : mine) {
                    if (!worker.thread.joinable()) continue;
                    if (worker.left && worker.left->load(std::memory_order_acquire)) {
                        try {
                            worker.thread.join();
                        } catch (...) {
                        }
                    } else {
                        try {
                            abandoning.push_back(std::move(worker.thread));
                        } catch (...) {
                            AbandonDetached(std::move(worker.thread));
                        }
                    }
                }
                if (!starting && (!pending || Clock::now() >= deadline)) break;
                if (Clock::now() >= deadline + std::chrono::milliseconds(50)) break;
                lane.cv.notify_all();
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            for (auto& thread : abandoning) AbandonDetached(std::move(thread));
        }

        // 可能在回调线程上执行（它握着最后一个 Impl）。只分离，不汇合，避免析构自己的 joinable 句柄。
        ~Impl() {
            std::vector<CallbackThread> mine;
            try {
                std::lock_guard lock(lane.mu);
                mine.swap(lane.threads);
            } catch (...) {
                return;
            }
            for (auto& worker : mine) {
                if (worker.thread.joinable()) AbandonDetached(std::move(worker.thread));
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

        void Disarm(const std::shared_ptr<Slot>& slot) {
            slot->armed.store(false, std::memory_order_release);
            if (auto* found = Find(slot.get())) {
                found->timer.Cancel();
                found->callback = nullptr;
                found->awaiting_dispatch = false;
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
                    failures.fetch_add(1, std::memory_order_relaxed);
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
            Disarm(slot);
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
                Disarm(cmd.slot);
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

        void Drain() {
            while (auto command = queue.TryPop()) Apply(std::move(*command));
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
                StartLane();
            } catch (...) {
                init_error = std::current_exception();
                try {
                    ShutdownLane();
                } catch (...) {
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
                            self->Drain();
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
                    self->ShutdownLane();
                }
            } exit{this};

            while (!stopping.load(std::memory_order_acquire)) {
                try {
                    RepairLane();
                    const auto now = Clock::now();
                    PollCallbacks(now);
                    Drain();
                    FlushHeld();
                    const auto next = wheel->NextDeadline();
                    if (next && *next <= now) {
                        wheel->AdvanceTo(now);
                        continue;
                    }
                    const auto callback_wake = NextCallbackWake(now);
                    if (callback_wake && *callback_wake <= now) continue;
                    std::unique_lock lock(mu);
                    if (work || stopping.load(std::memory_order_acquire)) {
                        work = false;
                        continue;
                    }
                    std::optional<TimePoint> wake_at = next;
                    if (callback_wake && (!wake_at || *callback_wake < *wake_at)) wake_at = callback_wake;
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

inline thread_local const TimerService::Impl* TimerService::Impl::callback_owner = nullptr;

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
            impl_->Disarm(slot_);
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
    return impl_ ? impl_->failures.load(std::memory_order_relaxed) : 0;
}

} // namespace infra::time
