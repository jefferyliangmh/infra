# P8 — Native Async I/O 与 Epoch/QSBR

## 目标

P8 在保留 P7 portable AsyncIoService 的同时，增加真正的内核 completion backend，并增加显式注册的 epoch-based reclamation / QSBR 域。平台范围限定 Linux 与 Windows，C++23。

## Native async API

Public header: infra/io/native_async_io_service.hpp; exported target: infra::native_async_io.

- Linux backend 使用 liburing/io_uring submission queue entries 与 completion queue entries。支持异步 ReadAt、WriteAt、Append、Flush completion 和 fsync。
- Windows backend 使用以 FILE_FLAG_OVERLAPPED 打开的文件句柄，将句柄关联到 IOCP，使用 ReadFile/WriteFile + OVERLAPPED 与 GetQueuedCompletionStatus；取消使用 CancelIoEx。
- NativeAsyncFile 由 service 打开并绑定唯一 backend；跨 service 提交被拒绝。
- 读取返回拥有型 Buffer；写请求捕获 Buffer；每个 pending operation 持有 shared file state。内核仍有机会访问的 buffer、OVERLAPPED、文件状态，直到原始 read/write 的终态 CQE / IOCP completion 才释放。
- Cancel 是 best effort。io_uring cancel SQE 的 CQE 不是原始 I/O 的终态；只有原始 operation CQE 才归还 buffer。CancelIoEx 同样只发出取消请求，仍必须等待 GetQueuedCompletionStatus 返回原 operation 的 OVERLAPPED。
- 提交队列有上限；满时返回 Errc::queue_full。Shutdown 拒绝新提交并 drain 全部已接受请求，再停止 completion dispatcher/workers。
- WriteAt 返回该内核操作实际写入的字节数，短写由调用方按 offset + count 继续。Append 在成功提交时预留完整 Buffer 长度的尾部区间，并在单个请求内部继续提交剩余段，直到整个 Buffer 写完或返回错误。同一 NativeAsyncFile 的 Append 仅在分配偏移与提交 request 的期间串行化；完成可以乱序，但预留范围互不重叠。
- 成功提交后的 Append reservation 不因取消或失败而回滚。若请求未写入全部内容，后续 Append 仍从预留区间之后开始，因此文件中可能留下空洞；错误时已写入的前缀仍会保留。调用方不得假设 native async append log 是无空洞的紧凑记录序列，应使用长度/校验 framing 并在恢复时验证记录边界。
- 不同 ReadAt/WriteAt/Sync 请求不保证顺序；写后 Sync 必须先等待相关写请求完成。
- Flush 为直接内核 I/O 场景下的 no-op completion；Sync 通过 io_uring fsync CQE 或 IOCP completion worker 上的 FlushFileBuffers 提供耐久性请求。Sync 一旦提交即不可取消；Cancel() 不会中断 durability 操作，必须等待原始完成结果。

## Build / dependencies

- Linux 配置要求 liburing-dev 2.5 或更新版本与 pkg-config。构建 infra 时用 pkg-config 找到 liburing，但安装后的 `infra::native_async_io` 只传播普通的头文件和库链接参数，`find_package(infra)` 不再为所有组件强制 `find_dependency(PkgConfig)`。`infra::infra` 也不再链接 native 后端。
- Windows 使用系统 Win32 API，不引入额外第三方 runtime dependency。
- 所有 Linux CI、API compatibility、release、soak、fuzz、benchmark job 在 CMake configure 前安装 liburing-dev/pkg-config。
- Native async tests 在 Linux host 不允许把真正的 backend test 静默转成通过；若运行环境禁用 io_uring，测试输出显式 SKIP。另有专门 Linux job 采用 required 模式验证原生 io_uring 环境；若 hosted runner 的内核/安全策略阻止 io_uring，会明确失败而不是记为 backend PASS。

## EpochDomain / QSBR

Public header: infra/concurrency/epoch_domain.hpp; exported target: infra::concurrency.

