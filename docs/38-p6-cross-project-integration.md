# P6 — Cross-project integration and operational validation

## Goal

P6 validates infra as an installable C++23 foundation for a realistic downstream service, not merely as independently compiling components. The integration executable uses only public exported APIs and adds no third-party runtime dependency.

## Composed service flow

1. Acquire an exclusive process lock and initialize callback logging, metrics, and tracing.
2. Submit bounded worker tasks. Each task acquires its rate budget, creates a caller-ID'd span, encodes a key/value record, computes XXH64 and CRC32C, records metrics, and emits a log.
3. Drain the ThreadPool and verify completion, error, in-flight, log, and span counters.
4. Frame records with bounded byte encoding, compress through the codec registry, and construct a size/checksum envelope.
5. Write a staging file, Sync it, atomically replace the published path, and request directory synchronization.
6. Read the published file, enforce envelope size limits, decompress, verify the whole-payload checksum, then validate each record checksum and hash.
7. Rebuild a Bloom Filter, ordered SkipList index, and ShardedLRU cache from verified records; verify positive and negative lookups.
8. Exercise cancellation and malformed/truncated-envelope rejection, flush logging, and release the process lock.

## Ownership and failure boundaries

- The application owns directory and file naming, ID generation, rate policy, codec registration, and shutdown order.
- Worker tasks own temporary encoded buffers until the bounded pool is drained. The application waits for shutdown before consuming those buffers.
- Trace/log callbacks are synchronous here. Async sinks must copy borrowed views and define queue, backpressure, shutdown, and durability behavior.
- AtomicReplace provides same-volume atomic visibility only. The caller Syncs the staging file before publication and SyncDirectory afterward. A `not_supported` directory result is a capability limitation, not durable success.
- The envelope applies size limits before decompression and verifies CRC32C. CRC32C and XXH64 detect accidental corruption; neither authenticates data.
- Codec IDs and envelope layout belong to the application protocol, not the generic compression registry.
- The sample's unlimited RateLimiter is explicit test configuration. Production must choose measured rate and burst policy.
- Lock Release and ThreadPool shutdown are explicit; destructors are best-effort cleanup.

## Downstream package verification

The installed consumer builds and runs this same example against installed `infra::infra`, validating exported transitive dependencies and composition outside the source-tree include path.

## Validation scope

Source-tree CI builds and tests the example with GCC, Clang, and MSVC. API compatibility CI installs the package, builds the downstream service executable, and runs it on all three platforms. Existing ASan/UBSan, TSan, Clang-Tidy, Fuzz, Soak, and workload benchmark workflows continue to validate their dedicated scopes.

This is a synthetic integration workload, not a production database, network server, serial/Modbus implementation, or universal durability guarantee.
