#pragma once

// ============================================================================
// 文件: include/infra/concurrency/callback_pool.hpp
// 模块: 并发组件：动态回调工作池
// 职责: 把用户回调在调用方线程之外执行，并提供逐调用超时观测与"逻辑所有者"粒度的健康上报。
//       用于把"有界 MPSC 命令队列 + 单驱动线程 + 定时器"这类多路复用的控制平面，与
//       "回调在可伸缩工作线程上执行、慢回调被隔离"的数据平面解耦。
// 设计要点:
//   - 固定保留 target_workers 条回调线程。取走一条回调时，如果队列里还有回调、
//     并且没有其它空闲线程，就在执行当前回调之前补线程，直到 max_workers。
//     不能只在 Submit 当时看 idle：两条回调可以在唯一线程仍处于等待时一起入队，
//     线程醒来只取走第一条，第二条会一直停在队列里。空闲线程多于目标数时回缩。
//   - 有界 FIFO 回调队列。Submit 不等待：队列满返回 queue_full，不消费回调，由调用方决定重试。
//   - 每次回调执行都带 started/finished/released 三态观测。调用方周期性 Poll 时，池对每个
//     真正执行过的调用恰好分类一次：完成时刻在 timeout 内记为 healthy，完成时刻超出 timeout
//     或到点仍在运行记为 slow。分类看回调自己的时间，不看 Poll 来得有多晚，并通过
//     Hooks 回调上报，由调用方实施策略（例如连续 slow 触发隔离）。validate 拒绝或抛出的调用
//     记为已跳过，不报 healthy、也不报 slow，避免一次过期调用把调用方的连续超时计数清零。
//     timeout 为 0 时不判超时。
//   - 回调对象在池内复用，满载反复触发不按次向堆申请；命令/回调直接放入 Invocation，不额外分配。
//     空闲链由独立互斥量保护，多个 Submit 可以并发取出和归还。
//   - 关闭安全：Shutdown 汇合已经返回的工作线程、在宽限期内分离仍阻塞的线程；析构只分离不汇合，
//     避免在回调线程上汇合/析构自己的 std::thread 导致 std::terminate。阻塞回调不会被强杀。
//   - 工作线程启动/结束或回调开始/结束时通过 Hooks::on_activity 通知调用方及时 Poll。
// 线程安全与生命周期: Submit 可并发（内部互斥量 + 条件变量），Poll/Shutdown 由单一线程调用。
//   回调在工作线程上并发执行，调用方必须自己同步共享状态。用户回调、validate、on_healthy、
//   on_slow 抛出的异常只计入 FailureCount 并交给 error_handler，其它回调继续触发；
//   validate 失败时本次调用不再执行。error_handler 可能在驱动线程或回调线程上被调用。
//   不承诺硬实时、wait-free。
// ============================================================================

#include "infra/core/error.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace infra::concurrency {

// 动态、可伸缩的回调执行池。回调在调用方线程之外执行，超时观测按"逻辑所有者"上报。
class CallbackPool final {
    struct State;

public:
    using Clock = std::chrono::steady_clock;
    using TimePoint = Clock::time_point;
    using Duration = Clock::duration;
    using Callback = std::move_only_function<void()>;
    // 逻辑所有者的不透明句柄：池只持有并把它原样回传给 Hooks，绝不解引用。
    // 它把所有者（例如一个定时器句柄）的存活期延长到本次调用被回收为止。
    using Owner = std::shared_ptr<void>;

    struct Options final {
        std::size_t target_workers{2};
        std::size_t max_workers{64};
        std::size_t queue_capacity{8192};
        // 单次回调超过此时长记一次 slow。0 表示不判定超时、不回收。
        Duration timeout{std::chrono::seconds(1)};
        std::function<void(std::exception_ptr)> error_handler;
    };

