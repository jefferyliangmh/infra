# P2 — Core component integration refactor

## Baseline and interpretation

The P2a–P2i extraction work is already present in this repository: CRC32C,
XXH64, Bloom Filter, Sharded LRU Cache, SkipList, Compression Registry,
ByteCodec, length-delimited fields, and PrefixBlock primitives. This phase is
therefore a second-pass refactor of those delivered components, not a source
copy or a fresh extraction.

- Repository: jefferyliangmh/infra
- Branch: integration/p6-cross-platform-production
- Audit baseline: 075839f9d53dc091b03ca4fec68badc952449daa
- Language: C++23
- Target matrix: Linux x86_64 (GCC/Clang), Windows x86_64 (MSVC)
- Source repository jefferyliangmh/lsm-tree remains read-only.

## Audit findings and changes

### 1. ShardedLRUCache transaction and lifetime boundaries

The old Insert path removed a same-key entry and evicted LRU entries before
allocating/inserting the replacement map node. If key copying or map allocation
then threw, valid cache contents had already been discarded.

The refactor now:

1. Creates a staged LRU node and candidate entry before acquiring the shard lock.
2. Reserves retired Value handles before changing shard state.
3. For a new key, inserts the map node before any eviction; allocation or key
   copy failure therefore leaves prior entries, charge, and LRU ordering intact.
4. For a replacement, moves the previous Value into an outside-lock retirement
   list and then commits the existing entry in place.
5. Stores the stable map iterator in each entry and an Entry pointer in each LRU
   node, so eviction erases the exact map node without repeating Hash/KeyEqual
   calls in the middle of mutation.
6. Clear locks shards in a stable order and reserves the entire retirement list
   before clearing any shard. Value destructors run after all locks are released.

The constructor's stateless/default-constructible Hash restriction and hard
per-shard capacity partition remain deliberate API constraints.

### 2. PrefixBlockBuilder exception safety

Add now checks size arithmetic and reserves the entry bytes, restart offsets,
and previous key buffers before appending bytes or updating restart metadata.
Allocation failure can change vector capacity but cannot partially change the
logical block, restart sequence, or ordering state.

### 3. BloomFilterBuilder batch arithmetic

AddBatch now checks size addition against vector max_size before calculating the
new capacity. It reserves the complete hash batch before processing keys; the
hashing and uint64 append loop does not allocate after reserve.

### 4. Compression Registry postcondition

The registry continues to reject decompressor results larger than the requested
maximum. A deliberately non-conforming test codec exercises this check. This
remains a postcondition: the registry cannot stop a custom codec from allocating
too much before returning, so each codec must enforce max_output_size while
producing output.

## Regression tests

- Cache insertion injects a Key copy failure after LRU staging but during map
  insertion, then verifies that the pre-existing full-shard entry remains
  present and its charge is unchanged.
- Cache Value destructors re-enter Size() while Clear operates across multiple
  shards, proving that values are released outside all shard locks.
- Compression Registry rejects an oversized result from a deliberately
  non-conforming codec.
- Existing PrefixBlock, Bloom, CRC32C, XXH64, SkipList, and integration tests
  remain enabled; no test is removed or weakened.

## Validation

This batch must be validated on its final commit SHA with:

- clean C++23 Release configure/build/CTest on Linux GCC, Linux Clang, and
  Windows MSVC x64;
- ASan/UBSan and TSan in separate clean build directories;
- Clang-Tidy;
- required Linux io_uring job;
- installed package and API compatibility consumers on all supported x64
  compiler targets;
- Fuzz, Soak, Benchmarks, and Linux/Windows x64 Release package workflows.

CI evidence from earlier P1/P2 commits is historical only. A successful result
must point to the exact final commit SHA.

## P1 follow-up: core correctness and lifecycle/concurrency

This tranche closes the highest-risk boundaries from the second-pass review:

1. SkipList comparator failures are injected in predecessor search, equivalence,
   erase, and find paths. Compare is documented as a strict-weak-order comparator
   whose const call operator must be safe for concurrent readers. A dedicated
   resource mutex serializes this list's PMR allocate/deallocate calls because
   Erase/Clear release the list mutex before node destruction.
2. ByteWriter reserves complete fixed-width, varint, byte, and length-prefixed
   fields before logical mutation. Self-referential View() spans are staged
   before vector reallocation, so append operations are alias-safe.
3. Bloom double hashing substitutes a nonzero odd delta for the degenerate
   zero-high-word case, preventing every probe from targeting the same bit.
4. Cache tests inject Hash/KeyEqual failures before commit and stress same-key
   replacement, lookup, erase, and Clear races.
5. Compression Registry tests concurrently dispatch through a shared codec and
   race duplicate/independent codec registration.

### P1 validation boundary

- Comparator exceptions preserve SkipList contents and ordering; MaxHeight=1
  and concurrent PMR allocate/deallocate are covered.
- ByteWriter self-append and length-prefixed self-append round-trip correctly.
- Bloom probe increments are nonzero for degenerate high-word inputs.
- Cache Hash/KeyEqual failures leave existing contents and charge unchanged;
  same-key concurrency with Clear preserves capacity and charge invariants.
- Registry registration remains single-winner for duplicate IDs while multiple
  threads concurrently compress/decompress through a shared codec.
