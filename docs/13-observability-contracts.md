# Observability 组件契约

## 1. 模块边界

- Logger 负责按严重级别过滤并向不可变 sink 列表分发文本事件。
- Sink 负责日志目的地（stderr、文件、回调）与该目的地的并发写语义。
- Metrics 提供低开销、relaxed 原子计数、瞬时 gauge 和固定边界 histogram。
- 不在本模块内建立业务指标注册表、标签系统、网络 exporter、采样器或后台上报线程；需要 Prometheus/OpenTelemetry 等集成时在 adapter 层实现。

## 2. Logger

### 级别与过滤
LogLevel 由低到高为 info、warning、error。Logger 的 minimum level 及运行期修改使用 relaxed atomic；被过滤消息不会触及 sink。

### Sink 组合
Logger 持有不可变的 shared_ptr sink 集合。每次 Log/Flush 依次访问 sink，不持有 logger-wide mutex。各 sink 必须定义自己的线程安全行为。

Logger 调用全部 sink，即使某个 sink 返回错误或抛出异常，也继续调用其余 sink；最后返回第一个失败。这样单一输出通道失效不会阻止其他通道收集事件。

### 消息生命周期
Log 接收 string_view，消息只保证在当前调用期间有效。Sink 不得保留该 view；若需异步排队，必须自行复制消息并管理其生命周期。

### 回调
CallbackLogSink 可由多个线程并发调用，回调必须线程安全。异常被捕获并转换成 Error，不得穿透后台线程入口。

### 文件输出
FileLogSink 使用追加模式、单实例 mutex、每条记录写完后 fflush。Flush 仅排空 C stdio 缓冲到 OS，不等价于 fsync/稳定存储。Open 失败显式返回 Error，不静默回退 stderr。日志文件析构时 best-effort flush/close。

### 重入
Logger 不持有全局分发锁调用用户回调。回调仍不应同步等待自己触发的递归日志链，以免产生递归或无限循环。

## 3. Metrics

### Counter
单调累加 unsigned 64-bit 计数器；Add/Increment/Value 使用 memory_order_relaxed。unsigned 溢出按模 2^64 回绕。Reset 只允许在没有并发写者的测量边界执行。

### Gauge
signed 64-bit 瞬时值，Set/Add/Value 使用 relaxed atomics。Gauge 不负责定义单位或保证多个 gauge 之间的一致快照。

### Histogram
构造时提供严格递增的 inclusive upper bounds。每个样本进入第一个 upper_bound >= sample 的桶；最后一桶为 +Inf overflow。桶计数为非累积值。Observe 在构造后不分配内存，多个线程可并发调用。

Snapshot 是观测快照；count、sum、桶计数分别 relaxed 读取，不承诺同一瞬间一致。sum/count 的 64-bit 无符号溢出按模回绕。Reset 要求停止并发 Observe 调用。

## 4. 线程安全摘要

| 组件 | 等级 | 备注 |
|---|---|---|
| Logger | Thread-safe | sink 列表不可变；level 为 atomic |
| StderrLogSink | Thread-safe | 所有实例共享进程内 stderr 输出锁 |
| FileLogSink | Thread-safe per instance | 写与 flush 使用实例 mutex |
| CallbackLogSink | Thread-safe dispatch | 回调可能并发，调用方须提供 thread-safe callback |
| Counter/Gauge | Thread-safe | relaxed atomic |
| Histogram::Observe/Snapshot | Thread-safe | 快照允许字段间轻微不一致 |
| Counter::Reset / Histogram::Reset | Quiescent-only | 重置时不能有并发写入/Observe |

## 5. 不在本批范围内

异步日志队列、日志轮转、结构化字段、格式化模板、注册表、标签、exporter、histogram 百分位估算、动态 bucket 调整、指标持久化不在当前交付。

## 集成回归补充

- FileLogSink 多线程并发 Write 必须保持记录边界完整，实例 mutex 负责序列化单条记录写入和 flush。
- Histogram::Observe 的并发回归在所有 producer join 后检查 count、sum 与 non-cumulative bucket counts；运行期间的 Snapshot 仍不承诺跨字段事务一致性。
