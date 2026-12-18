# Generic SkipList contracts

## Scope

`infra::containers::SkipList<Key, Value, Compare, MaxHeight>` is an in-memory
ordered map-like index with unique keys. It is independent of database internal
keys, WAL/SST formats, MemTable sharding, and any project-specific Slice/Arena.

## Concurrency

All public operations are thread-safe. `Find`, `Size`, `Empty`, and
`Snapshot` take a shared lock; `Insert`, `Erase`, and `Clear` take an
exclusive lock. This is a straightforward shared-mutex contract, not a
lock-free algorithm. Snapshot returns owned copies and does not expose node
pointers or iterators whose lifetime could race with erasure.

## Memory

Nodes are allocated from the supplied `std::pmr::memory_resource`, which must
outlive the SkipList. The default is the process default PMR resource. The
container destroys and deallocates each node; monotonic resources may defer
physical reclamation until their own release/destruction.

## Semantics

- Keys are unique under comparator equivalence.
- Insert returns false for an existing equivalent key.
- Find returns a copied optional value.
- Erase returns false when the key is absent.
- Snapshot is ordered according to Compare.

User-supplied Compare operations and Key/Value copy operations invoked while
reading or inserting must not re-enter the same SkipList. Erase and Clear detach
nodes under the exclusive lock and run Key/Value destructors after releasing it.
A null memory_resource is rejected with std::invalid_argument.
- Copy and move are disabled because synchronization and resource ownership are
  explicit.

## Deliberate non-goals

No lock-free reads, CAS writes, iterator API, concurrent reclamation, duplicate
keys, database MVCC encoding, sharded writer locks, or persistent format
compatibility are promised.
