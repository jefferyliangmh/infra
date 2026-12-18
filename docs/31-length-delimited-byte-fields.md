# Length-Delimited Byte Fields

## Scope

This extension of `infra::encoding` composes the canonical unsigned varint32 primitive with a byte span. The field representation is `varint32(payload byte count) || payload`. It is a primitive, not a record, message, or storage-file format.

## Writer

- `WriteLengthPrefixedBytes` returns false and leaves the writer unchanged if the payload length cannot fit in uint32.
- On success it appends the canonical length then the payload bytes.
- Allocation failures follow the standard C++ container exception behavior.

## Reader

- `ReadLengthPrefixedBytes(max_size, out)` rejects malformed/non-canonical length prefixes, lengths above the caller's bound, and truncated payloads.
- On failure, both cursor position and output span remain unchanged.
- On success, the returned span borrows the reader's input and remains valid only while that input storage remains valid.
- The caller supplies an explicit maximum to make resource limits part of the call contract.

## Concurrency

As with ByteReader and ByteWriter, instances are not internally synchronized. Independent instances may be used concurrently.
