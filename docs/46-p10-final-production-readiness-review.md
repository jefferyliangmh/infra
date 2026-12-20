# P10 — Final production-readiness review

## 1. Review baseline and scope

- Repository: `jefferyliangmh/infra`
- Branch: `integration/p6-cross-platform-production`
- Review baseline: `b69fbf942f17f6a27c7163ede40bb91d3939e386`
- Language/build contract: C++23, CMake 3.25+
- Supported matrix: Linux x86_64 (GCC and Clang), Windows x64 (MSVC)
- Explicit exclusions: macOS, ARM/ARM64, and all modifications to the source repository `lsm-tree`
- PR #24 remains Draft and unmerged.

This review covers the public API/ABI policy, ownership and resource lifetimes, exception/cancellation/shutdown semantics, platform-specific boundaries, documentation consistency, and the evidence required before production deployment.

## 2. Public API and ABI review

### Decisions

- The current package remains `0.1.0` and pre-1.0. Source-breaking changes are permitted in 0.x, but must be explicitly described in the changelog and compatibility review; no cross-minor 0.x source-compatibility promise is implied.
- For 1.x, public source API and semantic compatibility require deprecation, a replacement API, and a migration period before removal or behavior changes. Breaking changes belong in a new major version.
- No cross-compiler, standard-library, OS, or build-configuration binary ABI guarantee is made. The project currently distributes static libraries, templates, and inline headers; consumers rebuild with the matching toolchain/platform package.
- A stable shared-library ABI would require a separate PIMPL, symbol-visibility, baseline, and ABI-checker design. It is not silently promised by the current API gate.

### Evidence and hardening

- `api/public_headers.txt` is checked against the installed public header tree during CMake configure.
- Every public header is compiled in an isolated translation unit under C++23.
- Curated API assertions cover ownership traits and signatures; P10 extends them for native async request cancellation/result types, non-copyable file handles, service shutdown, and in-flight inspection.
- The installed consumer checks exported component targets and the umbrella target using `find_package`.
- The package-version test verifies that the current 0.1 package does not satisfy a 1.0 request.

These checks are a source/package compatibility gate, not a binary ABI checker and not an exhaustive proof of every public declaration.

## 3. Resource lifetime and asynchronous I/O

### Native request ownership

- An accepted operation is owned by the backend pending registry until its original terminal kernel completion is consumed.
- The request handle is move-only. Destroying or overwriting the handle does not cancel accepted I/O; the backend retains file/socket state and buffers until terminal completion.
- `Cancel()` is best effort. A cancellation request or cancellation CQE is not proof that the original I/O has terminated.
- For SEND_ZC, the payload remains alive until the data completion and any required notification completion have both been consumed.
- Multishot receive retains the provided-buffer ring and queued messages until terminal stream completion and buffer ownership transfer/recycling.
- `Shutdown()` closes admission, drains accepted operations and terminal notifications, then stops the Linux dispatcher or Windows IOCP workers. The tests verify that accepted reads still yield a terminal result after Shutdown returns.
- Sync is non-cancellable after submission; its actual fsync/FlushFileBuffers result remains authoritative.
- Ordinary read/write and Sync completion paths release operation-owned file state before publishing the terminal future; IOCP Sync also releases its pending/in-flight admission slot before waking `Get()`.
- Linux multishot cancellation submission failures retain the pending Operation and provided-buffer pool; later CQEs and Shutdown retry cancellation, and only the original terminal CQE authorizes pool release. Shutdown skips cancellations already submitted successfully.
- SEND_ZC releases the payload and socket state only after both the data completion and any required notification completion have been consumed.

The public native request and Shutdown comments now state the handle-drop and drain rules explicitly. Compile-time API assertions protect the relevant move/copy traits and signatures.

### Append and cancellation

A successfully submitted native Append permanently reserves its full tail range. Cancellation or partial failure does not roll back that range; later appends do not overlap it and may leave a hole. The cross-platform native test races cancellation of a large append against a subsequent marker append, verifies the marker at the end of the reserved range, Syncs, reopens, and reads the marker. Consumers requiring compact logs must use framing/checksums and recovery validation.

### Portable versus native asynchronous APIs

- `infra::async_io` is bounded thread-pool offload of blocking file operations. Cancellation is checked before dispatch and cannot interrupt an OS call already in flight.
- `infra::native_async_io` is the kernel-completion backend (io_uring on Linux, IOCP on Windows).
- The two targets remain separate; no Linux-only behavior is emulated with weaker Windows semantics.

## 4. Exception and error boundaries

- Public asynchronous request `Get()` translates completion exceptions to `Errc::internal_error`; backend operation paths translate OS errors into `Result`/status values.
- Codec plugin exceptions (standard and non-standard) are converted to the compression module's stable `codec_failure` result; logger and tracing sink exceptions are contained while later sinks are still visited.
- Backend operation state and owned buffers are retained independently of the user-facing request handle until terminal completion.
- Native service construction validates queue/worker/batch and registration limits before backend use; partial backend initialization is unwound on failure.
- Linux-only socket APIs are conditionally declared only on Linux. Unsupported platform features return explicit errors rather than silently substituting different semantics.
- The review does not claim that every OS/device failure can be deterministically reproduced on hosted CI. ENOSPC, device removal, read-only remount, and short-write injection remain deployment/fault-injection work where the host cannot safely provide those conditions.

## 5. Cross-platform boundary review

