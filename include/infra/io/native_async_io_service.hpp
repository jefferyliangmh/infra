#pragma once

// ============================================================================
// 文件: include/infra/io/native_async_io_service.hpp
// 模块: I/O 组件：原生异步文件与 Socket 完成服务
// 职责: 提供统一请求/资源所有权模型；Linux 使用 io_uring，Windows 使用 overlapped I/O + IOCP。
// 设计要点:
//   - 公共层只描述请求、文件、缓冲区和完成结果；SQE/CQE、OVERLAPPED、HANDLE/fd 留在平台后端。
//   - 已接受请求由后端 pending registry 持有，直到原始 I/O 终态完成；请求句柄销毁不代表内核停止访问缓冲区。
//   - Cancel 是 best-effort；取消请求完成与原始 I/O 完成是两个事件，只有原始终态才释放请求资源。
//   - Append 在提交成功时永久预留完整尾部区间；取消/失败不会回滚偏移，后续追加不会覆盖该区间。
//   - Shutdown 先关闭 admission，再排空 I/O 与终态通知，最后停止 dispatcher/worker。
// 平台边界: Linux 独有 registered buffers/files、SQPOLL、multishot receive、SEND_ZC；Windows 不模拟这些语义。
// 线程安全与生命周期: 文件/Socket 与创建它们的服务绑定；请求所有权独立于用户句柄。
// ============================================================================


#include "infra/core/buffer.hpp"
#include "infra/core/error.hpp"
#include "infra/io/write_mode.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <exception>
#include <future>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <vector>
#include <utility>

namespace infra::io {
namespace detail {
class NativeAsyncFileState;
class NativeAsyncIoBackend;
#if defined(__linux__)
class NativeAsyncSocketState;
class NativeAsyncReadStreamState;
#endif
}

// 后端资源/调度配置。默认值面向通用负载；注册资源和 SQPOLL 仅在目标工作负载证明收益后启用。
// queue_depth 是最多接受的在途请求容量，并不是初始化时主动填满的提交队列深度。
struct NativeAsyncIoOptions final {
    // 最大已接受内核操作数（容量上限，不表示启动时填满队列）。调用方应按实测负载控制 pipeline 深度。
    std::size_t queue_depth{256};
    // Windows IOCP 完成工作线程数量；Linux io_uring 当前由一个 CQ dispatcher 收割完成事件。
    std::size_t completion_threads{2};
    // Linux：注册并固定的可复用 Buffer 槽位数。匹配尺寸且有空槽的请求可走 READ_FIXED/WRITE_FIXED；
    // 尺寸超出或池耗尽时回退普通 owning-buffer I/O。注册会占用受内核限制的锁页资源。
    std::size_t registered_buffer_count{0};
    std::size_t registered_buffer_size{0};
    // Linux：创建 sparse fixed-file 表。文件描述符成功分配固定槽位后通过 IOSQE_FIXED_FILE 提交；
    // 槽位生命周期必须覆盖所有引用它的在途 SQE/CQE。
    std::size_t registered_file_count{0};
    // Linux：启用内核 SQPOLL 提交线程。权限/内核不支持时 Create 返回明确错误，不静默降级；
    // 该模式可能显著提高 CPU 占用，应单独测量并显式 opt-in。
    bool sqpoll{false};
    std::uint32_t sqpoll_idle_ms{2000};
    // Windows：单次 GetQueuedCompletionStatusEx 最多取出的完成包数；数组在 worker 启动时预分配，避免热路径分配。
    std::size_t completion_batch_size{32};
};

// 一次批量读的偏移和长度。ReadAtBatch 会尽量把这些请求放进同一次内核提交。
struct NativeAsyncReadSlice final {
    std::uint64_t offset{0};
    std::size_t length{0};
};

// 即使句柄被销毁/覆盖，后端仍须持有请求状态、文件/Socket 状态和 Buffer，直到原始 I/O 终态完成；
// 对 SEND_ZC，还必须等待可能出现的通知 CQE，才能确认内核不再引用用户缓冲区。
// 同一句柄的 Valid/Wait/WaitFor/Get 和移动操作需要单线程串行访问；Cancel 可独立发出 best-effort 请求。
// Cancel 仅表示“请求取消”，不承诺请求一定取消；需确定完成时必须 Wait/Get。
template <class T>
class NativeAsyncIoRequest final {
public:
    NativeAsyncIoRequest(std::future<Result<T>> future,
                         std::function<void()> cancel = {}) noexcept
        : future_(std::move(future)), cancel_(std::move(cancel)) {}

    NativeAsyncIoRequest(const NativeAsyncIoRequest&) = delete;
    NativeAsyncIoRequest& operator=(const NativeAsyncIoRequest&) = delete;
    NativeAsyncIoRequest(NativeAsyncIoRequest&&) noexcept = default;
    NativeAsyncIoRequest& operator=(NativeAsyncIoRequest&&) noexcept = default;

