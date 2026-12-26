#pragma once

// ============================================================================
// 文件: include/infra/concurrency/snapshot_store.hpp
// 模块: 并发组件：不可变快照存储
// 职责: 以 shared_ptr 发布不可变版本，为读者提供稳定快照；多个写者用 CAS 竞争发布。
// 设计要点:
//   - Read 使用 atomic shared_ptr acquire load，不获取任何互斥锁。
//   - Publish 在无锁循环中构造候选状态，再用 compare_exchange 安装；失败则沿用同一对象重试。
//   - 旧版本只在最后一个 shared_ptr 释放时析构，因此用户析构函数可以重入 Publish，不会自死锁。
// 线程安全与生命周期: 多个读者可并发 Read；多个写者并发 Publish 仍得到连续版本号。
//   本算法不再持有 writer mutex。进展依赖 atomic<shared_ptr> 的实现，不宣称 wait-free。
// ============================================================================

#include "infra/core/error.hpp"

#include <atomic>
#include <cstdint>
#include <limits>
#include <memory>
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
template <class T>
class Snapshot final {
public:
    Snapshot(const Snapshot&) noexcept = default;
    Snapshot& operator=(const Snapshot&) noexcept = default;
    Snapshot(Snapshot&&) noexcept = default;
    Snapshot& operator=(Snapshot&&) noexcept = default;

    [[nodiscard]] const T& Value() const noexcept { return state_->value; }
    [[nodiscard]] const T& operator*() const noexcept { return Value(); }
    [[nodiscard]] const T* operator->() const noexcept { return &Value(); }
    [[nodiscard]] std::uint64_t Version() const noexcept { return state_->version; }

private:
    friend class SnapshotStore<T>;
    explicit Snapshot(std::shared_ptr<const detail::SnapshotState<T>> state) noexcept
        : state_(std::move(state)) {}

    std::shared_ptr<const detail::SnapshotState<T>> state_;
};

// 无锁不可变快照发布。读者只做一次 atomic shared_ptr 加载；写者用 CAS 安装新版本。
// 没有任何互斥量，因此 T 的构造和析构都不能通过锁序把发布线程卡住。
// C++ 标准不保证 atomic<shared_ptr> 本身 lock-free；这里的“无锁”指算法不再获取 mutex。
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

    [[nodiscard]] Snapshot<T> Read() const noexcept {
        return Snapshot<T>(current_.load(std::memory_order_acquire));
    }

    // 发布一个不可变新值并返回严格递增的版本号。
    // 构造失败时当前快照保持不变。成功安装后，旧值在本函数内、且不持有任何锁时释放，
    // 因此旧值析构函数可以再次调用 Publish。
    [[nodiscard]] Result<std::uint64_t> Publish(T next_value) {
        std::shared_ptr<detail::SnapshotState<T>> staged;
        try {
            staged = std::make_shared<detail::SnapshotState<T>>(
                0, std::move(next_value));
        } catch (const std::bad_alloc&) {
            return Fail(Errc::out_of_memory, "snapshot allocation failed");
        } catch (...) {
            return Fail(Errc::construction_failed, "snapshot value construction failed");
        }

        for (;;) {
            std::shared_ptr<const detail::SnapshotState<T>> observed =
                current_.load(std::memory_order_acquire);
            if (observed->version == (std::numeric_limits<std::uint64_t>::max)())
                return Fail(Errc::resource_exhausted, "snapshot version exhausted");

            const std::uint64_t next_version = observed->version + 1;
            staged->version = next_version;
            std::shared_ptr<const detail::SnapshotState<T>> published = staged;
            if (current_.compare_exchange_weak(
                    observed, published,
                    std::memory_order_acq_rel,
                    std::memory_order_acquire)) {
                // 丢掉失败路径不会走到这里。成功后 observed 是旧版本；
                // 显式 reset，让用户析构在返回前、且没有任何锁的情况下运行。
                observed.reset();
                return next_version;
            }
        }
    }

    [[nodiscard]] std::uint64_t CurrentVersion() const noexcept {
        return current_.load(std::memory_order_acquire)->version;
    }

private:
    std::atomic<std::shared_ptr<const detail::SnapshotState<T>>> current_;
};

} // namespace infra::concurrency
