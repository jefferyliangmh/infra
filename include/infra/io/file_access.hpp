#pragma once

// ============================================================================
// 文件: include/infra/io/file_access.hpp
// 模块: I/O 抽象：文件句柄工厂
// 职责: 将路径打开能力限定为只读/可写句柄创建，避免把路径元数据和目录操作混入句柄接口。
// 设计要点:
//   - WriteMode::truncate 会截断现有内容；append 从打开时文件长度初始化逻辑追加偏移。
//   - 工厂返回 unique_ptr，表达句柄的唯一所有权；异步接口另以 shared_ptr 保证在飞请求期间延长状态生命周期。
// 线程安全与生命周期: 路径对象只在 Open 调用期间读取；返回句柄的线程安全遵循 IReadableFile/IWritableFile 契约。
// ============================================================================


#include "infra/io/file.hpp"

#include <filesystem>
#include <memory>

namespace infra::io {

// 创建可写句柄时的初始文件状态。truncate 会截断已有内容；append 保留已有内容并从打开时长度追加。
enum class WriteMode {
    truncate,
    append
};

// 内聚的文件句柄工厂。路径元数据、目录和锁能力放在独立接口中，避免 Reader/Writer 依赖无关方法。
// 返回 unique_ptr 表达唯一句柄所有权；异步操作若需延长句柄寿命，应由请求内部显式共享状态。
class IFileAccess {
public:
    virtual ~IFileAccess() = default;

    // 打开只读句柄；实现应拒绝不符合 regular-file 契约的特殊文件，失败返回明确 Error。
    [[nodiscard]] virtual Result<std::unique_ptr<IReadableFile>> OpenRead(
        const std::filesystem::path& path) = 0;
    // 打开可写句柄并应用 WriteMode；未知枚举值必须返回 invalid_argument，不得打开后才忽略。
    [[nodiscard]] virtual Result<std::unique_ptr<IWritableFile>> OpenWrite(
        const std::filesystem::path& path, WriteMode mode) = 0;
};

} // namespace infra::io