    // 内核提交后取消为 best-effort。Cancel 不消费 future，也不释放请求缓冲；Get 仍等待原始终态完成。
    void Cancel() noexcept {
        if (!cancel_) return;
        try {
            cancel_();
        } catch (...) {
            // Cancel 仅是尽力请求；请求仍由后端持有，直到原始 I/O 进入终态。
        }
    }

    // future 仍有效时返回 true；Get 消费结果后变为 false。
    [[nodiscard]] bool Valid() const noexcept { return future_.valid(); }
    // 阻塞等待完成但不消费结果；句柄有效时可随后调用 Get。
    void Wait() const { if (future_.valid()) future_.wait(); }

    template <class Rep, class Period>
    // 限时等待，不会取消请求；timeout 只影响调用线程等待时间，不影响后端 I/O。
    [[nodiscard]] std::future_status WaitFor(
        const std::chrono::duration<Rep, Period>& timeout) const {
        return future_.valid() ? future_.wait_for(timeout)
                               : std::future_status::deferred;
    }

    // 消费一次完成结果。重复调用返回 invalid_argument；future 中异常统一转成 internal_error。
    // 错误结果只表示该操作最终完成并上报失败，不表示已写入的字节自动回滚。
    [[nodiscard]] Result<T> Get() {
        if (!future_.valid())
            return Fail(Errc::invalid_argument,
                        "native async I/O result already consumed");
        try {
            return future_.get();
        } catch (const std::exception& exception) {
            return Fail(Errc::internal_error, exception.what());
        } catch (...) {
            return Fail(Errc::internal_error,
                        "native async I/O completion failed");
        }
    }

private:
    std::future<Result<T>> future_;
    std::function<void()> cancel_;
};

// 等待一组同类请求。单个请求的失败不会丢弃其余结果；调用方按返回的 Result 逐项判断。
template <class T>
[[nodiscard]] inline Result<std::vector<Result<T>>> WaitAll(
    std::vector<NativeAsyncIoRequest<T>>& requests) {
    std::vector<Result<T>> results;
    try {
        results.reserve(requests.size());
    } catch (const std::bad_alloc&) {
        return Fail(Errc::out_of_memory, "native async batch result allocation failed");
    }
    for (auto& request : requests) results.push_back(request.Get());
    return results;
}

// 不透明的异步文件句柄：封装平台文件状态，并绑定创建它的 NativeAsyncIoService 后端。
// 不能交给其他服务提交；请求会额外持有内部状态，防止句柄 wrapper 销毁后底层文件提前关闭。
class NativeAsyncFile final {
public:
    NativeAsyncFile(const NativeAsyncFile&) = delete;
    NativeAsyncFile& operator=(const NativeAsyncFile&) = delete;
    NativeAsyncFile(NativeAsyncFile&&) = delete;
    NativeAsyncFile& operator=(NativeAsyncFile&&) = delete;
    ~NativeAsyncFile() = default;

    // 返回后端当前已观测的文件长度。并发写入期间该值是原子观测，不构成读写顺序或耐久性屏障。
    [[nodiscard]] std::uint64_t Size() const noexcept;

private:
    friend class NativeAsyncIoService;
    NativeAsyncFile(std::shared_ptr<detail::NativeAsyncFileState> state,
                    std::weak_ptr<detail::NativeAsyncIoBackend> owner) noexcept
        : state_(std::move(state)), owner_(std::move(owner)) {}

    std::shared_ptr<detail::NativeAsyncFileState> state_;
    std::weak_ptr<detail::NativeAsyncIoBackend> owner_;
};

#if defined(__linux__)
// Linux 专属 Socket 扩展。AdoptSocket 会复制调用方传入的 socket descriptor；成功后本服务拥有副本，
// 调用方仍拥有原 descriptor。Windows 不声明这些接口，避免伪装成语义不同的等价实现。
class NativeAsyncSocket final {
public:
    NativeAsyncSocket(const NativeAsyncSocket&) = delete;
    NativeAsyncSocket& operator=(const NativeAsyncSocket&) = delete;
    NativeAsyncSocket(NativeAsyncSocket&&) = delete;
    NativeAsyncSocket& operator=(NativeAsyncSocket&&) = delete;
    ~NativeAsyncSocket() = default;

private:
    friend class NativeAsyncIoService;
    NativeAsyncSocket(
        std::shared_ptr<detail::NativeAsyncSocketState> state,
        std::weak_ptr<detail::NativeAsyncIoBackend> owner) noexcept
        : state_(std::move(state)), owner_(std::move(owner)) {}

