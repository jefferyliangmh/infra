#pragma once

// ============================================================================
// 文件: include/infra/execution/rate_limiter.hpp
// 模块: 执行控制组件：FIFO 令牌桶限速器
// 职责: 按字节速率限制后台/低优先级 I/O，允许受控短时突发，并为多个等待请求提供 FIFO 公平顺序。
// 设计要点:
//   - BasicTokenBucket 将时钟注入，按 steady_clock 流逝时间补充令牌，无需后台补充线程。
//   - 桶容量约等于 100ms 配额且至少 4KiB；超出桶容量的大请求分段消费，避免永久等待。
//   - RateLimiter 用等待链表保证 FIFO；TryAcquire 不得越过已有阻塞等待者。
//   - Acquire 取消时不返还已扣减令牌，避免已经发放/消费的配额被重复使用。
// 线程安全与生命周期: BasicTokenBucket 是单线程状态对象；RateLimiter 的公开操作由内部互斥锁保护。stop_token 取消等待，但不会回滚已消费的令牌。
// ============================================================================

#include "infra/core/error.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <list>
#include <iterator>
#include <mutex>
#include <stop_token>
#include <utility>

namespace infra::execution {

// 单线程令牌桶状态机。令牌余额用整数保存，亚令牌余数单独进位，避免 double 在高速率下丢失字节。
// Clock 注入便于用虚拟时间确定性测试补充/突发计算，无需真实 sleep。
// 调用方必须提供单调递增时间点；rate 单位为字节/秒，0 表示不限速。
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

    // 调整速率前先按旧速率补充令牌，再设置新速率和桶容量；保留已有令牌但裁剪到新容量。
    // 桶容量约为 100ms 配额，至少 4KiB，以允许一次常见小块写入通过。
    void SetRate(std::uint64_t bytes_per_second, TimePoint now) noexcept {
        Refill(now);
        rate_ = bytes_per_second;
        burst_capacity_ = (std::max)(std::uint64_t{4096}, bytes_per_second / 10);
        if (tokens_ > burst_capacity_) tokens_ = burst_capacity_;
        fraction_ = 0;
        last_refill_ = now;
    }

    [[nodiscard]] std::uint64_t Rate() const { return rate_; }
    [[nodiscard]] std::uint64_t BurstCapacity() const noexcept {
        return burst_capacity_;
    }

    // 非阻塞、全有或全无地预留令牌；额度不足时不消费部分令牌。
    [[nodiscard]] bool TryAcquire(std::uint64_t bytes, TimePoint now) noexcept {
        if (bytes == 0 || rate_ == 0) return true;
        Refill(now);
        if (tokens_ < bytes) return false;
        tokens_ -= bytes;
        return true;
    }

    // 消费当前已经补充的整数字节令牌，最多返回 maximum；适合大请求分段推进。
    [[nodiscard]] std::uint64_t ConsumeAvailable(
        std::uint64_t maximum, TimePoint now) noexcept {
        if (maximum == 0) return 0;
        if (rate_ == 0) return maximum;
        Refill(now);
        const auto granted = (std::min)(maximum, tokens_);
        tokens_ -= granted;
        return granted;
    }

    // 估算获得 min(requested, burst_capacity) 个令牌所需的等待时间。
    // 最小等待粒度用于避免极高速率下反复执行亚微秒级唤醒，造成无意义忙循环。
    [[nodiscard]] std::chrono::duration<double> TimeUntilAvailable(
        std::uint64_t requested, TimePoint now) noexcept {
        if (requested == 0 || rate_ == 0) return std::chrono::duration<double>::zero();
        Refill(now);
        const auto target_bytes = (std::min)(requested, burst_capacity_);
        if (tokens_ >= target_bytes) return std::chrono::duration<double>::zero();
        const auto deficit = target_bytes - tokens_;
        const auto estimate = std::chrono::duration<double>(
            static_cast<double>(deficit) / static_cast<double>(rate_));
        const auto minimum = std::chrono::duration<double>(
            std::chrono::microseconds{50});
        return (std::max)(estimate, minimum);
    }

private:
    struct U128 {
        std::uint64_t lo{0};
        std::uint64_t hi{0};
    };

    // 可移植 64x64->128 乘法，避免依赖编译器的 __int128 / _umul128。
    [[nodiscard]] static U128 Mul(std::uint64_t a, std::uint64_t b) noexcept {
        const std::uint64_t a0 = a & 0xffffffffull;
        const std::uint64_t a1 = a >> 32;
        const std::uint64_t b0 = b & 0xffffffffull;
        const std::uint64_t b1 = b >> 32;
        const std::uint64_t p0 = a0 * b0;
        const std::uint64_t p1 = a0 * b1;
        const std::uint64_t p2 = a1 * b0;
        const std::uint64_t p3 = a1 * b1;
        const std::uint64_t mid =
            (p0 >> 32) + (p1 & 0xffffffffull) + (p2 & 0xffffffffull);
        U128 result;
        result.lo = (p0 & 0xffffffffull) | (mid << 32);
        result.hi = p3 + (p1 >> 32) + (p2 >> 32) + (mid >> 32);
        return result;
    }

