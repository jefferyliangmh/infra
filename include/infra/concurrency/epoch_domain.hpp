#pragma once

// ============================================================================
// 文件: include/infra/concurrency/epoch_domain.hpp
// 模块: 并发组件：Epoch / QSBR 延迟回收域
// 职责: 将对象从共享数据结构摘除与真正释放内存分离；只有所有可能持有旧指针的读侧参与者离开保护区后，才执行回收回调。
// 设计要点:
//   - 每个读线程注册独立 Participant；进入最外层 Guard 时发布当前 epoch，退出最外层 Guard 时撤销公告。
//   - Retire 记录对象所属 epoch 并推进全局 epoch；Collect 只回收早于所有活跃读者 epoch 的条目。
//   - Synchronize 通过退休一个屏障回调等待 grace period；当前线程仍持有 Guard 时拒绝等待，避免自我死锁。
// 线程安全与生命周期: Participant 线程亲和，不得跨线程使用；Guard 必须先于被保护对象失效而释放。Disposer 必须 noexcept。该实现不是 lock-free：注册、Retire、Collect 使用互斥锁。
// ============================================================================


#include "infra/core/error.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <exception>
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

// 每个 Participant 独占一个 Slot。0 表示当前不在读侧临界区；非 0 表示进入时观察到的 epoch。
// owner_thread 用于检测跨线程误用，不能把同一个 Participant 在不同线程间转移使用。
struct EpochSlot final {
    std::atomic<std::uint64_t> announced_epoch{0};
    const std::thread::id owner_thread{std::this_thread::get_id()};
    EpochSlot* next{nullptr};
    EpochSlot* prev{nullptr};
    bool linked{false};
};

// 小型可移动回调。能放进 4 个指针的析构器不再经过 std::function 的堆分配。
class RetireCallback final {
public:
    RetireCallback() noexcept = default;
    RetireCallback(const RetireCallback&) = delete;
    RetireCallback& operator=(const RetireCallback&) = delete;

    template <class F>
    explicit RetireCallback(F&& function) {
        Emplace(std::forward<F>(function));
    }

    RetireCallback(RetireCallback&& other) noexcept { MoveFrom(other); }
    RetireCallback& operator=(RetireCallback&& other) noexcept {
        if (this == &other) return *this;
        Reset();
        MoveFrom(other);
        return *this;
    }
    ~RetireCallback() { Reset(); }

    [[nodiscard]] explicit operator bool() const noexcept {
        return invoke_ != nullptr;
    }

    void operator()() noexcept {
        if (invoke_ != nullptr) invoke_(Storage());
    }

private:
    static constexpr std::size_t kInline = 4 * sizeof(void*);

    template <class F>
    void Emplace(F&& function) {
        using T = std::decay_t<F>;
        if constexpr (sizeof(T) <= kInline && alignof(T) <= alignof(std::max_align_t)) {
            new (inline_) T(std::forward<F>(function));
        } else {
            void* memory = ::operator new(sizeof(T));
            try {
                new (memory) T(std::forward<F>(function));
            } catch (...) {
                ::operator delete(memory);
                throw;
            }
            heap_ = memory;
        }
        invoke_ = [](void* pointer) noexcept { (*static_cast<T*>(pointer))(); };
        destroy_ = [](void* pointer) noexcept { static_cast<T*>(pointer)->~T(); };
        move_ = [](void* dest, void* source) noexcept {
            new (dest) T(std::move(*static_cast<T*>(source)));
        };
    }

    void MoveFrom(RetireCallback& other) noexcept {
        invoke_ = other.invoke_;
        destroy_ = other.destroy_;
        move_ = other.move_;
        if (other.invoke_ == nullptr) return;
        if (other.heap_ != nullptr) {
            heap_ = other.heap_;
            other.heap_ = nullptr;
        } else {
            move_(inline_, other.inline_);
            other.destroy_(other.inline_);
        }
        other.invoke_ = nullptr;
        other.destroy_ = nullptr;
        other.move_ = nullptr;
    }

    void Reset() noexcept {
        if (invoke_ == nullptr) return;
        destroy_(Storage());
        if (heap_ != nullptr) ::operator delete(heap_);
        heap_ = nullptr;
        invoke_ = nullptr;
        destroy_ = nullptr;
        move_ = nullptr;
    }

