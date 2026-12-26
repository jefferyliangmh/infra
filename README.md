# infra

面向多项目复用的 **C++23 基础设施组件库**。当前工作分支从 `lsm-tree` 中识别通用机制，在本仓库独立重写、解耦和测试。源仓库是只读参考。

## 当前实现

| 模块 | 内容 | 状态 |
|---|---|---|
| `infra::core` | Error / Result、ByteView、Buffer | 首批验证通过 |
| `infra::memory` | Arena | P0 验证通过 |
| `infra::concurrency` | 有界 ThreadPool、BoundedMpscQueue、SnapshotStore、EpochDomain/QSBR | P0/P7 已验收；P8 新增 |
| `infra::io` | 文件句柄、路径级文件操作、目录操作、进程锁、portable AsyncIoService | P1a/P7 已验收 |
| `infra::native_async_io` | Linux io_uring / Windows IOCP native completion backend | P8 新增 |
| `infra::observability` | Logger sinks、Counter、Gauge、Histogram、W3C trace context、RAII spans、分片 PerformanceRecorder（采样延迟/队列/快照） | P1b/P5 已实现；性能测量组件在本分支提取验证 |
| `infra::execution` | FIFO Token Bucket RateLimiter | P1c 验证通过 |
| `infra::codec` | CRC32C（软件表驱动 + SSE4.2 自动分派） | P2a 验证通过 |
| `infra::hash` | XXH64 单条与批量哈希 | P2b 全矩阵验证通过 |
| `infra::filter` | 内存态 Bloom Filter 构建与并发查询 | P2c 已交付；退化探测边界、批量一致性及模型 Fuzz 已覆盖 |
| `infra::cache` | 泛型分片 LRU 缓存 | P2d 已交付；事务边界、同键并发及模型 Fuzz 已覆盖 |
| `infra::containers` | PMR 支持的泛型有序 SkipList | P2e 已交付；比较器异常、PMR 并发和 std::map 模型 Fuzz 已覆盖 |
| `infra::compression` | 可插拔压缩 Codec Registry 与输出大小策略 | P2f 已交付；并发注册与共享 Codec 调用已验证 |
| `infra::encoding` | 有界字节读写、LE 定宽整数、varint、长度前缀与重启式前缀压缩块 | P2i 已交付；ByteWriter 事务性、自引用追加和畸形 Block 验证已覆盖 |

## 技术要求

- 唯一标准：C++23；CMake 3.25+。
- Linux 原生异步后端构建依赖 liburing-dev 与 pkg-config；Windows IOCP 使用系统 API。
- 不承诺跨编译器 ABI；当前预 1.0 源码兼容边界见 API compatibility policy。
- 不引入 LSM DB / WAL / MANIFEST / SSTable 领域依赖。

## 构建与测试

