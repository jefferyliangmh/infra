# Generic compression registry contracts

## Purpose

`infra::compression::Registry` provides codec registration, dispatch, a
no-compression backend, and a consistent "keep original when compression does
not shrink" policy. Concrete algorithms are supplied by consumers through the
`Codec` interface.

## Concurrency and lifetime

Registry lookup and registration are protected by a shared mutex. Each
operation holds a shared pointer to its codec after lookup, so concurrent
registration and use do not invalidate an in-flight operation. Codec
implementations must themselves be safe for concurrent calls through a
shared-const instance.

## Safety contract

Decompressors receive an optional expected output size and a mandatory maximum
output size. The registry rejects an expected size above the maximum and
validates returned output size. Codec implementations must enforce the maximum
while producing output, not merely after allocation.

## Format boundary

The module deliberately has no numeric codec IDs, block trailers, checksums,
SSTable layout, version negotiation, or persistent framing. A storage engine
must own those format decisions and map its stable on-disk identifiers to
registered codec IDs.

## Non-goals

No LZ4/Zstd implementation or vendored third-party source is included. This
keeps the module independently buildable and lets consumers select dependency
versions and licensing terms.


## Postcondition regression boundary

The registry checks the size returned by every decompressor and rejects a
payload above max_output_size, even when a custom codec violates its contract.
This is a postcondition check: it cannot prevent a non-conforming codec from
allocating an oversized output before returning. Custom codecs remain responsible
for enforcing the supplied limit during production.
