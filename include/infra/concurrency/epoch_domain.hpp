#pragma once

#include "infra/core/error.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace infra::concurrency {
namespace detail {

struct EpochSlot final {
    std::atomic<std::uint64_t> announced_epoch{0};
    const std::thread::id owner_thread{std::this_thread::get_id()};
};

struct RetiredEpoch final {
    std::uint64_t epoch;
    std::function<void()> disposer;
};

class EpochState final {
public:
    ~EpochState() {
        // EpochParticipant owns this state as well. Therefore state destruction
        // happens only after every participant/guard has been destroyed.
        for (auto& item : retired_) {
            try {
                item.disposer();
            } catch (...) {
                std::terminate();
            }
        }
    }

    [[nodiscard]] Status Register(const std::shared_ptr<EpochSlot>& slot) {
        try {
            std::lock_guard lock(mutex_);
            slots_.emplace_back(slot);
            return {};
        } catch (const std::bad_alloc&) {
            return Fail(Errc::out_of_memory, "epoch participant registration failed");
        }
    }

    [[nodiscard]] Status Retire(std::function<void()> disposer) {
        if (!disposer)
            return Fail(Errc::invalid_argument, "epoch disposer is empty");

        try {
            RetiredEpoch item{0, std::move(disposer)};
            {
                std::lock_guard lock(mutex_);
                const auto epoch = global_epoch_.load(std::memory_order_seq_cst);
                if (epoch == (std::numeric_limits<std::uint64_t>::max)())
                    return Fail(Errc::resource_exhausted, "epoch counter exhausted");
                item.epoch = epoch;
                // Build/move the user callback into the retirement list only
                // after the deque node has been allocated. If allocation fails,
                // item is destroyed after the mutex guard has unwound.
                retired_.push_back(std::move(item));
                global_epoch_.store(epoch + 1, std::memory_order_seq_cst);
            }
            changed_.notify_all();
            (void)Collect();
            return {};
        } catch (const std::bad_alloc&) {
            return Fail(Errc::out_of_memory, "epoch retirement allocation failed");
        }
    }

    [[nodiscard]] std::uint64_t Enter(const std::shared_ptr<EpochSlot>& slot) noexcept {
        for (;;) {
            const auto epoch = global_epoch_.load(std::memory_order_seq_cst);
            slot->announced_epoch.store(epoch, std::memory_order_seq_cst);
            if (global_epoch_.load(std::memory_order_seq_cst) == epoch)
                return epoch;
            slot->announced_epoch.store(0, std::memory_order_seq_cst);
        }
    }

    void Leave(const std::shared_ptr<EpochSlot>& slot) noexcept {
        slot->announced_epoch.store(0, std::memory_order_seq_cst);
        changed_.notify_all();
    }

    [[nodiscard]] std::size_t Collect() noexcept {
        std::size_t reclaimed = 0;
        for (;;) {
            std::function<void()> disposer;
            {
                std::lock_guard lock(mutex_);
                std::uint64_t oldest_active =
                    (std::numeric_limits<std::uint64_t>::max)();

                auto output = slots_.begin();
                for (auto current = slots_.begin(); current != slots_.end(); ++current) {
                    if (auto slot = current->lock()) {
                        const auto epoch =
                            slot->announced_epoch.load(std::memory_order_seq_cst);
                        if (epoch != 0 && epoch < oldest_active)
                            oldest_active = epoch;
                        *output++ = *current;
                    }
                }
                slots_.erase(output, slots_.end());

                auto eligible = retired_.end();
                for (auto current = retired_.begin();
                     current != retired_.end(); ++current) {
                    if (oldest_active > current->epoch) {
                        eligible = current;
                        break;
                    }
                }
                if (eligible == retired_.end()) break;
                disposer = std::move(eligible->disposer);
                retired_.erase(eligible);
            }

            try {
                disposer();
            } catch (...) {
                // Reclamation callbacks are a no-throw contract. An exception
                // cannot be allowed to unwind through a quiescent-state path.
                std::terminate();
            }
            ++reclaimed;
            changed_.notify_all();
        }
        return reclaimed;
    }

    [[nodiscard]] bool IsCurrentThreadActive() const noexcept {
        const auto caller = std::this_thread::get_id();
        std::lock_guard lock(mutex_);
        for (const auto& weak_slot : slots_) {
            if (const auto slot = weak_slot.lock()) {
                if (slot->owner_thread == caller &&
                    slot->announced_epoch.load(std::memory_order_seq_cst) != 0)
                    return true;
            }
        }
        return false;
    }

