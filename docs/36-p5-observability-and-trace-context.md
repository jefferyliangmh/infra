# P5 — Production observability contracts

## Module boundaries

The observability module exposes three deliberately separate concerns:

- Metrics are in-process numeric instruments. Counter and Gauge use relaxed atomics; Histogram uses fixed buckets and performs no allocation in Observe after construction.
- Logging dispatches borrowed text views to sinks. Logger owns an immutable sink list, while each sink owns its destination-specific synchronization and error behavior.
- TraceContext carries distributed trace identity across process boundaries. It does not create IDs, own spans, export telemetry, or impose a runtime/SDK dependency.

Adapters for OpenTelemetry, Prometheus, structured logging, network exporters, sampling policy, and background delivery belong in separately maintained integration packages. They must not be required to use infra's core library.

## W3C traceparent subset

The new TraceContext value types represent 128-bit trace IDs, 64-bit span IDs, and the 8-bit trace flags field. ParseTraceParent and FormatTraceParent implement version 00 traceparent values. Parsing accepts upper- or lowercase hexadecimal; formatting emits lowercase hexadecimal.

Both identifiers must be non-zero. Unknown flag bits are preserved for forward compatibility; IsSampled tests only bit zero. Unsupported versions, malformed delimiters, invalid hex, zero IDs, and incorrect lengths return invalid_argument.

ID generation is intentionally caller-owned. This avoids silently choosing a random-number source, entropy policy, or process-global state in a low-level library. The parser/formatter use fixed-size storage and do not allocate on successful paths.

## Concurrency and cost contracts

Counter, Gauge, and Histogram observation remain relaxed atomic operations. Histogram Reset and Counter Reset require a quiescent boundary. Snapshot is observational, not a transactional multi-field snapshot.

Logger filtering happens before sink dispatch. Logger itself holds no global lock while invoking user sinks. Callback sinks may be called concurrently; callback implementations must be thread-safe and must not retain borrowed string_view values. File sink serialization is per instance. A successful Flush is not a durability guarantee.

## Deliberate non-goals

This layer does not implement span lifecycle management, baggage/tracestate, metric labels/registry, dynamic histogram buckets, async logging, log rotation, sampling, exporters, or telemetry transport. Those concerns require separate ownership, buffering, backpressure, shutdown, and dependency decisions.
