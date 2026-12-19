# P3 API stability review and performance benchmarks

## Scope and compatibility position

This review covers the public headers present at the P2i baseline and the P3 integration surface. The project is currently version 0.1.0; APIs are not yet declared stable and no cross-version ABI guarantee is made. Before a 1.0 release, names, error models, ownership rules, and thread-safety contracts should be reviewed together rather than stabilized module by module.

The review is contract-focused: ownership and lifetime, exception behavior, concurrency, bounds checking, dependency direction, and whether the public declarations match implementation behavior.

## Cross-module integration contract

tests/test_integration.cpp exercises one complete data path without adding a database-specific file format:

1. Build a sorted key/value block with infra::encoding::PrefixBlockBuilder.
2. Build an immutable membership filter with infra::filter::BloomFilterBuilder.
3. Insert the same keys into infra::containers::SkipList.
4. Compress the encoded block through the pluggable infra::compression::Registry using a test-only RLE codec.
5. Compute CRC32C and XXH64 over the original encoded bytes.
6. Decompress with explicit expected-size and maximum-output bounds.
7. Verify byte-for-byte equality and both checksums, parse the prefix block, query the Bloom filter, and find each key in the skip list.
8. Verify that a decompression output limit is rejected.

The test codec is local to the test executable. No third-party compression implementation or persistent record framing is introduced.

ASan/UBSan and TSan options are applied at directory scope so both library implementation translation units and test/soak executables are instrumented. Keep sanitizer configurations in separate clean build directories.

## Public API review

### Ownership and lifetime

- infra::ByteView, ByteReader, and PrefixBlockReader are borrowed views. Their backing storage must remain alive and stable for the duration of use; PrefixBlockReader::Find returns a borrowed value span.
- ByteWriter and PrefixBlockBuilder own their accumulated byte storage. A view returned by ByteWriter::View() is invalidated by mutating or releasing the writer.
- ShardedLRUCache owns cache entries but returns shared_ptr<const Value> handles; a handle remains valid after erase, replacement, or eviction.
- SkipList owns nodes through its supplied PMR resource. The resource must outlive the list. The list serializes its own allocate/deallocate calls so an unsynchronized resource is usable through that list; resource callbacks must not re-enter the same list, and external concurrent users of the same resource must synchronize independently. Snapshot() returns copies and does not expose internal node pointers or iterators.
- compression::Registry retains registered codecs through shared_ptr<const Codec>. The codec object must honor its own thread-safety contract when the same instance is called concurrently.

### Concurrency

- CRC32C and XXH64 are stateless and safe for concurrent calls.
- A finished Bloom filter is immutable and safe for concurrent readers; its builder is single-writer.
- SkipList serializes mutations and permits concurrent readers using shared_mutex; it is not lock-free or wait-free. Compare must be a strict-weak-order comparator whose const call operator is safe for concurrent readers; it runs under the list lock and must not re-enter the same list. Compare exceptions propagate before structural mutation. Key/Value operations and PMR resource callbacks invoked while a list lock is held must not re-enter the same list. Destruction requires exclusive ownership and must not race with any operation.
- Cache synchronization is per shard. Capacity is divided among shards and unused capacity is not borrowed by other shards. Hash/KeyEqual must be stable, default-constructible, safe for concurrent calls, and must not re-enter the cache; exceptions before the insert commit leave existing entries unchanged.
- Registry lookup/registration uses a shared mutex. Codec implementations are called after the registry lock is released; custom codecs must independently be safe for concurrent calls if shared by concurrent operations.
- Byte readers/writers and prefix-block builders/readers do not provide internal synchronization.

### Exceptions and error reporting

- std::expected reports domain errors from the compression registry; allocation failures and exceptions thrown by custom codec implementations may still propagate.
- Boolean-returning byte and prefix-block operations report malformed input, bounds, or ordering failures. They are not noexcept where vector growth or output copying can allocate. ByteWriter reserves each complete field before mutation and supports appending spans borrowed from its own View(); allocation failure leaves logical contents unchanged.
- Container operations may propagate exceptions from user-provided key/value/comparator/hash operations and memory allocation.
- Lock acquisition may throw std::system_error. The P3 review removed incorrect noexcept declarations from SkipList::Clear, Size, and Empty, which acquire a shared_mutex, and from RateLimiter::Rate, which acquires its mutex. The SkipList destructor performs cleanup without acquiring a lock; concurrent destruction remains outside the object contract.

### Noted API constraints retained for this pre-1.0 stage