| Concern | Linux x86_64 | Windows x64 |
|---|---|---|
| Native regular-file async I/O | liburing/io_uring | overlapped I/O / IOCP |
| Completion lifecycle | original CQE is terminal authority | original OVERLAPPED completion is terminal authority |
| Cancellation | best-effort cancel SQE; drain original CQE | CancelIoEx request; drain original completion |
| Durability | fsync CQE | FlushFileBuffers completion |
| Completion batching | io_uring CQ dispatcher | GetQueuedCompletionStatusEx, preallocated entry arrays |
| Advanced sockets | multishot receive and SEND_ZC | not exposed; no semantic emulation |
| Compiler matrix | GCC and Clang | MSVC |

CMake rejects unsupported operating systems. CI and release artifacts are scoped to Linux x86_64 and Windows x64; ARM64 and macOS are excluded.

## 6. Filesystem durability and recovery boundary

The documented publication protocol is:

1. Write a staging file in the destination directory/on the same volume.
2. Sync the staging file and propagate errors.
3. Atomically replace the destination without cross-volume copy fallback.
4. Sync the destination parent directory; when source and destination parents differ, account for both directory entries.
5. Treat `not_supported` as an explicit durability downgrade, not success.

Synchronous POSIX/Windows and native async Linux/Windows file-size accounting now ignore zero-byte write completions: an unsuccessful first write does not treat its requested offset as file growth. A Linux integration test exercises the synchronous path with `RLIMIT_FSIZE=0` and verifies both the handle's logical size and the actual file length remain zero.

The cross-platform child-process test terminates after staging/file Sync, after replacement, and after directory Sync, then reopens and checks the expected transaction-visible state. This proves process-exit/reopen behavior only. It does not prove power-loss durability.

## 7. Repository policy and CI gates

The GitHub repository currently exposes an active ruleset, ID `29976854`, with deletion and non-fast-forward restrictions, PR requirements, review-thread resolution, and ten required status contexts:

- Linux GCC, Linux Clang, and Windows MSVC build jobs
- ASan/UBSan and TSan
- Clang-Tidy
- required Linux io_uring native integration
- Linux GCC, Linux Clang, and Windows MSVC API compatibility jobs

The required-check policy does not require the PR branch to be strictly up to date with its base. The ruleset also currently sets `required_approving_review_count` to 0, has no required reviewers, and does not require CODEOWNERS review; therefore it does not enforce independent approval before a PR is merged. A repository administrator should set an explicit approval threshold appropriate to the release policy.

The ruleset API response also returns the ref include expression for the release-branch pattern as a combined literal string rather than separately normalized patterns. The default branch is covered by `~DEFAULT_BRANCH`; an administrator should verify the intended `releases/*` match in the GitHub Rulesets UI before relying on that rule for release branches. The available integration can read rulesets but cannot update them, so this report does not claim that the release-pattern expression was corrected.

PR #24 is intentionally left Draft and unmerged.

## 8. Validation evidence

All six files under `.github/workflows/` now pin their third-party Actions by full commit SHA: `actions/checkout` v7.0.1, `actions/upload-artifact` v7.0.2, and `actions/download-artifact` v8.0.2. Any future Action update should be reviewed as a dependency change and pinned to the audited release commit.

The exact review-baseline commit `b69fbf942f17f6a27c7163ede40bb91d3939e386` has the following observed workflow evidence:

- `infra-ci`: ASan/UBSan, Linux Clang, and the required native io_uring integration job passed. Linux GCC, Windows MSVC, TSan, and Clang-Tidy were cancelled when the branch advanced; these jobs are not counted as passed.
- `API Compatibility Gate`: Linux GCC and Linux Clang passed; Windows MSVC was cancelled when the branch advanced.
- `infra-benchmarks`: Linux GCC and Windows IOCP batching benchmarks passed.
- `infra-soak`: TSan and non-TSan concurrency soak passed.
- `infra-fuzz`: all six fuzz targets passed.
- `infra-release`: Linux x86_64 and Windows x64 release packages passed; publishing a GitHub Release was skipped as configured.

The workflow states above refer only to the exact code baseline named in Section 1. Cancelled required checks are not successful evidence. Later commits, including this documentation refresh, trigger new CI/API/release workflows and must be evaluated on their own exact commit SHA.

## 9. Remaining external production gates

The following cannot honestly be marked complete from a generic hosted CI run:

1. Real power-loss recovery on each target filesystem/device; requires VM/device power interruption or equivalent storage fault injection.
2. Long-duration production soak (hours) with the actual deployment kernel, filesystem, hardware, and business workload.
3. Controlled ENOSPC/EIO, short writes, read-only remount, device removal, and resource exhaustion on representative deployment environments.
4. Signed release provenance, SBOM, and artifact-source audit.
5. Business-specific throughput, P50/P95/P99, CPU, RSS, queue-depth, failure-rate, and recovery-time baselines.
6. Configure a non-zero independent PR approval requirement appropriate to the repository's release policy.
7. Administrator verification/correction of the release-branch ruleset pattern described above.

These are explicit deployment/repository administration gates, not missing code that can safely be simulated or falsely certified by this change.

## 10. P10 conclusion

The code-level review items for public API/ABI policy, native request ownership, cancellation/terminal completion, Shutdown drain, Append reservation, filesystem transaction ordering, and Linux/Windows API boundaries are implemented and covered by the repository's tests and compatibility gates. The remaining items are external production-environment or administrator tasks listed in Section 9.

No 1.0 release, PR merge, macOS/ARM support, or `lsm-tree` modification is performed by P10.