    // 调用方提供的策略钩子，全部可选。validate 在回调线程、执行前回调；on_healthy / on_slow
    // 在 Poll 线程；on_activity 在工作线程。钩子必须线程安全，不得销毁所属 CallbackPool。
    // 钩子抛出的异常记入 FailureCount，不终止工作线程，也不让一次抛出跳过同轮其它调用的分类。
    // validate 返回 false 或抛出时，本次调用不执行，也不报 healthy / slow。
    struct Hooks final {
        // 所有者保活令牌（弱引用，不持有所有权，避免引用环）。池在启动每条工作线程时 lock 它
        // 并把得到的 shared_ptr 捕进线程可调用对象，使其它钩子以裸指针捕获的所有者在该线程
        // 执行回调期间保持存活。为空表示无需保活。
        std::weak_ptr<void> owner;
        // 回调线程、执行前调用：返回 false 跳过这次已经过期的调用（不执行回调）。
        std::function<bool(void* owner, std::uint64_t tag)> validate;
        // Poll 线程：某次调用在 timeout 内完成（每个调用至多上报一次）。
        std::function<void(void* owner)> on_healthy;
        // Poll 线程：某次调用超过 timeout 仍在运行（每个调用至多上报一次）。
        std::function<void(void* owner)> on_slow;
        // 工作线程：有调用开始或结束，调用方应尽快 Poll 回收并做超时判定。
        std::function<void()> on_activity;
    };

    CallbackPool();
    explicit CallbackPool(Options options);
    explicit CallbackPool(Options options, Hooks hooks);
    ~CallbackPool();

    CallbackPool(const CallbackPool&) = delete;
    CallbackPool& operator=(const CallbackPool&) = delete;
    CallbackPool(CallbackPool&&) = delete;
    CallbackPool& operator=(CallbackPool&&) = delete;

    // 非阻塞提交。成功时移动 callback 并返回空 Status；失败（queue_full/closed）时不消费
    // callback，也不保留 owner。tag 原样交给 validate，供调用方判定调用是否过期。
    [[nodiscard]] Status Submit(Owner owner, std::uint64_t tag, Callback& callback);

    // 推进超时观测与回调对象回收。由单一线程周期性调用。
    void Poll(TimePoint now);

    // 最早的未完成调用可能超时的时刻；若有已完成待回收的调用则返回 now。
    // timeout 为 0 时返回 nullopt。
    [[nodiscard]] std::optional<TimePoint> NextWake(TimePoint now);

    // 优雅停止：汇合已返回的工作线程、分离仍在阻塞的线程。可重复调用。
    void Shutdown();

    // 当前线程是否是本池正在执行用户回调的工作线程。
    [[nodiscard]] bool InCallback() const noexcept;

    // 观测接口（均为近似值，仅用于诊断，不可用于同步判断）。
    [[nodiscard]] std::size_t Queued() const;
    [[nodiscard]] std::size_t Inflight() const;
    [[nodiscard]] std::size_t WorkerCount() const;
    [[nodiscard]] std::uint64_t FailureCount() const noexcept;

private:
    std::shared_ptr<State> state_;
};

// 内部状态与工作线程逻辑。State 独立持有于 shared_ptr：工作线程捕获 shared_ptr<State>，
// 因此即使 CallbackPool 对象先被销毁，仍在运行的线程也保有完整状态，直到它们退出。
struct CallbackPool::State final : std::enable_shared_from_this<State> {
    struct Invocation final {
        Owner owner;
        std::uint64_t tag{0};
        Callback callback;
        std::atomic<std::int64_t> started_ns{-1};
        std::atomic<std::int64_t> finished_ns{-1};
        // 0 = 未分类，1 = 已按 slow 上报，2 = 已按 healthy 上报，3 = 已跳过（过期或 validate 失败）。
        std::atomic<std::uint8_t> account{0};
        std::atomic<bool> finished{false};
        std::atomic<bool> released{false};
    };

    struct Worker final {
        std::shared_ptr<std::atomic<bool>> left;
        std::thread thread;
    };

    std::size_t target{2};
    std::size_t max_workers{64};
    std::size_t queue_capacity{8192};
    Duration timeout{std::chrono::seconds(1)};
    std::function<void(std::exception_ptr)> error_handler;
    Hooks hooks;

    std::mutex mu;
    std::condition_variable cv;
    std::deque<std::shared_ptr<Invocation>> queue;
    std::vector<std::shared_ptr<Invocation>> inflight;
    std::vector<Worker> workers;
    // 已启动且尚未离开 WorkerMain 的工作线程数。由 mu 保护。
    std::size_t live{0};
    std::size_t idle{0};
    // 正在 pthread_create、尚未把句柄放进 workers 的次数。关闭要等它归零。
    std::size_t starting{0};
    bool stopping{false};

