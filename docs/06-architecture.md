# 模块架构与依赖边界

## 当前模块与依赖图

```text
Applications / domain adapters
  ├─ infra::observability
  ├─ infra::execution
  ├─ infra::cache / infra::containers / infra::filter
  ├─ infra::concurrency
  │    ├─ ThreadPool
  │    ├─ BoundedMpscQueue
  │    └─ SnapshotStore
  └─ infra::async_io
       ├─ infra::io (IReadableFile / IWritableFile)
       └─ infra::concurrency (ThreadPool)
            └─ infra::core (Error / Result / Buffer / ByteView)

infra::io
  └─ private platform backend: Linux POSIX / Windows native APIs
```

- core 仅依赖标准库，不依赖平台 backend。
- concurrency 依赖 core 和 Threads；MPSC、SnapshotStore 与 ThreadPool 不知道文件系统或领域任务类型。
- io 依赖 core 和 Threads，平台实现分别位于 Linux 与 Windows backend。
- async_io 是接口隔离的适配层，依赖窄文件句柄接口和 ThreadPool，不改变同步文件接口的既有契约。
- infra 是便捷聚合 target，包含已导出的模块 target；下游仍可只链接细分 target。

## MPSC

BoundedMpscQueue 使用固定容量 power-of-two sequence ring。producer 通过 enqueue ticket reservation，构造后 release-publish；单 consumer acquire-observe 后 move-out、destroy，再 release-recycle slot。队列满以 Errc::queue_full 表示。容量固定，不做隐式扩容；T 的构造/移动/析构约束确保 reservation 不会因异常留下永久空洞。

消费者不可越过尚未发布的队首 slot。调用方负责保证只有一个 consumer，并在析构前停止所有 producer/consumer。AtomicsAreLockFree() 只反映底层原子对象是否 lock-free，不代表整个算法满足 lock-free progress guarantee。若 producer 在预留 head slot 后停滞，单 consumer 必须等待该项 publication。算法不承诺 producer 公平性。

## Snapshot/RCU

SnapshotStore 只发布完整不可变版本。读者通过 atomic shared_ptr pin 一份状态，版本号与值不可拆分观察；writer mutex 序列化 version allocate + store。旧版本的最终析构由最后一个 snapshot owner 触发。

这是基于 shared ownership 的 RCU-style snapshot，不是 raw-pointer RCU domain。标准库实现可以在 atomic shared_ptr 内部使用锁；不承诺 hard real-time read path 或 grace-period latency。T 及其间接可达数据必须由发布者按不可变对象处理；shared_ptr 只保证生命周期，不会递归冻结对象图。

## Async I/O

AsyncIoService 在 bounded ThreadPool 上调度既有同步 IReadableFile / IWritableFile 操作。异步读分配并返回拥有型 Buffer；异步写/追加由 request 捕获 Buffer；请求持有 shared file handle，避免 caller 提前释放。

提交时队列满返回 queue_full；关闭后提交返回 closed。Cancel 只向排队工作发 stop request，worker 在执行文件操作前检查；进入文件操作后不尝试中断系统调用。Shutdown 采用 drain，完成所有已接受请求。此后端是线程池 offload，不代表 io_uring/IOCP native completion backend。

## 领域隔离

公共头文件不出现 MemTable、SuperVersion、WAL sequence、SSTable、MANIFEST tag 等业务概念。database/network/serial/Modbus 等仅通过消费侧 adapter 组合 infra。
