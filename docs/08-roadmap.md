# 后续提取路线图

## 已交付阶段

| 阶段 | 组件 | 核心验收 |
|---|---|---|
| P0–P2 | Core、Memory、ThreadPool、FileSystem、Observability、RateLimiter、Hash/Codec/Cache/Containers | C++23、平台、生命周期、并发、oracle |
| P3–P4 | Encoding、API manifest、工程治理 | self-contained headers、fault injection、静态分析 |
| P5–P6 | Tracing、生产组合、业务 workload、平台发行包 | Linux/Windows x64、ASan/UBSan、TSan、Fuzz、Soak |
| P7 | Bounded MPSC、SnapshotStore、portable AsyncIoService | 确定性交错、pin lifetime、bounded queue、drain |
| P8 | Native io_uring、Windows IOCP、Epoch/QSBR | 原始 completion lifetime、取消竞态、grace-period reclamation、跨平台测试 |

## P8 实施内容

- Native async API 独立 target infra::native_async_io，不改变 P7 blocking-I/O offload API。
- Linux liburing/io_uring：ReadAt/WriteAt/Append/fsync、bounded pending registry、CQE dispatcher、cancel CQE 与原始 I/O CQE 区分。
- Windows IOCP：overlapped handles、completion port、completion workers、CancelIoEx、终态 completion lifetime。
- EpochDomain：per-thread participant、nested read-side guards、epoch advance、retire/collect、grace-period synchronize、timeout。
- 评估依赖/限制：Linux 安装 liburing-dev；Windows 不引入第三方 runtime；native buffer/fd state 直到原始完成 packet 安全回收；epoch reader 必须最终 quiescent。

## P9+ 候选

- io_uring registered buffers/files、SQPOLL、multishot、zero-copy；需真实负载证明收益并验证资源固定/取消清理。
- IOCP 批量 completion dequeue 与异步 flush optimization；需微基准和文件系统行为证据。
- Epoch participant 注册池、分段 epoch 和 QSBR heartbeat；需在 participant 规模及读写比例 profile 后优化。
- database/network/serial(Modbus) 消费方适配依然在上层，不将领域模型引入 infra。


## P2 核心组件重构（当前工作）

P2a–P2i 的提取交付已存在。第一轮稳定化已完成 Cache 插入/清理事务性、
PrefixBlockBuilder 多容器追加、Bloom 批量容量检查和 Compression Registry
超限返回值检查。第二轮 P1 优先完成 SkipList/PMR、ByteWriter、Bloom 双重
哈希边界、Cache 同键并发及 Registry 并发注册/调用，再进行整批验证。