    [[nodiscard]] void* Storage() noexcept { return heap_ != nullptr ? heap_ : inline_; }

    alignas(std::max_align_t) unsigned char inline_[kInline]{};
    void* heap_{nullptr};
    void (*invoke_)(void*) noexcept {nullptr};
    void (*destroy_)(void*) noexcept {nullptr};
    void (*move_)(void* dest, void* source) noexcept {nullptr};
};

struct RetiredEpoch final {
    std::uint64_t epoch{0};
    RetireCallback disposer;
};

// 域的共享状态。Participant/Guard 持有 shared_ptr，保证即使 Domain wrapper 先析构，
// 已注册参与者和延迟回收状态仍不会悬空；应用仍须在释放被保护对象前显式完成同步。
class EpochState final {
public:
    ~EpochState() {
        // EpochParticipant 也共享持有该状态，因此只有所有 Participant/Guard 都销毁后，
        // EpochState 才会析构，避免读侧仍在使用 Slot 时状态提前释放。
        for (auto& item : retired_) {
            try {
                item.disposer();
            } catch (...) {
                std::terminate();
            }
        }
    }

    [[nodiscard]] Status Register(const std::shared_ptr<EpochSlot>& slot) {
        if (!slot) return Fail(Errc::invalid_argument, "epoch slot is empty");
        std::lock_guard lock(mutex_);
        if (slot->linked) return {};
        slot->next = slots_;
        slot->prev = nullptr;
        if (slots_ != nullptr) slots_->prev = slot.get();
        slots_ = slot.get();
        slot->linked = true;
        return {};
    }

    void Unregister(EpochSlot* slot) noexcept {
        if (slot == nullptr) return;
        std::lock_guard lock(mutex_);
        if (!slot->linked) return;
        if (slot->prev != nullptr) slot->prev->next = slot->next;
        else slots_ = slot->next;
        if (slot->next != nullptr) slot->next->prev = slot->prev;
        slot->next = nullptr;
        slot->prev = nullptr;
        slot->linked = false;
    }

