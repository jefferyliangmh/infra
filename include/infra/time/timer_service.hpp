#pragma once

// ============================================================================
// 文件: include/infra/time/timer_service.hpp
// 模块: 时间组件：多生产者定时服务
// 职责: 用一个驱动线程独占 TimingWheel，通过有界 MPSC 命令队列接收多线程登记和取消。
// 设计要点:
//   - 不为每个定时器创建线程、timerfd 或 IOCP 定时器。高频多路超时共享一个时间轮。
//   - 驱动线程是时间轮的唯一修改者。其它线程只投递可无异常移动的命令。
//   - Arm 不等待。队列满返回 queue_full，只丢弃这次新回调；已经入队或已在轮上的登记仍会触发。
//   - 回调直接放在命令里，不额外堆分配。命令可无异常移动，满足 MPSC 约束。
//   - Cancel/析构会作废尚未开始的回调。非驱动线程会等到驱动线程处理完这次取消；
//     已经在执行的回调不会被打断，调用在它返回后结束。
//   - 驱动线程上的 Arm/Cancel 直接操作时间轮，避免自己等待自己的队列。
//   - 驱动循环和关闭收尾都吞掉意外异常，并仍然发布 stopped、唤醒等待取消的线程。
//     一个分配失败或回调外的异常不能让驱动线程终止，否则后续定时器再也不触发。
// 线程安全与生命周期: CreateTimer/Arm/Cancel 可并发。回调只在驱动线程运行。
//   回调不得调用 Shutdown，也不得析构 TimerService（Shutdown 返回 would_deadlock）。
//   回调里可以 Arm/Cancel 其它定时器，也可以重新登记自己。回调抛出的异常只计入 FailureCount，
//   同一次推进里的其它定时器继续触发。
//   不承诺硬实时、wait-free，到期粒度仍然是时间轮的一个 tick。
// ============================================================================

#include "infra/concurrency/mpsc_queue.hpp"
#include "infra/time/timing_wheel.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <exception>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <thread>
#include <unordered_map>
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
        // 失败（closed / queue_full / invalid_argument）时回调不运行。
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
    // 在驱动线程（含回调）中调用返回 would_deadlock，且不会开始停止。
    [[nodiscard]] Status Shutdown();

    [[nodiscard]] bool OnDriverThread() const noexcept;

    [[nodiscard]] std::uint64_t FailureCount() const noexcept;

