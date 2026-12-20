# Byte Encoding Contracts

## Scope

`infra::encoding` provides protocol-neutral byte primitives: fixed-width unsigned little-endian integers, unsigned base-128 varints, and bounded byte slices. It does not define a file, network, WAL, SSTable, or application record format.

## Ownership and lifetime

- `ByteWriter` owns its byte vector. `View()` and `Data()` are borrowed and may be invalidated by a later write, clear, or move.
- `Release()` transfers the owned vector and leaves the writer valid but unspecified in capacity.
- `ByteReader` borrows an immutable input span. The input must outlive the reader and all spans returned by `ReadBytes`.

## Encoding

- `WriteU16LE/U32LE/U64LE` encode least-significant byte first; host endianness and object layout are never observed.
- `WriteVarint32/64` use unsigned base-128 encoding, least-significant seven-bit group first.
- Signed integers, floating-point values, text encodings, checksums, framing, and schema/version policy are intentionally outside this module.

## Decoding and errors

- Reads are bounds checked. A failed read leaves the reader position and output argument unchanged.
- Varint decoders reject truncation, overflow, continuation beyond the integer width, and non-canonical overlong encodings.
- Returned byte spans borrow the input and are not null-terminated.
- Null output pointers are rejected.

## Concurrency

Instances are not internally synchronized. Independent instances may be used concurrently; sharing a writer or reader requires external synchronization.

## Source audit and separation

The read-only `lsm-tree` audit identified little-endian primitives in its WAL internal helper and varint32 helpers coupled to the SST block implementation. The generic integer transformations were independently implemented here. WAL marker/version/record fields, CRC framing, SST restart arrays, key prefix compression, and compatibility-sensitive on-disk layouts remain in the database layer and are not exposed as generic formats. No source implementation was copied.
