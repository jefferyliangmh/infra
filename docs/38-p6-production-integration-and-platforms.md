# P6 — Production integration, platform coverage, and business workloads

## Scope

P6 validates combinations of existing infra components rather than introducing a database storage engine or a new on-disk format. The implementation remains C++23 and has no new third-party runtime dependency.

## Production integration test

infra_production_workload_tests composes PrefixBlock and ByteReader/ByteWriter, Compression Registry, CRC32C and XXH64, NativeFileSystem staging writes/Flush/Sync/atomic replacement/directory sync/reopen/replay, Bloom Filter, SkipList, ShardedLRUCache, Counter, Histogram, Tracer, concurrent positional reads, and multi-producer appends.

The small file envelope is test-fixture framing only. It is not a new infra storage format or a compatibility commitment.

## Platform matrix

The supported platform scope is Linux and Windows only. The main build and installed-consumer/API compatibility gates cover Linux x86_64 (GCC and Clang), Linux ARM64 (GCC), Windows x86_64 (MSVC), and Windows ARM64 (MSVC). Each matrix entry compiles and executes the full test suite and installed consumer tests. macOS and other operating systems are explicitly outside the supported and tested platform scope. CMake rejects non-Linux/non-Windows targets during configuration rather than selecting the POSIX backend.

Sanitizer and fuzz jobs remain on their established Linux x86_64 runners; this does not imply sanitizer support on every platform. The x86 CRC32C implementation remains runtime-dispatched and the software path is retained on non-x86 architectures. Endianness-sensitive fields are encoded explicitly rather than using host object layout.

## Mixed business workload benchmark

infra_business_workload_benchmarks models a customer/account workload using a static ordered index, Bloom negative filter, and sharded cache:

- Dataset sizes: 1,024; 16,384; 65,536 accounts.
- Read-dominant: 80% successful reads, 10% misses, 10% updates.
- Balanced: 60% successful reads, 10% misses, 30% updates.
- Update-heavy: 40% successful reads, 10% misses, 50% updates.
- Concurrency: 1 and 4 workers.
- Reports compiler, C++ standard, steady clock, architecture, deterministic seed, Median, nearest-rank P95, throughput, checksum, cache size/charge, and optional per-round raw samples.

The workload is deterministic and designed to compare component composition and contention on a recorded machine. It is not a substitute for application-specific production traces. Record CPU, OS/kernel, compiler, CMake version, power policy, and commit when comparing machines. Do not compare absolute timings across unlike runners as a CI threshold.

## Validation boundaries

Main CI and API compatibility gates exercise Linux x86_64 with GCC and Clang, Linux ARM64 with GCC, Windows x86_64 with MSVC, and Windows ARM64 with MSVC. ASan/UBSan and TSan continue on Linux x86_64. Fuzz and soak jobs continue on their established Linux runners. Performance runs are smoke-tested in CI; timings are diagnostics, not pass/fail performance thresholds.

The release workflow builds native install bundles for Linux x86_64, Linux ARM64 (aarch64), Windows x64, and Windows ARM64. Pushes to integration branches and manual workflow dispatches exercise the complete configure/build/test/install/consumer/package path without publishing a release. Only a version tag push publishes a GitHub Release. Each platform/architecture bundle has a uniquely named SHA-256 manifest.
