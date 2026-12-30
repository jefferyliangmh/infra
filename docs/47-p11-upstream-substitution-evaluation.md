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


## 9. Pinned upstream baselines (2026-12-23)

| Project | Release/tag | Exact commit |
|---|---|---|
| RocksDB | v11.14.0 | `3f56cbf410d680da46af16e6f19ab10da52be2f5` |
| Boost.Beast | Boost 1.93.0 / `boost-1.93.0` | `94fc9398f64bf049195e0d9ec5be8a7602c660fb` |
| oneTBB | v2023.3.0 | `ffcea93a2c43897055bc98b8df296ced0a5faa45` |

These exact commits are reproducible P11 baselines; do not follow moving branches.

## 10. First-pass component audit

| infra component | Upstream contract | Decision | Required validation |
|---|---|---|---|
| Bloom Filter | RocksDB persists filter payloads in SSTs and recreates readers after reopen. Its private builder contract includes AddKey/AddKeyAndAlt, entry/space/FP estimates and Finish. | Adaptable with infra-owned format; not bit-compatible with RocksDB built-in Bloom. | Versioned serialization, malformed-input fail-open, builder/reader and DB reopen tests. |
| CRC32C | Same Castagnoli CRC32C family; infra has incremental, software and SSE4.2 paths. | Strong candidate, not accepted yet. | Differential checksum vectors and alignment/chunk matrix. |
| XXH64 | Same non-cryptographic hash family and seed-based interface. | Strong candidate, not accepted yet. | Differential vectors around 32-byte boundaries, unaligned buffers and seeds. |
| ShardedLRUCache | RocksDB Cache has explicit handle refs, pin/release, capacity mutation, usage/pinned accounting, callbacks and cache tiers. infra returns shared ownership and fixed per-shard capacity. | Partial, not drop-in. | Map resource and accounting semantics before designing any adapter. |
| Compression Registry | RocksDB compression contracts include block framing, dictionary/context and error/output-limit behavior. infra Codec is a generic byte-vector plugin API. | Partial, adapter required. | Algorithm/framing mapping and malformed-input/output-limit tests. |
| ByteCodec/PrefixBlock | RocksDB coding/slice utilities have specific varint/endian/prefix/bounds rules. | Candidate for differential tests. | Run exact upstream vectors; distinguish general encoding from RocksDB-specific block formats. |
| Native File I/O | RocksDB Env/WritableFile/RandomAccessFile include durability, sync, direct-I/O and alignment semantics. | No equivalence claim. | Separate durability and file-contract audit. |

## 11. P11-A Bloom persistence and RocksDB adapter

infra serialization format v2 has a 36-byte self-describing header plus a 4-byte
CRC32C trailer. The header contains magic, format version, hash algorithm ID, probe
count, bit count and seed, all little-endian. Deserialization validates the header,
algorithm, parameters, overflow, exact payload size and CRC32C before allocation.
The prior P11-only experimental v1 format is intentionally not accepted as v2; the
RocksDB adapter uses a distinct `infra.P11.BloomFilterPolicy.v2` compatibility name.
The Builder supports 0.001 bits/key precision and uses rounded
bits/key × ln(2) probe count.

The optional `INFRA_BUILD_ROCKSDB_INTEGRATION` fetches RocksDB's exact commit and
uses its private `table/block_based/filter_policy_internal.h` seam. It is intentionally
P11-only and excluded from installed/public infra headers. Its serialized payload
is infra-specific, not compatible with RocksDB built-in Bloom bytes. Corrupt or
unknown payloads fail open to avoid false negatives.

The batch adds:
- `infra_filter_tests`: round-trip query equivalence, corrupted headers/lengths,
  fractional bits/key, false-positive guard and concurrent reads.
- `infra_rocksdb_bloom_filter_tests`: direct builder/reader semantics plus DB
  Flush → close → reopen → hit/miss validation.
- Unmodified upstream `bloom_test` and `db_bloom_filter_test` suites.
- `infra_rocksdb_bloom_filter_benchmarks`: matched input/query sets against built-in
  RocksDB Bloom and infra adapter, reporting per-round build/query time, bytes,
  false positives and positives.
- `.github/workflows/p11-rocksdb.yml`: Linux x86_64 test/measurement workflow.

No pass or speedup is claimed until the new workflow completes. This experiment does
not assume infra Bloom outperforms RocksDB's built-in Bloom/Ribbon implementations.


## 12. P11-B: checksum/hash differential and DB-level Bloom measurement

The next batch extends the fixed RocksDB build with unmodified upstream
`crc32c_test`, `hash_test`, and the upstream `db_bench` tool. The adapter test
also compares infra CRC32C against `rocksdb::crc32c::Value/Extend` and infra XXH64
against the xxHash XXH64 implementation compiled into the pinned RocksDB library.
The comparison matrix covers empty and boundary lengths, unaligned offsets, multiple
seeds and chunked CRC continuation.

The RocksDB DB workload benchmark uses the same generated key/value set and point
query sets against both Bloom policies. It records:
- write + flush duration, positive read duration and negative read duration;
- total SST bytes;
- `BLOOM_FILTER_USEFUL`, `BLOOM_FILTER_FULL_POSITIVE` and
  `BLOOM_FILTER_FULL_TRUE_POSITIVE` deltas;
