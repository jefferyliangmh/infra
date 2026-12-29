# CallbackPool：动态回调工作池

## 定位

`infra::concurrency::CallbackPool` 把"回调在调用方线程之外执行"这条数据平面从控制平面里拆出来，供需要"多路复用控制 + 并发执行回调 + 慢回调隔离"的组件复用。它最初从 `infra::time::TimerService` 的内联回调车道沉淀而来，但不再知道定时器、时间轮、槽位或纪元语义：所有者只是一个不透明句柄，池只持有并原样回传。

## 职责与不职责

池拥有：

- 工作线程生命周期：固定保留 `target_workers`。唯一空闲线程一次取走回调时，若队列里还有回调，就在执行这条回调之前于 `max_workers` 以内补线程。只在 `Submit` 当时看 `idle` 不够：两条回调可以在线程仍处于等待时一起入队。空闲多余线程回缩到 `target`。
- 有界 FIFO 回调队列与回调对象复用：满载反复触发不按次向堆申请。
- 每次调用的三态观测（started / finished / released）。`Poll` 只对真正开始执行的调用分类一次：用回调自己的完成时刻判断，timeout 内结束的记为 healthy，结束时刻晚于 timeout、或到了 timeout 仍在运行的记为 slow。观察晚了不能把已经按时结束的调用改成 slow。`validate` 返回 false 或抛出的调用记为已跳过，不报 healthy、也不报 slow。timeout 为 0 时不判超时。
- 安全关闭：汇合已返回的线程、分离仍阻塞的线程，绝不因析构自己的 joinable 句柄而 `terminate`。

池不拥有：

- "所有者"是什么、什么算过期（`validate` 由调用方给出）、什么算"慢到该隔离"（`on_slow` 由调用方实施策略）。
- 队列满时的重试策略（`Submit` 只报告 `queue_full`，回调不被消费，由调用方决定是否稍后重试）。

## 接口

- `Options`：`target_workers` / `max_workers` / `queue_capacity` / `timeout` / `error_handler`。`timeout` 为 0 时只隔离、不判超时。
- `Hooks`：`owner`（`std::weak_ptr<void>`）是所有者保活令牌，池在启动每条工作线程时 lock 一次并捕进线程，使其它钩子以裸指针捕获的所有者在回调执行期间保持存活，同时不产生引用环；`validate(void* owner, std::uint64_t tag)` 在回调线程执行、返回 false 跳过过期调用且不计入 healthy/slow；`on_healthy(void*)` / `on_slow(void*)` 在 Poll 线程执行、每个真正执行过的调用至多一次；`on_activity()` 在工作线程执行，提示调用方尽快 Poll。全部可选，必须线程安全。`validate`、`on_healthy`、`on_slow` 抛出只计入 `FailureCount`，不终止工作线程，也不丢掉同一次 `Poll` 里其余调用的分类。
- `Submit(Owner, tag, Callback&)`：非阻塞。成功时移动 callback；失败时不消费 callback、不保留 owner，返回 `queue_full` / `closed` / `out_of_memory`，空回调返回 `invalid_argument`。
- `Poll(now)`：推进超时观测并回收对象，顺带在缺线程时补一条。`NextWake(now)` 返回最早的未完成调用可能超时的时刻，或 `now`（有待回收的已完成调用）。
- `Shutdown()`：优雅停止，可重复调用。`InCallback()`：当前线程是否正在执行本池的回调。
- 观测：`Queued` / `Inflight` / `WorkerCount` / `FailureCount`，均为近似值。

## 生命周期与线程安全

- `Submit` 可并发；`Poll` / `Shutdown` 由单一线程调用。
- 回调在各自工作线程上并发执行，调用方自己同步共享状态。回调异常只计入 `FailureCount` 并交给 `error_handler`，其它回调继续；`error_handler` 可能从回调线程或 Poll 线程进入，必须线程安全，其自身异常被吞掉。
- 一条永远不返回的回调会占住一条线程直到进程退出或它自己返回；达到 `max_workers` 后新回调只排队，不再无限补线程。关闭时最多再等一个 `timeout`（为 0 时等 50ms），已返回的线程被汇合、仍未返回的被分离。

## 不承诺

无硬实时、无 wait-free、无强杀阻塞回调。`Queued` / `Inflight` / `WorkerCount` 是诊断观测值，不可用于同步判断。