- ShardedLRUCache uses default-constructed Hash objects for shard selection and map storage. Custom stateful hashers are therefore not supported by the current constructor; use a stateless, default-constructible hasher. This should be reconsidered before 1.0 if stateful hashers are a requirement.
- The cache capacity is a hard per-shard partition, not a globally borrowable pool. This trades utilization flexibility for avoiding a global capacity lock.
- BloomFilterBuilder buffers one 64-bit hash per inserted key until Finish() determines the final bit-array size.
- A custom compression codec is contractually required not to emit more than max_output_size during decompression. The registry checks the returned size but cannot prevent a non-conforming codec from allocating excessively before returning.
- PrefixBlockReader validates the complete block at construction; construction can allocate while storing restart keys and may throw on allocation failure.

These are explicit limitations, not claims that the APIs provide stronger guarantees than they do.

## Benchmark methodology

Build and run the opt-in benchmark target with:

    cmake -S . -B build-bench -DCMAKE_BUILD_TYPE=Release -DINFRA_BUILD_TESTS=OFF -DINFRA_BUILD_EXAMPLES=OFF -DINFRA_BUILD_BENCHMARKS=ON
    cmake --build build-bench --target infra_benchmarks --parallel
    ./build-bench/infra_benchmarks

The runner prints the compiler version plus workload metadata and reports the CSV columns `benchmark,threads,items,rounds,iterations,median_ns_op,p95_ns_op,median_ops_second`. It covers CRC32C and XXH64 over 4 KiB, varint encode/decode, prefix-block exact lookup, Bloom-filter lookup, skip-list lookup, and sharded-LRU lookup. Default settings retain a short CI-friendly run. For longer local measurements, pass `--long` (101 rounds, 150,000 serial iterations, and 100,000 iterations per parallel worker), or override individual values with `--rounds N`, `--serial-iterations N`, and `--parallel-iterations N`. Use `--raw-samples FILE` to write every measured per-round sample to a separate CSV (`benchmark,threads,round,ns_op`) without changing the standard output CSV schema. Positive values are required; rounds are limited to 1,000 and iteration counts to 1,000,000,000. These controls are intended for local experiments; CI continues to use the default short mode. The benchmark workflow also smoke-tests the configurable path with a small two-round run and verifies that the raw-sample file is populated.

A GitHub Actions workflow runs the benchmark in a Release Linux GCC environment on pull requests and integration-branch pushes. Results are diagnostic logs, not pass/fail performance thresholds. Shared hosted runners are noisy; compare repeated runs on the same runner class and compiler, and do not treat a single CI run as a portable performance claim. The suite currently measures module operations, not a full LSM workload or a statistically rigorous cross-machine benchmark.

## Benchmark 2.0 methodology

The benchmark harness now separates setup from timed operations more carefully:

- Workload keys are generated before measurement and reused by lookup benchmarks; setup and key formatting are not charged to each lookup.
- Each serial benchmark performs a warm-up and the configured number of measured rounds. Results report the conventional median (the average of the two middle samples for an even sample count) and nearest-rank P95 nanoseconds per operation, plus throughput derived from the median.
- Bloom-filter, SkipList, and ShardedLRU read paths additionally run with 2, 4, and 8 worker threads, omitting thread counts above the machine's reported hardware concurrency.
- Worker threads synchronize at a barrier before and after the measured section, so thread creation is outside the timed interval. The timed interval includes both the start and completion barrier costs; this overhead is especially relevant to very low-latency operations. The benchmark emits `parallel_timing_includes_start_and_completion_barriers=true` in its metadata. The benchmark reports aggregate operations per second through the median per-operation time.
- The CSV schema is `benchmark,threads,items,rounds,iterations,median_ns_op,p95_ns_op,median_ops_second`.

The PrefixBlockReader public API currently constructs temporary key buffers internally while decoding entries. The harness precomputes lookup keys, but PrefixBlockReader still constructs temporary key buffers internally and transfers the matching key into the output parameter. The benchmark does not hide allocations intrinsic to the current implementation. These numbers therefore represent the public API's observed lookup cost, not a hypothetical allocation-free lower bound.

Benchmark 2.0 is a measurement-quality improvement, not evidence of a performance regression or improvement. Compare results only across equivalent compiler versions, runner classes, workload sizes, and repeated runs. Hosted CI remains a smoke/diagnostic environment; use a pinned, quiet machine for optimization decisions.

## Fuzz testing

