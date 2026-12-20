#pragma once

// ============================================================================
// 文件: include/infra/io/async_io_service.hpp
// 模块: I/O 组件：跨平台线程池异步文件服务
// 职责: 在 Linux/Windows 上提供统一异步调用外观，将同步文件操作提交给有界 ThreadPool 执行。
// 设计要点:
//   - 这是 blocking-I/O offload，不等同于 io_uring/IOCP 内核异步；平台实现语义一致。
//   - 有界队列按 FIFO 取出任务，但多个 worker 并发执行，实际文件操作完成/取得句柄锁的顺序不保证等于提交顺序。
//   - 请求捕获 shared_ptr 文件句柄和拥有型 Buffer，防止工作线程执行期间资源提前释放。
//   - Cancel 只在 worker 执行任务前的检查点生效；进入系统调用后不可强制中断。
//   - Shutdown 以 drain 模式排空已接受任务，再释放 worker。
// 线程安全与生命周期: 多个线程可并发提交；底层 IWritableFile 的同句柄并发语义由接口实现决定。销毁服务前须停止生产者；请求句柄析构不会取消已接受工作。
// ============================================================================


#include "infra/concurrency/thread_pool.hpp"
#include "infra/core/buffer.hpp"
#include "infra/io/file.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <future>
#include <memory>
#include <new>
#include <stop_token>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>

namespace infra::io {

struct AsyncIoOptions final {
    std::size_t worker_count{4};
    std::size_t queue_capacity{1024};
};

// 只移动的完成句柄。Cancel 只在 worker 执行前的取消检查点生效；检查点通过后，任务将运行到结束并报告实际结果。
// 销毁请求句柄不会取消已经接受的任务；服务 Shutdown 时会排空这些任务。Get() 只能消费一次。
template <class T>
class AsyncIoRequest final {
public:
    AsyncIoRequest(std::future<Result<T>> future, std::stop_source cancellation) noexcept
        : future_(std::move(future)), cancellation_(std::move(cancellation)) {}

    AsyncIoRequest(const AsyncIoRequest&) = delete;
    AsyncIoRequest& operator=(const AsyncIoRequest&) = delete;
    AsyncIoRequest(AsyncIoRequest&&) noexcept = default;
    AsyncIoRequest& operator=(AsyncIoRequest&&) noexcept = default;

    void Cancel() noexcept { cancellation_.request_stop(); }
    [[nodiscard]] bool Valid() const noexcept { return future_.valid(); }
    void Wait() const { if (future_.valid()) future_.wait(); }

    template <class Rep, class Period>
    [[nodiscard]] std::future_status WaitFor(
        const std::chrono::duration<Rep, Period>& timeout) const {
        return future_.valid() ? future_.wait_for(timeout) : std::future_status::deferred;
    }

    [[nodiscard]] Result<T> Get() {
        if (!future_.valid())
            return Fail(Errc::invalid_argument, "async I/O result already consumed");
        try {
            return future_.get();
        } catch (const std::exception& exception) {
            return Fail(Errc::internal_error, exception.what());
        } catch (...) {
            return Fail(Errc::internal_error, "async I/O completion failed");
        }
    }

private:
    std::future<Result<T>> future_;
    std::stop_source cancellation_;
};

// 跨平台异步门面，复用同步文件句柄接口；Linux 与 Windows 均通过有界 ThreadPool 执行任务。
// 已接受请求拥有文件句柄和写入 Buffer；读取结果返回拥有型 Buffer，不会让调用方传入的 span 悬空。
// 该实现是 blocking-I/O offload，并非 io_uring/IOCP 内核完成模型；取消只在 worker 派发前检查，
// 一旦进入 OS 调用就不能中断。需要内核完成事件语义时使用独立的 NativeAsyncIoService。
class AsyncIoService final {
public:
    explicit AsyncIoService(AsyncIoOptions options = {})
        : pool_(MakePoolOptions(options)) {}

    AsyncIoService(const AsyncIoService&) = delete;
    AsyncIoService& operator=(const AsyncIoService&) = delete;
    AsyncIoService(AsyncIoService&&) = delete;
    AsyncIoService& operator=(AsyncIoService&&) = delete;

    // 异步按偏移读取。请求捕获 file shared_ptr；读缓冲由任务内部创建并在完成时交给请求结果。
    // 返回 Buffer 的长度等于实际读取量，EOF 返回空 Buffer；短读由调用方按业务需要继续读取。
    [[nodiscard]] Result<AsyncIoRequest<Buffer>> ReadAt(
        std::shared_ptr<const IReadableFile> file,
        std::uint64_t offset, std::size_t length) {
        if (!file) return Fail(Errc::invalid_argument, "ReadAt requires a file handle");
        return Submit<Buffer>(
            [file = std::move(file), offset, length]() -> Result<Buffer> {
                Buffer destination(length);
                auto read = file->ReadAt(offset, destination.MutableView());
                if (!read) return std::unexpected(read.error());
                if (*read > length)
                    return Fail(Errc::internal_error, "file returned an oversized read");
                destination.Resize(*read);
                return destination;
            });
    }

