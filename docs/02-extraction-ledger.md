# 提取台账

## 本批实现

| 组件 | 来源 | infra 产物 | 状态 |
|---|---|---|---|
| Error / Result | include/lsm/status.h | include/infra/core/error.hpp | 首版实现，CI 通过 |
| ByteView | include/lsm/slice.h | include/infra/core/byte_view.hpp | 首版实现，CI 通过 |
| Buffer | Slice 借用语义配套 | include/infra/core/buffer.hpp | 新设计，CI 通过 |
| Arena | include/lsm/arena.h | include/infra/memory/arena.hpp | 独立重写，CI 通过 |
| ThreadPool | include/lsm/util/thread_pool.h + src/util/thread_pool.cpp | include/infra/concurrency/thread_pool.hpp | 独立重写，CI 通过 |

验证记录：实现提交 `a65ddcda4627768ae789f78b648eea5a31267c3f`，GitHub Actions run `50224209624`，所有 job 成功；详见 [验证记录](09-validation-record.md)。

每个模块拥有独立 CTest 目标：infra_core_tests、infra_memory_tests、infra_concurrency_tests。安装包另有独立 consumer smoke test。

## 有意修正

- Arena OOM 不再 abort；新增对齐和溢出检查。
- Arena Create 限制平凡析构类型，避免 bulk release 跳过析构。
- ThreadPool 无界队列改为有界；新增非阻塞 TrySubmit、可取消的 Submit。
- Shutdown 明确 drain/cancel_pending；阻止 worker 自我 join/满队列递归等待。

## 延后

- FileSystem：先建立读/写/文件锁/目录同步/原子替换的窄接口和平台能力矩阵。
- RateLimiter：定义公平性、取消、时钟可测性。
- MPSC：独立参考模型、内存序、ABA 与节点回收审查。
- RCU：domain/TLS/线程退出/延迟回收测试。
- Cache：handle pin 生命周期与 eviction 模型。
- CRC/Hash：独立 oracle 和硬件 dispatch 测试。
- Async I/O：buffer ownership、cancel、wait-error 收割和 shutdown 矩阵。

## 提取流水线

固定 source SHA → 阅读源代码/历史设计/正确性文档 → 写领域无关契约 → 独立参考测试 → infra 重写 → clean build → 单测/并发/Sanitizer/平台 CI → 评审注释和契约 → 更新台账。未通过当前 HEAD 证据不得标记 PASS。
