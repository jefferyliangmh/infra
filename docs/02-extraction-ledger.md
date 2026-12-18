# 提取台账

## 已实现

| 组件 | 来源 | infra 产物 | 状态 |
|---|---|---|---|
| Error / Result | include/lsm/status.h | include/infra/core/error.hpp | P0 CI 通过 |
| ByteView | include/lsm/slice.h | include/infra/core/byte_view.hpp | P0 CI 通过 |
| Buffer | Slice 借用语义配套 | include/infra/core/buffer.hpp | P0 CI 通过 |
| Arena | include/lsm/arena.h | include/infra/memory/arena.hpp | P0 CI 通过 |
| ThreadPool | include/lsm/util/thread_pool.h + src/util/thread_pool.cpp | include/infra/concurrency/thread_pool.hpp | P0 CI 通过 |
| File handles | include/lsm/env.h / env_posix.cpp / env_win.cpp | include/infra/io/file*.hpp | P1a CI 通过 |
| Directory operations | include/lsm/env.h / env_posix.cpp / env_win.cpp | include/infra/io/directory_access.hpp | P1a CI 通过 |
| Process lock | include/lsm/env.h / env_posix.cpp / env_win.cpp | include/infra/io/file_lock.hpp | P1a CI 通过 |

P1a 最终提交：`145284b99f6f349493941fefa12930e1df5a822e`；Actions run `50234474015` 全部 job 成功；详见 [P1 验证记录](12-p1-validation-record.md)。

## P1 的接口隔离与平台差异

- 文件句柄、文件元数据/命名操作、目录操作和锁提供者是不同接口面。
- POSIX 使用 pread/pwrite/fsync/flock；Windows 使用位置文件指针+同步 ReadFile/WriteFile、FlushFileBuffers、LockFileEx。
- 同一 reader 支持并发位置读；writer 每句柄串行化；不同 writer 句柄不承诺原子追加。
- AtomicReplace 只承诺同卷/同文件系统原子可见性，目录持久性必须单独 SyncDirectory。
- Windows 目录 Flush 明确返回 synced/not_supported；ACL 与 I/O 错误仍然失败。
- 目录列表出错不返回部分结果；硬链接只提供原语，不自动进行跨卷复制回退。

## 延后

- Logger/Metrics：已独立实现为 P1b observability（待 CI 验证）；异步队列、exporter 与动态注册仍延后。
- RateLimiter：待单独设计公平性、stop-token 取消和可控时钟语义。
- MPSC：独立参考模型、内存序、ABA 与节点回收审查。
- RCU：domain/TLS/线程退出/延迟回收测试。
- Cache：handle pin 生命周期与 eviction 模型。
- CRC/Hash：独立 oracle 和硬件 dispatch 测试。
- Async I/O：buffer ownership、cancel、wait-error 收割和 shutdown 矩阵。

## 提取流水线

固定 source SHA → 阅读源代码/历史设计/正确性文档 → 写领域无关契约 → 独立参考测试 → infra 重写 → clean build → 单测/并发/Sanitizer/平台 CI → 评审注释和契约 → 更新台账。未通过当前 HEAD 证据不得标记 PASS。
