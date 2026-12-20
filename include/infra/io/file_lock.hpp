#pragma once

// ============================================================================
// 文件: include/infra/io/file_lock.hpp
// 模块: I/O 抽象：进程间文件锁
// 职责: 用 RAII 对象表达跨进程独占锁持有关系，避免调用方直接管理平台锁句柄。
// 设计要点:
//   - AcquireExclusive 非阻塞获取独占锁；冲突应返回 busy，而非隐式无限等待。
//   - Release 可显式观察解锁/关闭错误；析构提供 best-effort 兜底。
//   - 锁文件不因释放而删除，避免其他进程已经打开同一路径后出现不同锁对象。
// 线程安全与生命周期: 锁对象应由单一所有者线程负责 Release/析构，不应并发释放同一个实例；锁的互斥范围由平台文件锁决定。
// ============================================================================


#include "infra/core/error.hpp"

#include <filesystem>
#include <memory>

namespace infra::io {

// 独占进程间锁。Release 可显式观察解锁/关闭错误且重复调用安全；若调用方未显式释放，
// 析构会尽力释放。锁对象应由单一所有者线程管理，不要并发调用 Release/析构。
class IFileLock {
public:
    virtual ~IFileLock() = default;
    [[nodiscard]] virtual Status Release() = 0;
};

// 文件锁工厂。通常通过稳定 lock-file 路径让不同进程竞争同一 OS 锁对象；释放锁不删除锁文件。
class IFileLockProvider {
public:
    virtual ~IFileLockProvider() = default;

    // 非阻塞获取独占锁。返回 Errc::busy 表示其他进程/线程已持有该锁，不会在接口内部无限等待。
    // 非阻塞获取独占锁；已被其他进程持有时返回 busy，不应在接口内部无限等待。
    // 成功返回的 RAII 对象持有底层文件句柄直到 Release/析构。
    // 实现应在创建/打开 lock file 前准备 RAII 所有者；锁对象分配 OOM 不得新建锁文件。
    // 锁冲突时 lock file 可以继续存在，这是稳定锁路径的设计要求，不代表取得了锁。
    [[nodiscard]] virtual Result<std::unique_ptr<IFileLock>> AcquireExclusive(
        const std::filesystem::path& lock_path) = 0;
};

} // namespace infra::io