    [[nodiscard]] std::size_t Pending() const noexcept {
        std::lock_guard lock(mutex_);
        return retired_.size();
    }


    [[nodiscard]] std::mutex& Mutex() noexcept { return mutex_; }
    [[nodiscard]] std::condition_variable& Changed() noexcept { return changed_; }

private:
    std::atomic<std::uint64_t> global_epoch_{1};
    mutable std::mutex mutex_;
    std::condition_variable changed_;
    std::vector<std::weak_ptr<EpochSlot>> slots_;
    std::deque<RetiredEpoch> retired_;
};

} // namespace detail

class EpochParticipant;

// RAII read-side critical section. A guard may be nested on its owning
// participant; reclamation is deferred until the outermost guard is released.
class EpochGuard final {
public:
    EpochGuard() noexcept = default;
    EpochGuard(const EpochGuard&) = delete;
    EpochGuard& operator=(const EpochGuard&) = delete;
    EpochGuard(EpochGuard&& other) noexcept
        : participant_(std::exchange(other.participant_, nullptr)) {}
    EpochGuard& operator=(EpochGuard&& other) noexcept;
    ~EpochGuard();

    [[nodiscard]] explicit operator bool() const noexcept {
        return participant_ != nullptr;
    }

private:
    friend class EpochParticipant;
    explicit EpochGuard(EpochParticipant* participant) noexcept
        : participant_(participant) {}
    EpochParticipant* participant_{nullptr};
};

// One participant is registered to one owning thread. It must not be shared
// between threads. Register a separate participant in each reader thread.
class EpochParticipant final {
public:
    EpochParticipant(const EpochParticipant&) = delete;
    EpochParticipant& operator=(const EpochParticipant&) = delete;
    EpochParticipant(EpochParticipant&& other) noexcept
        : state_(std::move(other.state_)),
          slot_(std::move(other.slot_)),
          owner_(other.owner_),
          depth_(std::exchange(other.depth_, 0)) {
        if (depth_ != 0) std::terminate();
    }
    EpochParticipant& operator=(EpochParticipant&& other) noexcept {
        if (this == &other) return *this;
        if (depth_ != 0 || other.depth_ != 0) std::terminate();
        state_ = std::move(other.state_);
        slot_ = std::move(other.slot_);
        owner_ = other.owner_;
        return *this;
    }
    ~EpochParticipant() {
        if (depth_ != 0) std::terminate();
    }

    [[nodiscard]] Result<EpochGuard> Enter() {
        if (!state_ || !slot_)
            return Fail(Errc::closed, "epoch participant is not registered");
        if (depth_ == (std::numeric_limits<std::size_t>::max)())
            return Fail(Errc::resource_exhausted,
                        "epoch guard nesting depth exhausted");
        if (std::this_thread::get_id() != owner_)
            return Fail(Errc::invalid_argument,
                        "epoch participant used from a non-owning thread");

        if (depth_ == 0) (void)state_->Enter(slot_);
        ++depth_;
        return EpochGuard(this);
    }

    // Explicit QSBR quiescent point for code that does not currently hold a
    // guard. Guard-based users normally reach this automatically on destruction.
    [[nodiscard]] Status Quiescent() {
        if (std::this_thread::get_id() != owner_)
            return Fail(Errc::invalid_argument,
                        "epoch participant used from a non-owning thread");
        if (depth_ != 0)
            return Fail(Errc::busy, "cannot report quiescence inside a read-side guard");
        if (state_) {
            state_->Leave(slot_);
            (void)state_->Collect();
        }
        return {};
    }

    [[nodiscard]] bool Active() const noexcept { return depth_ != 0; }

private:
    friend class EpochDomain;
    friend class EpochGuard;

    EpochParticipant(std::shared_ptr<detail::EpochState> state,
                     std::shared_ptr<detail::EpochSlot> slot) noexcept
        : state_(std::move(state)),
          slot_(std::move(slot)),
          owner_(std::this_thread::get_id()) {}

    void Exit() noexcept {
        if (std::this_thread::get_id() != owner_ || depth_ == 0)
            std::terminate();
        --depth_;
        if (depth_ == 0) {
            state_->Leave(slot_);
            (void)state_->Collect();
        }
    }

    std::shared_ptr<detail::EpochState> state_;
    std::shared_ptr<detail::EpochSlot> slot_;
    std::thread::id owner_;
    std::size_t depth_{0};
};