- false-positive count = full-positive minus true-positive;
- observed false-positive rate = false-positive / (false-positive + useful).

This separates actual DB-level filter behavior from the low-level builder/reader
microbenchmark. The unmodified `db_bench` run remains a native upstream baseline
using its built-in Bloom filter; the matched DB API workload is what compares the
infra adapter against built-in policy with identical generated keys and operations.
No performance result is claimed until the raw CSV/log artifacts are produced.

The earlier integration compile issue from calling `DB::DestroyDB` was corrected to
the RocksDB namespace-level `DestroyDB` API. A later audit also corrected the DB
benchmark's FilterPolicy shared ownership type. The next hardening batch adds an
intrinsic CRC32C trailer to the Bloom format and implements RocksDB's documented
AddKey/AddKeyAndAlt de-duplication semantics rather than treating the alternate key
as an ordinary second AddKey.


## 13. P11-C: Bloom payload integrity and upstream filter-builder semantics

- Serialization version advanced from experimental v1 to v2. The v2 payload retains
  its 36-byte explicit little-endian header and appends a 4-byte CRC32C over header
  plus bit-array bytes. This catches valid-looking corruption of seed, probe count
  and payload fields, not only malformed lengths.
- The parser validates structure and exact payload length before checking the CRC,
  then allocates the word array only after the checksum succeeds.
- Corrupt, unsupported or old v1 payloads fail open through the RocksDB reader.
  The RocksDB policy name and compatibility name are advanced to v2 so the on-disk
  format change is not advertised as read-compatible with P11 v1.
- The RocksDB adapter now follows `FilterBitsBuilder` de-duplication rules for
  `AddKey` and `AddKeyAndAlt`; the estimate counts unique XXH64 hashes actually
  added to infra's builder. A dedicated integration test covers pair-to-pair
  de-duplication and the rule that a standalone AddKey is not compared with a
  stale prior alternate.
- The Bloom fuzzer now feeds arbitrary bytes into `Deserialize`, then round-trips
  any accepted payload and compares membership decisions.
- The RocksDB differential matrix now also validates `CRC32C::ExtendSoftware`
  across chunk boundaries.



## 14. P11 primitive benchmark measurement correction

The primitive Bloom benchmark reports negative-query and positive-query durations
separately. Query strings are generated before timing, so string formatting/allocation
is not charged to the filter lookup. Every inserted key is checked and any false
negative fails the benchmark. One unreported warm-up run is performed for each policy
before measured rounds. The CSV records separate query counts, both query durations,
false-positive count/rate, positive matches and false negatives. Do not compare the
older combined `query_ms` field with the corrected negative-query duration as if they
measured the same operation.


## 15. Release-build requirement for performance evidence

All P11 performance measurements must be produced by an optimized Release build.
Correctness tests may run in Debug or Release, but benchmark executables and the
unmodified upstream `db_bench` used for performance comparisons must not be built
with Debug settings. The workflow configures the P11 integration as Release so the
adapter benchmarks and upstream `db_bench` share the same optimized build
configuration. A run that reports disabled optimization or enabled debug assertions
is functional evidence only; its timing results must not be used for performance
conclusions.


## 16. RocksDB RTTI compatibility in Release integration builds

The pinned RocksDB revision defaults `USE_RTTI=AUTO`, which enables RTTI
in Debug but disables it in Release. The infra FilterPolicy adapter derives
from RocksDB's polymorphic `FilterPolicy`, so a Release integration build must
set `USE_RTTI=ON` for the upstream RocksDB library as well as the adapter.
Without this setting the upstream static library omits the base-class typeinfo
and the adapter test executable fails to link. This is an ABI/build-configuration
requirement, not a benchmark workaround; both implementations are still built
with Release optimization.


## 17. Separate upstream correctness tests from Release measurements

The pinned RocksDB CMake configuration deliberately excludes its upstream unit-test
targets from non-Debug builds. It declares `WITH_TESTS` as a dependent option whose
condition is `CMAKE_BUILD_TYPE STREQUAL Debug`; a Release build therefore does not
generate targets such as `bloom_test`, `db_bloom_filter_test`, `crc32c_test` or
`hash_test`, even when a parent project initially places `WITH_TESTS=ON` in the
cache. Attempting to build those targets in the P11 Release tree fails before any
upstream test executable is run.

P11 now uses two build directories from the same fetched, pinned RocksDB source:

- `build-p11` remains `CMAKE_BUILD_TYPE=Release`. It builds the infra adapter,
  adapter integration tests, Bloom and DB workload benchmark executables, and the
  unmodified upstream `db_bench`. All performance measurements are collected only
  from this optimized build.
- `build-p11-upstream-tests` is a separate correctness-only `Debug` build with
  `WITH_TESTS=ON` and `WITH_ALL_TESTS=ON`. It builds and runs the unchanged
  `bloom_test`, `db_bloom_filter_test`, `crc32c_test` and `hash_test` suites.
  Its timing data is never used for performance conclusions.

Both configurations use the same pinned source commit, RTTI setting and disabled
optional compression backends. This split preserves upstream test assertions without
downgrading the adapter or benchmark binaries from Release.
