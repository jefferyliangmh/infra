# Changelog

All notable changes to this project are documented here. This project follows
Keep a Changelog conventions; release versions are derived from the CMake
project version and tagged as `vX.Y.Z`.

## [Unreleased]

### Added

- 实现 `UdpEngine` 和 `DatagramSocket`。一个线程、最多 8 个未连接 IPv4 套接字。接收按批交付并保持数据报边界；发送失败带回调用方标记，且不关闭套接字。所属线程用一个 `steady_clock` 时刻作为下一次等待的超时。`Ipv4Address` 下沉到 `ipv4_address.hpp`，TCP 头继续导出原名。`ProcessHandleCount` 与 `SampleProcess` 下沉到 `process_probe.hpp`。`EnsureNetworkRuntime` 单独成翻译单元。不与 `TcpEngine` 共享完成环，也不调用 `TcpEngine` 或 `PeerSocket`。游戏可靠层，以及 1376.1、DLMS、DNP3、BACnet 这类采集规约，都不进库。契约见 `docs/52-infra-udp-requirements.md`。
- 阻塞 TCP 对端 `PeerSocket`。句柄、半关闭、复位和非阻塞轮询放在平台翻译单元里，由构建系统选择 `peer_socket_posix.cpp` 或 `peer_socket_windows.cpp`。公开头、功能测试、长时浸泡和基准不再出现 `SOCKET`、`closesocket` 或平台 `#ifdef`。平台没有的能力仍返回 `not_supported` 或 `permission_denied`。
- `TcpEngine` 的写超时和固定文件补全到和已有组件同一套契约。`write_timeout_ms` 默认 0；非 0 时，未送出的字节、在途发送或未完成的写半关闭若在这段时间内没有进展，连接以 `closed` 关闭。它和空闲超时共用同一只 `TimingWheel`，下一次到期仍然是 io_uring 或 IOCP 的等待超时。`fixed_file_accept` 同时覆盖主动连接：套接字装进固定文件表后才提交 connect，进程 fd 随即关闭，更新失败的槽不再复用。SQPOLL 在内核不接受非固定描述符时，把 eventfd、监听套接字和连接装进同一张表，而不是退回普通环。连接数、队列满、丢弃、异常以及收发字节改用 `observability::Counter` 和 `Gauge`。
- `TcpEngine` 稳定性测试覆盖并发回显、对端复位、立即断开、读回调异常后的继续服务、`queue_full` 不拿走缓冲、超过连接上限、拒绝连接、负载中 `Stop`，以及沉默连接超时而活跃连接保留。续测要求旁路复位不改其他连接的字节、在途发送被复位后仍能服务、背压之后按序排空、跨连接关闭、写半关闭后拒绝再写、以及 `Stop` 时关闭数等于接入数。结束后连接数为 0，进程描述符回到基线。长时浸泡在 `tests/soak/tcp_engine_soak.cpp`，不进入默认 ctest。
- Add `infra::net::TcpEngine`, a thread-confined kernel TCP runtime for Linux io_uring and Windows IOCP. One thread owns the ring or completion port, the connection slots, and the preallocated read buffers. Listen, connect, read, bounded write, and close run on that thread; `Stop` is the only cross-thread call. A write that would exceed the queued-buffer count or the unsent-byte cap returns `queue_full` and leaves the caller's `Buffer` untouched. The descriptor is closed only after an in-flight read or write has reached its original completion. The completion queue is large enough for every listener backlog, and shutdown flushes overflow completions before the ring is closed, so an accepted descriptor is not dropped. `ShutdownWrite` flushes queued bytes, shuts the write side, and keeps receiving; a later `Write` returns `closed` without taking the buffer. `provided_multishot_recv` is off by default; when set, Linux receives with a provided-buffer multishot and returns the slot after the read callback, while Windows `Create` returns `not_supported`. `idle_timeout_ms` is 0 by default; when set, a connection that receives no bytes for that long is closed on the engine thread. The deadline comes from an unmodified timing wheel and is the io_uring or IOCP wait timeout. `send_zero_copy` is off by default; when set, Linux submits `SEND_ZC` and keeps the buffer until the notification CQE when the data CQE has `IORING_CQE_F_MORE`, while Windows `Create` returns `not_supported`. `fixed_file_accept` and `sqpoll` are off by default. Fixed-file accept installs the accepted descriptor directly in the io_uring file table and does not fall back to a process descriptor; SQPOLL does not fall back to a normal ring. Either `Create` succeeds or it returns `not_supported` or `permission_denied`. Functional tests cover the request's practical, lifetime, and zero-allocation invariants, and `infra_tcp_engine_benchmarks` records a 21-round loopback matrix without an absolute throughput gate.
- Add a thread-confined 4x256 hierarchical timing wheel (`infra::time`) for high-fanout timers. Arm, cancel, and expiry are O(1) per occupied slot; empty time is skipped with per-level bitmaps instead of a per-timer heap or a thread per timeout. Resolution defaults to 100us and is never finer than 1us. Deadlines beyond 2^32 ticks spill into an ordered overflow list. Callbacks run synchronously on `AdvanceTo`, in deadline then registration order. This is not a hard-realtime facility.
- Add `infra::timer_service`: one driver thread owns the wheel and accepts arm/cancel commands from many producers through a bounded MPSC queue. User callbacks run on a separate callback lane, so a blocked callback does not stop the wheel or other timers. A timer that stays unresponsive for `max_slow_callbacks` consecutive timeouts is disarmed until `Cancel`. `Arm` returns `queue_full` instead of blocking. `Shutdown` from the driver or a callback returns `would_deadlock`. Cancelling from another thread waits until a not-yet-started callback has been dropped; a callback that has already started runs to completion.
- Add functional tests for cascade boundaries, overflow horizon, cancel/reschedule, callback re-arm, and a multiplexed service, plus `infra_timing_wheel_benchmarks` comparing the wheel with a binary heap. Benchmarks report throughput only and are not an absolute CI gate.
- Add `infra::concurrency::CallbackPool`, a dynamic, self-scaling callback worker pool with per-owner timeout accounting. It owns worker lifecycle (grow up to `max_workers` when a callback is stuck, shrink to `target_workers`), a bounded FIFO callback queue, per-invocation started/finished/released observation, and safe shutdown that joins returned workers and detaches still-blocked ones. Hooks report per-owner `validate`/`on_healthy`/`on_slow` and worker `on_activity`, keeping timer-specific policy out of the pool.

