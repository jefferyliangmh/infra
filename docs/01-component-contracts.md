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

Arena 是 thread-confined；Allocate/Create/Rewind/Reset 不能并发调用。返回 span 在 Rewind、Reset 或析构后立即失效。Rewind 保留已申请的块并把游标归零；Reset 将块归还系统。BytesUsed 统计已提交字节（含对齐填充），BytesReserved 统计向系统申请的容量。当前块放不下时，Allocate 会复用其他块里已经保留的剩余空间，再申请新块。Arena 不调用对象析构；Create<T> 只允许 trivially destructible。对齐需为非零二次幂；尺寸溢出与 block OOM 返回错误。调用者不得跨 Arena 释放。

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

## 未承诺

无 future/task result、定时器、优先级、work-stealing、亲和性、动态扩缩容、硬实时、lock-free/wait-free 或强制中断运行任务。
