# 后续提取路线图

## 已交付阶段

| 阶段 | 组件 | 核心验收 |
|---|---|---|
| P0 | Error/Result、ByteView/Buffer、Arena、ThreadPool | 生命周期、并发、C++23、consumer、sanitizers |
| P1 | Linux/Windows FileSystem、Logging、Metrics、RateLimiter | ISP 窄接口、错误传播、平台能力、consumer |
| P2 | CRC32C、XXH64、Bloom Filter、Sharded LRU、SkipList、Compression Registry、ByteCodec | oracle、边界、并发和故障路径 |
| P3 | 编码块和公共 API 组织 | self-contained headers、API manifest、模块集成 |
| P4 | 工程治理与 release policy | fault injection、clang-tidy、依赖/版本策略 |
| P5 | TraceContext/Tracing、API 兼容和读路径基准 | trace 契约、consumer 版本测试、原始样本 |
| P6 | 生产组合、业务负载、平台矩阵 | Linux/Windows x64/ARM64、ASan/UBSan、TSan、Fuzz、Soak、Release packages |

## P7 — 当前实施

**MPSC、Snapshot/RCU、Async I/O**

- MPSC：固定容量、多 producer、单 consumer 的 sequence ring；队列满显式返回错误；确定性测试覆盖 producer reservation 与 publication 之间的交错。
- Snapshot/RCU：不可变版本、atomic shared_ptr read pin、writer-serialized version publish、旧版本最后引用回收。
- Async I/O：基于 ThreadPool 的有界任务 offload，异步读返回拥有型 Buffer，写/追加持有拥有型输入，future completion、排队取消与 drain shutdown。
- P7 完整验收包含 Linux x86_64 GCC/Clang、Linux ARM64 GCC、Windows x86_64/ARM64 MSVC，以及 sanitizer、consumer、soak 和性能 smoke。

## P8+ 候选

- Native async backends：Linux io_uring 与 Windows IOCP，需先设计 completion/cancel/close/buffer lifetime 竞态矩阵；不能将当前线程池 offload 描述成内核异步。
- Advanced RCU：仅在 profile 证明 shared_ptr overhead 需要优化时，研究 epoch/QSBR/hazard pointer，并验证线程注册、退出、reclamation latency。
- MPSC 其他拓扑：无界队列、多消费者和 wait-free producer 均需独立 API/算法/benchmark 论证。
- 消费方适配：database、network service、serial/Modbus sample project；领域知识仅停留在上层，不进入 infra。
