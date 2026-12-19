# 实施计划与依赖顺序

## 已完成阶段（P0–P6）

| 阶段 | 交付内容 | 主要验收 |
|---|---|---|
| P0 | Error/Result、ByteView/Buffer、Arena、ThreadPool | C++23、并发与生命周期测试、consumer、sanitizers |
| P1 | Linux/Windows FileSystem、Logging、Metrics、RateLimiter | ISP 窄接口、平台后端、错误传播、consumer |
| P2 | CRC32C、XXH64、Bloom Filter、LRU Cache、SkipList、Compression Registry、ByteCodec | oracle、边界/并发/错误路径、基准诊断 |
| P3 | 编码块与模块集成 | API manifest、self-contained headers、跨模块测试 |
| P4 | 工程治理 | fault injection、静态分析、依赖策略、发布约定 |
| P5 | TraceContext/Tracing、兼容性与业务工作负载 | 并发 sink、consumer 版本策略、原始样本 |
| P6 | 生产集成、Linux/Windows x64/ARM64 | full tests、fuzz、soak、benchmarks、四架构发行包 |

历史阶段的具体实现与验证记录保留在各自文档中。P0–P6 的 CI 通过不表示 ABI 已稳定；项目当前仍为 0.x。

## P7：MPSC、Snapshot/RCU、Async I/O

### 依赖顺序

1. **MPSC queue**：实现有界 MPSC/SPSC-consumer ring，明确容量、发布顺序、队列满行为、类型约束和销毁前 producer quiescence。
2. **Snapshot/RCU**：使用不可变版本和 atomic shared ownership 实现安全的 snapshot pin/reclaim；写者序列化，避免未经证明的 raw-pointer reclamation。
3. **Async I/O**：基于既有 IReadableFile/IWritableFile 和 ThreadPool，提供拥有型请求、future completion、queued cancellation、bounded backpressure 和 draining shutdown。
4. 将组件接入导出 targets、public header manifest、installed consumer、CMake API contracts、benchmark、soak 和平台 CI。
5. 完整测试后记录最终 SHA 与失败/环境边界；未经授权不合并默认分支。

### 验收矩阵

- GCC/Clang/MSVC C++23 编译，Linux x86_64/ARM64，Windows x86_64/ARM64。
- MPSC 确定性 unpublished-head interleaving、FIFO reservation order、多 producer 无丢失/重复、capacity/full/reuse。
- Snapshot pinned old-version lifetime、并发 reader monotonic versions、多 writer unique version、last-reader reclamation。
- Async I/O read/write/append/flush/sync、handle/buffer lifetime、queue-full、queued cancellation、in-flight non-preemptibility、error propagation、drain shutdown。
- clean full build、CTest、ASan/UBSan、TSan、Clang-Tidy、installed package consumer/API compatibility、Fuzz/Soak/benchmark smoke。
- 发行包只在版本 tag push 时发布；集成分支仅验证 package artifacts。

### 实现边界

MPSC 是 bounded queue，不提供阻塞等待 API；容量必须为 2 的幂且不小于 2。单消费者约束由调用方保证，析构前必须停止并 join 所有参与线程。

SnapshotStore 是基于 atomic shared_ptr 的 RCU-style snapshot/reclamation。C++ 实现不保证 atomic shared_ptr lock-free；本阶段不提供 hazard pointers、QSBR、epoch-based reclamation 或实时 grace-period 保证。

AsyncIoService 是可移植 blocking-I/O offload，不声称使用 io_uring/IOCP。取消检查发生在 worker dispatch 前；检查通过后请求进入执行态，不能取消底层同步系统调用。接受的请求在 Shutdown(drain) 中完成，队列达到上限时提交返回 queue_full。

## 后续候选（P8+）

- 原生内核异步 I/O：Linux io_uring 和 Windows IOCP 独立设计与适配；需要运行时能力探测、完成端口/队列关闭、取消竞态和 buffer pin 生命周期完整模型。
- 更高级 RCU：仅在 profile 证明 shared_ptr 原子计数成为瓶颈后，比较 epoch/QSBR/hazard pointers，并要求确定性延迟回收与线程退出模型。
- 无界 MPSC 或 wait-free producer：当前没有业务需求或性能证据，不预先承诺。
- database/network/serial(Modbus) 跨项目适配作为消费方示例，保持 infra 不反向依赖领域项目。
