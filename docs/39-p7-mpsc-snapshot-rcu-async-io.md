# P7 — MPSC、Snapshot/RCU 与 Async I/O

## 目标与依赖

本阶段在既有 C++23、Linux/Windows 约束下交付三个可组合的通用机制。MPSC 和 SnapshotStore 位于 infra::concurrency；AsyncIoService 位于 infra::io 的独立 infra::async_io target。Async I/O 依赖既有同步文件接口和 ThreadPool，不改变 IReadableFile/IWritableFile 的既有契约。

## 1. BoundedMpscQueue

Public header: infra/concurrency/mpsc_queue.hpp

- 固定容量 ring，容量必须为 2 的幂且至少为 2；不分配单项节点，不在运行中扩容。
- 多 producer 通过单调 ticket 与 per-cell sequence reservation；单 consumer 只读取 dequeue head。
- Producer 构造完成后 release-publish；consumer acquire-read 后 move-out、destroy，再 release-recycle slot。
- 队列满立即返回 Errc::queue_full。满队列失败不会移动传入值。
- 要求 T 不抛异常移动构造及析构；TryEmplace 的参数构造也必须 noexcept，避免 reservation 后留下不可发布的空洞。
- 不同 producer 的观察顺序由 reservation ticket 决定；同一个 producer 的 program order 保持。若更早 ticket 的 producer 延迟 publication，consumer 不越过它。
- 单 consumer 是调用方必须遵守的拓扑约束；析构前必须停止并 join 所有参与线程。
- AtomicsAreLockFree() 只报告底层原子对象的实现属性，不代表整个队列满足形式化 lock-free progress guarantee。producer 若停在 head reservation 后，consumer 必须等待该项 publication；不承诺 producer 公平性。

## 2. SnapshotStore / RCU-style snapshot

Public header: infra/concurrency/snapshot_store.hpp

- SnapshotStore<T> 只存储不可变的完整快照版本；Read() acquire-load 并返回拥有 shared reference 的 Snapshot<T>。
- Snapshot 把 version 和 value 绑定在同一状态对象上；旧版本在最后一个 reader pin 释放后回收。
- 多写者由 writer mutex 序列化版本分配与 publish，不丢失版本；Publish 返回新的单调 version。
- 若新状态分配/构造失败，当前已发布状态不变。
- Read 不获取应用级 writer mutex；但 C++ atomic<shared_ptr> 不保证底层 lock-free，引用计数也有成本。T 的顶层 const 不会自动冻结其指针所指对象；调用方必须保证发布值及可达对象图在 snapshot 生命周期内不可变。
- 此接口不暴露 raw pointer，不实现 QSBR/epoch/hazard pointer grace period，也不承诺硬实时回收延迟。

## 3. AsyncIoService

Public header: infra/io/async_io_service.hpp；exported target: infra::async_io.

- ReadAt(shared_ptr<const IReadableFile>, offset, length) 返回 AsyncIoRequest<Buffer>；Buffer 由完成结果拥有，不能借用调用方临时存储。
- WriteAt/Append 捕获拥有型 Buffer；请求持有 shared file handle，文件对象不会在任务完成前析构。
- Flush 和 Sync 通过同一个 bounded worker pool 调度，底层文件对象仍遵循 IWritableFile 的串行化契约。不同请求之间不保证完成/系统调用顺序；需要写后 Flush/Sync 语义时，调用方应先等待写请求完成，再提交 Flush/Sync。
- 请求以 future 返回 Result<T>；文件错误与 worker 捕获的异常都传回调用方，不从 worker thread 泄漏异常。
- 队列满返回 Errc::queue_full；服务关闭后新提交返回 Errc::closed。
- Cancel 发出 stop request；worker 在 dispatch 前检查一次。检查通过即视为提交执行，随后不能中断底层同步系统调用。取消请求在 worker 检查前后竞争时，以该次检查结果为准。取消的任务仍占用队列位置，直到 worker 将它取出并完成取消结果。丢弃 AsyncIoRequest 不会取消已接受的任务；service Shutdown/析构仍会 drain。
- Shutdown 采用 drain，所有已接受任务完成后返回。析构也由 ThreadPool drain。
- P7 当前实现是 blocking-I/O offload；不使用 Linux io_uring、Windows IOCP 或专用 kernel completion queue。P8 在独立的 infra::native_async_io target 中提供原生内核完成后端，见 docs/40-p8-native-async-io-epoch-qsbr.md。

## 4. 测试与性能

- MPSC tests: power-of-two/capacity validation、full/reuse、保留 rvalue on full、unpublished earlier reservation cannot be skipped、4 producers/1 consumer 共 80,000 项无丢失/重复且每 producer FIFO。
- Snapshot tests: old snapshot pin survives replacement、last-pin release reclaims old state、并发读者观察 version/value consistency、4 writers 发布唯一完整版本序列。
- Async tests: owned read/write/append buffers、Flush/Sync、I/O error propagation、null handle validation、queue-full backpressure、queued cancellation、in-flight cancellation non-preemption、request-held file lifetime、drain shutdown and closed rejection；另以真实 NativeFileSystem 完成写/追加/同步/重开/异步读取集成。
- Soak: MPSC 多生产者压力和 SnapshotStore 多读/单写版本一致性；主 CI TSan 对新测试目标执行全量 CTest。
- Benchmark: MPSC 4-producer throughput、Snapshot publish/read throughput。数字仅记录 runner 与编译器环境，不作跨机器绝对性能门槛。

## 5. 验收边界

CI 编译与测试覆盖 Linux GCC x64、Linux Clang x64、Linux GCC ARM64、Windows MSVC x64、Windows MSVC ARM64；ASan/UBSan、TSan 和 Soak 保持 Linux GCC runner。独立 installed consumer/API manifest 验证 public headers 与导出 target。项目仍为 0.x，不承诺稳定 ABI。


## 6. P8 演进边界

P7 的 BoundedMpscQueue、SnapshotStore 与 portable AsyncIoService API 保持不变。P8 新增 Linux io_uring、Windows IOCP 和 EpochDomain/QSBR，不把 kernel-specific handle 或 completion packet 暴露到 P7 公共抽象。原生异步 service 有独立的 target 和文件句柄类型，详见 [P8 design and validation](40-p8-native-async-io-epoch-qsbr.md)。

EpochDomain 为显式注册 participant 的 epoch-based reclamation 域：读侧使用嵌套 RAII guard，写侧在 unlink 后 Retire，Collect 等待所有旧 epoch 读者 quiescent。它与 SnapshotStore 的 atomic shared_ptr lifetime pin 并存，不替换 P7 snapshot API。