### Fixed

- Windows 上对端在 `AcceptEx` 完成前复位或关闭时，这次握手仍作为连接交付，再由接收结束关掉。先前直接丢掉预投递套接字，和 Linux 上 accept 成功后再看到 EOF 或复位不一致，并发复位时关闭回调会少掉。
- Count a timer in `Size()` before the overflow insert, not after. An allocation failure runs the error callback while the node is already on the due list; `Cancel` or `AdvanceTo` there used to drop a count that `Arm` then added back, so `Size()` stayed at 1 after the timer was gone.
- Drop a deferred timer from the driver's held list before releasing its slot. Destroying that timer on the driver thread, after the callback queue had refused it, freed the slot and the next `FlushHeld` read it (`heap-use-after-free` in `Find`).
- Keep a separate epoch participant per skip-list domain on each thread. One shared participant terminated the process when a comparator entered another list of the same type while the outer guard was still active.
- Do not leave a failed positioned async write's reservation on the append cursor. `Append` reservations stay put after submit; a `WriteAt` that finishes without a later reservation returns the cursor to the bytes actually committed. A zero-byte `EFBIG` at offset 4096 no longer makes the next append land at 4097.
- Classify a callback as slow from its own finish time, not from when `Poll` happens to run. A callback that returned inside the timeout was reported slow if the owner polled later, which cleared the wrong strike on `TimerService`.
- Do not hand out more token-bucket credit than `burst` when the rate is above 2^53. Counts were stored in `double`, so a full bucket granted `burst + 1` (and 103 extra tokens at `UINT64_MAX`) and `TryAcquire(burst + 1)` succeeded. Refill is integer nanoseconds; a leftover fraction of a byte is kept for the next refill.
- Spawn another callback worker when the only idle worker dequeues one callback and more remain queued, up to `max_workers`. Two callbacks can be queued while that worker is still inside its wait; previously it ran only the first, and the second stayed queued for as long as the first did not return.
- Do not count a skipped or `validate`-failed callback as healthy. `TimerService` clears its consecutive-slow count on healthy, so a cancelled invocation was wiping a strike that should still lead to quarantine. `validate`, `on_healthy`, and `on_slow` exceptions are now counted and isolated; a throwing `validate` no longer hits `std::terminate` from a `noexcept` worker. The callback-object freelist is guarded so concurrent `Submit` calls do not race on it.
- Bound the timer-service command drain so a sustained producer stream cannot starve the timing-wheel advance. Draining the queue without bound kept the driver thread from ever reaching `AdvanceTo`, so due timers never fired and the fault-storm stress test destroyed its producer threads unjoined (`std::terminate` under TSan). A full batch must not put the driver to sleep: commands past the batch would otherwise stay queued until an unrelated wake.
- Drop the skip-list epoch collector's ThreadSanitizer annotations, which over-stated a happens-before the grace period does not have and let TSan miss the use-after-free. TSan still cannot derive the grace period's happens-before from the seq_cst announced-epoch handshake, so that reclamation race is now covered by a targeted `tsan.supp` instead.
- Do not reclaim a skip-list node that is still reachable, and do not reclaim one the inserting thread can still link into a higher level. Helping-unlink no longer follows a marked node's own successor when the predecessor CAS fails: that walk can leave the live tower, treat a still-linked node as absent, and retire it. A reader that enters the next epoch then loads the node while `Collect` frees it (`infra_tsan_stress` under ASan). Unlink failure now restarts from the head of that level. Separately, the last publish and the deletion mark are a seq_cst Dekker pair so exactly one side unlinks after the last possible link and claims the single retirement. TSan missed the use-after-free because the epoch collector's annotations invent a happens-before the grace period does not have.
- Keep later timers behind a zero-delay rearm chain. After 1024 generations, `AdvanceTo` stops at the current tick, remembers the requested target, and a later call — even with the same or an earlier timestamp — finishes that chain before moving time forward.
- Do not drop a timer when the overflow list cannot allocate; it is scheduled at the current tick instead. Rebucketing collects pointers before unlinking, so a failed allocation leaves the wheel unchanged. Cancelling recycles nodes on an intrusive freelist and cannot throw out of a destructor.
- Isolate driver-thread failures in `TimerService`. Unexpected exceptions are counted and the loop continues; shutdown still publishes `stopped` and wakes threads waiting on cancel. A failed service startup reports the exception from the constructor instead of waiting forever. `queue_full` still discards only the new callback. Callbacks are stored in the command itself, without a per-arm heap allocation.
- Run timer callbacks off the driver thread. A stuck callback does not stop other timers; the service adds a replacement callback thread up to `max_callback_threads`. After `max_slow_callbacks` consecutive overruns of `callback_timeout`, that timer is disarmed and `Arm` returns `cancelled` until `Cancel`. Shutdown detaches a callback that still has not returned.
- Keep a due callback when the callback lane is full instead of dropping it. The driver retries the dispatch when a callback thread frees a slot, and still does not run the callback itself. `Shutdown` drops that not-yet-started callback.
- A timing-wheel snapshot allocation failure no longer leaves the wheel unable to advance. `AdvanceTo` may throw `bad_alloc`, then a later call continues from the same tick. `Options::on_allocate` is a null production hook for injecting that failure.
- Publish timer-service shutdown on the driver mutex before waking it. Setting the stop flag outside that mutex can drop the wakeup, so `Shutdown` waits forever.
- Join callback threads that have already returned, and detach only a callback that is still running. The `std::thread` handle is never destroyed on that callback's thread; doing so calls `std::terminate` on both libstdc++ and MSVC. ThreadSanitizer also terminates if that detached handle is destroyed immediately, so the handle is kept for the rest of the process only in TSan builds.

