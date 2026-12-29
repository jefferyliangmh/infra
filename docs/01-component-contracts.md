# 首批组件接口与生命周期契约

本文是当前分支的初始契约，不是稳定 ABI 承诺。

## 全局规则

- 唯一标准 ISO C++23；CMake 强制标准模式，禁止衰减。
- 公共接口位于 include/infra，命名空间 infra。
- 普通运行错误使用 Result<T>（std::expected）；不以异常作普通控制流。
- 构造参数非法可抛 invalid_argument；标准容器分配异常遵循标准语义；组件自有 block 分配失败经 Result 返回。
- 不承诺跨编译器 C++ ABI。
- 公共头文件不得暴露 LSM 领域类型或磁盘格式概念。

## Error / Result

Error 含 Errc、诊断消息和可选 error_code；消息构造可能分配，错误路径不承诺零分配。Result<T> 使用 C++23 std::expected；Status 为 Result<void>。

## ByteView / Buffer

ByteView 和 MutableByteView 是借用视图，不拥有内存。所有者必须活得比视图长；不得跨越 Buffer 扩容、resize、clear、移动或析构。稳定存储上的并发只读可行，并发写入不受保护。Buffer 拥有字节，但自身不提供同步。

## Arena

Arena 是 thread-confined；Allocate/Create/Reset 不能并发调用。返回 span 在 Reset 或析构后立即失效。Arena 不调用对象析构；Create<T> 只允许 trivially destructible。对齐需为非零二次幂；尺寸溢出与 block OOM 返回错误。调用者不得跨 Arena 释放。

## ThreadPool

- FIFO、有界待执行队列；默认 worker 数为硬件并发数（至少 1），默认容量 1024。
- TrySubmit 不等待；队列满返回 queue_full 且任务未接受。
- Submit 在队列满时等待，可用 stop_token 取消提交等待；取消不影响已接受/执行任务。
- worker 在本池队列满时不得阻塞式递归 Submit，返回 would_deadlock。
- 首个启动关闭的调用决定模式：drain 执行已接受任务；cancel_pending 丢弃未开始任务。正在执行任务不被强制中断。
- 并发 Shutdown 串行化，重复调用幂等。
- 任务异常不逸出 worker；Failed 计数增加，handler 可能被多个 worker 并发调用，必须线程安全。handler 异常会被捕获。
- worker 不得调用本池 Shutdown；池不得在自身 worker 内析构。
- 析构前调用者必须停止生产者并确保没有其它线程仍调用对象方法。

## CallbackPool

- 动态、可伸缩的回调执行池，把用户回调在调用方线程之外执行，并按"逻辑所有者"粒度做逐调用超时观测。默认保留 target_workers（2）条回调线程。唯一空闲线程取走一条回调时，若队列里还有回调，就在执行它之前于 max_workers（64）以内补线程；空闲多余线程回缩到 target。
- Submit 不等待：成功时消费（移动）callback；失败时不消费 callback、不保留 owner。失败码区分 queue_full / closed / out_of_memory，空回调返回 invalid_argument。tag 原样交给 validate，供调用方判定调用是否过期。
- 每次调用都带 started/finished/released 三态观测。调用方周期性 Poll 时，池对每个真正执行过的调用恰好分类一次：按回调自己的完成时刻，timeout 内结束记为 healthy，超时后仍在运行或结束晚于 timeout 记为 slow，通过 Hooks 上报。Poll 来晚不会把已经按时结束的调用改成 slow。validate 拒绝或抛出的调用记为已跳过，不报 healthy/slow。timeout 为 0 时不判超时。NextWake 给出最早的未完成调用可能超时的时刻。
- validate 在回调线程执行、执行前调用，返回 false 跳过这次过期调用；on_healthy / on_slow 在 Poll 线程执行；on_activity 在工作线程执行。钩子必须线程安全，不得销毁所属 CallbackPool。钩子异常只计入 FailureCount。owner 是不透明句柄，池只持有并原样回传，绝不解引用。空闲回调对象链在并发 Submit 下由独立互斥量保护。
- 回调抛出的异常只增加 FailureCount 并交给 error_handler，其它回调继续。error_handler 可能从回调线程或 Poll 线程进入，必须线程安全；其自身异常被吞掉。
- Shutdown 汇合已返回的工作线程、在宽限期内分离仍阻塞的线程；析构只分离不汇合，避免在回调线程上析构 joinable 的 std::thread 导致 terminate。阻塞回调不会被强杀。
- Submit 可并发；Poll / Shutdown 由单一线程调用。不承诺硬实时、wait-free。

## TimingWheel