    void Saturate() noexcept {
        tokens_ = burst_capacity_;
        fraction_ = 0;
    }

    void AddWhole(std::uint64_t amount) noexcept {
        if (amount >= burst_capacity_ || tokens_ >= burst_capacity_ - amount)
            tokens_ = burst_capacity_;
        else
            tokens_ += amount;
    }

    // 按 elapsed * rate 补充整数令牌，余数以纳秒*速率的分子保留到下一次。
    // 结果被桶容量截断；倒退或相同时间不补充。
    void Refill(TimePoint now) noexcept {
        if (rate_ == 0 || now <= last_refill_) return;
        const auto elapsed = now - last_refill_;
        if (elapsed > std::chrono::nanoseconds::max()) {
            Saturate();
            last_refill_ = now;
            return;
        }
        const auto nanoseconds =
            std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count();
        if (nanoseconds <= 0) return;
        const auto ns = static_cast<std::uint64_t>(nanoseconds);
        constexpr std::uint64_t kNano = 1000000000ull;
        const std::uint64_t whole_seconds = ns / kNano;
        const std::uint64_t sub_ns = ns % kNano;

        if (whole_seconds != 0) {
            if (rate_ != 0 &&
                (whole_seconds > burst_capacity_ ||
                 rate_ > (std::numeric_limits<std::uint64_t>::max)() / whole_seconds ||
                 whole_seconds * rate_ >= burst_capacity_)) {
                Saturate();
                last_refill_ = now;
                return;
            }
            AddWhole(whole_seconds * rate_);
            if (tokens_ == burst_capacity_) {
                fraction_ = 0;
                last_refill_ = now;
                return;
            }
        }

        const U128 product = Mul(sub_ns, rate_);
        U128 sum = product;
        sum.lo += fraction_;
        if (sum.lo < product.lo) ++sum.hi;
        if (sum.hi != 0 || sum.lo / kNano >= burst_capacity_) {
            Saturate();
            last_refill_ = now;
            return;
        }
        AddWhole(sum.lo / kNano);
        fraction_ = static_cast<std::uint32_t>(sum.lo % kNano);
        if (tokens_ == burst_capacity_) fraction_ = 0;
        last_refill_ = now;
    }

    std::uint64_t rate_{0};
    std::uint64_t burst_capacity_{4096};
    std::uint64_t tokens_{0};
    std::uint32_t fraction_{0};
    TimePoint last_refill_{};
};

// 线程安全的 FIFO 字节限速器，适合后台文件写入、压缩或批处理速率整形。
// Acquire 可按桶容量分段取得配额；取消时不退还已消费的令牌，避免配额被重复使用。
// 已经进入 waiters_ 的阻塞请求具有优先顺序，TryAcquire 不会越过队列中的等待者。
class RateLimiter final {
public:
    explicit RateLimiter(std::uint64_t bytes_per_second = 0) noexcept
        : bucket_(bytes_per_second) {}

    RateLimiter(const RateLimiter&) = delete;
    RateLimiter& operator=(const RateLimiter&) = delete;

    // 阻塞申请 bytes 字节配额。请求按 FIFO 排队，队首可持续分段消费令牌，直到满足完整请求。
    // stop_token 可取消等待；取消会删除等待节点并通知后继，但此前已经扣减的令牌不回滚。
    // generation_ 用于避免 SetRate/队列变化发生在等待开始前而造成丢失唤醒。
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

    // 立即申请完整配额；只要已有阻塞等待者就返回 false，保护 FIFO 公平性。
    [[nodiscard]] bool TryAcquire(std::uint64_t bytes) {
        if (bytes == 0) return true;
        std::lock_guard lock(mutex_);
        if (!waiters_.empty()) return false;
        return bucket_.TryAcquire(bytes, Clock::now());
    }

    // 运行期调整速率并递增 generation，随后唤醒所有等待者，让队首按新速率重新计算等待时间。
    void SetRate(std::uint64_t bytes_per_second) {
        {
            std::lock_guard lock(mutex_);
            bucket_.SetRate(bytes_per_second, Clock::now());
            ++generation_;
        }
        changed_.notify_all();
    }

    [[nodiscard]] std::uint64_t Rate() const {
        std::lock_guard lock(mutex_);
        return bucket_.Rate();
    }

    [[nodiscard]] std::size_t PendingRequests() const {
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
