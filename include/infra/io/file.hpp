#pragma once

// ============================================================================
// 文件: include/infra/io/file.hpp
// 模块: I/O 抽象：打开文件句柄能力
// 职责: 以窄接口分别描述按偏移读取和写入操作，供同步文件系统及异步 offload 复用。
// 设计要点:
//   - ReadAt 不依赖共享文件游标，返回实际字节数；0 表示 EOF，短读不等同于数据损坏。
//   - Reader 的 Size 是打开时长度快照；文件可能随后被其他句柄截断。
//   - Writer 的 WriteAt/Append/Flush/Sync 语义显式分离，避免把 OS 缓冲刷新误当稳定存储耐久性。
// 线程安全与生命周期: Reader 接口允许多个线程并发 ReadAt；WritableFile 的同句柄串行化契约由实现提供。句柄析构不隐式 Sync。
// ============================================================================


#include "infra/core/byte_view.hpp"
#include "infra/core/error.hpp"

#include <cstddef>
#include <cstdint>

namespace infra::io {

// 只读句柄在打开时记录文件长度快照。ReadAt 返回实际读取字节数，0 表示 EOF；短读可能由
// 并发截断、文件末尾或平台读取行为造成，不能单独判定为数据损坏。同一句柄支持并发 ReadAt。
class IReadableFile {
public:
    virtual ~IReadableFile() = default;
    // 从 offset 读取至多 destination.size() 字节，不修改共享文件游标。
    // 返回实际读取长度；0 表示 EOF。destination 由调用方拥有，调用期间必须保持可写且有效。
    [[nodiscard]] virtual Result<std::size_t> ReadAt(
        std::uint64_t offset, MutableByteView destination) const = 0;
    [[nodiscard]] virtual std::uint64_t Size() const noexcept = 0;
};

// 可写句柄负责串行化自身操作。同一句柄内 Append 与其他写操作协调；独立打开的句柄之间不承诺原子追加。
// WriteAt/Append 会尝试写完全部输入；若返回错误，目标文件可能已经包含成功写入的前缀，调用方必须将
// 文件视为已修改，并根据记录格式执行校验、恢复或截断，不能假设失败自动回滚。
// 可写句柄能力。实现应定义同一句柄上 WriteAt/Append/Flush/Sync/Size 的并发协调规则；
// 本库 NativeFileSystem 的同一句柄操作会串行化。句柄析构只关闭，不隐式 Sync。
class IWritableFile {
public:
    virtual ~IWritableFile() = default;
    // 按指定偏移写入整个 source 或返回错误；错误时可能已有前缀写入，不承诺回滚。
    [[nodiscard]] virtual Status WriteAt(
        std::uint64_t offset, ByteView source) = 0;
    // 在该句柄的逻辑尾部追加；原子性/跨独立句柄协调由具体实现契约决定。
    [[nodiscard]] virtual Status Append(ByteView source) = 0;

    // Flush 将库内部缓冲排入操作系统，但不承诺稳定存储；Sync 才请求同步文件数据/元数据。
    // 两者不能互相替代，且 Sync 成功仍受文件系统、设备缓存和硬件行为边界约束。
    // 排空组件用户态缓冲；Flush 不等价于持久化到稳定存储。
    [[nodiscard]] virtual Status Flush() = 0;
    // 请求同步文件数据及所需元数据（如 fsync/FlushFileBuffers）；错误必须传递给调用方。
    [[nodiscard]] virtual Status Sync() = 0;
    [[nodiscard]] virtual std::uint64_t Size() const = 0;
};

} // namespace infra::io
