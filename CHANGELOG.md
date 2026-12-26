# Changelog

All notable changes to this project are documented here. This project follows
Keep a Changelog conventions; release versions are derived from the CMake
project version and tagged as `vX.Y.Z`.

## [Unreleased]

### Changed

- `infra::infra` 只聚合 `infra::core_bundle` 与 `infra::io_bundle`，不再链接 `infra::native_async_io`。只要缓存、容器或同步 I/O 的下游不必准备 liburing。native 后端改为传播普通 include/lib 参数，安装配置不再对所有组件 `find_dependency(PkgConfig)`。
- `SnapshotStore::Publish` 改为 `atomic<shared_ptr>` CAS，不再使用写者互斥锁。旧值在返回前、且不持有锁时释放，析构函数可以重入 `Publish`。
- `SkipList` 读路径不再使用 `shared_mutex`。写者只在改链的短窗口内暂停读者；比较器异常不会发布半截节点，PMR 分配和 Key/Value 析构都在该窗口之外。
- `ShardedLRUCache` 改为侵入式 LRU 加链式桶，每个键在锁外哈希并只拷贝一次。`Insert` 返回带 `operator bool` 的 `CacheInsertResult`，失败时带 `Errc`。
- Bloom Filter 的位数组向上取 2 的幂，查询用掩码代替取模，并增加 `MightContainHash`。
- 令牌桶改为整数令牌加纳秒余数，避免 `double` 在高速率下丢字节。
- `EpochDomain` 的回收回调优先放入 4 个指针大小的内联缓冲；`Collect` 只遍历仍然注册的 participant，participant 析构或移动赋值时解除注册。
- Linux `ReadAtBatch` 把多次读放进同一次 `io_uring_submit`。每个请求仍用 `std::future` 取结果。io_uring 后端仍是一个翻译单元：ring、pending 表和提交锁是同一个类，按文件/socket/缓冲池硬拆会把这把锁拆散。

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
