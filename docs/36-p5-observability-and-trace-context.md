# P5 — Production observability contracts

## Module boundaries

The observability module exposes three deliberately separate concerns:

- Metrics are in-process numeric instruments. Counter and Gauge use relaxed atomics; Histogram uses fixed buckets and performs no allocation in Observe after construction.
- Logging dispatches borrowed text views to sinks. Logger owns an immutable sink list, while each sink owns its destination-specific synchronization and error behavior.
- Tracing carries distributed context and records scoped spans through an immutable sink list. It does not impose an ID generator, exporter, telemetry SDK, or transport.

Adapters for OpenTelemetry, Prometheus, structured logging, network exporters, sampling policy, and background delivery belong in separately maintained integration packages. They are not required to use infra's core library.

## W3C traceparent subset

TraceId and SpanId are fixed-size value types. TraceContext carries a 128-bit trace ID, 64-bit current span ID, and the 8-bit trace flags field. ParseTraceParent and FormatTraceParent implement version 00 traceparent values. Parsing accepts upper- or lowercase hexadecimal; formatting emits lowercase hexadecimal.

Both identifiers must be non-zero. Unknown flag bits are preserved for forward compatibility; IsSampled tests only bit zero. Unsupported versions, malformed delimiters, invalid hex, zero IDs, and incorrect lengths return invalid_argument.

ID generation is caller-owned. The caller supplies the new span ID and optional parent span ID, so the low-level library does not choose an RNG, entropy source, or global ID state.

## Span lifecycle

Tracer owns an immutable list of shared ITraceSink instances. StartSpan validates the name and context and creates a move-only ScopedSpan. ScopedSpan measures steady-clock elapsed nanoseconds and synchronously fans out a SpanRecord on explicit End() or destruction.

- End() is idempotent and returns the first sink error after attempting every sink.
- Sink exceptions are contained and converted to internal_error; later sinks still receive the span.
- The destructor ends an unfinished span and suppresses sink errors because destructors cannot report them.
- Each sink may be called concurrently and must synchronize its own state.
- SpanRecord::name is borrowed only during OnSpanEnd; sinks must copy it if they need to retain it.
- A ScopedSpan is a single-owner object; do not call End concurrently on the same instance.

The caller is responsible for unique span IDs and correct parent/child relationships. A span's duration is an observational steady-clock duration, not a wall-clock timestamp.

## Metrics and logging cost/concurrency

Counter, Gauge, and Histogram observation remain relaxed atomic operations. Histogram Reset and Counter Reset require a quiescent boundary. Snapshot is observational, not a transactional multi-field snapshot.

Logger filtering happens before sink dispatch. Logger itself holds no global lock while invoking user sinks. Callback sinks may be called concurrently; callback implementations must be thread-safe and must not retain borrowed string_view values. File sink serialization is per instance. A successful Flush is not a durability guarantee.

## Deliberate non-goals

Baggage/tracestate, metric labels/registry, dynamic histogram buckets, async logging, log rotation, sampling, exporters, and telemetry transport remain adapter-layer concerns. They require separate ownership, buffering, backpressure, shutdown, and dependency decisions.
