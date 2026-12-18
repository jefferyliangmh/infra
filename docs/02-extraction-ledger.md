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
| Logger | include/lsm/logger.h / options.h / db.cpp | include/infra/observability/logger.hpp | P1b CI 通过 |
| Metrics primitives | include/lsm/metrics.h / src/metrics.cpp | include/infra/observability/metrics.hpp | P1b CI 通过 |

P1a 文件系统提交：`145284b99f6f349493941fefa12930e1df5a822e`，Actions run `50234474015` 通过。
P1b observability 最终代码提交：`0d5c2cd99cc354378702f2259c3f9c470a9014f2`，Actions run `50235474077` 通过；详见 [P1b 验证记录](docs/15-p1b-validation-record.md)。

## P1a 文件系统的接口隔离与平台差异

- 文件句柄、文件元数据/命名操作、目录操作和锁提供者是不同接口面。
- POSIX 使用 pread/pwrite/fsync/flock；Windows 使用位置文件指针+同步 ReadFile/WriteFile、FlushFileBuffers、LockFileEx。
- 同一 reader 支持并发位置读；writer 每句柄串行化；不同 writer 句柄不承诺原子追加。
- AtomicReplace 只承诺同卷/同文件系统原子可见性，目录持久性必须单独 SyncDirectory。
- Windows 目录 Flush 明确返回 synced/not_supported；ACL 与 I/O 错误仍然失败。

## P1b Observability 的边界

- Logger 使用窄 `ILogSink` 接口，不绑定日志框架或 LSM 事件名；stderr、文件和 callback 是独立 sink。
- Logger fan-out 时不持有全局锁调用 sink；单个 sink 失败不阻止后续 sink。
- Counter/Gauge/Histogram 只提供原子观测，不承担业务正确性同步。
- Metrics Reset 需要 quiescent boundary；Histogram bounds 在构造时固定，Observe 不分配。
- 异步队列、exporter、注册表、标签系统、百分位估算仍未实现。

## 延后

- RateLimiter：P1c 单独设计公平性、stop-token 取消和可控时钟。
- MPSC：独立参考模型、内存序、ABA 与节点回收审查。
- RCU：domain/TLS/线程退出/延迟回收测试。
- Cache：handle pin 生命周期与 eviction 模型。
- CRC/Hash：独立 oracle 和硬件 dispatch 测试。
- Async I/O：buffer ownership、cancel、wait-error 收割和 shutdown 矩阵。

## 提取流水线

固定 source SHA → 阅读源代码/历史设计/正确性文档 → 写领域无关契约 → 独立参考测试 → infra 重写 → clean build → 单测/并发/Sanitizer/平台 CI → 评审注释和契约 → 更新台账。未通过当前 HEAD 证据不得标记 PASS。
