# API Compatibility Gate

## Compatibility policy (version 0.1.x)

The project is pre-1.0. Public C++ source APIs are regression-checked, but are not yet declared stable across minor releases. No cross-version ABI compatibility guarantee is made. Consumers should rebuild against each release. The installed CMake package uses `SameMajorVersion`; a consumer may request a minimum 0.1 package, while a 1.0 request must be rejected for the current 0.1.0 package.

Before 1.0, source-breaking changes remain possible but must be explicit in the changelog and compatibility review. A deprecated declaration must carry a compiler-visible deprecation message, identify its replacement, and be recorded in the changelog. A 0.x API may be removed before 1.0, but removal must not be presented as backward-compatible. At 1.0, maintainers must explicitly decide the source-compatibility window and ABI policy.

The exported package contains both header-oriented INTERFACE targets and compiled STATIC targets. The gate distinguishes:

- **Source API:** public declarations, header self-containment, include paths, C++23 requirement, and documented ownership/lifetime/error/thread-safety contracts.
- **Package API:** installed headers, exported infra:: targets, target dependencies, and find_package(infra CONFIG) behavior, including version selection.
- **Binary ABI:** not promised at this stage. Static archives are linked into consumers and do not provide a stable shared-library ABI boundary. Template and inline implementation changes require consumer recompilation. No ABI checker is enabled until a shared-library distribution and ABI policy are intentionally introduced.

## Gate components

### Public header manifest

api/public_headers.txt is the authoritative inventory of installable headers under include/infra. CMake compares it with the actual recursive header set during configuration. Adding, removing, or renaming a public header must update the manifest in the same change; unreviewed drift fails configuration.

### Header self-containment

For each manifest entry, CMake generates a translation unit whose only project include is that header. The object target compiles each translation unit independently under C++23. This catches missing direct includes and accidental dependence on include order.

### Curated API contract assertions

tests/api/api_contract.cpp uses compile-time assertions for selected contracts across core error/byte views, ThreadPool lifecycle, RateLimiter clock/cancellation, cache and SkipList ownership, Bloom Filter builder semantics, CRC32C/XXH64 entry points, encoding readers, compression and file-system interfaces, Arena allocation, metrics/logger types, and fixed-size trace context values. Assertions are intentionally curated rather than an exhaustive declaration inventory.

### Installed-package consumer

The installed consumer verifies the umbrella target (infra::infra) and each exported component target in a separate executable. It uses only installed headers and find_package, exercising generated package config, imported target names, C++23 propagation, and transitive include/link requirements. A CTest probe additionally verifies that the installed 0.1 package rejects an incompatible 1.0 request rather than silently selecting it.

## Running locally

    cmake -S . -B build-api -DCMAKE_BUILD_TYPE=Release -DINFRA_BUILD_TESTS=ON -DINFRA_BUILD_EXAMPLES=OFF
    cmake --build build-api --parallel
    ctest --test-dir build-api --output-on-failure
    cmake --install build-api --prefix install-prefix
    cmake -S tests/consumer -B consumer-build -DCMAKE_PREFIX_PATH="$PWD/install-prefix"
    cmake --build consumer-build --parallel
    ctest --test-dir consumer-build --output-on-failure

The infra-ci Build jobs on Linux GCC, Linux Clang, and Windows MSVC compile these checks, run the tests, and exercise the installed consumer. There is no separate API Compatibility Gate workflow.

## Deliberate limits

- This is a source and package compatibility gate, not a full ABI compatibility checker.
- Assertions cover curated contractual declarations, not every overload or implementation detail.
- A manifest update is a review signal, not automatic proof that a public API change is backward-compatible.
- ABI tooling should be added only with a defined shared-library artifact, supported platforms/toolchains, symbol visibility policy, and an explicit compatibility baseline.
