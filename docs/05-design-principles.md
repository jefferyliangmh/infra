# 设计原则与代码规范

设计以真实变化边界为准，不以模式覆盖率为目标。

## 高内聚、低耦合

一个模块围绕单一且稳定的变化原因组织；模块间经小而稳定的公开契约协作。依赖图保持有向无环，低层模块不能反向依赖高层。只有跨项目通用机制进入 infra；DB/WAL/SST/MANIFEST/Compaction 等领域行为留在上层。

## 接口隔离（ISP）

- 接口只包含某一类调用方完成其职责所需的操作。
- 不把文件读写、目录同步、文件锁、异步提交、取消和完成通知塞入万能 I/O 接口。
- 只需要 ByteView 的调用方不应依赖 Buffer 的修改操作。
- 只需要任务执行的调用方不应依赖缓存、日志或平台细节。
- 组合接口由上层按需组合，底层接口保持窄小。

## 依赖倒置（DIP）

仅在存在平台差异、外部资源或策略替换需求时定义抽象。纯算法/纯值类型不为 DIP 而虚拟化。编译期策略优先使用 concepts、templates、value types 和 callable；运行时多态只用于真实运行时替换边界。

## 单一职责与内聚

Error/Result 表达错误；ByteView 表达借用视图；Buffer 负责拥有字节；Arena 负责批量分配；ThreadPool 负责调度执行。Buffer 不承担 I/O、序列化或同步；ThreadPool 不隐含重试、限速、定时或业务错误策略。

## 生命周期与所有权

每个 public API 说明创建者、所有者、释放者、view/pointer 有效期、失效操作、关闭等待语义、回调并发/重入与析构前置条件。优先 RAII、值语义和 unique ownership；共享所有权只用于确有共享生命周期场景。借用 view 不暗示所有权。

## 并发契约

逐组件声明 Thread-safe、Concurrent-read、Thread-confined 或 Externally-synchronized；同时记录线性化点、阻塞点、背压、取消、关闭顺序、回调重入和锁序。不能仅以“内部有 mutex”宣称线程安全。

## 错误与异常

Result 表达可预期运行错误；异常用于构造失败或无法继续的路径。后台线程不能让异常逃出入口。不要静默吞掉 I/O、同步和资源回收错误，不以 abort 处理可恢复资源错误。错误路径也必须测试。

## 头文件与性能

头文件自包含、最小 include；public 与 detail 分离；禁止循环依赖、全局可变状态和隐式单例资源所有权。CMake targets 体现模块边界。先做基准测量再优化，不以裸指针或 lock-free 作为性能目标本身。记录吞吐、p50/p95/p99、内存和分配数据。

Strategy、Adapter、Factory、Observer、Pimpl、RAII、Object Pool 只在确有算法/平台/运行时替换或资源生命周期边界时采用，不为形式模式增加层次。