inline EpochGuard& EpochGuard::operator=(EpochGuard&& other) noexcept {
    if (this == &other) return *this;
    if (participant_ != nullptr) participant_->Exit();
    participant_ = std::exchange(other.participant_, nullptr);
    return *this;
}

inline EpochGuard::~EpochGuard() {
    if (participant_ != nullptr) participant_->Exit();
}

// Epoch-based reclamation / QSBR domain.
//
// Retire() is called after a protected pointer has been unlinked with release
// semantics. Readers must Enter() before loading/dereferencing that pointer.
// The domain advances a monotonically increasing epoch for each retirement;
// callbacks become eligible only after every participant active in the retired
// epoch or earlier has left its read-side critical section.
//
// This is not a lock-free API: registration, retirement, and collection use a
// mutex. Reader Enter/Exit only update per-participant atomics. Each thread must
// register its own participant and periodically leave all guards / report
// Quiescent(). The domain must outlive the protected data and its participants.
class EpochDomain final {
public:
    EpochDomain() : state_(std::make_shared<detail::EpochState>()) {}
    EpochDomain(const EpochDomain&) = delete;
    EpochDomain& operator=(const EpochDomain&) = delete;
    EpochDomain(EpochDomain&&) = delete;
    EpochDomain& operator=(EpochDomain&&) = delete;
    ~EpochDomain() { (void)Collect(); }

    [[nodiscard]] Result<EpochParticipant> RegisterParticipant() {
        try {
            auto slot = std::make_shared<detail::EpochSlot>();
            const Status registered = state_->Register(slot);
            if (!registered) return std::unexpected(registered.error());
            return EpochParticipant(state_, std::move(slot));
        } catch (const std::bad_alloc&) {
            return Fail(Errc::out_of_memory, "epoch participant allocation failed");
        }
    }

    template <class Disposer>
        requires std::copy_constructible<std::decay_t<Disposer>> &&
                 std::is_nothrow_invocable_r_v<void, Disposer&>
    [[nodiscard]] Status Retire(Disposer&& disposer) {
        try {
            return state_->Retire(std::function<void()>(
                std::forward<Disposer>(disposer)));
        } catch (const std::bad_alloc&) {
            return Fail(Errc::out_of_memory, "epoch disposer allocation failed");
        } catch (...) {
            return Fail(Errc::construction_failed,
                        "epoch disposer construction failed");
        }
    }

    [[nodiscard]] std::size_t Collect() noexcept {
        return state_->Collect();
    }

    [[nodiscard]] std::size_t PendingRetirements() const noexcept {
        return state_->Pending();
    }

    [[nodiscard]] Status Synchronize() {
        return SynchronizeUntil(std::chrono::steady_clock::time_point::max());
    }

    template <class Rep, class Period>
    [[nodiscard]] Status SynchronizeFor(
        const std::chrono::duration<Rep, Period>& timeout) {
        return SynchronizeUntil(std::chrono::steady_clock::now() +
                                std::chrono::duration_cast<
                                    std::chrono::steady_clock::duration>(timeout));
    }

private:
    [[nodiscard]] Status SynchronizeUntil(
        std::chrono::steady_clock::time_point deadline) {
        if (state_->IsCurrentThreadActive())
            return Fail(Errc::would_deadlock,
                        "cannot synchronize while the calling thread holds an epoch guard");
        try {
            auto completed = std::make_shared<std::atomic<bool>>(false);
            const auto shared_state = state_;
            const Status queued = Retire([completed, shared_state]() noexcept {
                {
                    std::lock_guard lock(shared_state->Mutex());
                    completed->store(true, std::memory_order_release);
                }
            });
            if (!queued) return queued;

            while (!completed->load(std::memory_order_acquire)) {
                (void)Collect();
                if (completed->load(std::memory_order_acquire)) break;
                std::unique_lock lock(state_->Mutex());
                const auto completed_predicate = [&] {
                    return completed->load(std::memory_order_acquire);
                };
                if (deadline == std::chrono::steady_clock::time_point::max()) {
                    state_->Changed().wait(lock, completed_predicate);
                } else if (!state_->Changed().wait_until(
                               lock, deadline, completed_predicate)) {
                    return Fail(Errc::busy, "epoch synchronization timed out");
                }
            }
            return {};
        } catch (const std::bad_alloc&) {
            return Fail(Errc::out_of_memory, "epoch synchronization allocation failed");
        }
    }

    std::shared_ptr<detail::EpochState> state_;
};

} // namespace infra::concurrency
