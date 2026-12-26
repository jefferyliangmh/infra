# 可观测性性能测量组件分层架构

## 组织原则

性能测量按“基础组件层 + 专用组件层”组织。专用组件必须组合基础组件；当基础组件的语义、正确性或性能不能满足实际应用时，应先改进基础组件，并通过基础组件自己的测试与基准验证，再由专用组件使用。禁止在专用组件中复制一套仅为绕开基础组件缺陷的计数器、直方图、计时器或并发原语。

分层不是简单的依赖方向约定，而是职责边界：

- 基础组件提供稳定、通用、可独立测试的能力，不理解业务阶段名称、数据库事务、WAL 或具体队列策略。
- 专用组件负责把基础能力组织成面向某类任务的模型，提供更高层的采集策略、生命周期和统计解释。
- 专用组件可以拥有领域适配数据结构，但不得复制基础组件已经具备的通用机制。
- 不为“复用”而强行依赖不匹配的组件；应先判断语义是否一致、热路径是否足够轻、生命周期是否正确。

## 基础组件层

| 组件 | 通用职责 | 性能/正确性要求 |
|---|---|---|
| Counter | 单调累计值 | 并发更新不丢失；溢出饱和并可观测；不承担业务同步 |
| Gauge | 可增减的瞬时值 | 有符号边界饱和；明确覆盖/增量语义 |
| Histogram | 分布统计 | 固定边界或固定指数桶；采集路径不分配；溢出可见；快照明确弱一致 |
| Clock/Stopwatch | 单调时间测量 | 使用 steady clock；未采样时不读取时钟 |
| 分片指标存储 | 多 Producer 低竞争写入 | 预注册、缓存行隔离、单写者快速路径、共享槽退化路径显式可见 |
| MetricSnapshot | 只读观测结果 | 区分弱一致实时快照和静止快照；不把多个原子读取伪装成事务快照 |

当前 `Counter`、`Gauge`、`Histogram` 属于基础层。本轮修复了 Counter 的无符号回绕和 Gauge 的有符号溢出问题：改为 CAS 饱和更新，并提供 Overflowed 标志；Histogram 对桶计数、样本数和总和执行饱和更新，并在快照中暴露 overflow。Reset 仍要求外部静默边界。

基础层新增实现（本轮）：

- `sharded_metrics.hpp` 提供通用 `ShardedCounter` 与 `ShardedExponentialHistogram`，默认 64 个 Producer 独立槽，超额 Producer 使用共享 CAS 槽；普通槽为单写者 relaxed 更新，所有累计值饱和并暴露溢出。
- 指数直方图采用 `bit_width` 定位，采集路径固定数组、无动态分配和边界二分查找；快照提供固定桶数组、count/sum、弱一致标记与共享槽使用标记。
- 新增独立测试覆盖多 Producer 溢出槽并发计数、固定指数桶边界和快照聚合。
- `PerformanceRecorder` 已组合基础层：operations/bytes/failures 与 submitted/started/completed 使用独立的 `ShardedCounter`；延迟分布使用 `ShardedExponentialHistogram`；RAII 延迟测量使用 `SteadyStopwatch`。专用层仍保留 queue gauge、stage slots、采样序号及快照解释，因为这些属于测量模型而非通用计数原语。
- 当前六个计数器各自维护一套分片槽，Histogram 独立维护一套桶槽；这种布局保留每指标的缓存行隔离，但增加 Recorder 常驻内存。暂不引入 `ShardedCounterGroup`：必须先用目标平台 `sizeof`、多线程吞吐与缓存竞争数据证明收益，且不能破坏单写者约束。
- 性能基准报告 Recorder、Producer 和 Stopwatch 的实际 `sizeof`；该值是当前编译器/ABI 的对象尺寸，不等同于动态分配总量或 RSS。

基础层后续审查项：

1. 继续评估分片 Counter/Histogram 的缓存行占用和共享溢出槽竞争；默认 64 个普通 Producer 槽，超额 Producer 轮转到 8 个有界 Overflow 分片；注册阶段统计每片写者数，无碰撞 Overflow 分片走单写者 relaxed 快路径，只有同片多 Producer 时才走 CAS。所有注册须在写入开始前完成；PerformanceRecorder 的注册须由单一初始化线程串行执行，以保证其组合的计数器、直方图与专用状态分片序号一致。
2. 评估是否需要多计数器共享 Producer 分片的通用原语；只有在实际对象尺寸与多线程基准均证明有净收益、且单写者语义及指标隔离不退化时才实施。
3. 基准补齐单线程/多线程扩展数据、注册成本、快照成本、样本数、中位数、MAD、CV；Smoke 结果仅用于回归观察，不用于生产默认参数决策。
4. 通过多线程吞吐、扩展性、饱和边界和快照语义测试决定是否替换现有实现，不以 API 表面复用作为验收。

### 性能基准覆盖与解释

`infra_performance_metrics_benchmarks` 保留标准输出中的四种采集模式 CSV，供 CI Smoke 做结构和基本数值校验；补充测量通过标准错误输出独立 CSV，避免改变现有 Smoke 解析协议。

补充维度包括：