- Full Linux GCC/Clang and Windows MSVC x64 CI, sanitizers, fuzz, soak, API gate,
  consumers, benchmarks, and release packaging run against the final commit SHA.

## P2-4: encoding input validation and verification cost

- PrefixBlockReader reuses its previous/current key buffers while validating and
  searching instead of constructing a new pair of vectors for every entry.
- Restart offsets use compact uint32 storage. Restart keys are borrowed spans into
  the source block rather than copied key vectors; initial span-index reservation
  is capped, avoiding allocation proportional to an untrusted restart count.
- Malformed-block tests cover truncated trailers, impossible restart counts,
  noncanonical/truncated varints, truncated suffixes, out-of-order keys, invalid
  first offsets, duplicate/descending offsets, offsets inside entries or at the
  end boundary, and restart entries with a nonzero shared prefix.
- The fuzzer validates generated well-formed blocks, checks every generated
  key/value round trip, and mutates structured blocks to reach deeper validator
  states.
- The benchmark runner measures PrefixBlockReader construction/validation
  separately from exact lookup; the validation sample count is bounded so the
  benchmark stays practical in CI.

## P2-5: cross-platform algorithm consistency

- XXH64 tests add 21 official upstream sanity vectors over deterministic
  reference input, including 31/32/33, 63/64/65-byte boundaries, larger payloads
  through 4 KiB, and both seed 0 and 0x9E3779B1.
- The same published vectors are checked at eight input alignments.
- CRC32C independent bitwise-oracle tests now sweep more unaligned offsets,
  checking the selected backend against the same oracle. The test also confirms
  the selected hardware/software backend agrees with runtime feature detection.

Reference: Cyan4973/xxHash tests/sanity_test_vectors.h and
tests/sanity_test.c; the published XXH64 specification defines little-endian
input reads and platform-independent results.

## P2-6: model-based container and filter fuzzing

Three additional bounded libFuzzer targets are included:

- SkipList executes random insert/find/erase/clear/snapshot sequences and
  compares results, size, and order with std::map.
- ShardedLRUCache models shard assignment, MRU/LRU order, replacement, eviction,
  erase, clear, value lookup, total size, and byte charge with independent
  standard-library structures.
- Bloom Filter fuzzing checks AddBatch versus individual Add, no false negatives,
  probe configuration, and raw-hash degenerate inputs.

CI's fuzz matrix now builds and smoke-tests all six targets. Each target remains
bounded by the existing per-target time and input-size limits.

## P2-7: repeatable contention and write-path benchmarks

A dedicated `infra_core_contention_benchmarks` executable measures component
contention and write throughput independently from the existing lookup-focused
microbenchmarks:

- ShardedLRUCache: one hot key, 256 keys mapped to one shard, uniformly
  distributed shard lookups, concurrent same-key replacement, and concurrent
  unique-key insertion without eviction. Lookup/replacement thread counts are
  1/2/4/8; unique insertion uses four writers.
- SkipList: concurrent read hits at 1/2/4/8 threads, concurrent unique-key
  insertion with four writers, and a 3-reader/1-writer mixed workload.
- Bloom Filter: complete builder execution and Finish() are measured for
  single-key Add and AddBatch using the same deterministic input set.

Dataset construction, initial population, and unique-key generation are outside
the timed region. Parallel timings include start/completion barrier overhead,
which is explicitly reported in benchmark metadata. Every workload reports
median, nearest-rank P95, throughput, checksum, and optional per-round raw CSV.
The runner verifies cache size/charge, SkipList node counts, and Bloom no-false-
negative postconditions outside the timed interval. The CI smoke test validates
the complete 25-row matrix and 50 raw samples; it intentionally sets no absolute
or cross-machine performance threshold.

## P2-8: exit review and acceptance

After P2-7 is validated on its final commit SHA, perform a documentation and
scope audit across the component contracts, public headers, CMake targets,
benchmark workflow, README, changelog, and implementation roadmap. Re-run the
complete required CI matrix on that exact SHA; confirm that Linux x86_64
(GCC/Clang) and Windows x64 (MSVC) are the only supported targets, C++23 is
required, and `lsm-tree` remains unchanged. P2 closes only when all required
jobs pass and the branch/PR state is verified without merging the draft PR.

`+` benchmark targets and workload smoke tests are additive; no production
component API or runtime behavior is changed by P2-7.

`+` performance results are diagnostic evidence, not portable absolute gates.

`+` raw per-round samples remain opt-in for normal runs and are collected by CI
smoke validation.

`-` no hardware-specific tuning, lock-free claim, or scheduler assumption is
introduced by the benchmark harness.

## Remaining boundaries

- A non-conforming compression codec may allocate above the requested limit
  before returning; the registry can only reject the returned oversized value.
- Stateful Hash/KeyEqual injection remains unsupported by the cache constructor;
  the policy and map use default-constructed, stateless functors.
- Bloom builder retains one 64-bit hash per key until Finish.
- PrefixBlockReader validates the full block during construction and allocates
  compact restart-offset and borrowed restart-key span indexes; the source block
  must remain alive and stable for the reader and returned value spans.
- Hosted CI performance results are diagnostic, not cross-machine thresholds.