    std::shared_ptr<detail::NativeAsyncSocketState> state_;
    std::weak_ptr<detail::NativeAsyncIoBackend> owner_;
};

// 有界 multishot 接收流。Next 是单消费者阻塞接口；消息 Buffer 在移交给调用方前由内部队列持有，
// 只有完成所有权移交后才可回收并重新提供对应的内核 buffer slot。
class NativeAsyncReadStream final {
public:
    NativeAsyncReadStream(const NativeAsyncReadStream&) = delete;
    NativeAsyncReadStream& operator=(const NativeAsyncReadStream&) = delete;
    NativeAsyncReadStream(NativeAsyncReadStream&& other) noexcept
        : state_(std::move(other.state_)) {}
    NativeAsyncReadStream& operator=(NativeAsyncReadStream&& other) noexcept {
        if (this != &other) {
            Cancel();
            state_ = std::move(other.state_);
        }
        return *this;
    }
    ~NativeAsyncReadStream() { Cancel(); }

    // 阻塞取出下一条消息；成功且 optional 有值表示收到数据，空 optional 表示正常终止，Error 表示异常终止。
    // 每次返回的 Buffer 独立拥有数据，调用方可在后续 Next/Cancel 后继续持有。
    [[nodiscard]] Result<std::optional<Buffer>> Next();
    // 请求结束接收流。此调用不会直接释放内核提供缓冲区；后端必须先消费原始 multishot 终态 CQE。
    // 析构和移动赋值都会调用 Cancel，调用方仍须避免多个消费者并发调用 Next。
    void Cancel() noexcept;

private:
    friend class NativeAsyncIoService;
    explicit NativeAsyncReadStream(
        std::shared_ptr<detail::NativeAsyncReadStreamState> state) noexcept
        : state_(std::move(state)) {}

    std::shared_ptr<detail::NativeAsyncReadStreamState> state_;
};
#endif

// 原生内核完成服务。
// Linux：io_uring 文件 I/O、可选注册资源/SQPOLL，以及 Linux 专属 stream socket multishot/SEND_ZC。
// Windows：OVERLAPPED 文件 I/O 与批量 IOCP completion dequeue。
// 文件/Socket 必须通过该服务打开或 Adopt；跨服务提交将被拒绝。
// Shutdown 会拒绝新请求并排空原始终态完成和终态通知，再停止 completion dispatcher/workers。
class NativeAsyncIoService final {
public:
    // 创建平台后端并验证配置。Linux 初始化 io_uring ring/注册资源；Windows 创建 IOCP 与完成 worker。
    // 部分初始化失败必须回滚已创建资源并返回错误，不返回半初始化服务。
    [[nodiscard]] static Result<std::unique_ptr<NativeAsyncIoService>> Create(
        NativeAsyncIoOptions options = {});

    NativeAsyncIoService(const NativeAsyncIoService&) = delete;
    NativeAsyncIoService& operator=(const NativeAsyncIoService&) = delete;
    NativeAsyncIoService(NativeAsyncIoService&&) = delete;
    NativeAsyncIoService& operator=(NativeAsyncIoService&&) = delete;
    ~NativeAsyncIoService();

    // 在该服务后端上打开只读文件并绑定 service identity；Linux/Windows 均要求 regular file。
    [[nodiscard]] Result<std::shared_ptr<NativeAsyncFile>> OpenRead(
        const std::filesystem::path& path);
    // 打开可写文件；truncate/append 语义与 WriteMode 一致。成功返回的句柄只能交给创建它的服务使用。
    // 公共 NativeAsyncFile wrapper 与平台 backend state 应在后端创建/截断文件前分配完成；
    // 这些所有权对象的 OOM 不得创建新文件或破坏既有文件。底层 OS 错误的副作用仍遵循平台契约。
    [[nodiscard]] Result<std::shared_ptr<NativeAsyncFile>> OpenWrite(
        const std::filesystem::path& path, WriteMode mode);

    // ReadAt 返回拥有型 Buffer，大小为实际读到的字节数；EOF 返回空 Buffer。请求提交后 Buffer 由后端管理。
    // 异步按偏移读取。长度和偏移必须符合平台范围与服务队列容量；完成结果不借用调用方内存。
    [[nodiscard]] Result<NativeAsyncIoRequest<Buffer>> ReadAt(
        const std::shared_ptr<NativeAsyncFile>& file,
        std::uint64_t offset, std::size_t length);

    // 对同一文件提交一组 ReadAt。Linux 上这些 SQE 共用一次 io_uring_submit；
    // Windows 上每个请求仍立即投递到 IOCP，返回值仍然是一组独立请求。
    // 若中途某个切片无法接受，已经接受的前缀会随返回的错误一起被放弃（句柄析构不取消内核 I/O）。
    [[nodiscard]] Result<std::vector<NativeAsyncIoRequest<Buffer>>> ReadAtBatch(
        const std::shared_ptr<NativeAsyncFile>& file,
        std::span<const NativeAsyncReadSlice> slices);

