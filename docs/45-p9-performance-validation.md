# P9 — Native async-I/O performance validation

## Implemented feature set

The feature implementation and lifecycle contracts are documented in
[docs/41-p9-advanced-io-uring-iocp-batching.md](41-p9-advanced-io-uring-iocp-batching.md).
This document adds performance evidence collection, not a second implementation
of those features.

## Benchmark matrix

### Linux x86_64

- Regular-file ReadAt/WriteAt with 4 KiB and 64 KiB payloads:
  ordinary io_uring, registered buffers, sparse fixed files, both registration
  modes together, and SQPOLL with fixed files.
- Stream-socket receive compares ordinary `recv` with multishot/provided-buffer-ring delivery using the same socketpair payload and concurrent sender.
- TCP loopback send compares ordinary `send` with a single SEND_ZC request for the same complete payload; short SEND_ZC completions send only the remaining tail through the ordinary send path.

### Windows x64

- Regular-file ReadAt/WriteAt with 4 KiB and 64 KiB payloads.
- IOCP completion batch sizes: 1, 8, 32, 128, and 256.
- The existing preallocated OVERLAPPED_ENTRY arrays and completion workers are
  exercised under bounded outstanding I/O.

## Measurement method

The runner uses a bounded pipeline (queue depths 32/64/128/256 for file I/O). Dataset setup,
temporary file creation, and write-payload generation are outside the timed
interval. The timed interval includes request submission and terminal completion
waits. Read payload comparison happens after timing. Socket benchmarks use a concurrent sender or receiver as appropriate; normal
receive and multishot receive use the same socketpair workload, and normal send
and SEND_ZC use identical payload sizes. Payloads are compared byte-for-byte
after the timed interval.

Output columns include workload/mode, payload size, operations, rounds,
Median, nearest-rank P95, operations/sec, MiB/sec and checksum. Optional raw
per-round samples are supported through `--raw-samples`. The standard CI run
uses 21 rounds (rather than a two-round smoke-only sample) so nearest-rank P95
is not merely the maximum of two measurements.

## CI

- Linux benchmark job runs the io_uring variants and the socket paths. SQPOLL
  and other host-dependent modes may report explicit SKIP with a reason; the
  required native integration workflow remains responsible for proving core
  registered-resource, multishot and SEND_ZC operation.
- Windows benchmark job exercises every configured IOCP batch size.
- Smoke validation checks required matrix rows, positive timings/throughput,
  byte-level verification, and raw sample integrity. No absolute performance
  thresholds are imposed across different hosted runners.

## Interpretation

Compare variants only within the same runner, compiler, kernel, filesystem,
payload, queue depth and concurrency configuration. Registered buffers include
the owning Buffer-to-pinned-slot copy for writes and the pinned-slot-to-owning
Buffer copy for reads; the benchmark measures the public API's complete cost.
SEND_ZC transfers use one owning Buffer for the full payload and wait for the
data/notification CQE lifecycle before the request completes. Any short-send
tail is completed by normal send after the zero-copy request becomes terminal. IOCP batch-size comparisons include
submission and the terminal completion dispatch path.

Do not infer that a faster result on one hosted runner guarantees a production
workload win. Any follow-on tuning requires repeated measurements on target
hardware, including tail latency and CPU utilization.


## Queue-depth and CPU-repeat pass

The repeat-test matrix sweeps queue depths 32, 64, 128 and 256 across Linux
io_uring resource/SQPOLL modes and Windows IOCP batch sizes. The CI run uses
512 operations per round and 21 rounds. File summaries and raw samples include
process CPU utilization calculated from the process CPU clock divided by
measured wall time; values can exceed 100% when multiple process threads
execute concurrently. This metric includes userspace process threads, but
does not account for the kernel SQPOLL worker thread, so it must not be used
alone to claim SQPOLL has no extra CPU cost.


## P9 measured default profile

The repeated hosted-runner pass completed on Linux x86_64 (GCC 15.2) and
Windows x64 (MSVC 19.52). Both native-I/O matrices used 512 operations per
round and 21 rounds. Linux covered queue depths 32/64/128/256, 4 KiB and
64 KiB file payloads, registered-buffer/fixed-file combinations, SQPOLL,
multishot receive and SEND_ZC. Windows covered the same file payloads and
queue depths with IOCP batch sizes 1/8/32/128/256. Every required row had
positive timing/throughput and the payload/checksum validations passed.

### Default selection

The public defaults remain deliberately balanced:

| Option | Default | Decision |
|---|---:|---|
| queue_depth | 256 | Bounded admission capacity, not an instruction to keep 256 requests in flight. |
| completion_threads | 2 | Retains the existing Windows worker balance; Linux uses one CQ dispatcher. |
| completion_batch_size | 32 | Balanced IOCP setting across both payload sizes and queue depths. |
| registered_buffer_count | 0 | Opt-in: buffer registration/copy costs regressed several ordinary workloads. |
| registered_file_count | 0 | Opt-in: benefits varied with payload and queue depth; fixed-file table has resource/lifetime costs. |
| sqpoll | false | Opt-in: improves latency/throughput in this runner but increases process CPU substantially; process metric excludes the kernel SQPOLL thread. |

The ordinary Linux io_uring baseline varied by queue depth rather than having
one universal winner. At Q32 it led the 4 KiB write and 64 KiB read medians
(4.03 us and 28.95 us); Q256 led the 64 KiB write median (14.11 us), while
Q128/Q256 were close for 4 KiB reads (3.52/3.55 us). This supports keeping
256 as the admission ceiling while allowing callers to choose actual pipeline
depth from their own workload measurements.

SQPOLL at Q256 reached 1.86 us for 4 KiB writes and 9.55 us for 64 KiB writes,
but reported process CPU around 335% for that mode; this does not include the
kernel polling thread. It is therefore not a responsible universal default.
Registered buffers were slower than ordinary I/O for most Q256 file cases,
including 4 KiB read/write and 64 KiB read/write. Fixed files showed useful
large-payload gains in some cases, but not a uniform small-payload win.

On Windows, batch 128/256 occasionally led an individual 4 KiB result, but
batch 32 was more consistent across read/write and 64 KiB cases. Batch 256
was not a consistent large-payload winner. The default remains 32; deployments
with a known workload can select a larger value after target-machine profiling.

Socket extensions remain explicit opt-ins. In the repeated Linux run, ordinary
4 MiB receive/send medians were approximately 803/802 us, versus 1,034 us for
multishot receive and 1,155 us for SEND_ZC. Their feature/lifetime semantics
remain available, but this run does not support enabling them by default.

These measurements are evidence for a balanced baseline, not universal
performance guarantees. CI validates correctness and matrix completeness;
it does not impose hardware-independent latency thresholds.
