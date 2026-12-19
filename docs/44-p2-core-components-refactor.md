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

## Remaining boundaries

- A non-conforming compression codec may allocate above the requested limit
  before returning; the registry can only reject the returned oversized value.
- Stateful Hash/KeyEqual injection remains unsupported by the cache constructor;
  the policy and map use default-constructed, stateless functors.
- Bloom builder retains one 64-bit hash per key until Finish.
- PrefixBlockReader validates the full block during construction and may
  allocate restart-key storage.
- Hosted CI performance results are diagnostic, not cross-machine thresholds.
