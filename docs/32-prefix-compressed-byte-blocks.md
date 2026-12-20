# Restartable Prefix-Compressed Byte Blocks

## Scope

`PrefixBlockBuilder` and `PrefixBlockReader` encode sorted byte-string keys and byte-string values into a self-contained block. Keys use unsigned-byte lexicographic ordering. Every configured interval starts a restart entry with no shared prefix, allowing lookup to binary-search restart keys and scan only from the selected restart point.

This is a generic sorted byte-key block primitive. It does not define SSTable trailers, internal-key ordering, record types, checksums, file framing, or persistence compatibility.

## Builder

- Keys must be strictly increasing under unsigned-byte lexicographic ordering.
- Duplicate or out-of-order keys are rejected without changing the block.
- A zero restart interval is normalized to one.
- `Finish` returns a new byte vector containing entries, little-endian restart offsets, and a little-endian restart count.
- An empty builder produces a valid empty block.

## Reader

- The reader validates the complete block at construction, including restart boundaries, canonical varints, payload bounds, and strict key ordering.
- `Find` performs exact lookup. It binary-searches the restart keys and scans from the selected restart point.
- The found key is copied to caller-owned storage; the found value is a span borrowing the original block.
- The input block must outlive the reader and every returned value span.
- Invalid blocks are reported by `IsValid() == false`; lookups on invalid blocks fail.

## Concurrency

Builder and reader instances are not internally synchronized. A validated reader is immutable and may be shared for concurrent lookups if each caller uses separate output objects.


## Builder exception safety

Add reserves the entry buffer, restart-offset buffer, and previous-key buffer
before appending any bytes or advancing ordering/restart state. A capacity or
allocation failure therefore leaves the logical block contents and previous-key
state unchanged. Boolean validation failures also leave the builder unchanged.
