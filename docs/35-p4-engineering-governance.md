# P4 Engineering Governance and Release Readiness

## 1. Build and dependency governance

The supported language level is C++23 and the minimum CMake version is 3.25.
The runtime dependency inventory is intentionally small:

- C++23 standard library and the implementation's standard runtime.
- CMake's `Threads` package for portable thread linkage.
- Native platform APIs used by the POSIX and Windows filesystem backends.

There are no third-party runtime libraries, vendored dependency trees, or
configure-time network fetches. Do not introduce FetchContent, package-manager
bootstrapping, or generated downloads in the default configure path. A future
third-party dependency must document its license, version/update policy,
platform support, transitive footprint, and offline build behavior.

`CMakePresets.json` is the canonical local configuration interface:

| Preset | Purpose |
|---|---|
| `dev-gcc`, `dev-clang` | Debug build and full unit/integration tests |
| `asan` | AddressSanitizer + UndefinedBehaviorSanitizer |
| `tsan` | ThreadSanitizer; separate build tree |
| `analysis` | Clang-Tidy curated checks |
| `benchmarks` | Release microbenchmarks |

Examples:

```sh
cmake --preset dev-gcc
cmake --build --preset dev-gcc --parallel
ctest --preset dev-gcc

cmake --preset asan
cmake --build --preset asan --parallel
ctest --preset asan

cmake --preset analysis
cmake --build --preset analysis --parallel
ctest --preset analysis
```

Presets use Ninja and expect the selected compiler and Ninja to be installed.
The project does not download tools or dependencies automatically. ASan/UBSan
and TSan must use distinct build directories.

Strict compiler warnings can be enabled with
`-DINFRA_ENABLE_STRICT_WARNINGS=ON`; this applies `/W4 /permissive-` on MSVC
and `-Wall -Wextra -Wpedantic` on GCC/Clang. The option is opt-in to avoid
silently imposing a new warning-as-error policy on downstream consumers.

## 2. Fault-injection and failure-path validation

Failure tests use narrow test doubles rather than global allocator overrides
or production-only failure switches:

- A failing PMR resource throws on a selected SkipList node allocation. The
  test verifies the exception propagates, list size and visibility remain
  unchanged, and a subsequent allocation/insert succeeds.
- An IWritableFile decorator injects failures independently into WriteAt,
  Append, Flush, and Sync. Tests verify the returned `infra::Status` carries
  the injected I/O error and the wrapper can resume normal operation afterward.
- Existing ThreadPool tests inject task exceptions and cancellation/destructor
  reentrancy; compression tests cover malformed streams and output limits.

This strategy exercises public contracts and exception-safety boundaries
without adding a public fault-injection API or introducing process-wide
allocator behavior changes. Native OS failures that require privileged
filesystem manipulation remain platform/environment dependent and are not
pretended to be exhaustively simulated by these tests.

## 3. Static analysis

The repository-owned `.clang-tidy` configuration enables a curated set of
bug-prone, performance, and modernization checks. The pull-request workflow
runs Clang-Tidy as part of the ordinary build, so diagnostics are attached to
the same compile database and source configuration as the tested build.
Selected lifetime hazards are warnings-as-errors; other enabled checks remain
visible diagnostics until the baseline is deliberately tightened.

The analysis job is one additional job in the existing Main CI workflow; it
does not create a separate workflow or a second pull-request trigger. Fuzz,
soak, and benchmark workflows run on integration-branch pushes (rather than
also running on the corresponding pull_request event), avoiding duplicate
execution for the same branch commit.

## 4. Release process

A release is initiated only by pushing a tag matching `v*`. The workflow:

1. Verifies that the tag exactly matches `project(infra VERSION ...)` in
   `CMakeLists.txt`.
2. Builds native Release artifacts and runs the full CTest suite on Linux
   x86_64/ARM64 and Windows x64/ARM64.
3. Installs the package and builds/runs the downstream consumer against the
   installed tree on all four supported architecture targets.
4. Creates an architecture-specific tar/zip archive and a matching SHA-256
   checksum manifest.
5. Creates a GitHub Release with generated release notes and attaches both
   platform packages and checksums.

Pull requests and ordinary branch pushes never publish releases. Tagging is a
maintainer action and must follow `release/RELEASE_CHECKLIST.md`.

### Reproducibility boundary

The release archives are deterministic in file ordering, ownership metadata,
and normalized archive timestamps where the platform tooling supports it.
Binary bit-for-bit reproducibility is not claimed across compilers, SDKs,
operating systems, or hosted runner images. Record the compiler, CMake version,
OS image, and source commit in release notes; consumers should rebuild from
source when a different target ABI is required.

## 5. Version and compatibility policy

The current project is pre-1.0 (CMake project version 0.1.0). Public source
contracts are regression-checked, but cross-minor source compatibility and
cross-version ABI stability are not promised. The release workflow validates
the installed package on supported CI platforms; it does not create a stable
shared-library ABI promise. A 1.0 release requires a separately reviewed
compatibility policy and ABI decision.