    // 把对象的回收动作登记到当前 epoch，然后推进全局 epoch。
    // 先把退休记录成功加入队列，再推进 epoch：若内存分配失败，不得出现已经推进但
    // 没有对应回收记录的状态。Collect 在解锁后运行用户回调，避免回调重入内部锁。
    [[nodiscard]] Status Retire(RetireCallback disposer) {
        if (!disposer)
            return Fail(Errc::invalid_argument, "epoch disposer is empty");

        try {
            RetiredEpoch item;
            item.disposer = std::move(disposer);
            {
                std::lock_guard lock(mutex_);
                const auto epoch = global_epoch_.load(std::memory_order_seq_cst);
                if (epoch == (std::numeric_limits<std::uint64_t>::max)())
                    return Fail(Errc::resource_exhausted, "epoch counter exhausted");
                item.epoch = epoch;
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

    // 读侧进入协议：先读取全局 epoch，再发布到 Slot，最后复读全局 epoch。
    // 若两次读取不同，说明期间发生了退休/推进，撤销公告并重试；这样不会把
    // 已经进入退休阶段的对象误判为“没有旧读者”。顺序一致内存序是该协议的证明前提。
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

    // 扫描活跃 Slot 得到最老读者 epoch，只回收 retirement_epoch 严格小于最老活跃 epoch
    // 的项目。没有活跃读者时 oldest_active 为 uint64_t 最大值，所有已退休项目均可回收。
    // 先从队列摘除回调，再在锁外执行；Disposer 违反 noexcept 契约会终止进程。
    [[nodiscard]] std::size_t Collect() noexcept {
        std::size_t reclaimed = 0;
        for (;;) {
            RetireCallback disposer;
            {
                std::lock_guard lock(mutex_);
                std::uint64_t oldest_active =
                    (std::numeric_limits<std::uint64_t>::max)();

                for (EpochSlot* slot = slots_; slot != nullptr; slot = slot->next) {
                    const auto epoch =
                        slot->announced_epoch.load(std::memory_order_seq_cst);
                    if (epoch != 0 && epoch < oldest_active) oldest_active = epoch;
                }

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
                // 回收回调约定为 noexcept。回调若抛异常，不能让异常穿过静默状态/回收路径向外传播，
                // 否则可能破坏已更新的 epoch 和退休队列状态，因此实现选择终止进程。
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
        for (EpochSlot* slot = slots_; slot != nullptr; slot = slot->next) {
            if (slot->owner_thread == caller &&
                slot->announced_epoch.load(std::memory_order_seq_cst) != 0)
                return true;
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
    EpochSlot* slots_{nullptr};
    std::vector<RetiredEpoch> retired_;
};

} // namespace detail

class EpochParticipant;

// 读侧临界区的 RAII 令牌。Guard 不拥有 Participant，只保存其地址，因此 Participant
// 必须比所有 Guard 活得更久；同一 Participant 可嵌套 Guard，只有最外层退出才宣布静默。
// Guard 只能在 Participant 的所有者线程内移动和销毁；跨线程转移后退出会触发线程亲和检查并终止进程。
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

// 一个 Participant 固定绑定注册它的线程，不可跨线程共享或并发调用。每个读线程应单独注册；
// 移动不会改变 owner_：若移动到其他线程，在该线程调用 Enter/Quiescent 会返回 invalid_argument；需要继续使用时必须移回原线程。
// 移动构造/赋值、析构或覆盖仍持有 Guard 的 Participant 会 terminate，防止 Slot 被错误地提前宣布静默。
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
        if (state_ && slot_) state_->Unregister(slot_.get());
        state_ = std::move(other.state_);
        slot_ = std::move(other.slot_);
        owner_ = other.owner_;
        return *this;
    }
    ~EpochParticipant() {
        if (depth_ != 0) std::terminate();
        if (state_ && slot_) state_->Unregister(slot_.get());
    }

    // 进入读侧保护区；首次（depth 从 0 到 1）才发布 epoch，嵌套进入只增加本地深度。
    // 返回 Guard 后，受保护指针的读取/解引用必须在 Guard 生命周期内完成。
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

    // 显式报告 QSBR 静默点：仅当当前线程没有活动 Guard 时调用。调用后本线程不再声明
    // 可能持有旧指针，并尝试推进回收；若仍在读侧临界区则返回 busy。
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

// Epoch / QSBR 延迟回收域。
// 使用约束：写者必须先用 release 语义把目标指针从共享结构中摘除，再调用 Retire；
// 读者必须先 Enter，再读取或解引用该指针。退休项只有在所有进入过同 epoch 或更早
// epoch 的读者离开临界区后才有资格执行回收回调。
// 性能与进展：读侧 Enter/Exit 主要更新参与者原子变量；注册、退休、扫描回收会加锁，
// 因而本实现不宣称 lock-free。每个读线程须定期退出所有 Guard 或显式 Quiescent，
// 长时间不退出的读者会阻止旧对象回收并使 PendingRetirements 持续增长。
// 生命周期：Domain、Participant 和受保护对象必须按“先结束读者、再同步回收、最后释放数据”顺序关闭。
class EpochDomain final {
public:
    EpochDomain() : state_(std::make_shared<detail::EpochState>()) {}
    EpochDomain(const EpochDomain&) = delete;
    EpochDomain& operator=(const EpochDomain&) = delete;
    EpochDomain(EpochDomain&&) = delete;
    EpochDomain& operator=(EpochDomain&&) = delete;
    ~EpochDomain() { (void)Collect(); }

    // 为当前线程注册独立 Participant。建议在线程启动时注册、线程退出前销毁，
    // 不要在每次读操作中反复分配注册对象。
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
        requires std::is_nothrow_invocable_r_v<void, std::decay_t<Disposer>&>
    [[nodiscard]] Status Retire(Disposer&& disposer) {
        try {
            return state_->Retire(detail::RetireCallback(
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

    // 等待在调用前已退休的对象全部经过 grace period；无限等待直到所有相关读者静默。
    // 调用线程若自己持有本域 Guard 会返回 would_deadlock。
    [[nodiscard]] Status Synchronize() {
        return SynchronizeUntil(std::chrono::steady_clock::time_point::max());
    }

    // 带超时等待 grace period；超时返回 busy，不代表已经完成回收，后续仍可 Collect/重试。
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
