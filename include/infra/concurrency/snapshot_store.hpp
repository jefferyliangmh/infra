#pragma once

// ============================================================================
// 文件: include/infra/concurrency/snapshot_store.hpp
// 模块: 并发组件：不可变快照存储
// 职责: 以 shared_ptr 发布不可变版本，为读者提供稳定快照；写者串行发布单调递增版本。
// 设计要点:
 //   - Read 使用 atomic shared_ptr acquire load 取得当前版本，不获取写者互斥锁。
 //   - Publish 在写锁外构造候选状态，在写锁内执行 acq_rel exchange；构造失败时旧版本保持不变。
 //   - 旧版本由读者持有的 shared_ptr 自动延长生命周期；无读者时也在写锁释放后析构，无需读侧显式登记回收屏障。
 // 线程安全与生命周期: 多个读者可并发 Read；多个写者由内部互斥锁串行化。快照中的 Value 通过 const 引用暴露，读者不得修改已发布对象。
// ============================================================================


#include "infra/core/error.hpp"

#include <atomic>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <type_traits>
#include <utility>

namespace infra::concurrency {
namespace detail {
template <class T>
struct SnapshotState final {
    std::uint64_t version;
    T value;

    SnapshotState(std::uint64_t current_version, T&& current_value)
        : version(current_version), value(std::move(current_value)) {}
};
} // namespace detail

template <class T>
class SnapshotStore;

// Snapshot 固定持有一个不可变版本。只要 Snapshot 自身存活，其版本和值就继续存活，
// 即使 Store 后续发布了新版本，甚至 Store wrapper 已经析构，也不会使旧快照悬空。
// Snapshot 通过 shared_ptr 持有某个不可变版本；即使 Store 发布了新版本，旧快照仍然有效。
// Value() 返回 const 引用，其有效期不超过 Snapshot 对象本身。
template <class T>
class Snapshot final {
public:
    Snapshot(const Snapshot&) noexcept = default;
    Snapshot& operator=(const Snapshot&) noexcept = default;
    Snapshot(Snapshot&&) noexcept = default;
    Snapshot& operator=(Snapshot&&) noexcept = default;

    // 读取当前快照持有的不可变值；Snapshot 移动后源对象不再持有状态，不得对移动后的源对象调用 Value/Version。
    [[nodiscard]] const T& Value() const noexcept { return state_->value; }
    [[nodiscard]] const T& operator*() const noexcept { return Value(); }
    [[nodiscard]] const T* operator->() const noexcept { return &Value(); }
    // 读取发布版本号；版本仅在同一个 Store 内单调递增。
    [[nodiscard]] std::uint64_t Version() const noexcept { return state_->version; }

private:
    friend class SnapshotStore<T>;
    explicit Snapshot(std::shared_ptr<const detail::SnapshotState<T>> state) noexcept
        : state_(std::move(state)) {}

    std::shared_ptr<const detail::SnapshotState<T>> state_;
};

// 基于 shared_ptr 的不可变快照发布，采用类似 RCU 的版本固定与延迟回收方式。
// 读者通过原子 shared_ptr 固定一个完整版本，不获取写者互斥锁；写者串行化，避免版本分配/发布丢失。
// 最后一个读者释放旧版本后，旧状态自动析构；不需要裸指针 grace-period API。
// C++ 标准库不保证 atomic<shared_ptr> 一定 lock-free，因此本组件不宣称读路径无锁。
// 轻量读、多写者串行的快照发布器。内部 current_ 是 atomic shared_ptr，读者不获取写者互斥锁。
// T 在发布后必须通过 Snapshot 的 const 视图访问；不要通过外部别名继续修改已发布对象。
template <class T>
class SnapshotStore final {
    static_assert(std::is_move_constructible_v<T>,
                  "SnapshotStore values must be move constructible");
    static_assert(std::is_nothrow_destructible_v<T>,
                  "SnapshotStore values must be nothrow destructible");

public:
    explicit SnapshotStore(T initial)
        : current_(std::make_shared<const detail::SnapshotState<T>>(
              1, std::move(initial))) {}

    SnapshotStore(const SnapshotStore&) = delete;
    SnapshotStore& operator=(const SnapshotStore&) = delete;
    SnapshotStore(SnapshotStore&&) = delete;
    SnapshotStore& operator=(SnapshotStore&&) = delete;

    // 获取当前快照。acquire load 与 Publish 的 acq_rel exchange 配对，确保读者看到完整构造并已发布的 T。
    // shared_ptr 引用计数同时解决旧版本回收，不需要读者显式登记临界区。
    [[nodiscard]] Snapshot<T> Read() const noexcept {
        return Snapshot<T>(current_.load(std::memory_order_acquire));
    }

    // 发布一个不可变新值并返回严格递增的版本号。
    // 若对象构造、内存分配或版本推进失败，当前已发布快照保持不变。
    // 发布新值：先在写者锁外分配并移动构造候选状态；再在锁内分配严格递增版本并原子交换；旧状态在解锁后释放。
    // 构造/分配失败时 current_ 不变；旧状态只有在最后一个 Snapshot 释放后才析构。
    // 返回新版本号；版本号耗尽或内存/值构造失败时返回错误。
    [[nodiscard]] Result<std::uint64_t> Publish(T next_value) {
        // 先在写者锁外完成分配和 T 的移动构造，避免分配器/用户类型代码在内部互斥量下运行。
        std::shared_ptr<detail::SnapshotState<T>> staged;
        try {
            staged = std::make_shared<detail::SnapshotState<T>>(
                0, std::move(next_value));
        } catch (const std::bad_alloc&) {
            return Fail(Errc::out_of_memory, "snapshot allocation failed");
        } catch (...) {
            return Fail(Errc::construction_failed, "snapshot value construction failed");
        }

        // 暂存旧版本的共享所有权，保证替换导致的最后一次释放发生在 writer_mutex_ 解锁之后。
        std::shared_ptr<const detail::SnapshotState<T>> retired;
        std::uint64_t next_version = 0;
        {
            std::lock_guard lock(writer_mutex_);
            if (version_ == std::numeric_limits<std::uint64_t>::max())
                return Fail(Errc::resource_exhausted, "snapshot version exhausted");

            next_version = version_ + 1;
            staged->version = next_version;
            std::shared_ptr<const detail::SnapshotState<T>> published =
                std::move(staged);
            retired = current_.exchange(
                std::move(published), std::memory_order_acq_rel);
            version_ = next_version;
        }

        // 旧快照只在最后一个读者释放引用后析构；无读者时也必须在写者锁外触发析构。
        retired.reset();
        return next_version;
    }

    // 读取当前已发布版本号；这是并发观测值，不应将它用作跨对象事务锁。
    [[nodiscard]] std::uint64_t CurrentVersion() const noexcept {
        return current_.load(std::memory_order_acquire)->version;
    }

private:
    std::atomic<std::shared_ptr<const detail::SnapshotState<T>>> current_;
    mutable std::mutex writer_mutex_;
    std::uint64_t version_{1};
};

} // namespace infra::concurrency
