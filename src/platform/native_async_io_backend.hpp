#pragma once

// ============================================================================
// 文件: src/platform/native_async_io_backend.hpp
// 模块: I/O 内部抽象：原生异步后端接口
// 职责: 隔离公共 NativeAsyncIoService 与平台实现，统一文件状态、请求类型和关闭行为。
// 设计要点:
//   - 公共层只依赖 NativeAsyncIoBackend；Linux/Windows 具体实现位于独立源文件并由工厂按平台创建。
//   - FileState 以共享所有权传入请求，保证请求排队/执行期间底层 fd/HANDLE 不会提前关闭。
//   - Linux Socket/Multishot 接口通过条件编译隔离；Windows 不暴露语义不同的“模拟接口”。
// 生命周期: 后端 Shutdown 必须先 drain 原始内核完成事件，再释放 pending registry、注册资源和 dispatcher。
// ============================================================================

#include "infra/io/native_async_io_service.hpp"

namespace infra::io::detail {

// 平台文件状态基类。具体子类持有 fd/HANDLE、访问权限、大小/Append 元数据以及可能的固定文件槽位。
// 请求通过 shared_ptr 持有该状态，只有所有在飞请求终结且外部句柄释放后才允许关闭 native handle。
class NativeAsyncFileState {
public:
    virtual ~NativeAsyncFileState() = default;
    [[nodiscard]] virtual std::uint64_t Size() const noexcept = 0;
    [[nodiscard]] virtual bool CanRead() const noexcept = 0;
    [[nodiscard]] virtual bool CanWrite() const noexcept = 0;
};

// Linux Socket 状态，仅供 io_uring socket 扩展使用；其中可同时持有复制后的 descriptor 和 fixed-file 槽位。
#if defined(__linux__)
class NativeAsyncSocketState {
public:
    virtual ~NativeAsyncSocketState() = default;
};

// Linux multishot receive 流状态。Next 负责把队列中的消息 Buffer 所有权交给用户；Cancel 仅发出终止请求，
// 实现仍须等待原始 multishot 终态 CQE 后才能销毁 provided-buffer ring。
class NativeAsyncReadStreamState {
public:
    virtual ~NativeAsyncReadStreamState() = default;
    [[nodiscard]] virtual Result<std::optional<Buffer>> Next() = 0;
    virtual void Cancel() noexcept = 0;
};
#endif

// 平台后端接口。方法返回的 Request 必须拥有独立 future 状态；pending registry 必须延长底层文件/缓冲生命周期。
// Shutdown 是幂等 drain 门面：成功返回后不应再存在任何可能被内核引用的请求状态。
class NativeAsyncIoBackend {
public:
    virtual ~NativeAsyncIoBackend() = default;

    [[nodiscard]] virtual Result<std::shared_ptr<NativeAsyncFileState>> OpenRead(
        const std::filesystem::path& path) = 0;
    [[nodiscard]] virtual Result<std::shared_ptr<NativeAsyncFileState>> OpenWrite(
        const std::filesystem::path& path, WriteMode mode) = 0;

    // 异步读：后端拥有 file state 并创建返回 Buffer；读操作完成前不能释放内核目标缓冲。
    [[nodiscard]] virtual Result<NativeAsyncIoRequest<Buffer>> ReadAt(
        std::shared_ptr<NativeAsyncFileState> file,
        std::uint64_t offset, std::size_t length) = 0;
    // 异步定位写：data 的所有权转交后端；结果为实际写入字节数，短写由接口调用方处理。
    [[nodiscard]] virtual Result<NativeAsyncIoRequest<std::size_t>> WriteAt(
        std::shared_ptr<NativeAsyncFileState> file,
        std::uint64_t offset, Buffer data) = 0;
    // 异步追加：实现必须在提交成功时协调并保留尾部区间，不可在取消请求发出时提前复用该范围。
    [[nodiscard]] virtual Result<NativeAsyncIoRequest<std::size_t>> Append(
        std::shared_ptr<NativeAsyncFileState> file, Buffer data) = 0;
    [[nodiscard]] virtual Result<NativeAsyncIoRequest<void>> Flush(
        std::shared_ptr<NativeAsyncFileState> file) = 0;
    [[nodiscard]] virtual Result<NativeAsyncIoRequest<void>> Sync(
        std::shared_ptr<NativeAsyncFileState> file) = 0;
#if defined(__linux__)
    [[nodiscard]] virtual Result<std::shared_ptr<NativeAsyncSocketState>>
    AdoptSocket(std::uintptr_t native_socket) = 0;
    [[nodiscard]] virtual Result<std::shared_ptr<NativeAsyncReadStreamState>>
    ReceiveMultishot(std::shared_ptr<NativeAsyncSocketState> socket,
                     std::size_t buffer_size,
                     std::size_t buffer_count) = 0;
    [[nodiscard]] virtual Result<NativeAsyncIoRequest<std::size_t>> SendZeroCopy(
        std::shared_ptr<NativeAsyncSocketState> socket, Buffer data) = 0;
#endif

    // 停止 admission，取消/排空必要操作，等待原始 I/O 终态以及 SEND_ZC 等额外通知完成后释放资源。
    [[nodiscard]] virtual Status Shutdown() = 0;
    [[nodiscard]] virtual std::size_t InFlight() const noexcept = 0;
    [[nodiscard]] virtual std::size_t Capacity() const noexcept = 0;

    // 同一线程上的批量提交。Begin 之后、Flush 之前，本后端的 Submit 只填充 SQE/重叠请求，
    // 由 Flush 一次提交。其他线程的提交不受影响，它们的 submit 也会顺带冲掉已排队的 SQE。
    virtual void BeginDeferredSubmit() noexcept {}
    [[nodiscard]] virtual Status FlushSubmissions() { return {}; }
};

[[nodiscard]] Result<std::shared_ptr<NativeAsyncIoBackend>>
CreateNativeAsyncIoBackend(NativeAsyncIoOptions options);

} // namespace infra::io::detail
