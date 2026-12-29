# 模块架构与依赖边界

## 当前模块与依赖图

Applications
- infra::observability / execution / cache / containers
- infra::concurrency：ThreadPool、BoundedMpscQueue、SnapshotStore、EpochDomain、EpochParticipant、EpochGuard
- infra::time：线程限定的四层分层时间轮
- infra::timer_service：单驱动线程推进时间轮，用户回调在可扩容的回调线程上执行，连续无响应的定时器会被取消并回收
- infra::io：Linux POSIX / Windows native file handles
- infra::async_io：portable ThreadPool offload facade
- infra::native_async_io：Linux liburing/io_uring SQE -> CQE dispatcher；Windows FILE_FLAG_OVERLAPPED / IOCP -> GQCS workers

## NativeAsyncIoService

Native async is a distinct target/API; the P7 ThreadPool offload service remains available.

- The backend owns a bounded pending-operation registry. Submission returns queue_full at the configured capacity and closed after shutdown begins.
- Linux SQEs hold shared operation state. CQE processing is the only path that releases the original read/write Buffer and file state. A cancel SQE produces its own CQE; it does not finish or reclaim the original request.
- Windows file handles are created with FILE_FLAG_OVERLAPPED and associated with one IOCP instance. Each OVERLAPPED object and Buffer stays owned by the pending registry until its completion packet is dequeued. CancelIoEx is advisory; the original operation completion is still consumed.
- WriteAt exposes a short completion byte count. Append internally continues partial kernel writes until its entire owned buffer is written or the operation fails. Append submissions on a single NativeAsyncFile serialize tail-offset reservation and submission only; the asynchronous writes may complete out of order while targeting disjoint ranges. Other requests are not globally ordered.
- Shutdown closes admission, waits for pending operations to complete, then stops CQ/IOCP workers and releases the backend.
- Sync is io_uring fsync on Linux and FlushFileBuffers dispatched from IOCP completion workers on Windows. Flush is an immediate completion because writes bypass an application buffer.

## EpochDomain

- Every reader thread registers its own EpochParticipant. It is thread-affine and not a shared cross-thread handle.
- Enter publishes a per-participant epoch then rechecks global epoch before the caller may load protected pointers. EpochGuard supports nesting; only the outermost exit marks the reader quiescent.
- Retire tags old pointers with a monotonically increasing epoch and advances global epoch. Collect checks all active participants and invokes eligible callbacks only after no older/equal reader remains.
- Synchronize publishes a grace-period marker. It waits for readers that were active before that marker, and returns would_deadlock if the calling thread itself still holds an epoch guard.
- Reclamation callbacks are noexcept and run outside the domain mutex. The retire/collect path is mutex-backed; no global lock-free or hard real-time claim is made.
- The application must unlink protected pointers with release/acq_rel ordering and must not dereference them before Enter. Domain participants and guards must not outlive their protected object lifecycle without a completed Synchronize.

## Platform/build dependencies

Linux backend uses liburing through pkg-config and exports the imported link dependency transitively for installed packages. Windows IOCP uses system Win32 APIs. The supported OS set stays strictly Linux and Windows.
