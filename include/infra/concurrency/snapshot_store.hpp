#pragma once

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

// A pinned, immutable view. Keeping this object alive keeps its version and value
// alive even after later publications or destruction of the SnapshotStore.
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

// Immutable snapshot publication with shared_ptr-based RCU-style reclamation.
// Readers atomically pin one complete version and never take the writer mutex.
// Writers are serialized so version assignment and publication cannot be lost.
// The last reader releases the old state; there is no raw-pointer grace-period API.
// Atomic shared_ptr is not guaranteed to be lock-free by the C++ implementation.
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

    // Publishes a new immutable value and returns its strictly increasing version.
    // Failure leaves the currently published snapshot unchanged.
    [[nodiscard]] Result<std::uint64_t> Publish(T next_value) {
        std::lock_guard lock(writer_mutex_);
        if (version_ == std::numeric_limits<std::uint64_t>::max())
            return Fail(Errc::resource_exhausted, "snapshot version exhausted");

        const auto next_version = version_ + 1;
        try {
            auto next = std::make_shared<const detail::SnapshotState<T>>(
                next_version, std::move(next_value));
            current_.store(std::move(next), std::memory_order_release);
            version_ = next_version;
            return next_version;
        } catch (const std::bad_alloc&) {
            return Fail(Errc::out_of_memory, "snapshot allocation failed");
        } catch (...) {
            return Fail(Errc::construction_failed, "snapshot value construction failed");
        }
    }

    [[nodiscard]] std::uint64_t CurrentVersion() const noexcept {
        return current_.load(std::memory_order_acquire)->version;
    }

private:
    std::atomic<std::shared_ptr<const detail::SnapshotState<T>>> current_;
    mutable std::mutex writer_mutex_;
    std::uint64_t version_{1};
};

} // namespace infra::concurrency
