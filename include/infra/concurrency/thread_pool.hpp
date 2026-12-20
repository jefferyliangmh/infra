#pragma once

// ============================================================================
// 文件: include/infra/concurrency/thread_pool.hpp
// 模块: 并发组件：有界工作线程池
// 职责: 把任务提交、排队、执行、异常隔离与关闭过程封装为统一的 C++23 接口。
// 设计要点:
//   - 固定 worker 数量 + 有界 FIFO；非阻塞 TrySubmit 与可取消等待的 Submit 分离。
//   - Shutdown 的首个调用确定 drain/cancel_pending 模式，后续调用等待同一次 join。
//   - StopToken 只影响等待入队，不会中断已接受或正在执行的任务。
// 线程安全与生命周期: 任务和错误回调可在不同 worker 上并发执行；析构前必须停止外部生产者；worker 不得 Join 或销毁自身线程池。
// ============================================================================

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
// drain：不再接受新任务，但执行完所有已入队任务；cancel_pending：取消尚未开始的任务。
// 两种模式都不会强行中断正在执行的用户任务。
enum class ShutdownMode { drain, cancel_pending };

// 线程池创建参数。worker_count 必须大于 0；queue_capacity 是等待队列容量，不包含正在执行的任务。
struct ThreadPoolOptions final {
    std::size_t worker_count{
        static_cast<std::size_t>(std::max(1u, std::thread::hardware_concurrency()))};
    std::size_t queue_capacity{1024};
    // 错误回调在 worker 线程中执行，多个 worker 可能并发调用；回调必须线程安全，且不得销毁所属 ThreadPool。
    std::function<void(std::exception_ptr)> error_handler;
};

// 固定 worker 数量、有限 FIFO 等待队列的线程池。
// stop_token 只取消 Submit 对队列空位的等待，不撤销已接受或正在执行的任务。
// 析构要求所有外部生产者已停止并与销毁线程完成同步。
class ThreadPool final {
public:
    using Task = std::move_only_function<void()>;

    // 创建 worker。若创建中途线程启动失败，先通知已启动 worker 退出并 join，随后再抛出异常，
    // 避免局部 joinable jthread 析构导致 terminate。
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

    // 非阻塞提交：队列满立即返回 queue_full，不会等待 worker 释放空间。
    // 任务成功入队后由线程池持有其捕获对象，直到执行结束或 cancel_pending 摘除。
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

    // 阻塞式提交：队列满时等待空位，stop_token 可中止等待；被接受后不再响应该 token。
    // worker 若向同一已满线程池阻塞提交，会自我等待，故返回 would_deadlock。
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

    // 关闭线程池。第一次进入时确定关闭模式；并发/重复调用者通过 join_mutex_ 等待同一轮 join。
    // drain 保留待执行队列；cancel_pending 把队列移到局部变量并在释放状态锁后销毁任务捕获。
    // 不能从 worker 调用，因为 join 自己会死锁；失败语义通过 Status 返回。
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
        // 用户任务闭包可能在析构时执行任意用户代码，因此先把待销毁任务移到局部容器，释放 state mutex 后再析构。
        // join_mutex_ 使用递归锁，允许这些析构函数在同一线程重入 Shutdown；同时继续串行化其他关闭调用者。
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
    // worker 主循环：在状态锁下等待/取出任务，释放锁后执行用户代码；执行期间不持有队列锁。
    // 任务异常只增加 failed 计数并交给错误回调，回调本身再抛异常也不能穿透 noexcept worker。
    // stopping 且队列为空时退出；drain 模式下 stopping 不会丢弃仍在队列中的任务。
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