    // WriteAt 返回该内核操作实际写入字节数；短写由调用方按 offset + count 继续。
    // Append 会尝试写完整个 owning Buffer。提交成功即永久预留完整尾部区间；后续取消/失败或部分写入
    // 不回滚 reservation，因此同一 NativeAsyncFile 句柄上的后续 Append 从预留区间之后开始，文件可能留下空洞。
    // 同一句柄内多个 Append 的 reservation 区间互不重叠，但完成顺序可能与提交顺序不同。
    // 独立 OpenWrite 得到的不同句柄各自维护追加游标，不保证跨句柄原子追加或区间不重叠；需要跨句柄协调时由上层统一分配偏移。
    // 需要紧凑日志时必须自建 framing/恢复策略。
    // 异步定位写；data 按值取得所有权，完成前由后端固定持有。调用方需检查返回字节数是否等于请求长度。
    [[nodiscard]] Result<NativeAsyncIoRequest<std::size_t>> WriteAt(
        const std::shared_ptr<NativeAsyncFile>& file,
        std::uint64_t offset, Buffer data);
    // 异步追加；成功提交即预留 data.size() 的完整偏移区间，即使随后失败/取消也不回收该区间。
    [[nodiscard]] Result<NativeAsyncIoRequest<std::size_t>> Append(
        const std::shared_ptr<NativeAsyncFile>& file, Buffer data);

    // Flush 当前是 no-op completion：写入直接提交给 OS，没有组件用户态缓冲可排空。
    // Sync 提交不可取消的耐久性操作（fsync/FlushFileBuffers）；Get 返回平台真实同步结果，不可忽略失败。
    [[nodiscard]] Result<NativeAsyncIoRequest<void>> Flush(
        const std::shared_ptr<NativeAsyncFile>& file);
    // 提交文件同步屏障。调用方必须先等待需要纳入屏障的写请求完成，再提交 Sync；Sync 自身不能被 Cancel 中断。
    [[nodiscard]] Result<NativeAsyncIoRequest<void>> Sync(
        const std::shared_ptr<NativeAsyncFile>& file);

#if defined(__linux__)
    // 复制并接管 Linux stream socket descriptor；原 descriptor 仍归调用方所有。
    [[nodiscard]] Result<std::shared_ptr<NativeAsyncSocket>> AdoptSocket(
        std::uintptr_t native_socket);
    // 启动有界 multishot stream receive；buffer_count 必须符合内核 provided-buffer ring 的约束。
    // 每条消息复制到 owning Buffer，只有 Next 将消息交给调用方后才回收相应注册槽位。
    [[nodiscard]] Result<NativeAsyncReadStream> ReceiveMultishot(
        const std::shared_ptr<NativeAsyncSocket>& socket,
        std::size_t buffer_size = 64 * 1024,
        std::size_t buffer_count = 32);
    // 返回请求在数据 CQE 之后可能仍需等待 IORING_CQE_F_NOTIF；只有通知确认内核不再引用 payload 后才释放 Buffer。
    // 提交 Linux SEND_ZC。成功结果表示内核接受的字节数，调用方仍须处理短发送；零拷贝是请求模式而非路径级保证。
    [[nodiscard]] Result<NativeAsyncIoRequest<std::size_t>> SendZeroCopy(
        const std::shared_ptr<NativeAsyncSocket>& socket, Buffer data);
#endif

    // 拒绝新请求，并排空所有已接受操作及其终态内核通知，
    // 然后才停止完成事件 dispatcher/worker。
    [[nodiscard]] Status Shutdown();
    // 当前已接受且尚未终结的请求数量；是并发观测值，不用于代替 Shutdown 或同步屏障。
    [[nodiscard]] std::size_t InFlight() const noexcept;
    // 服务接受请求的容量上限（queue_depth），不是当前可用槽位，也不是实际同时执行请求数。
    [[nodiscard]] std::size_t Capacity() const noexcept;

private:
    explicit NativeAsyncIoService(
        std::shared_ptr<detail::NativeAsyncIoBackend> backend) noexcept
        : backend_(std::move(backend)) {}

    [[nodiscard]] Status ValidateFile(
        const std::shared_ptr<NativeAsyncFile>& file) const;
#if defined(__linux__)
    [[nodiscard]] Status ValidateSocket(
        const std::shared_ptr<NativeAsyncSocket>& socket) const;
#endif

    std::shared_ptr<detail::NativeAsyncIoBackend> backend_;
};

} // namespace infra::io