- `counter_dedicated_scaling`：1/2/4/8/16/32 个线程，每线程独占一个普通槽 Producer；`counter_overflow_striped`：先占满 64 个普通槽，再让 1/2/4/8/16/32 个线程写轮转分配的 8 个 Overflow 分片；前 8 个写者各自独占分片，超过 8 个后才有分片内竞争。两组均在计时前完成注册，计时窗口不包含注册、线程创建、join 和静止快照；计时后校验操作总数及 Overflow 标志，避免把错误路径当成有效样本。
- `registration_per_producer`：1/4/16/64/65 个 Producer，计时只覆盖注册调用；65 个 Producer 用于显式触达共享溢出槽。
- `snapshot_weak` 与 `snapshot_quiescent`：在无并发写者条件下测量两种快照 API，分别报告 1/4/16/64/65 个 Producer 的成本。这里比较的是调用路径成本，不代表并发快照干扰写入的代价。
- 每组补充测量报告重复次数、中位数、MAD 和 CV。对象注册、快照循环的结果消费与计时边界应保持明确；所有结果均为当前 CI 机器/编译器环境下的观测值。

最近一次 CI 性能基准（run `51940437114`，Linux GCC，每组 5 次重复）中，`counter_overflow_striped` 在 1/2/4/8/16/32 个写者下的中位数分别为 1.65/1.01/0.90/1.24/2.95/3.62 ns/op；对应 CV 为 11.49%/1.63%/18.13%/9.75%/18.14%/29.75%。超过 8 个写者后发生分片内碰撞，开销上升；32 写者 CV 较高，结果只作回归线索，不作跨机器结论。相同 CI 的 Recorder 主路径（4 线程、7 次重复）中，disabled 为 0.63 ns/op（CV 19.51%）、counters_only 为 2.66 ns/op（CV 17.91%）、sample_1_64 为 3.09 ns/op（CV 16.73%）、sample_1_1 为 19.12 ns/op（CV 6.02%）。对象尺寸为 Recorder 101888 B、Producer 136 B、Stopwatch 16 B。上述结果来自单一 CI runner，波动较大；特别是主路径 CV 较高，不据此调整生产默认值。\n\n当前补充基准尚未覆盖硬件缓存未命中/缓存行迁移计数、动态分配次数或真实 RSS。不能将 Producer 数量扩展曲线解释为 CPU 核数扩展曲线，也不能仅凭这些数据判断 `ShardedCounterGroup` 的收益。

## 专用组件层

### PerformanceRecorder

`PerformanceRecorder` 是基于基础组件构建的性能测量模型，负责：

- Producer 预注册和每 Producer 采样序号；
- 采样策略与 eligible/sample 分母；
- 业务可映射的固定阶段 ID；
- 队列深度、在途数和最老等待年龄的观测模型；
- 阶段耗时统计和操作/字节/失败计数的聚合；
- 实时弱一致快照、静止快照、分位数可用性和溢出解释。

它不负责实现通用 Counter、Gauge、Histogram、Clock，也不启动后台线程或引入内部异步队列。

### Tracing

Tracing 用于需要 TraceContext、父子关系、Sink 分发和跨组件关联的场景。它不是默认的高频性能计数路径。由于当前 ScopedSpan 会持有字符串、shared_ptr 并在结束时分发 Sink，不应默认替代轻量阶段计时；应作为可选诊断能力。

## 现有组件复用边界

- MPSC Queue、ThreadPool 不进入 PerformanceRecorder 的采集热路径。把测量数据先排队会改变被测负载，并引入丢弃、背压和调度语义。
- SnapshotStore/RCU/Epoch 用于不可变对象发布或延迟回收，不等价于指标快照；只有确实需要发布动态配置或异步导出对象时才考虑使用。
- Tracing 与 Metrics 互补，不应把所有计数都实现成 Span。
- 基础 Histogram 若无法满足分片写入和固定指数桶的性能要求，应增强 Histogram 的通用能力，再由 PerformanceRecorder 组合使用；不能在专用层悄悄复制一份直方图实现。

## 验收门槛

每项基础组件增强必须独立验证：

1. 语义：并发安全、溢出策略、Reset 生命周期、弱一致快照边界。
2. 性能：单线程与多线程吞吐、线程数扩展、热路径分配数、缓存竞争。
3. 实用性：API 能否被日志、缓存、I/O、执行器和数据库等不同模块复用。
4. 低扰动：disabled、仅计数、采样 1/N、全量采样对照；报告样本数、中位数、MAD、CV，不以单次微基准或跨机器绝对阈值下结论。

## 当前状态

- 已实现：基础 `Counter`、`Gauge`、`Histogram` 的饱和溢出可观测行为；通用 `ShardedCounter`、`ShardedExponentialHistogram` 与 `SteadyStopwatch`；对应独立测试。
- 已实现：`PerformanceRecorder` 的六类累计计数、延迟直方图和 RAII 计时组合基础组件；专用层保留队列状态、阶段统计、采样策略和快照解释。
- 已验证（以最近一次 CI 对应提交为准）：Linux GCC、Linux Clang、Windows MSVC x64、ASan/UBSan、TSan、Clang-Tidy、Linux io_uring 专项、Performance recorder benchmark smoke，以及 Linux GCC/Clang 和 Windows MSVC x64 API Compatibility Gate 均通过。
- 当前已知取舍：六类 Counter 独立分片会增加常驻内存；尚无实测证据支持引入 `ShardedCounterGroup`，因此不以估算代替实测，也不引入未经验证的布局改造。
- 已验证：本轮线程扩展、注册和快照补充基准已在 CI run `51940437114` 实际运行；每个辅助维度 5 次重复，输出包含 median/MAD/CV，结构校验通过。Overflow 竞争数据见上文；硬件缓存事件、动态分配次数和真实 RSS 仍未测量。Smoke 不作为生产默认参数的依据。
- PR 保持 Draft；本文件状态随代码和 CI 证据更新，不将待测项目描述为已完成。
