# 通用性能测量组件设计与验收

## 目标与边界

`infra::observability::PerformanceRecorder` 是与具体业务无关的 C++23 运行期性能观测原语。它不参与锁定、对象发布、队列正确性、事务提交、WAL 持久化或资源回收。业务状态与观测状态必须分离。

设计从 LSM-Tree `correctness/integrity-gate-20261213b` 的测量模型提取：生产者分片、eligible/sample 分母、固定指数直方图、饱和计数、弱一致快照、静止态分位数、队列深度/在途/最老年龄、阶段计时与测量扰动校准。数据库专有的 WAL、Flush、Compaction 阶段名不进入 infra API。

## API 与语义

- `RegisterProducer()`：必须在工作线程启动前调用。每个 Producer 句柄同一时刻只能由一个线程使用；句柄不得跨线程并发共享。
- `RecordOperation(bytes, success)`：记录请求数、字节数和失败数。每个 producer slot 单写者，使用 relaxed load/store，避免共享 RMW。
- `RecordSubmitted/Started/Completed`：任务生命周期累计计数；这些是观测值，不是任务同步协议。
- `RecordStageDuration(stage_id, ns)`：16 个固定阶段槽，分别汇总调用次数、累计耗时和最大耗时；阶段名称由业务侧维护，不在热路径存储字符串或动态分配。
- `SetQueueState(queued, in_flight, oldest_age_ns)`：覆盖当前瞬时状态。应给每个逻辑队列指定唯一 producer owner；多 owner 时快照会对各分片求和。
- `RecordLatency(ns)`：每次增加 eligible；按每个 Producer 独立序号采样。interval=0 不产生样本。
- `Measure()`：RAII 计时器。未命中采样时不读取时钟；命中时使用 `steady_clock`。
- 64 桶指数直方图：桶索引由 `bit_width(ns)` 决定；百分位返回桶上界，是近似区间的上界。
- `Snapshot()`：逐字段 relaxed 读取，必须视为 weakly consistent；不用于跨字段守恒断言。
- `SnapshotQuiescent()`：调用方必须先停止并 join 所有生产者。只有静止快照且桶计数与样本数匹配时，百分位才可用。

## 低扰动策略

1. 生产者槽在初始化阶段领取，热路径无锁、无分配；64 个独立缓存行槽减少伪共享。
2. 正常 slot 单写者饱和更新采用 relaxed load/store；超过 64 个 producer 时进入共享 CAS 溢出槽，并在快照显式标记。
3. interval=0 仅增加 eligible；RAII timer 不读取时钟。
4. 直方图为固定内存；快照/百分位计算只在观测端执行。
5. 采样序号按 producer slot 独立推进，使用比较/回绕而非热路径取模；实际采样比例必须使用 `samples / eligible`，不能把配置的 1/N 当成精确全局比例。
6. 计数饱和必须显式标记；Reset 与生产者并发不受支持。本版本不提供在线 Reset，测量窗口应创建新 recorder。

## 统计解释

- 阶段累计时间、并行任务累计时间不能直接相加成墙钟时间。
- `submitted/started/completed` 是不同观测时刻读取的弱一致累计值；短窗口中不保证等式成立。
- `queue_depth` 与 `in_flight` 是当前状态，不是累计量；`oldest_queue_age_ns` 是当前最老排队年龄。
- 两个弱一致快照的差分必须标记为弱一致窗口；若累计值回退，窗口无效，不应强制归零。
- 采样百分位不可用于弱一致快照；样本少、无采样机会、溢出或桶计数不匹配时应报告 unavailable。

## 测试与基准计划

单元测试覆盖精确计数、并发 producer、采样分母、interval=0、RAII 计时、百分位最近秩、队列状态、共享溢出槽与静止快照有效性。独立 benchmark 比较 disabled、counters-only、1/64、1/1 四种模式，记录多轮中位数、MAD、CV 和相对基线开销；基准不设置跨机器绝对阈值。

验收必须分别报告：
- 正确性：计数、桶总数、采样覆盖、队列状态与溢出语义。
- 实用性：真实并发工作负载、API 易用性、快照解释与可导出字段。
- 性能：吞吐、ns/op、不同线程数扩展性。
- 低扰动：与 disabled 配对比较，报告中位数/MAD/CV；不同机器和构建环境重新校准。

当前阶段不把任何未经 CI 和受控基准验证的性能数字写成结论。