private:
    struct Slot final {
        std::mutex api_mu;
        std::atomic<std::uint64_t> epoch{0};
        std::uint64_t published{0};
        std::atomic<bool> armed{false};
        std::atomic<bool> retired{false};
        std::mutex wait_mu;
        std::condition_variable wait_cv;
        std::uint64_t settled{0};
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
    };

    struct Impl final : std::enable_shared_from_this<Impl> {
        explicit Impl(Options options)
            : tick(options.tick),
              handler(std::move(options.error_handler)),
              queue(options.queue_capacity) {
            const auto nanos = std::chrono::duration_cast<std::chrono::nanoseconds>(tick);
            if (nanos < std::chrono::microseconds(1)) {
                throw std::invalid_argument("timer service tick must be at least 1us");
            }
        }

        Duration tick;
        std::function<void(std::exception_ptr)> handler;
        concurrency::BoundedMpscQueue<Command> queue;
        std::mutex admit_mu;
        std::mutex mu;
        std::condition_variable cv;
        std::mutex registry_mu;
        std::vector<std::weak_ptr<Slot>> registry;
        std::unordered_map<Slot*, DriverTimer> active;
        std::unique_ptr<TimingWheel<Clock>> wheel;
        std::thread::id driver_id{};
        std::atomic<bool> ready{false};
        std::atomic<bool> stopping{false};
        std::atomic<bool> closed{false};
        std::atomic<bool> stopped{false};
        bool work{false};
        std::atomic<std::uint64_t> failures{0};
        std::exception_ptr init_error;

        void NoteFailure(std::exception_ptr error) noexcept {
            failures.fetch_add(1, std::memory_order_relaxed);
            if (!handler) return;
            try {
                handler(std::move(error));
            } catch (...) {
            }
        }

        void InvokeIsolated(Callback callback) noexcept {
            if (!callback) return;
            try {
                callback();
            } catch (...) {
                NoteFailure(std::current_exception());
            }
        }

        [[nodiscard]] bool OnDriverThread() const noexcept {
            return ready.load(std::memory_order_acquire) &&
                   std::this_thread::get_id() == driver_id;
        }

        void Register(const std::shared_ptr<Slot>& slot) {
            std::lock_guard lock(registry_mu);
            if (registry.size() > 1024) {
                std::erase_if(registry, [](const std::weak_ptr<Slot>& weak) {
                    return weak.expired();
                });
            }
            registry.push_back(slot);
        }

        void NotifySlots() noexcept {
            std::vector<std::weak_ptr<Slot>> snapshot;
            try {
                std::lock_guard lock(registry_mu);
                snapshot = registry;
            } catch (...) {
                try {
                    std::lock_guard lock(registry_mu);
                    for (auto& weak : registry) {
                        if (auto slot = weak.lock()) slot->wait_cv.notify_all();
                    }
                } catch (...) {
                }
                return;
            }
            for (auto& weak : snapshot) {
                if (auto slot = weak.lock()) slot->wait_cv.notify_all();
            }
        }

        void Settle(const std::shared_ptr<Slot>& slot, std::uint64_t epoch) {
            {
                std::lock_guard lock(slot->wait_mu);
                if (epoch > slot->settled) slot->settled = epoch;
            }
            slot->wait_cv.notify_all();
        }

        void Wait(const std::shared_ptr<Slot>& slot, std::uint64_t epoch) {
            std::unique_lock lock(slot->wait_mu);
            slot->wait_cv.wait(lock, [&] {
                return slot->settled >= epoch || stopped.load(std::memory_order_acquire);
            });
        }

        [[nodiscard]] bool Enqueue(Command cmd, bool retry_until_queued) {
            for (;;) {
                bool queued = false;
                {
                    std::lock_guard lock(admit_mu);
                    if (closed.load(std::memory_order_acquire)) return false;
                    auto status = queue.TryEmplace(std::move(cmd));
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
            if (auto found = active.find(slot.get()); found != active.end()) {
                found->second.timer.Cancel();
                found->second.callback = nullptr;
            }
        }

        void ArmOnDriver(const std::shared_ptr<Slot>& slot, std::uint64_t epoch, TimePoint when,
                         Callback callback) {
            if (!wheel || slot->retired.load(std::memory_order_acquire) ||
                slot->epoch.load(std::memory_order_acquire) > epoch) {
                return;
            }
            try {
                auto& entry = active[slot.get()];
                if (!entry.slot) {
                    entry.slot = slot;
                    entry.timer = wheel->CreateTimer();
                }
                entry.epoch = epoch;
                entry.callback = std::move(callback);
                auto self = shared_from_this();
                auto status = entry.timer.ArmAt(when, [self, slot, epoch] {
                    self->OnFire(slot, epoch);
                });
                if (!status) {
                    Callback dropped = std::move(entry.callback);
                    slot->armed.store(false, std::memory_order_release);
                    failures.fetch_add(1, std::memory_order_relaxed);
                    InvokeIsolated(std::move(dropped));
                    return;
                }
                slot->armed.store(true, std::memory_order_release);
            } catch (...) {
                NoteFailure(std::current_exception());
                Callback dropped = std::move(callback);
                if (!dropped) {
                    if (auto found = active.find(slot.get());
                        found != active.end() && !found->second.timer.Armed()) {
                        dropped = std::move(found->second.callback);
                    }
                }
                InvokeIsolated(std::move(dropped));
            }
        }

        void OnFire(const std::shared_ptr<Slot>& slot, std::uint64_t epoch) {
            if (slot->epoch.load(std::memory_order_acquire) > epoch) {
                slot->armed.store(false, std::memory_order_release);
                return;
            }
            Callback callback;
            if (auto found = active.find(slot.get()); found != active.end())
                callback = std::move(found->second.callback);
            if (slot->epoch.load(std::memory_order_acquire) > epoch) {
                slot->armed.store(false, std::memory_order_release);
                return;
            }
            slot->armed.store(false, std::memory_order_release);
            if (callback) callback();
        }

        void RetireOnDriver(const std::shared_ptr<Slot>& slot, std::uint64_t epoch) {
            Disarm(slot);
            active.erase(slot.get());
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
                if (cmd.kind == Command::Kind::Retire) active.erase(cmd.slot.get());
                Settle(cmd.slot, cmd.epoch);
            } catch (...) {
                NoteFailure(std::current_exception());
                InvokeIsolated(std::move(cmd.callback));
                if (cmd.slot) {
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
            std::vector<std::shared_ptr<Slot>> slots;
            slots.reserve(active.size());
            for (auto& entry : active) {
                entry.second.timer.Cancel();
                entry.second.callback = nullptr;
                if (entry.second.slot) {
                    entry.second.slot->armed.store(false, std::memory_order_release);
                    slots.push_back(entry.second.slot);
                }
            }
            active.clear();
            for (auto& slot : slots)
                Settle(slot, std::numeric_limits<std::uint64_t>::max());
        }

        void Run() {
            try {
                TimingWheel<Clock>::Options wheel_options;
                wheel_options.tick = tick;
                wheel_options.error_handler = [this](std::exception_ptr error) {
                    NoteFailure(std::move(error));
                };
                wheel = std::make_unique<TimingWheel<Clock>>(std::move(wheel_options), Clock::now());
            } catch (...) {
                init_error = std::current_exception();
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
                    self->stopped.store(true, std::memory_order_release);
                    self->NotifySlots();
                    self->cv.notify_all();
                }
            } exit{this};

            while (!stopping.load(std::memory_order_acquire)) {
                try {
                    Drain();
                    const auto now = Clock::now();
                    const auto next = wheel->NextDeadline();
                    if (next && *next <= now) {
                        wheel->AdvanceTo(now);
                        continue;
                    }
                    std::unique_lock lock(mu);
                    if (work || stopping.load(std::memory_order_acquire)) {
                        work = false;
                        continue;
                    }
                    if (next) {
                        cv.wait_until(lock, *next, [&] {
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
    if (impl_->OnDriverThread()) {
        impl_->stopping.store(true, std::memory_order_release);
        impl_->cv.notify_all();
        if (thread_.joinable()) thread_.detach();
        return;
    }
    impl_->stopping.store(true, std::memory_order_release);
    impl_->cv.notify_all();
    std::lock_guard lock(join_mu_);
    if (thread_.joinable()) thread_.join();
}

inline TimerService::Timer TimerService::CreateTimer() {
    auto slot = std::make_shared<Slot>();
    impl_->Register(slot);
    return Timer(impl_, std::move(slot));
}

inline Status TimerService::Shutdown() {
    if (!impl_) return {};
    if (impl_->OnDriverThread()) {
        return Fail(Errc::would_deadlock,
                    "cannot shut down timer service from its driver thread");
    }
    impl_->stopping.store(true, std::memory_order_release);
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