    std::vector<std::shared_ptr<Invocation>> job_pool;
    // 回调线程还握着 shared_ptr 时不能复用。先搁一轮，等它放开再进空闲链。
    std::vector<std::shared_ptr<Invocation>> quarantine;
    std::vector<std::shared_ptr<Invocation>> poll_slow;
    std::vector<std::shared_ptr<Invocation>> poll_healthy;
    std::vector<std::shared_ptr<Invocation>> poll_keep;
    std::vector<std::shared_ptr<Invocation>> poll_done;

    std::atomic<std::uint64_t> failures{0};
    // 只保护 job_pool。Submit 可并发归还，Poll 也可回收，不能和 mu 嵌套。
    std::mutex pool_mu;
    static thread_local const State* callback_owner;

    explicit State(Options options, Hooks hooks_in)
        : target(options.target_workers),
          max_workers(options.max_workers),
          queue_capacity(options.queue_capacity),
          timeout(options.timeout),
          error_handler(std::move(options.error_handler)),
          hooks(std::move(hooks_in)) {
        if (target == 0) throw std::invalid_argument("CallbackPool target_workers must be positive");
        if (max_workers < target)
            throw std::invalid_argument("CallbackPool max_workers must cover target_workers");
        if (queue_capacity == 0)
            throw std::invalid_argument("CallbackPool queue_capacity must be positive");
        if (timeout < Duration::zero())
            throw std::invalid_argument("CallbackPool timeout must not be negative");
        workers.reserve(max_workers);
    }

    void NoteFailure(std::exception_ptr error) noexcept {
        failures.fetch_add(1, std::memory_order_relaxed);
        if (!error_handler) return;
        try {
            error_handler(std::move(error));
        } catch (...) {
        }
    }

    [[nodiscard]] bool InCallback() const noexcept { return callback_owner == this; }