The opt-in fuzz configuration uses Clang libFuzzer with AddressSanitizer and UndefinedBehaviorSanitizer. It is intentionally separate from the ordinary test and sanitizer configurations:

    cmake -S . -B build-fuzz -DCMAKE_CXX_COMPILER=clang++ -DCMAKE_BUILD_TYPE=RelWithDebInfo -DINFRA_BUILD_TESTS=OFF -DINFRA_BUILD_EXAMPLES=OFF -DINFRA_BUILD_FUZZERS=ON
    cmake --build build-fuzz --parallel
    ./build-fuzz/infra_fuzz_byte_codec -max_total_time=60 -max_len=4096 corpus/byte-codec
    ./build-fuzz/infra_fuzz_prefix_block -max_total_time=60 -max_len=4096 corpus/prefix-block
    ./build-fuzz/infra_fuzz_compression_registry -max_total_time=60 -max_len=4096 corpus/compression

The initial targets exercise ByteReader varint/fixed-width/length-prefixed parsing, PrefixBlockReader validation and lookup, and Compression Registry decompression boundaries. The RLE fuzz codec enforces a 1 MiB output cap itself, matching the custom-codec contract; the registry is also exercised through the uncompressed `none` path. Fuzzer inputs are bounded in CI to 4 KiB, and each target receives a 20-second smoke run. Generated corpora and crash artifacts are uploaded for diagnosis.

This is an initial parser-focused fuzz surface, not exhaustive coverage of every module. Follow-up work should add corpus seeds from valid serialized blocks and expand to filesystem metadata, cache/container operation sequences, and concurrency-aware stress testing. Fuzz targets require Clang/libFuzzer and cannot be combined with the project's separate `INFRA_ENABLE_ASAN_UBSAN` or `INFRA_ENABLE_TSAN` switches.

## Concurrency soak testing

The opt-in `infra_soak_tests` executable runs four bounded concurrent workloads:

- ThreadPool: four producers, four workers, bounded queue, stop-token cancellation, drain shutdown, and intentional task exceptions to verify completed/failed/error-handler accounting.
- RateLimiter: four clients repeatedly acquire variable byte budgets while the configured rate changes; shutdown verifies cancellation and an empty waiter queue.
- ShardedLRUCache: eight workers mix insert, lookup, erase, and size queries under a capacity smaller than the working set, then verify total charge remains within capacity. A deterministic single-shard eviction check verifies LRU removal and that an externally held shared pointer remains valid after eviction.
- SkipList: eight workers mix insert, find, and erase; the final snapshot is checked for strict key ordering and key/value consistency.

Build and run locally:

    cmake -S . -B build-soak -DCMAKE_BUILD_TYPE=RelWithDebInfo -DINFRA_BUILD_TESTS=OFF -DINFRA_BUILD_EXAMPLES=OFF -DINFRA_BUILD_SOAK_TESTS=ON
    cmake --build build-soak --target infra_soak_tests --parallel
    ./build-soak/infra_soak_tests 60

The argument is the duration in seconds for each subsystem (1 to 300). CI runs a short GCC soak and a shorter TSan-instrumented Clang soak. This is a bounded concurrency regression test, not a substitute for multi-hour production-like soak campaigns or workload-specific latency/throughput measurements.

## Validation checklist

- [x] Cross-module integration test passes on Linux GCC, Linux Clang, Windows MSVC, ASan/UBSan, and TSan.
- [x] Installed package consumer still configures, builds, and tests.
- [x] Release benchmark target builds and the benchmark workflow records results.
- [x] API findings and remaining pre-1.0 constraints are reflected in public documentation.

## Benchmark 2.0 CI snapshot

The first successful Benchmark 2.0 run (workflow run 50261168266, Ubuntu 26.04, GCC 15.2.0, runner-reported hardware concurrency 4) produced this single-run snapshot. Each row summarizes 21 measured rounds; the 2-thread and 4-thread cases each perform 20,000 operations per worker per round.

| Benchmark | Threads | Median ns/op | P95 ns/op | Median ops/s |
|---|---:|---:|---:|---:|
| CRC32C, 4 KiB | 1 | 410.21 | 413.36 | 2,437,765 |
| XXH64, 4 KiB | 1 | 391.40 | 392.23 | 2,554,932 |
| Varint32 encode/decode | 1 | 35.65 | 36.60 | 28,054,294 |
| PrefixBlock lookup, 4,096 entries | 1 | 297.14 | 304.93 | 3,365,466 |
| Bloom lookup, 4,096 keys | 1 | 12.76 | 13.08 | 78,388,336 |
| SkipList lookup, 4,096 entries | 1 | 104.97 | 114.60 | 9,526,184 |
| ShardedLRU lookup, 4,096 entries | 1 | 35.42 | 37.81 | 28,231,734 |
| Bloom lookup, 4,096 keys | 2 | 7.28 | 7.92 | 137,308,412 |
| SkipList lookup, 4,096 entries | 2 | 67.63 | 89.19 | 14,785,889 |
| ShardedLRU lookup, 4,096 entries | 2 | 58.48 | 61.22 | 17,100,762 |
| Bloom lookup, 4,096 keys | 4 | 6.42 | 9.78 | 155,709,881 |
| SkipList lookup, 4,096 entries | 4 | 53.32 | 74.07 | 18,756,100 |
| ShardedLRU lookup, 4,096 entries | 4 | 53.64 | 59.28 | 18,643,642 |

