# P9 — Advanced io_uring and IOCP batching

## Scope and compatibility

P9 extends the P8 native completion backend. The portable P7 `infra::async_io` target and the existing regular-file `NativeAsyncIoService` methods keep their signatures and ownership rules. The public target remains `infra::native_async_io`; no new runtime dependency is introduced beyond the existing Linux liburing requirement.

The platform boundary is explicit:

- Linux: registered buffers, sparse fixed files, SQPOLL, stream-socket multishot receive, and `IORING_OP_SEND_ZC`.
- Windows: completion packet batching with `GetQueuedCompletionStatusEx`.
- Windows does not emulate Linux SEND_ZC or multishot semantics. Those socket APIs are only declared on Linux.

## Registered buffers

`NativeAsyncIoOptions::registered_buffer_count` and `registered_buffer_size` opt into a preallocated page-aligned buffer pool. The backend registers the pool once at ring initialization.

A request leases a slot only when it is a read/write request that fits the configured slot size and a slot is available. The Linux backend uses `IORING_OP_READ_FIXED` / `IORING_OP_WRITE_FIXED`; if the request is too large or the pool has no free slot, it uses the standard owned Buffer path. Write data is copied into the registered slot before submission. Read data is copied back into the request-owned Buffer only after the terminal CQE. Slot release happens under the backend admission/submit mutex after the CQE, never when the request object is dropped.

Configuration limits are deliberately bounded:

- at most 4,096 registered buffers;
- at most 16 MiB per buffer;
- at most 256 MiB total pinned buffer memory.

The host kernel and `RLIMIT_MEMLOCK` may impose stricter limits. A registration failure unwinds all partially allocated/registered resources and returns an error.

## Sparse fixed files

`registered_file_count` creates an io_uring sparse fixed-file table. Each opened regular file or adopted socket attempts to allocate an unused slot with `io_uring_register_files_update`. Requests with a slot use the slot index and `IOSQE_FIXED_FILE`; when no table is configured, ordinary descriptors are used. A full table returns `queue_full` rather than silently bypassing an explicitly configured registration policy.

The file/socket state owns the slot. Pending operations hold shared state, so a slot cannot be released while the kernel may still reference it. Destruction clears the sparse slot before closing the duplicated/opened descriptor. Failed slot removal is not reused, avoiding accidental redirection to an uncertain kernel reference.

## SQPOLL

`sqpoll=true` opts into `IORING_SETUP_SQPOLL`; `sqpoll_idle_ms` controls the kernel submission thread idle interval. It is not enabled by default and is not silently downgraded. If ring creation is denied or the kernel lacks the required mode, creation returns `not_supported` / `permission_denied`. If the kernel does not advertise `IORING_FEAT_SQPOLL_NONFIXED`, a fixed-file table must be configured so submissions can use registered file slots.

SQPOLL is host-permission dependent. The native integration test attempts a real I/O operation through the SQPOLL ring when the runner allows it and emits an explicit feature-specific SKIP when the host denies the mode. Other required native tests do not treat an unavailable SQPOLL mode as a successful SQPOLL execution.

## Multishot receive

The Linux-only API is:

- `AdoptSocket(uintptr_t)`: duplicates a valid socket descriptor; the caller retains ownership of the original descriptor.
- `ReceiveMultishot(socket, buffer_size, buffer_count)`: starts a stream-socket multishot receive using a provided-buffer ring.
- `NativeAsyncReadStream::Next()`: single-consumer blocking dequeue returning an owned `Buffer`, or an empty optional after clean close.
- `Cancel()`: requests cancellation; the original multishot terminal CQE remains authoritative.

The provided-buffer count must be a power of two in [2, 32,768], and total provided-buffer memory is bounded to 256 MiB. A CQE's buffer ID is copied into an owned Buffer. The corresponding provided slot is only returned to the ring after `Next()` transfers that Buffer to the caller; an unconsumed message is never overwritten by the kernel.

When a multishot SQE terminates without an error but includes a final message, the stream marks itself inactive before publishing the message. This ordering prevents a consumer from recycling the last buffer before the producer advertises that it can re-arm. `-ENOBUFS` similarly marks the stream inactive; consuming and recycling a queued buffer may re-arm it. On cancel/close/error, the original terminal CQE is consumed before the provided ring and buffers are released. Shutdown cancels active streams, drains their terminal CQEs, then unregisters pools.

## Zero-copy send

The Linux-only `SendZeroCopy(socket, Buffer)` API requires a stream socket. It submits `IORING_OP_SEND_ZC`. The request owns the payload until the data CQE and any later notification CQE have both been consumed:

- a data CQE with `IORING_CQE_F_MORE` means the kernel may still reference the payload;
- the later `IORING_CQE_F_NOTIF` is the release point;
- if the data CQE has no `F_MORE`, no later notification is expected and the payload can be released at that data CQE.