### Changed

- 不再单独跑 API Compatibility Gate。公开头清单、头文件自包含、API contract 和 installed consumer 仍由 `infra-ci` 的三个 Build 任务执行。分支规则也不再把那三个检查列为必需状态。
- Cut timer memory and per-fire allocation under a full load. Wheel sentinels are intrusive links, not callback objects, and `ArmAt(when, hook, arg)` stores a function pointer in the node. `TimerService` keeps one shared cancel wait instead of a condition variable per timer, a dense driver table instead of a node map, and a freelist of callback objects. A driver wakeup is notified once until that wake is consumed.
- Keep a callback thread that is still starting, or still recorded, at shutdown from being destroyed on itself. The driver detaches it; ThreadSanitizer keeps that detached handle for the rest of the process.
- Reuse `infra::concurrency::CallbackPool` for `TimerService` callback execution instead of an inline callback lane. The service supplies the timer-specific policy (stale-invocation validation and slow-strike quarantine) through the pool's hooks. `FailureCount` now uses `infra::observability::Counter` in both the wheel and the service.

## [0.1.0] - 2026-12-20

### Added

- Add the P10 final production-readiness review, including native async request ownership semantics and expanded compile-time API contract assertions.
- Add a native async-I/O performance matrix for Linux registered resources/SQPOLL/multishot/SEND_ZC and Windows IOCP completion batching, with percentile and raw-sample reporting.

