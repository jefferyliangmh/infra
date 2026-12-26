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
- `PerformanceRecorder` 已开始组合基础层：operations/bytes/failures 与 submitted/started/completed 使用 `ShardedCounter`；延迟分布使用 `ShardedExponentialHistogram`；RAII 延迟测量使用 `SteadyStopwatch`。专用层仍保留 queue gauge、stage slots、采样策略及快照解释，因为这些属于测量模型而非通用计数原语。

基础层后续审查项：

1. 评估固定指数桶 Histogram，避免每个样本进行通用边界二分查找。
2. 评估分片 Histogram/Counter 的通用实现，使多个 Producer 不争用同一组原子变量。
3. 评估可复用的单调计时器原语；计时器必须支持零采样成本路径。
4. 通过多线程吞吐、扩展性、饱和边界和快照一致性测试决定是否替换现有实现，不以 API 表面复用作为验收。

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

## 本轮状态

- 已完成：基础 Counter/Gauge/Histogram 溢出行为的修复；补充 Counter、Gauge 饱和边界测试。
- 待完成：将 PerformanceRecorder 的专用分片采集改为组合基础层分片指标原语；固定指数直方图和通用 Stopwatch 的设计、实现与基准；重新测量基础组件改进前后的扰动。
- 当前不宣称 PerformanceRecorder 已完成基础组件复用重构；在上述待完成项验证前，PR 继续保持 Draft。
