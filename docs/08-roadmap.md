# 后续提取路线图

## 已交付阶段

| 阶段 | 组件 | 核心验收 |
|---|---|---|
| P0–P2 | Core、Memory、ThreadPool、FileSystem、Observability、RateLimiter、Hash/Codec/Cache/Containers | C++23、平台、生命周期、并发、oracle |
| P3–P4 | Encoding、API manifest、工程治理 | self-contained headers、fault injection、静态分析 |
| P5–P6 | Tracing、生产组合、业务 workload、平台发行包 | Linux/Windows x64、ASan/UBSan、TSan、Fuzz、Soak |
| P7 | Bounded MPSC、SnapshotStore、portable AsyncIoService | 确定性交错、pin lifetime、bounded queue、drain |
| P8 | Native io_uring、Windows IOCP、Epoch/QSBR | 原始 completion lifetime、取消竞态、grace-period reclamation、跨平台测试 |
| P9 | registered buffers/fixed files、SQPOLL、multishot、SEND_ZC、IOCP batching | 资源生命周期、取消/终态 completion、真实 backend 测试 |

## P8 实施内容

- Native async API 独立 target infra::native_async_io，不改变 P7 blocking-I/O offload API。
- Linux liburing/io_uring：ReadAt/WriteAt/Append/fsync、bounded pending registry、CQE dispatcher、cancel CQE 与原始 I/O CQE 区分。
- Windows IOCP：overlapped handles、completion port、completion workers、CancelIoEx、终态 completion lifetime。
- EpochDomain：per-thread participant、nested read-side guards、epoch advance、retire/collect、grace-period synchronize、timeout。
- 评估依赖/限制：Linux 安装 liburing-dev；Windows 不引入第三方 runtime；native buffer/fd state 直到原始完成 packet 安全回收；epoch reader 必须最终 quiescent。

## P9 性能验证与 P9+ 候选

P9 的 registered buffers/files、SQPOLL、multishot receive、SEND_ZC 和 IOCP
completion batching 已实现。下一轮基准在 Linux x86_64 比较普通提交、注册资源、
SQPOLL、multishot 和 SEND_ZC；Windows x64 比较多个 IOCP batch size。测试报告
记录 Median/P95/吞吐量与 raw samples，不设置跨机器绝对阈值。

P9+ 候选：
- direct I/O / registered buffer selection heuristics：先以真实文件系统负载和对齐要求证明收益。
- SQPOLL CPU affinity 与 adaptive IOCP batch size：必须先有延迟分布和 CPU 使用率证据。
- Epoch participant 注册池、分段 epoch 和 QSBR heartbeat：需在 participant 规模及读写比例 profile 后优化。
- database/network/serial(Modbus) 消费方适配依然在上层，不将领域模型引入 infra。
- UDP 数据报引擎已实现，契约见 [UDP 引擎需求](52-infra-udp-requirements.md)。一个线程、最多 8 个未连接 IPv4 套接字，调用方用一个 `steady_clock` 时刻把所属线程叫醒。Linux 功能测试已覆盖；Windows 路径随同一份源码编译，尚未在 Windows 上跑过。

分层时间轮与单驱动线程定时服务已作为 `infra::time` / `infra::timer_service` 落地，见
[高频多路定时器](49-hierarchical-timing-wheel.md)。后续只在有跨平台延迟分布证据时再考虑
timerfd/IOCP 后端或更细的 tick。


## P2 核心组件重构（当前工作）

P2a–P2i 的提取交付已存在。第一轮稳定化和第二轮 P1 核心正确性/生命周期
重构已完成。本轮实施 P2-4 PrefixBlock/ByteReader 输入验证与验证成本优化、
P2-5 XXH64/CRC32C 独立参考结果和跨平台一致性、P2-6 SkipList/Cache/Bloom
模型对照 Fuzz；全部六个 Fuzz 目标已纳入 CI。最终验收以本批最终 SHA 的
平台构建、sanitizer、API、Fuzz、Soak、Benchmark 和 Release 工作流为准。

## P2-7 performance and P2-8 acceptance

P2-7 introduces the dedicated `infra_core_contention_benchmarks` executable:
Cache hot-key/hot-shard/uniform lookup, replacement and insertion; SkipList
parallel read, unique insertion and 3-reader/1-writer; Bloom Add versus AddBatch
full-build throughput. It records median/P95/throughput/checksum and optional raw
samples, verifies postconditions, and is included in the CI benchmark workflow.

P2-8 is the final documentation/scope audit and full-CI acceptance on one final
SHA. The supported matrix remains Linux x86_64 (GCC/Clang) and Windows x64
(MSVC), C++23 is required, `lsm-tree` is read-only, and PR #24 stays Draft and
unmerged.

## P9 advanced native-I/O performance matrix

P9 features are already implemented and function-tested. The dedicated native-I/O
benchmark target now compares Linux registered buffers/fixed files/SQPOLL,
multishot receive and SEND_ZC, plus Windows IOCP batch sizes. The CI benchmark
workflow validates both Linux io_uring and Windows x64 IOCP outputs, including
the performance summary and raw per-round samples.
