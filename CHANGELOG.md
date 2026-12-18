# Changelog

All notable changes to this project are documented here. This project follows
Keep a Changelog conventions; release versions are derived from the CMake
project version and tagged as `vX.Y.Z`.

## [Unreleased]

### Added

- CMake configure, build, and test presets for GCC, Clang, sanitizers,
  benchmarks, and static analysis.
- Curated Clang-Tidy checks and a pull-request static-analysis job.
- PMR allocation-failure and I/O operation fault-injection regression tests.
- Cross-platform release packaging, installed-consumer validation, and SHA-256
  checksums on version tags.

### Changed

- Documented the runtime dependency inventory and the pre-1.0 release boundary.

### Fixed

- SkipList allocation-failure regression coverage verifies that a failed node
  allocation does not publish a partial entry.