```bash
cmake -E rm -rf build
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

可单独运行模块测试：`infra_core_tests`、`infra_memory_tests`、`infra_concurrency_tests`、`infra_mpsc_tests`、`infra_snapshot_tests`、`infra_epoch_domain_tests`、`infra_io_tests`、`infra_async_io_tests`、`infra_native_async_io_tests`、`infra_observability_tests`、`infra_performance_metrics_tests`、`infra_trace_context_tests`、`infra_tracing_tests`、`infra_execution_tests`、`infra_codec_tests`、`infra_hash_tests`、`infra_filter_tests`、`infra_cache_tests`、`infra_containers_tests`、`infra_compression_tests`、`infra_encoding_tests`。

## 下游集成

```cmake
find_package(infra 0.1 CONFIG REQUIRED)
target_link_libraries(app PRIVATE infra::infra)
```

## P5：生产可观测性、兼容性与真实工作负载

- Metrics/Logging 保留低开销原子计量、固定桶直方图、sink 线程安全和借用生命周期约束。
- TraceContext 实现 W3C traceparent v00；Tracer/ScopedSpan 提供显式 span 上下文、RAII 生命周期、同步 sink fan-out、错误隔离和并发调用契约。
- ID 生成由调用方提供，不引入全局 RNG 或第三方 telemetry SDK。
- 安装 consumer 验证 CMake SameMajorVersion 兼容规则，确保 0.x 包拒绝 1.0 请求。
- Bloom Filter + SkipList 组合读路径基准覆盖多数据规模和命中率，支持原始样本 CSV；不宣称跨机器绝对性能可比。


## P6：生产集成、跨平台与业务负载

- 新增端到端客户记录验证：PrefixBlock/ByteCodec、压缩、CRC32C/XXH64、NativeFileSystem 持久化与原子替换、Bloom Filter、SkipList、ShardedLRUCache、Metrics 和 Tracing 组合。
- 验证多线程随机读和多生产者并发追加、Sync、重新打开及记录回放。
- 仅支持 Linux 与 Windows；CMake 会拒绝其他操作系统。主构建和安装 Consumer/API Gate 覆盖 Linux x64（GCC/Clang）与 Windows x64（MSVC）；ARM 与 macOS 不在支持范围内。
- 新增客户账户混合读/缺失查询/更新基准，覆盖 1,024、16,384、65,536 条记录，三种读写比例和 1/4 线程；支持原始样本 CSV。
- 基准只用于工作负载诊断，不设跨机器绝对性能门槛。
- Release workflow 为 Linux x86_64 和 Windows x64 构建原生发行包，并提供独立 SHA-256 校验文件。


## P7：MPSC、Snapshot/RCU 与 Async I/O

- **BoundedMpscQueue**：有界、多生产者、单消费者序号环形队列；容量必须为 2 的幂；满时返回 queue_full；消费者不会越过尚未发布的队首 reservation。
- **SnapshotStore**：发布不可变版本，读取方通过 Snapshot 固定版本；写者串行化并分配单调版本；旧版本由 shared_ptr 引用计数延迟回收。
- **AsyncIoService**：异步 ReadAt、WriteAt、Append、Flush、Sync，采用有界线程池 offload。读结果与写入数据均由请求持有；取消只在任务开始前生效；Shutdown 排空已接受请求。
- P7 Async I/O 是 Linux/Windows 公共线程池异步 facade，不是 io_uring 或 IOCP 内核完成端口；P8 原生后端由独立的 infra::native_async_io target 提供。
- MPSC、Snapshot、Async I/O 各有独立测试目标；Async I/O 同时验证真实 NativeFileSystem 写/追加/Flush/Sync/重开/异步读；Soak 覆盖 MPSC 与 snapshot 压力，完整 CTest 纳入 TSan。并发基准记录吞吐，不设置跨机器绝对性能门槛。


## P8：原生 Async I/O 与 Epoch/QSBR

- 新增独立的 infra::native_async_io target。Linux 通过 liburing/io_uring 提交 SQE 并消费 CQE；Windows 使用 FILE_FLAG_OVERLAPPED 文件句柄、IOCP completion workers 和 CancelIoEx。
- NativeAsyncFile 与创建它的 NativeAsyncIoService 绑定。请求持有 file state 与 owning Buffer；只有原始内核 I/O 的终态 CQE / IOCP completion 到达后才释放缓冲区。
- 队列深度有界，Shutdown drain；取消是 best effort，不将 cancel CQE / CancelIoEx 请求发出误当成 I/O 已经终结。
- 新增 EpochDomain / EpochParticipant / EpochGuard：线程注册、嵌套读侧临界区、Retire/Collect、Synchronize 和超时同步。该实现不承诺 lock-free reclamation；长时间不 quiescent 的 reader 会延迟回收。
- Linux 构建依赖 liburing-dev 与 pkg-config；Windows 使用系统 IOCP API。测试包含 native I/O、epoch race、Soak 和对应 benchmark。
- P7 的 ThreadPool AsyncIoService 继续保留，适用于跨平台 blocking-I/O offload；native backend 独立 opt-in。


## P9：高级 io_uring 与 IOCP completion batching

设计与资源生命周期说明见 [P9 advanced native I/O design](docs/41-p9-advanced-io-uring-iocp-batching.md)。Linux 编译要求 liburing 2.5 或更新版本。

- Linux io_uring 可选注册页对齐 buffers 与 sparse fixed-file slots；匹配大小的文件请求使用 READ_FIXED/WRITE_FIXED 和 IOSQE_FIXED_FILE，池耗尽或请求较大时退回普通 owning-buffer I/O。没有用户取消请求的内核 ECANCELED 写完成会对同一文件范围做最多两次有界重试。
- SQPOLL 为显式 opt-in；需要内核/权限支持，不支持时创建失败并返回 not_supported，不静默切换为普通提交。
- Multishot receive 使用 Linux socket + provided-buffer ring，Next() 单消费者按需取出消息并归还 buffer；取消/关闭等待原始 multishot CQE 后再释放 ring。
- Linux SEND_ZC 只用于 stream socket。payload 直到数据 CQE 与可能出现的 IORING_CQE_F_NOTIF 通知 CQE 均处理后才释放；该操作是内核 zero-copy send 请求，不保证每个内核/网络栈都能实际避免复制。
- Windows IOCP worker 使用 GetQueuedCompletionStatusEx 按配置 batch size 批量移除 completion packet，每个 worker 的 OVERLAPPED_ENTRY 数组在启动时预分配。
- 注册资源、SQPOLL、multishot 与 SEND_ZC 均可独立关闭；受限内核返回明确的 not_supported/permission error。Windows 不暴露 Linux 专属 socket SEND_ZC API。
- 测试覆盖 registered file/buffer read/write、SQPOLL 探测与 I/O、socket multishot 多消息读取/取消、SEND_ZC loopback 传输和 IOCP batch 高并发负载；性能结果记录环境，不设跨机器阈值。


## 生产可靠性加固

P0 加固范围、事务顺序、持久化边界、崩溃恢复验证、Append 失败语义、
1.0 兼容策略与发布前置条件见
[Production Readiness Hardening](docs/42-production-readiness-hardening.md)。


## P2 核心组件稳定化重构

P2 算法提取已完成；当前补强重点是 cache 的失败原子性、PrefixBlockBuilder
跨容器更新的异常安全、Bloom 批量添加的溢出检查和 Compression Registry
对超限 codec 返回值的拒绝。详细范围与验收见
[ P2 core components refactor ](docs/44-p2-core-components-refactor.md)。

## P2 core-component stabilization

P2-4 strengthens malformed PrefixBlock/ByteReader validation, reuses decode
buffers, keeps restart offsets compact and restart keys borrowed, and separates
reader validation-cost measurements from lookup benchmarks. P2-5 adds upstream
XXH64 sanity vectors and expanded CRC32C oracle checks across input alignments.
P2-6 adds model-based SkipList, ShardedLRUCache, and Bloom Filter fuzz targets;
all six fuzzers run in the bounded CI matrix. See
[ P2 core-component refactor ](docs/44-p2-core-components-refactor.md).

## Core-component contention benchmarks

Configure with `-DINFRA_BUILD_BENCHMARKS=ON`, then build and run
`infra_core_contention_benchmarks` to measure Cache hot-key/hot-shard lookup,
replacement and unique insertion; SkipList concurrent lookup, insertion and
mixed read/write; and Bloom Filter Add versus AddBatch full-build throughput.
Use `--rounds N --operations N --raw-samples FILE` for repeatable runs and raw
per-round CSV. Parallel timings include barrier overhead; CI validates workload
coverage and invariants without imposing machine-specific performance limits.

## Native async I/O performance benchmarks

With `-DINFRA_BUILD_BENCHMARKS=ON`, build and run
`infra_native_async_io_benchmarks`. Linux compares ordinary io_uring with
registered buffers/fixed files and SQPOLL, and measures multishot receive plus
SEND_ZC against ordinary TCP send. Windows compares IOCP completion batch sizes
1, 8, 32, 128 and 256. Use `--rounds N --operations N --raw-samples FILE`.
Reports include median/P95 latency, operations/sec, MiB/sec and payload
checksums. CI validates correctness and report coverage without hardware-
specific performance thresholds.


## P10：最终生产化审查

P10 对公共 API/ABI 边界、native I/O 请求与文件资源生命周期、取消和
Shutdown drain、Linux/Windows 平台边界及文档一致性进行最终审查。审查记录、
已完成的代码级验收和仍需部署环境验证的事项见
[ P10 final production-readiness review ](docs/46-p10-final-production-readiness-review.md)。


## 通用性能测量组件（feature/performance-measurement-20261226）

本分支从 LSM-Tree correctness integrity-gate 测量模型提取独立的
`infra::observability::PerformanceRecorder`，不携带 DB/WAL/Flush/Compaction 领域概念。

- 每生产者独立缓存行分片，注册在热路径之外；单写者槽使用 relaxed load/store。
- 64 桶指数延迟直方图，支持 eligible/sample 分母、每生产者采样、RAII 计时。
- 任务 submitted/started/completed、队列深度、in-flight 与最老排队年龄。
- 弱一致运行快照与调用方保证静止后的 quiescent 快照分离；只有有效静止快照可导出近似分位数。
- 计数饱和显式标记；超过 64 个生产者时使用共享溢出槽并暴露状态。
- `infra_performance_metrics_tests` 覆盖正确性和并发；启用 `INFRA_BUILD_BENCHMARKS` 后可运行
  `infra_performance_metrics_benchmarks`，比较 disabled/counters-only/1:64/1:1 模式。
- 基准报告多轮中位数、MAD 和 CV，不设置跨机器绝对性能阈值。

API 与统计口径见 [通用性能测量组件设计与验收](docs/45-performance-measurement-component.md)。
