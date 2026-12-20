#pragma once

// ============================================================================
// 文件: include/infra/io/file_operations.hpp
// 模块: I/O 抽象：路径与文件元数据操作
// 职责: 描述不依赖已打开句柄的文件命名空间操作，与 Readable/Writable handle 能力隔离。
// 设计要点:
//   - Exists 仅在确定不存在时返回 false；权限、元数据或 I/O 错误必须保留为 Error。
//   - AtomicReplace 只保证同一文件系统/卷内原子可见性，不承诺跨卷复制回退或掉电持久性。
//   - Truncate、Remove、HardLink 各自保留平台错误，不通过静默降级伪造成功。
// 线程安全与生命周期: 接口可并发调用；同一目标路径的并发操作仍遵循 OS 竞态规则。原子替换后是否持久化目录项需另行调用 SyncDirectory。
// ============================================================================


#include "infra/core/error.hpp"

#include <cstdint>
#include <filesystem>

namespace infra::io {

// 文件命名空间与元数据能力独立于打开句柄 I/O；这些操作按路径定位，不拥有持续打开的 Reader/Writer。
class IFileOperations {
public:
    virtual ~IFileOperations() = default;

    // 只有确认不存在才返回 false；权限拒绝、路径类型异常和元数据查询失败必须返回 Error。
    [[nodiscard]] virtual Result<bool> Exists(
        const std::filesystem::path& path) const = 0;
    [[nodiscard]] virtual Result<std::uint64_t> FileSize(
        const std::filesystem::path& path) const = 0;
    [[nodiscard]] virtual Status RemoveFile(
        const std::filesystem::path& path) = 0;

    // 截断系统调用成功后即已改变文件长度；后续 fsync/FlushFileBuffers 失败时函数返回错误，
    // 但不会回滚已完成的截断，掉电持久性也未知。调用方应重新检查文件内容/长度并按事务策略恢复。
    [[nodiscard]] virtual Status TruncateFile(
        const std::filesystem::path& path, std::uint64_t size) = 0;

    // 同一卷/文件系统内使用替换语义执行文件重命名。原子可见性不等于目录项耐久性；
    // 若事务要求掉电后保留命名空间变更，必须另行调用 SyncDirectory 并处理 not_supported。
    // 对同一卷/文件系统内的源和目标执行原子可见性替换；跨设备必须失败，不能复制回退。
    // 原子可见性不等于掉电持久性；替换完成后还需按策略 Sync 目标父目录。
    [[nodiscard]] virtual Status AtomicReplace(
        const std::filesystem::path& source,
        const std::filesystem::path& destination) = 0;

    // 创建指向同一底层文件对象的第二个目录项；通过任一硬链接修改文件内容，其他链接都会观察到变化。
    // 创建同卷硬链接；多个路径指向同一文件对象，任一路径写入都会影响其他链接。
    // 不支持/跨卷时返回平台错误，由上层决定是否复制回退。
    [[nodiscard]] virtual Status CreateHardLink(
        const std::filesystem::path& existing_file,
        const std::filesystem::path& new_link) = 0;
};

} // namespace infra::io
