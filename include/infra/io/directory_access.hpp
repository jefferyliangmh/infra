#pragma once

// ============================================================================
// 文件: include/infra/io/directory_access.hpp
// 模块: I/O 抽象：目录命名空间能力
// 职责: 隔离目录创建、枚举和目录项持久化能力，与打开文件句柄读写接口分离。
// 设计要点:
//   - ListChildren 只枚举直接子项，不承诺递归遍历或快照一致性。
//   - SyncDirectory 区分 synced 与 not_supported；后者是能力降级，不等于成功持久化。
//   - 目录同步只作用于目录项更新，不替代文件数据本身的 Sync。
// 线程安全与生命周期: 接口方法可并发调用，具体同路径竞态遵循平台文件系统语义；调用方须单独处理 not_supported 降级策略。
// ============================================================================


#include "infra/core/error.hpp"

#include <filesystem>
#include <vector>

namespace infra::io {

// 目录项持久化能力结果。not_supported 表示平台/文件系统不能提供该保证，不可按成功处理。
enum class DirectorySyncResult {
    synced,
    not_supported
};

// 目录命名空间能力独立于文件句柄读写；目录同步与文件数据 Sync 是两个不同的持久化步骤。
class IDirectoryAccess {
public:
    virtual ~IDirectoryAccess() = default;

    [[nodiscard]] virtual Status CreateDirectoryIfMissing(
        const std::filesystem::path& path) = 0;

    // 仅返回直接子项名称（不是完整路径），并排序以便调用方获得确定性结果。
    // 枚举中途失败时不返回部分列表，避免上层把不完整目录当作完整视图。
    // 枚举直接子项并返回完整列表；失败时不得将部分列表伪装成成功结果。
    // 返回项按文件系统路径语义表达，不递归枚举，也不承诺并发变更下的一致快照。
    [[nodiscard]] virtual Result<std::vector<std::filesystem::path>> ListChildren(
        const std::filesystem::path& directory) const = 0;

    // POSIX 通常通过目录句柄 fsync 同步目录项；部分 Windows 文件系统不提供等价的目录刷新能力，
    // 此时明确返回 not_supported。权限拒绝和真实 I/O 故障必须保留为 Error，不得降级成“不支持”。
    // 请求同步目录项元数据。synced 表示同步调用成功；not_supported 是显式降级，
    // 其余失败应返回 Error。跨目录 rename 应分别考虑源父目录和目标父目录。
    [[nodiscard]] virtual Result<DirectorySyncResult> SyncDirectory(
        const std::filesystem::path& directory) = 0;
};

} // namespace infra::io
