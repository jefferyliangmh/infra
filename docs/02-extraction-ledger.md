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
| RateLimiter | include/lsm/rate_limiter.h | include/infra/execution/rate_limiter.hpp | P1c CI 通过 |

P1a 文件系统提交：`145284b99f6f349493941fefa12930e1df5a822e`，Actions run `50234474015` 通过。
P1b observability 最终代码提交：`0d5c2cd99cc354378702f2259c3f9c470a9014f2`，Actions run `50235474077` 通过。
P1c RateLimiter 最终代码提交：`c4e81374ad0a743b4165838d13a79b2898009e0d`，Actions run `50236999680` 通过；详见 [P1c 验证记录](18-p1c-validation-record.md)。

## 接口隔离与平台差异

- 文件句柄、路径级操作、目录操作、进程锁独立为不同接口面。
- POSIX 与 Windows 的文件同步和目录同步不作等价保证；Windows 明确返回 `not_supported` 的目录同步降级状态。
- Logger sink 独立负责输出端并发；Metrics 只作 relaxed 原子观测，不承担业务正确性同步。
- RateLimiter 把纯令牌桶状态与线程安全等待门面分开；FIFO、取消、改速唤醒与部分令牌不退款均有契约。

## 后续

- Cache：handle pin 生命周期与 eviction 模型。
- CRC/Hash/ByteCodec：独立 oracle、malformed input 与边界测试。
- MPSC：参考模型、内存序、ABA 与节点回收。
- RCU：domain/TLS/线程退出/延迟回收。
- Async I/O：buffer ownership、cancel、wait-error 收割和 shutdown 矩阵。

## 提取流水线

固定 source SHA → 阅读源代码/历史设计/正确性文档 → 写领域无关契约 → 独立参考测试 → infra 重写 → clean build → 单测/并发/Sanitizer/平台 CI → 评审注释和契约 → 更新台账。未通过当前 HEAD 证据不得标记 PASS。
