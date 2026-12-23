# P11 — Upstream-library substitution and differential evaluation

## 1. Purpose and decision rule

P11 evaluates whether infra components can replace equivalent facilities in mature,
domain-specialist C++ projects without weakening correctness, semantics, portability,
or performance. The upstream projects remain the behavioral and performance reference.
This is an evaluation, not a claim that infra is already a drop-in replacement.

The experiment must preserve each upstream test's assertions and workload semantics.
A test that cannot be run unchanged must be recorded as an adapter/integration test,
not counted as an upstream pass. Unsupported semantics are reported as gaps rather
than hidden behind a compatibility shim.

## 2. Selected projects

The initial portfolio intentionally spans three different engineering domains:

| Project | Domain and reason | infra candidates | Primary upstream evidence |
|---|---|---|---|
| [RocksDB](https://github.com/facebook/rocksdb) | Embedded LSM storage engine; mature tests and workload benchmarks exercise filters, caches, checksums, compression, encoding, and concurrency under realistic storage behavior. | Bloom Filter, ShardedLRUCache, CRC32C, XXH64, compression registry/codec adapters, ByteCodec/PrefixBlock, file I/O | RocksDB unit tests for filter/cache/compression/coding/checksum; db_bench and relevant microbenchmarks |
| [Boost.Beast](https://github.com/boostorg/beast) | HTTP/1 and WebSocket protocol implementation with demanding parser, framing, buffer, and asynchronous integration tests. | ByteView/Buffer and bounded encoding where semantics match; ThreadPool/Async I/O only as explicitly scoped executor/storage adapters | Beast HTTP and WebSocket test suites, parser robustness tests, examples and benchmarks where available |
| [oneTBB](https://github.com/oneapi-src/oneTBB) | Parallel runtime and concurrent algorithm library; tests stress scheduler behavior, synchronization, scalable allocation and parallel throughput. | ThreadPool, BoundedMpscQueue, SnapshotStore/EpochDomain, Arena only where contracts match | oneTBB functional/conformance tests and task/parallel-algorithm benchmarks |

These projects are established upstream references, not a claim that one implementation
is universally best in every workload. Before pinning a test baseline, record the exact
upstream commit, release, compiler, build flags, platform, and dependency versions.

## 3. Substitution boundaries

### 3.1 RocksDB

Start with isolated primitive seams rather than replacing the database's storage engine.
Provide adapters for filter policy, cache lookup/insert/erase, checksum and compression
interfaces only when the upstream extension point permits the same semantics.

Required semantic checks:
- Bloom false-positive behavior, no false negatives, hash seeding, serialization and
  compatibility of filter format.
- Cache capacity/accounting, pinning/handle lifetime, eviction behavior, sharding,
  concurrent lookup/insert/erase and failure behavior.
- Codec output bounds, malformed input, decompression limits and error propagation.
- CRC32C/XXH64 byte order, seed, incremental operation and exact known-answer vectors.
- File write/flush/sync/rename semantics must not be represented as equivalent unless
  the durability contract is actually met.

A result from a primitive microbenchmark is not a RocksDB end-to-end result. Run the
upstream tests first, then db_bench workloads with matched data, options, cache size,
compression, thread count, storage medium and warm-up.

### 3.2 Boost.Beast

Beast is primarily a protocol and asynchronous networking library. infra currently
does not expose a general cross-platform TCP/HTTP socket stack equivalent to
Boost.Asio/Beast. Therefore the first phase is deliberately narrow:
- Test bounded byte views/buffers and parser-facing storage adapters only where
  ownership, lifetime, growth and error contracts match.
- Do not claim ThreadPool or file AsyncIoService replaces an Asio executor/socket.
- Do not replace Beast's HTTP/WebSocket parser or protocol state machine with unrelated
  infra primitives.
- Record missing networking capabilities as an explicit not_supported boundary.

Run the unmodified Beast parser/protocol tests against any adapter seam; separately
measure allocations, copied bytes, throughput and latency. Full socket substitution is
a later project and requires a complete cross-platform socket/executor contract.

### 3.3 oneTBB

Use oneTBB as the reference for task scheduling and parallel execution, not as a
one-to-one API match:
- Compare ThreadPool only for fixed-worker bounded FIFO task workloads with matched
  queue admission/backpressure semantics.
- Compare BoundedMpscQueue only against MPSC queue workloads, not against oneTBB's
  general concurrent containers.
- Compare Arena and reclamation facilities only after documenting allocation,
  ownership, progress and reclamation guarantees.
- oneTBB work-stealing, task groups, affinity, cancellation and nested parallelism
  are not implied by infra ThreadPool. Treat these as gaps, not failed equivalence.

Run oneTBB's relevant functional tests where a direct adapter can preserve the test
contract; run matched scheduling/parallel-loop benchmarks separately.

## 4. Experimental protocol

For each project and component:

1. Pin an upstream release/commit and retain its license and test invocation.
2. Build and run the untouched upstream baseline on supported Linux x86_64. Keep
   Windows x64 in scope where the upstream suite and infra backend support it.
3. Identify the narrowest official extension point and implement a test-only adapter
   outside the public infra API unless a reusable production abstraction is justified.
4. Run the same upstream test cases against the adapter. Preserve assertions, test data,
   timeouts and failure expectations. List every excluded test and why.
5. Run matched benchmarks for baseline and infra adapter on the same machine and build.
   Capture raw samples, median, P95/P99 where applicable, throughput, CPU, RSS,
   allocation counts and correctness checksums.
6. Repeat enough rounds to estimate variance. Report compiler, CPU, OS/kernel,
   filesystem, power policy, build type, flags, data size, concurrency and warm-up.
7. Run sanitizer/fuzz/stress tests for the adapter and infra component.
8. Classify each component: replaceable, replaceable with adapter, partial,
   or not equivalent. No performance conclusion without matched semantics.

No absolute performance threshold is portable across machines. Regressions and wins
must be reported as relative measurements with raw data and environment metadata.

## 5. Acceptance criteria

A substitution is accepted only when all applicable criteria pass:

- Correctness: all applicable upstream assertions pass; no weakened tests or silent skips.
- Semantic fit: ownership, lifetime, ordering, cancellation, capacity, error and durability
  contracts are equivalent or explicitly documented as a narrower supported subset.
- Stability: sanitizer, stress and malformed-input paths show no new defects.
- Portability: Linux GCC/Clang and Windows MSVC results are separated; no platform is
  inferred from another platform's pass.
- Performance: compare equivalent operations and include tail latency, throughput,
  allocation/copy behavior and resource use; explain any regression.
- Maintainability: adapters are thin, dependencies remain optional, and domain-specific
  behavior does not leak into infra core APIs.

## 6. Initial feasibility assessment

| Domain | Initial feasibility | Main risk / missing capability |
|---|---|---|
| Storage primitives (RocksDB) | High for isolated Bloom/cache/hash/checksum/codec seams; medium for file I/O | Persistent format compatibility, cache pin semantics, compression error contract and durability |
| HTTP/WebSocket (Beast) | Low for full replacement; medium for buffer/byte-storage seams | infra has no equivalent general cross-platform socket + executor + protocol stack |
| Parallel runtime (oneTBB) | Medium for bounded FIFO worker/queue workloads; low for full scheduler replacement | Work-stealing, task groups, nested parallelism, affinity and cancellation semantics |

These are hypotheses to test, not measured outcomes.

## 7. Execution order

1. RocksDB primitive seams: highest overlap with existing infra components and most
   direct opportunities to reuse upstream correctness tests and workload benchmarks.
2. oneTBB scheduler/queue seams: quantify where infra's simpler bounded primitives
   are useful and where a full task runtime is required.
3. Boost.Beast buffer seams: validate the limited overlap, document the network-stack
   gap, and avoid premature expansion of infra's public API.

The first implementation batch should target RocksDB's Bloom Filter, checksum, cache and
compression seams. Keep all adapters and benchmark glue in a dedicated integration
directory/target; do not add RocksDB, Beast or oneTBB as mandatory runtime dependencies.

## 8. Current repository constraints

- C++23 and CMake 3.25+.
- Linux x86_64 (GCC/Clang) and Windows x64 (MSVC); no macOS or ARM64 scope.
- Work only in infra; do not modify lsm-tree.
- Keep integration work on an independent branch and Draft PR; do not merge automatically.
- Prefer a consolidated CI run after the full batch instead of repeated per-component CI.
- Report exact commits, tests, skipped cases, raw benchmark artifacts and CI results.
