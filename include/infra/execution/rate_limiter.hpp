#pragma once
#include "infra/core/error.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <list>
#include <mutex>
#include <stop_token>

namespace infra::execution {

// Single-threaded token-bucket state. Clock is injected so refill/burst arithmetic
// can be tested deterministically without sleeping. Callers must supply monotonic
// time points. Rate is bytes per second; zero means unlimited.
template <class Clock = std::chrono::steady_clock>
class BasicTokenBucket final {
public:
    using TimePoint = typename Clock::time_point;

    explicit BasicTokenBucket(
        std::uint64_t bytes_per_second = 0,
        TimePoint now = Clock::now()) noexcept
        : last_refill_(now) {
        SetRate(bytes_per_second, now);
    }

    void SetRate(std::uint64_t bytes_per_second, TimePoint now) noexcept {
        Refill(now);
        rate_ = bytes_per_second;
        burst_capacity_ = (std::max)(std::uint64_t{4096}, bytes_per_second / 10);
        tokens_ = (std::min)(tokens_, static_cast<double>(burst_capacity_));
        last_refill_ = now;
    }

    [[nodiscard]] std::uint64_t Rate() const noexcept { return rate_; }
    [[nodiscard]] std::uint64_t BurstCapacity() const noexcept {
        return burst_capacity_;
    }

    // All-or-nothing non-blocking reservation.
    [[nodiscard]] bool TryAcquire(std::uint64_t bytes, TimePoint now) noexcept {
        if (bytes == 0 || rate_ == 0) return true;
        Refill(now);
        const double requested = static_cast<double>(bytes);
        if (tokens_ < requested) return false;
        tokens_ -= requested;
        return true;
    }

    // Consumes whatever whole-byte budget is currently available, up to maximum.
    [[nodiscard]] std::uint64_t ConsumeAvailable(
        std::uint64_t maximum, TimePoint now) noexcept {
        if (maximum == 0) return 0;
        if (rate_ == 0) return maximum;
        Refill(now);
        const auto whole_tokens = static_cast<std::uint64_t>(tokens_);
        const auto granted = (std::min)(maximum, whole_tokens);
        tokens_ -= static_cast<double>(granted);
        return granted;
    }

    // Estimated duration until min(requested, burst capacity) tokens are available.
    // A small floor avoids sub-microsecond busy wakeups at extremely high rates.
    [[nodiscard]] std::chrono::duration<double> TimeUntilAvailable(
        std::uint64_t requested, TimePoint now) noexcept {
        if (requested == 0 || rate_ == 0) return std::chrono::duration<double>::zero();
        Refill(now);
        const auto target_bytes = (std::min)(requested, burst_capacity_);
        const double deficit = static_cast<double>(target_bytes) - tokens_;
        if (deficit <= 0.0) return std::chrono::duration<double>::zero();

        const auto estimate = std::chrono::duration<double>(
            deficit / static_cast<double>(rate_));
        const auto minimum = std::chrono::duration<double>(
            std::chrono::microseconds{50});
        return (std::max)(estimate, minimum);
    }

private:
    void Refill(TimePoint now) noexcept {
        if (rate_ == 0 || now <= last_refill_) return;
        const double elapsed =
            std::chrono::duration<double>(now - last_refill_).count();
        const double replenished =
            tokens_ + elapsed * static_cast<double>(rate_);
        tokens_ = (std::min)(
            replenished, static_cast<double>(burst_capacity_));
        last_refill_ = now;
    }

    std::uint64_t rate_{0};
    std::uint64_t burst_capacity_{4096};
    double tokens_{0.0};
    TimePoint last_refill_{};
};

// Thread-safe, FIFO rate limiter for background byte streams.
// Acquire may consume budget in burst-sized portions. Cancellation after a partial
// grant does not refund already-consumed tokens. SetRate wakes queued callers.
// TryAcquire never jumps ahead of an existing blocking waiter.
class RateLimiter final {
public:
    explicit RateLimiter(std::uint64_t bytes_per_second = 0) noexcept
        : bucket_(bytes_per_second) {}

    RateLimiter(const RateLimiter&) = delete;
    RateLimiter& operator=(const RateLimiter&) = delete;

    [[nodiscard]] Status Acquire(
        std::uint64_t bytes, std::stop_token stop = {}) {
        if (bytes == 0) return {};
        if (stop.stop_requested()) {
            return Fail(Errc::cancelled, "rate-limit acquisition cancelled");
        }

        std::unique_lock lock(mutex_);
        std::list<Waiter>::iterator waiter;
        try {
            waiters_.push_back(Waiter{bytes});
            waiter = std::prev(waiters_.end());
        } catch (...) {
            return Fail(Errc::out_of_memory, "rate-limiter waiter allocation failed");
        }

        for (;;) {
            if (stop.stop_requested()) {
                waiters_.erase(waiter);
                ++generation_;
                lock.unlock();
                changed_.notify_all();
                return Fail(Errc::cancelled, "rate-limit acquisition cancelled");
            }

            if (waiter == waiters_.begin()) {
                if (bucket_.Rate() == 0) {
                    waiters_.erase(waiter);
                    ++generation_;
                    lock.unlock();
                    changed_.notify_all();
                    return {};
                }

                const auto now = Clock::now();
                const auto granted =
                    bucket_.ConsumeAvailable(waiter->remaining, now);
                waiter->remaining -= granted;

                if (waiter->remaining == 0) {
                    waiters_.erase(waiter);
                    ++generation_;
                    lock.unlock();
                    changed_.notify_all();
                    return {};
                }

                const auto wait_duration = bucket_.TimeUntilAvailable(
                    (std::min)(waiter->remaining, bucket_.BurstCapacity()),
                    Clock::now());
                const auto observed_generation = generation_;
                changed_.wait_for(
                    lock, stop, wait_duration,
                    [this, observed_generation] {
                        return generation_ != observed_generation;
                    });
            } else {
                const auto observed_generation = generation_;
                changed_.wait(
                    lock, stop, [this, observed_generation] {
                        return generation_ != observed_generation;
                    });
            }
        }
    }

    [[nodiscard]] bool TryAcquire(std::uint64_t bytes) noexcept {
        if (bytes == 0) return true;
        std::lock_guard lock(mutex_);
        if (!waiters_.empty()) return false;
        return bucket_.TryAcquire(bytes, Clock::now());
    }

    void SetRate(std::uint64_t bytes_per_second) noexcept {
        {
            std::lock_guard lock(mutex_);
            bucket_.SetRate(bytes_per_second, Clock::now());
            ++generation_;
        }
        changed_.notify_all();
    }

    [[nodiscard]] std::uint64_t Rate() const noexcept {
        std::lock_guard lock(mutex_);
        return bucket_.Rate();
    }

    [[nodiscard]] std::size_t PendingRequests() const noexcept {
        std::lock_guard lock(mutex_);
        return waiters_.size();
    }

private:
    using Clock = std::chrono::steady_clock;

    struct Waiter final {
        std::uint64_t remaining;
    };

    mutable std::mutex mutex_;
    std::condition_variable_any changed_;
    BasicTokenBucket<Clock> bucket_;
    std::list<Waiter> waiters_;
    std::uint64_t generation_{0};
};
} // namespace infra::execution
