# P5 — Compatibility governance and workload benchmarks

## Version and compatibility policy

The current package is 0.1.0 and pre-1.0. The installed CMake package uses SameMajorVersion compatibility. Consumers can request a minimum 0.1 version; a request for 1.0 must be rejected by the generated package version file. The installed-consumer CTest suite exercises both the positive package lookup and the incompatible-major rejection.

Before 1.0:

- Public headers and exported targets are reviewed and checked by the API manifest, self-containment compilation, curated contract assertions, and installed-consumer tests.
- Source compatibility between 0.x releases is not promised. A source-level breaking change must still be called out in the changelog and compatibility review.
- No cross-version ABI stability is promised. Static libraries and inline/template code require consumers to rebuild.
- Deprecations must include a compiler-visible message, replacement guidance, and a changelog entry. A 0.x API may be removed before 1.0, but removal must be explicit in release notes and must not be disguised as a compatible change.

At 1.0, maintainers must explicitly decide the supported source-compatibility window, ABI policy, shared-library status, symbol visibility, supported compiler/platform matrix, and ABI baseline tooling before declaring binary compatibility.

## End-to-end workload benchmark

The additional workload benchmark composes Bloom Filter and SkipList into a simple read path: a Bloom negative short-circuits the lookup; a possible hit proceeds to the ordered index. It runs deterministic datasets of 256, 4,096, and 16,384 keys with 100%, 90%, and 50% hit ratios.

The executable reports compiler, C++ standard, steady clock, deterministic seed, item count, hit ratio, rounds, iterations, median, nearest-rank P95, throughput, and checksum. Optional raw CSV samples allow independent recomputation. This is a controlled synthetic workload, not a claim that it represents every production access distribution or a complete database workload.

Run a short smoke benchmark:

    cmake -S . -B build-workload -DCMAKE_BUILD_TYPE=Release -DINFRA_BUILD_BENCHMARKS=ON
    cmake --build build-workload --target infra_workload_benchmarks
    ./build-workload/infra_workload_benchmarks --rounds 2 --iterations 100

Run a longer local evaluation:

    ./build-workload/infra_workload_benchmarks --rounds 101 --iterations 150000 --raw-samples workload.csv

Record CPU model, OS/kernel, compiler version, CMake version, power policy, and source commit alongside results when comparing machines. Do not compare absolute timings across unlike runners as a regression threshold. No performance improvement is claimed without a controlled before/after experiment.

## Validation

The normal CI build compiles the new public trace header independently and exercises parser/formatter behavior. Installed-consumer tests verify CMake package version selection. The benchmark workflow builds both microbenchmarks and the composed read-path workload, and smoke-tests raw sample output.
