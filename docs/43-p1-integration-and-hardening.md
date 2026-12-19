# P1 — Filesystem, Observability, and RateLimiter integration hardening

## Scope

P1 consists of three component deliveries already present in the integration branch:

- P1a: interface-segregated native filesystem (IFileAccess, IReadableFile, IWritableFile, IFileOperations, IDirectoryAccess, IFileLockProvider).
- P1b: Logger sinks and Metrics (Counter, Gauge, fixed-bucket Histogram).
- P1c: BasicTokenBucket and thread-safe FIFO RateLimiter.

This document records the integrated audit and regression hardening on top of those implementations. It does not duplicate or replace historical per-batch records in docs/11, docs/12, docs/14, docs/15, docs/17 and docs/18.

## Implemented hardening

### Filesystem

- Linux OpenRead uses nonblocking open before regular-file validation. A FIFO without a writer can no longer block the caller in open(); non-regular paths return Errc::invalid_argument.
- POSIX and Windows OpenWrite validate WriteMode before touching the target path. Unknown enum values return Errc::invalid_argument.
- Tests verify reader length snapshots after a separate append handle grows the file.
- Tests verify hard links share file identity (reading through the link and observing truncation through either path).
- Tests verify explicit file-lock Release() is idempotent.

### Observability

- FileLogSink is exercised by concurrent producers against one shared sink instance; every emitted record must remain a complete line.
- Histogram::Observe is exercised by concurrent producers; after all producers join, count, sum and non-cumulative bucket counts are checked.
- Logger fan-out is tested for both a returned I/O error and a thrown callback exception; later sinks must still receive the record.

### RateLimiter

- In addition to head-waiter cancellation, a non-head FIFO waiter is cancelled while requests before and after it remain queued.
- The cancelled waiter must be removed; changing the rate to unlimited must release the remaining queue and leave PendingRequests at zero.

## Platform scope

P1 integration validation targets:

- Linux x86_64: GCC and Clang.
- Windows x86_64: MSVC.

ARM architectures and macOS are not supported targets and are not included in the CI or release matrix. Sanitizers run on Linux x86_64; they do not imply Windows sanitizer coverage.

## Validation requirements

The final P1 integration commit must be validated on its exact SHA with:

1. clean C++23 Release configure/build/CTest on Linux GCC x64, Linux Clang x64, and Windows MSVC x64;
2. separate ASan/UBSan and TSan Linux builds;
3. Clang-Tidy;
4. required native io_uring integration on a Linux x64 runner;
5. installed-consumer configure/build/CTest on all three x64 compiler targets;
6. API Compatibility Gate on Linux GCC x64, Linux Clang x64, and Windows MSVC x64;
7. integration-branch Fuzz, Soak, Benchmarks, and Release package workflows.

CI evidence must identify this document's final commit SHA. Historical P1 batch CI runs remain historical evidence only and cannot substitute for this integrated run.

## Boundaries

- Native filesystem Sync/Flush/AtomicReplace/SyncDirectory are platform requests; they do not prove physical power-loss durability across arbitrary filesystems and device caches.
- Process termination/reopen tests are not hardware power-cut tests.
- Histogram Snapshot remains observational rather than a transactional multi-field snapshot.
- RateLimiter FIFO order is successful enqueue order, not caller wall-clock start order; head-of-line blocking is deliberate.
- The source repository jefferyliangmh/lsm-tree remains read-only.
