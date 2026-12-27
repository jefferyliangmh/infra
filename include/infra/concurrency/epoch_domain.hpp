#pragma once

// ============================================================================
// 文件: include/infra/concurrency/epoch_domain.hpp
// 模块: 并发组件：Epoch / QSBR 延迟回收域
// 职责: 将对象从共享数据结构摘除与真正释放内存分离；只有所有可能持有旧指针的读侧参与者离开保护区后，才执行回收回调。
// 设计要点:
//   - 每个读线程注册独立 Participant；进入最外层 Guard 时发布当前 epoch，退出最外层 Guard 时撤销公告。
//   - Retire 记录对象所属 epoch 并推进全局 epoch；Collect 只回收早于所有活跃读者 epoch 的条目。
//   - Synchronize 通过退休一个屏障回调等待 grace period；当前线程仍持有 Guard 时拒绝等待，避免自我死锁。
// 线程安全与生命周期: Participant 线程亲和，不得跨线程使用；Guard 必须先于被保护对象失效而释放。Disposer 必须 noexcept。读侧 Enter/Exit 只做原子发布/撤销、不取域互斥量，因此是无锁的；注册、Retire、Collect、Synchronize 使用互斥锁，故整体不承诺 lock-free 回收。
// ============================================================================


#include "infra/core/error.hpp"

#include <atomic>
#include <chrono>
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

// ThreadSanitizer 注解：QSBR 的"宽限期"是时序同步，TSan 无法从 seq_cst 原子推导出
// 读者节点访问与写者回收之间的 happens-before，故用 acquire/release 注解显式表达。
// 读者在退出临界区（Leave）时 release 本域；写者在回收（Collect）前 acquire 本域。
#if defined(__SANITIZE_THREAD__)
extern "C" void __tsan_acquire(void* addr);
extern "C" void __tsan_release(void* addr);
#define INFRA_TSAN_ACQUIRE(addr) __tsan_acquire(reinterpret_cast<void*>(addr))
#define INFRA_TSAN_RELEASE(addr) __tsan_release(reinterpret_cast<void*>(addr))
#else
#define INFRA_TSAN_ACQUIRE(addr) ((void)0)
#define INFRA_TSAN_RELEASE(addr) ((void)0)
#endif

namespace infra::concurrency {
namespace detail {

// 每个 Participant 独占一个 Slot。0 表示当前不在读侧临界区；非 0 表示进入时观察到的 epoch。
// owner_thread 用于检测跨线程误用，不能把同一个 Participant 在不同线程间转移使用。
struct EpochSlot final {
    std::atomic<std::uint64_t> announced_epoch{0};
    const std::thread::id owner_thread{std::this_thread::get_id()};
};

// 待回收对象的退休 epoch 与析构回调。回调只会在所有更早/同 epoch 的读者退出后执行。
struct RetiredEpoch final {
    std::uint64_t epoch;
    std::function<void()> disposer;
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
        try {
            std::lock_guard lock(mutex_);
            slots_.emplace_back(slot);
            return {};
        } catch (const std::bad_alloc&) {
            return Fail(Errc::out_of_memory, "epoch participant registration failed");
        }
    }

    // 把对象的回收动作登记到当前 epoch，然后推进全局 epoch。
    // 先把退休记录成功加入队列，再推进 epoch：若内存分配失败，不得出现已经推进但
    // 没有对应回收记录的状态。Collect 在解锁后运行用户回调，避免回调重入内部锁。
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
                // 先让 deque 成功分配节点，再把用户回调移动进退休队列。
                // 若节点分配失败，item 会在 mutex guard 退出、互斥量释放后析构，避免用户析构代码在锁内执行。
                retired_.push_back(std::move(item));
                global_epoch_.store(epoch + 1, std::memory_order_seq_cst);
            }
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
        // 先发布读侧 release 栅栏（把本线程在临界区内对节点的访问与后续回收建立 happens-before），
        // 再撤销 epoch 公告。
        INFRA_TSAN_RELEASE(this);
        slot->announced_epoch.store(0, std::memory_order_seq_cst);
    }

    // 扫描活跃 Slot 得到最老读者 epoch，只回收 retirement_epoch 严格小于最老活跃 epoch
    // 的项目。没有活跃读者时 oldest_active 为 uint64_t 最大值，所有已退休项目均可回收。
    // 先从队列摘除回调，再在锁外执行；Disposer 违反 noexcept 契约会终止进程。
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

            // 回收前发布 acquire 栅栏：与所有已退出临界区的读者（Leave 的 release）建立 happens-before，
            // 使读者对节点内存的访问先于本回收，从而对 TSan 明确宽限期同步。
            INFRA_TSAN_ACQUIRE(this);
            try {
                disposer();
            } catch (...) {
                // 回收回调约定为 noexcept。回调若抛异常，不能让异常穿过静默状态/回收路径向外传播，
                // 否则可能破坏已更新的 epoch 和退休队列状态，因此实现选择终止进程。
                std::terminate();
            }
            ++reclaimed;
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

private:
    std::atomic<std::uint64_t> global_epoch_{1};
    mutable std::mutex mutex_;
    std::vector<std::weak_ptr<EpochSlot>> slots_;
    std::deque<RetiredEpoch> retired_;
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
        state_ = std::move(other.state_);
        slot_ = std::move(other.slot_);
        owner_ = other.owner_;
        return *this;
    }
    ~EpochParticipant() {
        if (depth_ != 0) std::terminate();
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
        // 只在最外层退出时撤销公告。这里不再调用 Collect：读侧 Enter/Exit 只做原子发布/撤销，
        // 不触碰域互斥量，因此是无锁的；回收由写侧的 Retire/Collect/Synchronize 与显式 Quiescent 驱动。
        if (depth_ == 0) {
            state_->Leave(slot_);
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

    // 返回域内部状态的稳定身份指针，供外部缓存/比较同一域；仅用于身份比较，不得解引用。
    [[nodiscard]] const void* StateId() const noexcept { return state_.get(); }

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

            // 读侧退出 Guard 只做无锁原子撤销、不驱动 Collect，因此这里不阻塞等待条件变量，
            // 而是以 yield 退避反复 Collect，直到屏障被回收（completed 置位）或超时。
            while (!completed->load(std::memory_order_acquire)) {
                (void)Collect();
                if (completed->load(std::memory_order_acquire)) break;
                if (deadline != std::chrono::steady_clock::time_point::max() &&
                    std::chrono::steady_clock::now() >= deadline) {
                    return Fail(Errc::busy, "epoch synchronization timed out");
                }
                std::this_thread::yield();
            }
            return {};
        } catch (const std::bad_alloc&) {
            return Fail(Errc::out_of_memory, "epoch synchronization allocation failed");
        }
    }

    std::shared_ptr<detail::EpochState> state_;
};

} // namespace infra::concurrency
