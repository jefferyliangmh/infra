#pragma once
#include "infra/core/error.hpp"
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <exception>
#include <functional>
#include <mutex>
#include <stdexcept>
#include <stop_token>
#include <thread>
#include <utility>
#include <vector>

namespace infra {
enum class ShutdownMode { drain, cancel_pending };

struct ThreadPoolOptions final {
    std::size_t worker_count{
        static_cast<std::size_t>(std::max(1u, std::thread::hardware_concurrency()))};
    std::size_t queue_capacity{1024};
    // Invoked on worker threads; calls can overlap. It must be thread-safe and
    // must not destroy this ThreadPool.
    std::function<void(std::exception_ptr)> error_handler;
};

// Fixed-size pool with a bounded FIFO pending-task queue.
// Stop-token cancellation applies to Submit's wait, not to accepted/running work.
// Owner must stop producers and externally synchronize object destruction.
class ThreadPool final {
public:
    using Task = std::move_only_function<void()>;

    explicit ThreadPool(ThreadPoolOptions options = {})
        : queue_capacity_(options.queue_capacity),
          error_handler_(std::move(options.error_handler)) {
        if (options.worker_count == 0) throw std::invalid_argument("worker_count must be positive");
        if (queue_capacity_ == 0) throw std::invalid_argument("queue_capacity must be positive");
        workers_.reserve(options.worker_count);
        try {
            for (std::size_t i = 0; i < options.worker_count; ++i)
                workers_.emplace_back([this](std::stop_token stop) { Worker(stop); });
        } catch (...) {
            {
                std::lock_guard lock(mutex_);
                stopping_ = true;
            }
            work_available_.notify_all();
            for (auto& worker : workers_) if (worker.joinable()) worker.join();
            throw;
        }
    }

    ~ThreadPool() {
        const Status status = Shutdown(ShutdownMode::drain);
        if (!status) std::terminate();
    }

    ThreadPool(const ThreadPool&) = delete;
    ThreadPool& operator=(const ThreadPool&) = delete;
    ThreadPool(ThreadPool&&) = delete;
    ThreadPool& operator=(ThreadPool&&) = delete;

    [[nodiscard]] Status TrySubmit(Task task) {
        if (!task) return Fail(Errc::invalid_argument, "empty task");
        {
            std::lock_guard lock(mutex_);
            if (stopping_) return Fail(Errc::closed, "ThreadPool is shutting down");
            if (tasks_.size() >= queue_capacity_)
                return Fail(Errc::queue_full, "ThreadPool queue is full");
            try { tasks_.push_back(std::move(task)); }
            catch (...) { return Fail(Errc::out_of_memory, "queue allocation failed"); }
        }
        work_available_.notify_one();
        return {};
    }

    [[nodiscard]] Status Submit(Task task, std::stop_token stop = {}) {
        if (!task) return Fail(Errc::invalid_argument, "empty task");
        std::unique_lock lock(mutex_);
        if (active_pool_ == this && tasks_.size() >= queue_capacity_)
            return Fail(Errc::would_deadlock, "worker cannot block on its own full queue");

        const bool ready = queue_space_.wait(lock, stop, [this] {
            return stopping_ || tasks_.size() < queue_capacity_;
        });
        if (!ready) return Fail(Errc::cancelled, "submission wait cancelled");
        if (stopping_) return Fail(Errc::closed, "ThreadPool is shutting down");
        try { tasks_.push_back(std::move(task)); }
        catch (...) { return Fail(Errc::out_of_memory, "queue allocation failed"); }
        lock.unlock();
        work_available_.notify_one();
        return {};
    }

    // The first shutdown call determines the mode. Later calls wait for the same join.
    [[nodiscard]] Status Shutdown(ShutdownMode mode = ShutdownMode::drain) {
        if (active_pool_ == this)
            return Fail(Errc::would_deadlock, "worker cannot join its own ThreadPool");

        std::unique_lock join_lock(join_mutex_);
        std::deque<Task> discarded;
        {
            std::lock_guard lock(mutex_);
            if (!stopping_) {
                stopping_ = true;
                if (mode == ShutdownMode::cancel_pending) {
                    discarded.swap(tasks_);
                    cancelled_.fetch_add(discarded.size(), std::memory_order_relaxed);
                }
            }
        }
        work_available_.notify_all();
        queue_space_.notify_all();
        for (auto& worker : workers_) {
            if (worker.joinable()) {
                worker.request_stop();
                worker.join();
            }
        }
        workers_.clear();
        // Destroy user task captures outside the state mutex. The recursive
        // join mutex permits same-thread Shutdown re-entry from those destructors
        // while keeping concurrent Shutdown callers serialized until cleanup ends.
        discarded.clear();
        return {};
    }

    [[nodiscard]] std::size_t Queued() const {
        std::lock_guard lock(mutex_);
        return tasks_.size();
    }
    [[nodiscard]] std::size_t Completed() const noexcept {
        return completed_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::size_t Failed() const noexcept {
        return failed_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::size_t Cancelled() const noexcept {
        return cancelled_.load(std::memory_order_relaxed);
    }

private:
    void Worker(std::stop_token stop) noexcept {
        const ThreadPool* previous = active_pool_;
        active_pool_ = this;
        struct Restore final {
            const ThreadPool*& slot;
            const ThreadPool* value;
            ~Restore() { slot = value; }
        } restore{active_pool_, previous};

        for (;;) {
            Task task;
            {
                std::unique_lock lock(mutex_);
                const bool ready = work_available_.wait(lock, stop, [this] {
                    return stopping_ || !tasks_.empty();
                });
                if (!ready && tasks_.empty()) return;
                if (tasks_.empty() && stopping_) return;
                if (tasks_.empty()) continue;
                task = std::move(tasks_.front());
                tasks_.pop_front();
            }
            queue_space_.notify_one();
            try {
                task();
                completed_.fetch_add(1, std::memory_order_relaxed);
            } catch (...) {
                failed_.fetch_add(1, std::memory_order_relaxed);
                if (error_handler_) {
                    try { error_handler_(std::current_exception()); }
                    catch (...) { /* reporting failure must not terminate worker */ }
                }
            }
        }
    }

    inline static thread_local const ThreadPool* active_pool_{nullptr};
    const std::size_t queue_capacity_;
    std::function<void(std::exception_ptr)> error_handler_;
    mutable std::mutex mutex_;
    std::recursive_mutex join_mutex_;
    std::condition_variable_any work_available_;
    std::condition_variable_any queue_space_;
    std::deque<Task> tasks_;
    std::vector<std::jthread> workers_;
    bool stopping_{false};
    std::atomic<std::size_t> completed_{0};
    std::atomic<std::size_t> failed_{0};
    std::atomic<std::size_t> cancelled_{0};
};
} // namespace infra