    // 异步按偏移写入。data 按值传入并移动进任务闭包，调用方提交成功后即可释放原变量。
    // 底层 IWritableFile::WriteAt 的失败通过 Get() 返回；已写入前缀是否保留由文件接口契约决定。
    [[nodiscard]] Result<AsyncIoRequest<void>> WriteAt(
        std::shared_ptr<IWritableFile> file,
        std::uint64_t offset, Buffer data) {
        if (!file) return Fail(Errc::invalid_argument, "WriteAt requires a file handle");
        return Submit<void>(
            [file = std::move(file), offset, data = std::move(data)]() mutable -> Status {
                return file->WriteAt(offset, data.View());
            });
    }

    // 异步追加。追加偏移协调和多句柄行为由具体 IWritableFile 实现决定。
    // 多个 Append 并发提交时，worker 调度和句柄互斥量竞争可能改变实际追加顺序；
    // 若业务要求严格遵循提交顺序，必须等待前一个请求 Get() 完成后再提交下一个。
    [[nodiscard]] Result<AsyncIoRequest<void>> Append(
        std::shared_ptr<IWritableFile> file, Buffer data) {
        if (!file) return Fail(Errc::invalid_argument, "Append requires a file handle");
        return Submit<void>(
            [file = std::move(file), data = std::move(data)]() mutable -> Status {
                return file->Append(data.View());
            });
    }

    [[nodiscard]] Result<AsyncIoRequest<void>> Flush(
        std::shared_ptr<IWritableFile> file) {
        if (!file) return Fail(Errc::invalid_argument, "Flush requires a file handle");
        return Submit<void>([file = std::move(file)]() -> Status {
            return file->Flush();
        });
    }

    // 异步执行底层 Sync；Get() 成功只表示 OS 同步请求成功，不代表设备固件/硬件绝无掉电风险。
    // ThreadPool 不会自动把先前提交的 WriteAt/Append 排在该 Sync 之前；需要建立持久化屏障时，
    // 调用方必须先等待所有需要纳入屏障的写请求完成，再提交 Sync。
    [[nodiscard]] Result<AsyncIoRequest<void>> Sync(
        std::shared_ptr<IWritableFile> file) {
        if (!file) return Fail(Errc::invalid_argument, "Sync requires a file handle");
        return Submit<void>([file = std::move(file)]() -> Status {
            return file->Sync();
        });
    }

    // 停止接收新任务并等待已接受任务结束；任务捕获的文件句柄/Buffer 在其完成之前保持存活。
    // 关闭后新提交返回 closed；不得从本线程池 worker 内执行会 join 自身的 Shutdown。
    [[nodiscard]] Status Shutdown() {
        return pool_.Shutdown(ShutdownMode::drain);
    }

    [[nodiscard]] std::size_t Queued() const { return pool_.Queued(); }
    [[nodiscard]] std::size_t Completed() const noexcept { return pool_.Completed(); }

private:
    static ThreadPoolOptions MakePoolOptions(const AsyncIoOptions& options) {
        ThreadPoolOptions pool_options;
        pool_options.worker_count = options.worker_count;
        pool_options.queue_capacity = options.queue_capacity;
        return pool_options;
    }

    template <class T, class Work>
    [[nodiscard]] Result<AsyncIoRequest<T>> Submit(Work&& work) {
        try {
            auto completion = std::make_shared<std::promise<Result<T>>>();
            auto future = completion->get_future();
            std::stop_source cancellation;
            const auto token = cancellation.get_token();

            auto task = [completion, token,
                         operation = std::forward<Work>(work)]() mutable {
                if (token.stop_requested()) {
                    completion->set_value(Fail(Errc::cancelled,
                                               "async I/O cancelled before start"));
                    return;
                }
                try {
                    completion->set_value(operation());
                } catch (const std::bad_alloc&) {
                    completion->set_value(Fail(Errc::out_of_memory,
                                               "async I/O allocation failed"));
                } catch (const std::length_error& exception) {
                    completion->set_value(Fail(Errc::out_of_range, exception.what()));
                } catch (const std::exception& exception) {
                    completion->set_value(Fail(Errc::io_error, exception.what()));
                } catch (...) {
                    completion->set_value(Fail(Errc::internal_error,
                                               "async I/O operation threw"));
                }
            };

            Status submitted = pool_.TrySubmit(ThreadPool::Task(std::move(task)));
            if (!submitted) return std::unexpected(submitted.error());
            return AsyncIoRequest<T>(std::move(future), std::move(cancellation));
        } catch (const std::bad_alloc&) {
            return Fail(Errc::out_of_memory, "async I/O request allocation failed");
        } catch (...) {
            return Fail(Errc::construction_failed, "async I/O request construction failed");
        }
    }

    ThreadPool pool_;
};

} // namespace infra::io