- P2 core-component hardening for transactional cache updates, exception-safe prefix-block building, checked Bloom batches, and codec output-limit postconditions.

- P1 integration hardening for filesystem special-file rejection, concurrent logging/metrics, and queued RateLimiter cancellation.
- Linux x86_64 and Windows x64-only build, API compatibility, and release package matrix.

- Child-process termination and reopen tests for staged file replacement recovery.
- Explicit native async Append reservation semantics and cancellation-race coverage.
- Production readiness hardening plan and P0 release criteria.

- CMake configure, build, and test presets for GCC, Clang, sanitizers,
  benchmarks, and static analysis.
- Curated Clang-Tidy checks and a pull-request static-analysis job.
- PMR allocation-failure and I/O operation fault-injection regression tests.
- Cross-platform release packaging, installed-consumer validation, and SHA-256
  checksums on version tags.
- W3C Trace Context version 00 traceparent parsing and formatting without
  introducing an RNG or telemetry SDK dependency.
- Installed-package compatibility test for SameMajorVersion behavior.
- Composed Bloom Filter and SkipList read-path workload benchmarks with
  deterministic dataset sizes, hit-ratio matrix, and raw sample export.

### Changed

- Documented the runtime dependency inventory and the pre-1.0 release boundary.
- Clarified deprecation, source-compatibility, package-version, and ABI policies.

### Added

- Add model-based libFuzzer targets for SkipList, ShardedLRUCache, and Bloom Filter; extend the Fuzz workflow to cover all six targets.
- Add repeatable Cache contention/write, SkipList concurrent read/write, and Bloom Add/AddBatch build-throughput benchmarks with percentile statistics and raw sample export.
- Add official XXH64 reference vectors over block-boundary, unaligned, seeded, and large inputs; add structured PrefixBlock corruption tests and validation-cost benchmark.

### Fixed

- Serialize SkipList PMR allocation/deallocation across concurrent insert/erase/clear operations; add comparator exception-injection coverage for search and equivalence paths.
- Make ByteWriter field appends transactional and support self-referential byte spans; prevent a zero Bloom double-hash delta from repeating the same probe.
- Verify cache Hash/KeyEqual exception atomicity and concurrent same-key replacement/erase/Clear; exercise concurrent compression registration and shared-codec dispatch.
- Preserve existing cache entries when a staged insertion fails; make Clear reserve retirement storage before mutating shards.
- Prevent PrefixBlockBuilder from partially appending an entry when a buffer reservation fails; guard Bloom AddBatch capacity arithmetic.

- Prevent Linux OpenRead from blocking on FIFO paths before rejecting non-regular files; reject invalid WriteMode values consistently on POSIX and Windows.

- SkipList allocation-failure regression coverage verifies that a failed node
  allocation does not publish a partial entry.
