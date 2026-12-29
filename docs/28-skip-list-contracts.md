# Generic SkipList contracts

## Scope

`infra::containers::SkipList<Key, Value, Compare, MaxHeight>` is an in-memory
ordered map-like index with unique keys. It is independent of database internal
keys, WAL/SST formats, MemTable sharding, and any project-specific Slice/Arena.

## Concurrency

`Find`, `Contains`, `Insert`, and `Erase` are **lock-free**: they perform no
mutex acquisition on the shared structure and use `compare_exchange` on tagged
`next` pointers plus a per-node mark bit stored in the low bit of `next[0]`.
Safe memory reclamation uses epoch-based reclamation (QSBR) via
`infra::concurrency::EpochDomain`: a retired node is freed only after every
reader that entered before the retirement has quiesced.

- Reads (`Find`, `Contains`, `Snapshot`) hold an `EpochGuard` while they
  dereference node pointers and copy values, so they never observe reclaimed
  memory. Node copying happens under the guard; `Snapshot` returns owned copies
  and exposes no node pointers or iterators.
- Writes link level 0 first (the linearization point of `Insert`), then link
  upper levels best-effort. Those CAS operations are the last stores that can
  publish the node. The inserter then `seq_cst`-stores `links_frozen` and
  `seq_cst`-loads the deletion mark. `Erase` `seq_cst`-CASes the mark into
  `next[0]` (the linearization point) and `seq_cst`-loads `links_frozen`.
  In the seq_cst total order it is impossible for both loads to miss the other
  side's store. The side that observes the other flag unlinks every level and
  claims the only retirement. A failed helping unlink restarts from the head of
  that level instead of following a marked node off the live tower; otherwise a
  still-reachable node can be retired. Reclamation happens only after that
  unlink and after every pre-retirement reader has quiesced.
- `Clear` is a rare, **atomic** bulk reset, not a lock-free one: it sets a
  `clearing_` flag, waits for every in-flight operation to leave its guard via
  the epoch grace period, atomically detaches the whole list, then unseals and
  destroys the detached chain. Every other operation checks the flag when
  entering its guard, so an operation either finishes before `Clear` (its data is
  cleared) or starts after it (on the empty table); no received data is silently
  lost by a racing `Clear`.
- `Size`/`Empty` return a single atomic observation of a counter updated at the
  linearization points. `Size` is exact at the instant it is read.

This is a lock-free data-structure with blocking reclamation: the QSBR
registration, `Retire`, `Collect`, and `Synchronize` paths use an internal mutex,
so reclamation is not itself lock-free. Long-lived readers that never exit a
guard delay reclamation; `CollectGarbage` drives it explicitly.

## Memory

Nodes are allocated from the supplied `std::pmr::memory_resource`, which must
outlive the SkipList **and must be safe for concurrent `allocate`/`deallocate`**.
The default (`new_delete_resource`) and `std::pmr::synchronized_pool_resource`
satisfy this; `unsynchronized_pool_resource` and `monotonic_buffer_resource` do
not, and callers using them are responsible for external synchronization. The
container no longer serializes resource access itself. The default is the
process default PMR resource. A null resource is rejected with
`std::invalid_argument`.

## Semantics

- Keys are unique under comparator equivalence; a key may only re-appear after
  the previous node is logically deleted.
- `Insert` returns false for an existing equivalent live key.
- `Find` returns a copied optional value; `Contains` reports membership without
  copying the value.
- `Erase` returns false when the key is absent or already logically deleted.
- `Snapshot` is ordered according to `Compare` and skips logically-deleted nodes.
- `Clear` atomically removes all elements: every element present at the moment
  `Clear` seals the table is destroyed, and every operation that starts after
  `Clear` unseals operates on the empty table. Calling `Clear` while the current
  thread already holds a guard (re-entrant) throws `std::logic_error`.

User-supplied `Compare` operations and `Key`/`Value` copy/destructor logic must
not re-enter the same SkipList. Another SkipList of the same type may be used:
each domain keeps its own thread-local epoch participant, so a nested call does
not move the outer participant while its guard is still active. `Key`/`Value`
destructors must be `noexcept`.
A throwing comparator propagates the exception and does not corrupt the
structure; a mutating operation interrupted before publishing a node releases it,
while an already-published node is reclaimed by the normal path. Copy and move
are disabled because synchronization and resource ownership are explicit.

## Reclamation management

- `PendingRetirements` reports the number of logically-deleted nodes awaiting a
  grace period.
- `CollectGarbage` runs one reclamation pass and returns the number of nodes
  freed in that pass.
- The destructor first destroys live nodes, then `Synchronize` + `Collect` to
  reclaim retired nodes; it requires that no other thread still access the
  container.

## Deliberate non-goals

No iterator API, duplicate keys, database MVCC encoding, sharded writer locks,
persistent format compatibility, or lock-free reclamation are promised.