- 线程限定。四层、每层 256 槽的分层时间轮；默认 tick 100 微秒，短于 1 微秒的 tick 在构造时抛出 `invalid_argument`。
- `ArmAt` / `ArmAfter` 只登记，不在调用里执行回调。`delay == 0` 或已经落在当前 tick 内的截止时间，在下一次 `AdvanceTo` 到期，即使逻辑时间没有向前走。
- 回调只在 `AdvanceTo` 的调用线程里执行，顺序是截止 tick，同一 tick 内保持登记顺序。回调可以再登记或取消，也可以嵌套 `AdvanceTo`；不得销毁时间轮。
- 回调抛出的异常不打断后续定时器。`FailureCount` 增加，可选 `error_handler` 在同一线程被调用；handler 自己的异常被吞掉。
- 同一轮零延迟再登记最多链式执行 1024 轮。达到上限后逻辑时间停在当前 tick，已经请求过的目标会被记住；后续 `AdvanceTo`（包括同一个或更早的时间）先跑完剩余到期项，再补走到该目标，不会提前触发更晚的定时器。
- 取消走侵入式空闲链，不再分配。溢出表在分配失败时改为当前 tick 到期，不把定时器从轮上丢掉。重分桶和溢出表下沉都先准备快照，分配失败时不摘链。`AdvanceTo` 因此可能抛出 `bad_alloc`，但不会把轮留在“正在推进”的状态；再次调用会从同一 tick 继续。`Options::on_allocate` 仅用于注入这种失败，生产环境保持为空。
- 超过 2^32 个 tick 的截止时间进入有序溢出表，靠近视界时再落入轮内。销毁时间轮会使尚未到期的定时器失效，之后的 `Arm` 返回 `closed`。
- 不承诺硬实时、跨线程调用，也不承诺比一个 tick 更细的到期粒度。

## TimerService

- 一个驱动线程独占一个 `TimingWheel`，其它线程用有界 MPSC 命令登记和取消，默认队列容量 4096，容量必须是不小于 2 的 2 的幂。用户回调不在驱动线程上执行。回调线程数默认 2，某条回调堵住时会在 `max_callback_threads`（默认 64）以内再补线程，其它定时器继续触发。取消等待共用服务上的一把条件变量，不给每个定时器各配一把。没有线程等在取消上时，登记只发布序号。到期回调对象复用，不按次分配。
- `callback_timeout`（默认 1 秒）内没有返回记一次无响应。同一条定时器连续达到 `max_slow_callbacks`（默认 3）次后取消登记，句柄进入隔离；之后 `Arm` 返回 `cancelled`，`Cancel` 清除隔离后才能再次登记。超时设为 0 则只隔离、不回收。
- 永远不返回的回调无法安全地杀掉。关闭时最多再等一个 `callback_timeout`（超时为 0 时等 50ms）。已经返回的回调线程由驱动线程汇合；仍未返回的分离，服务本身仍能停下来。回调线程不会析构 joinable 的 `std::thread`。
- `ArmAfter` 的起点是 `steady_clock::now()`，不是驱动线程可能正在追赶的逻辑时间。命令队列满返回 `queue_full`，这次新回调不运行，已经成功入队的上一次登记仍然触发。回调线程队列满时，已经到期的回调留在驱动侧等待空位，不在驱动线程执行，也不丢掉；关闭时这些尚未开始的回调被丢弃。时间轮分配失败时，这次回调改为尽快投递，而不是消失。
- 驱动线程吞掉轮和时间轮以外的异常并继续跑。关闭路径即使中途失败也会发布停止并唤醒正在等待取消的线程。构造阶段创建时间轮或回调线程失败会把异常交给 `TimerService` 的构造函数，而不是让构造函数永久等待。
- 非回调、非驱动线程的 `Cancel` 和定时器析构会等待驱动线程确认这次取消。已经开始的回调不会被打断，也不会被这次取消掐断。
- 驱动线程上的登记和取消直接操作时间轮。回调线程上的登记和取消走命令队列。在回调或驱动线程里调用 `Shutdown` 返回 `would_deadlock`，并且不会开始停止。
- 回调异常只增加 `FailureCount` 并可选地交给构造时的 handler。handler 可能在驱动线程或回调线程上运行，必须线程安全；handler 自己的异常被吞掉。
- 析构会请求停止并汇合驱动线程。不要在回调里析构服务。重复 `Shutdown` 是幂等的。
- 不承诺硬实时、wait-free，也不为每个定时器分配线程或 timerfd。

## 未承诺

无 future/task result、优先级定时器、work-stealing、亲和性、动态扩缩容、硬实时、lock-free/wait-free 或强制中断运行任务。