- 每个 reader thread 显式 RegisterParticipant，participant thread-affine，不得共享给多个线程。
- Enter() 返回嵌套 RAII EpochGuard；只有最外层 guard 离开才宣布 quiescent。
- 发布/删除 pointer 的调用方负责使用 release/acq_rel 原子操作；读者必须先 Enter 再 acquire-load/dereference。
- Retire(noexcept disposer) 标记当前 global epoch 并推进 epoch。Collect 只有在所有 active participant 均比 retired epoch 更新或 quiescent 后才执行 disposer。
- Dispose callback 在 domain state mutex 外执行；回收回调要求 noexcept。
- Synchronize() 建立 grace-period barrier；SynchronizeFor(timeout) 超时返回 Errc::busy。调用线程若自身仍位于读侧临界区，返回 Errc::would_deadlock。
- 退出 participant 需先释放所有 guard；析构时仍 active 属于程序错误并终止。
- 当前实现是 mutex-backed retire/collect 与原子读侧公告，不承诺 lock-free reclamation，也不承诺墙钟时间上有界的 grace period。若某线程长期不离开 guard，回收会延迟。
- Domain 必须在受保护数据与 participant 使用期内保持存活；participant 可持有内部状态，令延迟回收在 domain wrapper 析构后仍然安全，但应用仍应显式 Synchronize 并结束所有读者后销毁 domain 关联数据。

## Tests and performance

- infra_epoch_domain_tests: nested guard, outermost quiescence, synchronize waits, timeout, self-deadlock detection, thread affinity, concurrent pointer swap/read/retire and exact reclamation.
- infra_native_async_io_tests: native backend option validation, open, asynchronous read/write/append/flush/sync, EOF/invalid range/access checks, cross-service rejection, cancellation race, in-flight accounting and drain shutdown.
- Linux integration test reports SKIP only when io_uring genuinely unavailable; a required io_uring workflow job runs in an environment configured to require kernel support.
- Soak adds multi-reader/retire/reclaim epoch pressure. Benchmark measures epoch guard and retire/collect throughput next to MPSC and SnapshotStore. No cross-machine absolute threshold.

## P9 advanced native I/O capabilities

The P9 layer extends the existing native backend without changing the P7 portable blocking-I/O offload API.

- Linux may opt in to a fixed-size registered-buffer pool and sparse fixed-file table. Each request leases a registered buffer slot only while the original kernel operation is pending. READ_FIXED/WRITE_FIXED and IOSQE_FIXED_FILE are used only when a lease/slot is available; requests that do not fit retain ordinary owning-buffer/fd submission.
- Registered buffer configuration is bounded: 4,096 slots maximum, 16 MiB per slot maximum and 256 MiB total pinned memory maximum. The actual kernel may impose a lower RLIMIT_MEMLOCK or registration limit; startup then returns the native registration error and tears down all partially registered resources.
- SQPOLL is a separate opt-in ring setup mode. It is not enabled by default and is never silently downgraded. If the kernel/permissions do not permit SQPOLL, service creation returns not_supported or permission_denied. Kernels that do not advertise SQPOLL non-fixed support require the configured fixed-file table.
- Multishot receive is Linux stream-socket only. It uses a provided-buffer ring and a bounded power-of-two pool. Each CQE is copied into an owned Buffer before the provided slot is made available to the kernel again. The single-consumer Next() call returns queued messages; a slot is recycled only after Next() has transferred ownership. Cancellation and shutdown wait for the original multishot terminal CQE before freeing the ring.
- SEND_ZC is Linux SOCK_STREAM only. The request keeps the payload alive after the data CQE when IORING_CQE_F_MORE is set and completes only after the IORING_CQE_F_NOTIF notification proves the kernel no longer references that payload. The kernel may fall back to copying for small or otherwise ineligible sends; this API does not promise that every call avoids a copy.
- Windows completion workers use GetQueuedCompletionStatusEx with a configurable batch size in [1, 1024]. Each worker owns a preallocated OVERLAPPED_ENTRY array; operation completion, Append continuation and in-flight accounting are processed for every packet returned by the batch call. Windows does not expose the Linux socket multishot or SEND_ZC APIs.
- The API reports unsupported features rather than substituting a semantically different operation. Feature-specific tests report an explicit SKIP when the host does not provide an optional capability; the dedicated native Linux job uses required mode for registered resources, multishot and SEND_ZC. SQPOLL remains a host-permission dependent opt-in and its test reports an explicit skip if unavailable.

Fixed-buffer, fixed-file, multishot, zero-copy and IOCP batching remain experimental 0.x features. Direct I/O, registered-buffer selection policy beyond the bounded pool, SQPOLL CPU affinity, multishot send, and IOCP batching autotuning remain outside this phase.