This snapshot confirms that the updated harness builds, runs, emits repeated-round statistics, and exercises concurrent read paths. It is not a before/after performance comparison: the old harness measured different per-operation work, and this is one shared hosted runner. The 8-thread case was correctly omitted because the runner reported four hardware threads. Treat these numbers as a reproducible diagnostic point, not a portable performance claim.

## Initial CI benchmark snapshot

The first successful hosted Release run (workflow run 50259866327, Ubuntu 26.04, GCC 15.2.0) reported the following single-run snapshot:

| Benchmark | Iterations | ns/op | ops/s |
|---|---:|---:|---:|
| CRC32C, 4 KiB | 30,000 | 410.50 | 2,436,049 |
| XXH64, 4 KiB | 30,000 | 390.55 | 2,560,495 |
| Varint32 encode/decode | 50,000 | 41.39 | 24,159,293 |
| Prefix-block exact lookup, 4,096 entries | 30,000 | 327.96 | 3,049,110 |
| Bloom query, 4,096 keys | 50,000 | 51.84 | 19,288,687 |
| SkipList lookup, 4,096 entries | 30,000 | 121.84 | 8,207,611 |
| Sharded-LRU lookup, 4,096 entries | 30,000 | 94.38 | 10,595,559 |

This is a smoke-test baseline proving that the benchmark executable runs and emits measurements. It is not a statistically stable performance claim: runner CPU allocation, frequency scaling, background load, and compiler/toolchain revisions affect results. Repeat runs on the same runner class before drawing comparisons. The first run also exposed an ignored nodiscard result in benchmark setup; that warning was corrected in the follow-up commit.

A second successful run after the benchmark warning cleanup (workflow run 50260011791, same Ubuntu 26.04 / GCC 15.2.0 class) reported:

| Benchmark | Iterations | ns/op | ops/s |
|---|---:|---:|---:|
| CRC32C, 4 KiB | 30,000 | 361.92 | 2,763,027 |
| XXH64, 4 KiB | 30,000 | 287.39 | 3,479,594 |
| Varint32 encode/decode | 50,000 | 34.87 | 28,675,463 |
| Prefix-block exact lookup, 4,096 entries | 30,000 | 281.56 | 3,551,688 |
| Bloom query, 4,096 keys | 50,000 | 56.10 | 17,823,927 |
| SkipList lookup, 4,096 entries | 30,000 | 115.13 | 8,685,735 |
| Sharded-LRU lookup, 4,096 entries | 30,000 | 75.30 | 13,280,806 |

The spread between these two hosted runs is itself evidence that CI is a smoke-test environment, not a stable benchmark lab. In particular, Bloom lookup moved in the opposite direction from most other cases. Keep both snapshots as raw observations; do not infer a regression or improvement from them.


## P2 core-component rework review (2026-12-19)

The first integrated hardening pass closes three concrete failure-path gaps:

- ShardedLRUCache::Insert stages the LRU node and map node before evicting. Key
  copy or allocation failure during new insertion no longer discards prior LRU
  contents; the eviction path follows the stored map iterator and does not
  repeat Hash/KeyEqual lookups after mutation begins. Clear reserves the complete
  retirement list before clearing any shard and releases Value objects after all
  locks are dropped.
- PrefixBlockBuilder::Add reserves all three affected buffers before appending
  entry bytes or updating restart/previous-key state. Allocation failure cannot
  leave a partially appended entry.
- BloomFilterBuilder::AddBatch checks size arithmetic before reserve and reserves
  the complete batch before the noexcept hash/append loop.
- Compression Registry retains its post-return output-size check. A regression
  test deliberately uses a non-conforming codec to prove oversized output is
  rejected; this does not protect against allocation performed internally by
  that codec before it returns.

The existing API constraints below remain: shard capacities are hard partitions,
stateful hashers are not accepted by the current constructor, Bloom builder
buffers one hash per inserted key, and custom codecs must enforce their own
output cap while producing bytes.
