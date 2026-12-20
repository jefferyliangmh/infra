# 实施计划与依赖顺序

## 已完成阶段（P0–P7）

| 阶段 | 交付内容 | 主要验收 |
|---|---|---|
| P0–P2 | 基础类型、内存、执行、文件系统、观测、限速、Hash/Codec/Filter/Cache/Containers | GCC/Clang/MSVC、生命周期、oracle、sanitizers |
| P3–P4 | 编码块、公共 API、工程治理 | API manifest、fault injection、静态分析、依赖策略 |
| P5–P6 | Tracing、生产集成、Linux/Windows x64 | consumer、业务 workload、Fuzz/Soak/Release |
| P7 | MPSC、SnapshotStore、ThreadPool AsyncIoService | 确定性交错、共享快照 pin、请求 ownership、drain |

## P8：Native Async I/O 与 Epoch/QSBR

### Native Async I/O

1. 以单独 infra::native_async_io target 和 NativeAsyncIoService API 增加原生后端，不改变 P7 portable AsyncIoService。
2. Linux 使用 liburing/io_uring；Windows 使用 overlapped file handles + IOCP。
3. 每个请求持有 buffer/file-state/OVERLAPPED，直到原始 I/O completion；取消确认不能替代终态 completion。
4. 队列深度有界、提交错误可见、shutdown drain、跨 service handle 误用拒绝。
5. 完整测试覆盖真实 backend；Linux host 若禁止 io_uring，普通矩阵显式 SKIP，但专门 required job 必须证明 runner 真正支持 io_uring。

### Epoch/QSBR

1. 每条 reader thread 显式注册 participant，按 thread-affinity 使用。
2. Enter/Guard 嵌套，最外层退出报告 quiescent。
3. Retire 将对象放入待回收队列并推进 epoch；Collect 只在所有旧 epoch 读者 quiescent 后回调。
4. Synchronize 建立 grace-period 屏障；超时和本线程自等待检测。
5. callback 要求 noexcept，且在内部 mutex 外执行；reader 注册/退出、跨线程误用和长时间 reader 造成的回收延迟均测试。

### Build / CI matrix

- Linux x86_64 GCC/Clang：安装 liburing-dev + pkg-config，并运行 native io_uring tests。
- Windows x86_64 MSVC：编译与执行 IOCP tests。
- ASan/UBSan、TSan、Clang-Tidy、installed package consumers、API gate、Fuzz、Soak、benchmark、Linux x86_64 与 Windows x64 packages。
- Linux required native job 不可将 io_uring 不可用误判成功。

### 明确边界

当前 io_uring/IOCP 实现覆盖 regular-file read/write/append/fsync、取消请求、完成分派和 drain。P9 已增加 registered buffers/files、SQPOLL、multishot receive、SEND_ZC 与 IOCP completion batching；direct I/O、SQPOLL CPU affinity、multishot send 和 adaptive batching 仍是 P9+ 候选。P9 性能工作通过独立基准评估注册资源、SQPOLL、multishot、SEND_ZC 与 IOCP batch size，不设置跨机器绝对性能门槛。

EpochDomain 是 mutex-backed retire/collect 的 epoch/QSBR 风格回收域；reader fast path 使用 per-participant atomic epoch announce，但全套 API 不声称 lock-free。Participant thread-affinity、RAII guard 和显式 quiescent 是调用契约。

项目仍为 0.x，不承诺稳定 ABI。PR 保持 Draft，不自动合并默认分支。


## P2 核心组件集成重构（2026-12-19）

P2a–P2i 的算法/组件提取已完成；本轮是第二阶段集成与异常安全复核，不是
重新提取 LSM 源码。第一轮 Cache、PrefixBlockBuilder、Bloom AddBatch 和
Compression Registry 输出后置检查已完成。第二轮 P1 重构继续覆盖：

1. SkipList 比较器异常原子性、Compare 并发契约和 PMR allocate/deallocate
   并发访问。
2. ByteWriter 完整字段 reserve/提交及对自身 View() 输入的别名安全。
3. Bloom 双重哈希零增量退化处理。
4. Cache Hash/KeyEqual 异常路径以及同 Key 的并发替换、删除和 Clear。
5. Compression Registry 并发注册、重复 ID 竞争和共享 Codec 并发调用。
6. 每项变更增加定向回归测试，并在同一最终 SHA 上执行完整 CI。

P1 工作已完成。后续 P2-4/P2-5/P2-6 继续覆盖 PrefixBlock 输入验证及验证成本、
XXH64/CRC32C 跨平台参考结果，以及 SkipList/Cache/Bloom 模型对照 Fuzz；
三个 Fuzz 新目标必须纳入 CI 矩阵，不允许只在本地手动运行。

## P2-7 / P2-8 — performance evidence and phase exit

P2-7 adds repeatable Cache contention/write, SkipList concurrent read/write, and
Bloom builder throughput benchmarks. The CI benchmark workflow builds and runs
the new target and validates all workload rows plus raw sample output. Timing
includes barrier overhead for parallel cases; setup is outside the measured
interval, and no absolute cross-machine performance gate is used.

P2-8 is the final exit review: audit public contracts and supported-platform
claims, ensure README/changelog/roadmap/build targets agree, then execute the
full required CI matrix against the final SHA. P2 is accepted only when all
required jobs pass on Linux x86_64 GCC/Clang and Windows x64 MSVC, the repository
remains C++23-only, the source `lsm-tree` remains untouched, and PR #24 remains
open/draft/unmerged.

## P9 — Advanced native-I/O performance validation

The P9 feature set (registered buffers/files, SQPOLL, multishot receive,
SEND_ZC, and IOCP completion batching) is implemented. Add the separate
`infra_native_async_io_benchmarks` executable and CI coverage:

- Linux x86_64: ordinary io_uring, registered buffers, fixed files, combined
  registration, SQPOLL, multishot receive and SEND_ZC versus ordinary TCP send.
- Windows x64: IOCP batch sizes 1/8/32/128/256.
- Report Median/P95, ops/sec, MiB/sec, checksums and optional raw samples.
  The measured path includes submit and terminal completion; setup/payload
  creation and post-operation byte verification are excluded.
- Run the same matrix on the supported Linux/Windows x64 CI targets. Skip only
  capability-dependent optional modes with an explicit reason; never silently
  downgrade SQPOLL or a requested registration mode.

P9+ optimization is evidence-driven. Direct I/O, affinity tuning, multishot send
and adaptive batch-size policies remain deferred until benchmark results show
a repeatable bottleneck and their contracts receive separate API review.