    void WakeOwner() noexcept {
        try {
            if (hooks.on_activity) hooks.on_activity();
        } catch (...) {
        }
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

    // 调用方必须已经把 live 加一，且此时不能持有 mu。
    // 不能在持有 mu 时创建线程：新线程要拿这把锁，TSan 的 pthread_create 会和它对死。
    void StartReservedWorker() {
        {
            std::lock_guard lock(mu);
            if (stopping) {
                if (live > 0) --live;
                return;
            }
            ++starting;
        }
        auto self = shared_from_this();
        auto keep = hooks.owner.lock();
        auto left = std::make_shared<std::atomic<bool>>(false);
        bool started = false;
        try {
            std::thread spawned([self, keep, left] { self->WorkerMain(*left); });
            started = true;
            struct ReleaseIfOwned {
                std::thread& thread;
                bool owned{true};
                ~ReleaseIfOwned() {
                    if (owned) AbandonDetached(std::move(thread));
                }
            } release{spawned};
            std::lock_guard lock(mu);
            if (!stopping) {
                workers.push_back(Worker{std::move(left), std::move(spawned)});
                release.owned = false;
            }
            if (starting > 0) --starting;
            cv.notify_all();
        } catch (...) {
            std::lock_guard lock(mu);
            if (starting > 0) --starting;
            if (!started && live > 0) --live;
            cv.notify_all();
            throw;
        }
    }

    void StartWorkers() {
        const std::size_t reserved = target;
        {
            std::lock_guard lock(mu);
            live += reserved;
        }
        std::size_t started = 0;
        try {
            for (; started < reserved; ++started) StartReservedWorker();
        } catch (...) {
            std::lock_guard lock(mu);
            const std::size_t leftover = reserved - started - 1;
            if (live >= leftover) live -= leftover;
            else live = 0;
            throw;
        }
    }

    // 队列里有回调但没有空闲线程时补一条。创建失败只记账，下一轮 Submit/Poll 再试。
    void Repair() noexcept {
        bool spawn = false;
        {
            std::lock_guard lock(mu);
            if (!stopping && idle == 0 && !queue.empty() && live < max_workers) {
                ++live;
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

    // 必须在持有 mu 时调用。
    void RetireWorkerLocked(std::atomic<bool>& left) noexcept {
        if (live > 0) --live;
        left.store(true, std::memory_order_release);
        cv.notify_all();
    }

    void WorkerMain(std::atomic<bool>& left) noexcept {
        bool retired = false;
        struct Guard {
            State* self;
            std::atomic<bool>& left;
            bool& retired;
            ~Guard() noexcept {
                if (retired) return;
                try {
                    std::lock_guard lock(self->mu);
                    self->RetireWorkerLocked(left);
                } catch (...) {
                }
            }
        } guard{this, left, retired};
        try {
            for (;;) {
                std::shared_ptr<Invocation> job;
                bool stop = false;
                bool spawn = false;
                {
                    std::unique_lock lock(mu);
                    ++idle;
                    cv.notify_all();
                    struct DecIdle {
                        std::size_t& idle;
                        ~DecIdle() { --idle; }
                    } dec_idle{idle};
                    cv.wait(lock, [&] { return stopping || !queue.empty(); });
                    if (queue.empty()) {
                        RetireWorkerLocked(left);
                        retired = true;
                        stop = true;
                    } else {
                        job = std::move(queue.front());
                        queue.pop_front();
                        // idle 还含着当前这条即将离开等待的线程。idle == 1 表示没有别人在等。
                        // 队列里仍有回调时必须先补线程，再执行刚刚取走的回调；否则这条回调
                        // 不返回，后面的回调就没有线程来取。
                        if (!queue.empty() && idle == 1 && live < max_workers && !stopping) {
                            ++live;
                            spawn = true;
                        }
                    }
                }
                if (stop) return;
                if (spawn) {
                    try {
                        StartReservedWorker();
                    } catch (...) {
                        NoteFailure(std::current_exception());
                    }
                }
                RunInvocation(job);
                {
                    std::lock_guard lock(mu);
                    if (stopping || (live > target && queue.empty())) {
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
            const State* previous;
            explicit Owner(const State* self) : previous(callback_owner) { callback_owner = self; }
            ~Owner() { callback_owner = previous; }
        } owner{this};
        bool skip = false;
        if (hooks.validate && job->owner) {
            try {
                skip = !hooks.validate(job->owner.get(), job->tag);
            } catch (...) {
                // validate 在 noexcept 的工作循环里。抛出必须在这里吃掉，否则 std::terminate。
                NoteFailure(std::current_exception());
                skip = true;
            }
        }
        if (skip) {
            // 没有执行用户回调。不能记成 healthy，否则会清掉调用方按所有者累计的 slow 次数。
            job->account.store(3, std::memory_order_release);
            job->finished.store(true, std::memory_order_release);
            job->released.store(true, std::memory_order_release);
            WakeOwner();
            return;
        }
        job->started_ns.store(Clock::now().time_since_epoch().count(), std::memory_order_release);
        WakeOwner();
        Callback callback = std::move(job->callback);
        try {
            if (callback) callback();
        } catch (...) {
            NoteFailure(std::current_exception());
        }
        job->finished_ns.store(Clock::now().time_since_epoch().count(), std::memory_order_release);
        job->finished.store(true, std::memory_order_release);
        job->released.store(true, std::memory_order_release);
        WakeOwner();
    }

    [[nodiscard]] std::shared_ptr<Invocation> AcquireInvocation() {
        {
            std::lock_guard lock(pool_mu);
            if (!job_pool.empty()) {
                auto job = std::move(job_pool.back());
                job_pool.pop_back();
                job->owner.reset();
                job->callback = nullptr;
                job->tag = 0;
                job->started_ns.store(-1, std::memory_order_relaxed);
                job->finished_ns.store(-1, std::memory_order_relaxed);
                job->account.store(0, std::memory_order_relaxed);
                job->finished.store(false, std::memory_order_relaxed);
                job->released.store(false, std::memory_order_relaxed);
                return job;
            }
        }
        return std::make_shared<Invocation>();
    }

    // 只在确认没有其它所有者时回收。from_worker 时必须先看到回调线程的 release。
    void RecycleInvocation(std::shared_ptr<Invocation> job, bool from_worker) noexcept {
        if (!job) return;
        if (from_worker && !job->released.load(std::memory_order_acquire)) return;
        if (job.use_count() != 1) return;
        job->callback = nullptr;
        job->owner.reset();
        try {
            std::lock_guard lock(pool_mu);
            const std::size_t limit = queue_capacity + max_workers;
            if (job_pool.size() >= limit) return;
            job_pool.push_back(std::move(job));
        } catch (...) {
        }
    }

    [[nodiscard]] Status Submit(Owner owner, std::uint64_t tag, Callback& callback) {
        if (!callback) return Fail(Errc::invalid_argument, "callback is empty");
        auto job = AcquireInvocation();
        job->owner = std::move(owner);
        job->tag = tag;
        bool queued = false;
        bool spawn = false;
        Errc fail_code = Errc::queue_full;
        std::string fail_message = "CallbackPool queue is full";
        {
            std::lock_guard lock(mu);
            if (stopping) {
                fail_code = Errc::closed;
                fail_message = "CallbackPool is shutting down";
            } else if (queue.size() >= queue_capacity) {
                // 队列满：不消费 callback，交给调用方重试。
            } else {
                try {
                    job->callback = std::move(callback);
                    inflight.push_back(job);
                    queue.push_back(job);
                    queued = true;
                    if (idle == 0 && live < max_workers) {
                        ++live;
                        spawn = true;
                    }
                } catch (...) {
                    // 回滚：把已经搬进 job 的回调还给调用方，并摘掉刚挂上的 job。
                    if (!callback && job->callback) callback = std::move(job->callback);
                    if (!queue.empty() && queue.back() == job) queue.pop_back();
                    if (!inflight.empty() && inflight.back() == job) inflight.pop_back();
                    queued = false;
                    fail_code = Errc::out_of_memory;
                    fail_message = "CallbackPool enqueue allocation failed";
                }
            }
        }
        if (!queued) {
            RecycleInvocation(std::move(job), false);
            return Fail(fail_code, std::move(fail_message));
        }
        if (spawn) {
            try {
                StartReservedWorker();
            } catch (...) {
                NoteFailure(std::current_exception());
            }
        }
        cv.notify_one();
        return {};
    }

    void Poll(TimePoint now) {
        // 队列里有回调但没有空闲线程时补一条；失败只记账，下一轮再试。
        Repair();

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
            std::lock_guard lock(mu);
            const auto count = inflight.size();
            poll_keep.reserve(count);
            poll_done.reserve(count);
            poll_slow.reserve(count);
            poll_healthy.reserve(count);
            const bool timing = timeout > Duration::zero();
            for (auto& job : inflight) {
                const bool done = job->finished.load(std::memory_order_acquire);
                const auto started = job->started_ns.load(std::memory_order_acquire);
                const auto account = job->account.load(std::memory_order_acquire);
                // 用回调自己的完成时刻，不用这次 Poll 的时刻。Poll 来晚了，不能把按时
                // 结束的调用记成 slow；仍在跑并且已经超过 timeout 的，才是 slow。
                bool overrun = false;
                if (account == 0 && timing && started >= 0) {
                    const auto deadline = TimePoint{Duration{started}} + timeout;
                    if (!done) {
                        overrun = now >= deadline;
                    } else {
                        const auto finished_ns =
                            job->finished_ns.load(std::memory_order_acquire);
                        overrun = finished_ns >= 0 &&
                                  TimePoint{Duration{finished_ns}} >= deadline;
                    }
                }
                if (overrun) poll_slow.push_back(job);
                else if (done && account == 0) poll_healthy.push_back(job);
                if (done) {
                    poll_done.push_back(std::move(job));
                    continue;
                }
                poll_keep.push_back(std::move(job));
            }
            inflight.swap(poll_keep);
        }
        poll_keep.clear();
        for (auto& job : poll_healthy) {
            std::uint8_t expected = 0;
            if (!job->account.compare_exchange_strong(expected, 2, std::memory_order_acq_rel)) continue;
            if (!hooks.on_healthy) continue;
            try {
                hooks.on_healthy(job->owner ? job->owner.get() : nullptr);
            } catch (...) {
                // 已经记成 healthy，不再重试，避免把非幂等钩子调用两次。异常只打断这一次上报。
                NoteFailure(std::current_exception());
            }
        }
        for (auto& job : poll_slow) {
            std::uint8_t expected = 0;
            if (!job->account.compare_exchange_strong(expected, 1, std::memory_order_acq_rel)) continue;
            if (!hooks.on_slow) continue;
            try {
                hooks.on_slow(job->owner ? job->owner.get() : nullptr);
            } catch (...) {
                NoteFailure(std::current_exception());
            }
        }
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

    [[nodiscard]] std::optional<TimePoint> NextWake(TimePoint now) {
        std::lock_guard lock(mu);
        if (timeout <= Duration::zero()) return std::nullopt;
        std::optional<TimePoint> best;
        for (const auto& job : inflight) {
            if (job->finished.load(std::memory_order_acquire)) return now;
            if (job->account.load(std::memory_order_acquire) != 0) continue;
            const auto started = job->started_ns.load(std::memory_order_acquire);
            if (started < 0) continue;
            const TimePoint due = TimePoint{Duration{started}} + timeout;
            if (!best || due < *best) best = due;
        }
        return best;
    }

    void Shutdown() noexcept {
        {
            std::lock_guard lock(mu);
            stopping = true;
            queue.clear();
        }
        cv.notify_all();
        const auto grace = timeout > Duration::zero()
                               ? timeout
                               : Duration{std::chrono::milliseconds(50)};
        const auto deadline = Clock::now() + grace;
        std::vector<std::thread> abandoning;
        for (;;) {
            std::vector<Worker> mine;
            bool pending_start = false;
            bool pending_live = false;
            {
                std::lock_guard lock(mu);
                mine.swap(workers);
                pending_start = starting > 0;
                pending_live = live > 0;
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
            if (!pending_start && (!pending_live || Clock::now() >= deadline)) break;
            if (Clock::now() >= deadline + std::chrono::milliseconds(50)) break;
            cv.notify_all();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        for (auto& thread : abandoning) AbandonDetached(std::move(thread));
    }

    // 可能在回调线程上执行（它握着最后一个 State）。只分离，不汇合，避免析构自己的 joinable 句柄。
    ~State() {
        std::vector<Worker> mine;
        try {
            std::lock_guard lock(mu);
            mine.swap(workers);
        } catch (...) {
            return;
        }
        for (auto& worker : mine) {
            if (worker.thread.joinable()) AbandonDetached(std::move(worker.thread));
        }
    }
};

inline thread_local const CallbackPool::State* CallbackPool::State::callback_owner = nullptr;

inline CallbackPool::CallbackPool() : CallbackPool(Options{}, Hooks{}) {}

inline CallbackPool::CallbackPool(Options options) : CallbackPool(std::move(options), Hooks{}) {}

inline CallbackPool::CallbackPool(Options options, Hooks hooks)
    : state_(std::make_shared<State>(std::move(options), std::move(hooks))) {
    state_->StartWorkers();
}

inline CallbackPool::~CallbackPool() = default;

inline Status CallbackPool::Submit(Owner owner, std::uint64_t tag, Callback& callback) {
    return state_->Submit(std::move(owner), tag, callback);
}

inline void CallbackPool::Poll(TimePoint now) { state_->Poll(now); }

inline std::optional<CallbackPool::TimePoint> CallbackPool::NextWake(TimePoint now) {
    return state_->NextWake(now);
}

inline void CallbackPool::Shutdown() { state_->Shutdown(); }

inline bool CallbackPool::InCallback() const noexcept { return state_->InCallback(); }

inline std::size_t CallbackPool::Queued() const {
    std::lock_guard lock(state_->mu);
    return state_->queue.size();
}

inline std::size_t CallbackPool::Inflight() const {
    std::lock_guard lock(state_->mu);
    return state_->inflight.size();
}

inline std::size_t CallbackPool::WorkerCount() const {
    std::lock_guard lock(state_->mu);
    return state_->live;
}

inline std::uint64_t CallbackPool::FailureCount() const noexcept {
    return state_->failures.load(std::memory_order_relaxed);
}

} // namespace infra::concurrency
