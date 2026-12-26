#pragma once

// ============================================================================
// 文件: include/infra/io/durable_publish.hpp
// 模块: I/O 组件：同卷文件发布协议
// 职责: 用已经隔离的文件、路径和目录接口组合“写入暂存文件、同步、原子替换、同步目录项”。
// 设计要点:
//   - 不扩展 NativeFileSystem，也不把目录同步塞进 IWritableFile。调用方只传入自己需要的三个窄接口。
//   - 内容可见性与目录项耐久性分开报告。AtomicReplace 成功后，后续目录同步失败不会伪装成“文件未发布”。
//   - best_effort 接受 DirectorySyncResult::not_supported；required 把它视为明确的耐久性降级错误。
// 线程安全与生命周期: 函数本身不持有状态。contents 只在 WriteAt 调用期间被读取。
//   同一目标路径的并发发布仍由调用方和操作系统协调。
// ============================================================================

#include "infra/core/byte_view.hpp"
#include "infra/core/error.hpp"
#include "infra/io/directory_access.hpp"
#include "infra/io/file_access.hpp"
#include "infra/io/file_operations.hpp"

#include <filesystem>
#include <optional>
#include <utility>

namespace infra::io {

// best_effort 把目录 fsync 不支持记录在结果里并返回成功；
// required 在内容已经可见后仍返回 not_supported，提醒调用方目录项耐久性没有达成。
enum class DirectoryDurability {
    best_effort,
    required
};

// destination_directory 是目标父目录的同步结果。
// 只有暂存文件和目标不在同一父目录时才填写 staging_directory。
struct DurablePublishResult final {
    DirectorySyncResult destination_directory{DirectorySyncResult::synced};
    std::optional<DirectorySyncResult> staging_directory;
};

// 将 contents 经暂存文件发布到 destination。
// 顺序固定为：截断打开 staging、WriteAt、Flush、Sync、关闭句柄、AtomicReplace、
// 同步目标父目录；父目录不同时再同步暂存文件父目录。
// 替换完成前的失败不会改写 destination。替换一旦成功，内容即对后续打开可见；
// 若此时目录同步返回 I/O 错误或 required 策略遇到 not_supported，函数返回错误，
// 并且错误文本会说明内容已经可见，调用方不得把失败理解成旧文件仍是唯一版本。
// 写入/Flush/Sync 失败时会尽力删除暂存文件，但清理失败不会覆盖原始错误。
// 原子替换失败时保留已同步的暂存文件，便于调用方检查或重试替换。
[[nodiscard]] inline Result<DurablePublishResult> PublishFileAtomically(
    IFileAccess& access,
    IFileOperations& operations,
    IDirectoryAccess& directories,
    const std::filesystem::path& destination,
    ByteView contents,
    const std::filesystem::path& staging,
    DirectoryDurability durability = DirectoryDurability::best_effort) {
    if (destination.empty() || staging.empty()) {
        return Fail(Errc::invalid_argument, "publish paths must not be empty");
    }
    if (destination == staging) {
        return Fail(Errc::invalid_argument,
                    "staging path must differ from the destination");
    }

    const auto destination_directory = destination.parent_path();
    const auto staging_directory = staging.parent_path();
    if (destination_directory.empty() || staging_directory.empty()) {
        return Fail(Errc::invalid_argument,
                    "publish paths must name a parent directory");
    }

    {
        auto writer = access.OpenWrite(staging, WriteMode::truncate);
        if (!writer) return std::unexpected(writer.error());
        if (auto written = (*writer)->WriteAt(0, contents); !written) {
            writer->reset();
            (void)operations.RemoveFile(staging);
            return std::unexpected(written.error());
        }
        if (auto flushed = (*writer)->Flush(); !flushed) {
            writer->reset();
            (void)operations.RemoveFile(staging);
            return std::unexpected(flushed.error());
        }
        if (auto synced = (*writer)->Sync(); !synced) {
            writer->reset();
            (void)operations.RemoveFile(staging);
            return std::unexpected(synced.error());
        }
    }

    if (auto replaced = operations.AtomicReplace(staging, destination); !replaced) {
        return std::unexpected(replaced.error());
    }

    auto destination_sync = directories.SyncDirectory(destination_directory);
    if (!destination_sync) {
        return Fail(destination_sync.error().code,
                    "atomic replace already committed: " + destination_sync.error().message,
                    destination_sync.error().system_error);
    }

    DurablePublishResult result;
    result.destination_directory = *destination_sync;
    if (staging_directory != destination_directory) {
        auto staging_sync = directories.SyncDirectory(staging_directory);
        if (!staging_sync) {
            return Fail(staging_sync.error().code,
                        "atomic replace already committed: " + staging_sync.error().message,
                        staging_sync.error().system_error);
        }
        result.staging_directory = *staging_sync;
    }

    const auto directory_unsupported =
        result.destination_directory == DirectorySyncResult::not_supported ||
        (result.staging_directory.has_value() &&
         *result.staging_directory == DirectorySyncResult::not_supported);
    if (durability == DirectoryDurability::required && directory_unsupported) {
        return Fail(Errc::not_supported,
                    "directory entry durability is not supported; file content is already visible");
    }
    return result;
}

} // namespace infra::io