The result reports the number of bytes accepted by the send operation. A caller must handle a short result. Linux may use an internal copy for payloads or network paths that are not eligible for zero-copy; the API exposes the kernel operation and its lifetime contract, not a guarantee that every send bypasses copying.

For regular-file writes, a kernel `-ECANCELED` completion that was not requested through the public Cancel() callback is treated as a transient kernel completion anomaly: the backend retries the exact same file range at most twice while service admission remains open. Append retries only its not-yet-completed tail. Explicitly cancelled operations are never retried. After the retry bound, the original error is reported to the caller. Reusing the same offset and data makes a retry idempotent even if the kernel had performed partial progress before reporting cancellation.

## Windows IOCP batching

Windows completion workers use `GetQueuedCompletionStatusEx` with `completion_batch_size` in [1, 1,024]. Each worker owns a preallocated `OVERLAPPED_ENTRY` array, so completion batches do not allocate an array on the dequeue hot path.

Every returned entry is processed independently: ordinary read/write, append continuation, Sync dispatch, error translation, and shutdown stop packets all retain the same pending-registry and in-flight accounting as before. Stop packets co-batched by one worker are requeued so every completion worker exits exactly once. The existing per-operation OVERLAPPED and Buffer remain pinned until that entry is handled.

## Validation

The native integration test covers:

- registered fixed-file and registered-buffer read/write with payload comparison;
- configured SQPOLL creation and a real file write when the host permits it;
- stream-socket multishot receive of multiple messages, buffer recycling, cancellation and stream termination;
- TCP loopback SEND_ZC, verifying the peer receives the exact payload;
- concurrent file Append requests under configurable Windows completion batch size;
- resource-bound validation and Windows rejection of Linux-only options;
- full CTest, installed package consumer, API compatibility, sanitizer, soak, and the supported Linux x86_64 / Windows x64 release matrix.

The dedicated Linux native-I/O workflow runs `infra_native_async_io_tests --require-native`: registered file/buffer, multishot and SEND_ZC tests must execute successfully. SQPOLL is separately capability-gated because hosted runner privileges vary; its test logs an explicit SKIP if the host denies SQPOLL. Windows x64 runs the IOCP batching tests in the normal full suite and installed-consumer/release jobs.

## Deferred work

P9 does not add direct I/O, SQPOLL CPU affinity, multishot send, fixed-buffer selection heuristics, a general socket abstraction on Windows, or adaptive IOCP batch-size tuning. Those require workload profiling and separate API review.


## Sync cancellation contract

Sync is a non-cancellable durability operation on both platforms. Cancel() on a Sync request is a no-op; the Linux fsync CQE or Windows queued FlushFileBuffers work packet remains authoritative and is drained to completion.


## Completion-queue wait and shutdown wake

The Linux completion dispatcher uses the untimed `io_uring_wait_cqe()` API. It deliberately does not call `io_uring_wait_cqe_timeout()`: on kernels without `IORING_FEAT_EXT_ARG`, liburing implements the timeout helper by acquiring and submitting an internal timeout SQE. That helper mutates the submission queue and is not safe when SQ submission and CQ consumption are split across threads without shared synchronization. The backend keeps SQ submission serialized under its admission mutex while the dispatcher consumes the CQ independently.

Shutdown posts a reserved NOP SQE with `user_data == 0` under the same submission mutex. The dispatcher consumes this wake CQE, observes the stopping/drained state and exits. Normal operation IDs start at one, and cancellation CQEs use the high-bit namespace, so the wake identifier cannot collide with an operation or cancellation request. The wake SQE does not alter pending-operation accounting.


## P9 performance profiling

The dedicated `infra_native_async_io_benchmarks` executable measures the
features above without adding production API or runtime dependencies:

- Linux regular-file ReadAt/WriteAt compares ordinary submissions, registered
  buffers, fixed files, the combined mode, and SQPOLL with fixed files. Payloads
  are 4 KiB and 64 KiB; requests are pipelined at a bounded queue depth.
- Linux socket benchmarks compare ordinary TCP `send` with one SEND_ZC request
  over the same full payload, and ordinary `recv` with multishot receive over a
  local socket pair. Payload verification is outside the timed interval, while
  ownership, completion, buffer recycling and stream shutdown remain inside the
  measured operation.
- Windows runs the same regular-file workload for IOCP batch sizes 1, 8, 32,
  128 and 256, using the preallocated completion arrays in the backend.

The runner reports compiler, architecture, queue depth, Median, nearest-rank
P95, operations/sec, MiB/sec, checksum, and optional per-round raw CSV. File
payload construction is outside the timed interval; submission and completion
waits are included. Socket tests include a concurrent receiver so the sender
cannot benchmark an unbounded in-process buffer. All results are diagnostic:
CI checks matrix coverage, positive metrics, byte-for-byte correctness and raw
sample integrity, but deliberately imposes no cross-machine performance gate.
