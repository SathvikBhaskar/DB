# Ignis storage architecture

Ignis is a C++20 library with a small CLI. It stores byte-string keys and
values in a local directory and exposes put, get, delete and flush. It does
not implement SQL, networking, or replication.

```mermaid
flowchart LR
    Write["Put / delete"] --> WAL["Checksummed write-ahead log"]
    WAL --> Mem["Skip-list memtable"]
    Mem -->|"checkpoint"| Table["Immutable sorted tables"]
    Table -->|"compaction"| New["Replacement table"]
    New --> Meta["Atomically replaced manifest"]
    Read["Get"] --> Mem
    Read -->|"on a miss"| Table
```

## Writes and reads

A synchronous write enters the WAL queue and waits for a successful file sync
before changing the in-memory table. An asynchronous write returns without
waiting for that sync, unless it triggers maintenance that has to drain the
WAL. The public engine serializes calls on one instance. The WAL layer can
batch writes from multiple callers, but that does not imply parallel engine
writes. A directory lock prevents a second cooperating engine process from
opening the same store.

Reads check the memtable, then inspect active disk tables from newest to oldest.
A Bloom filter lets a lookup skip tables that cannot contain the key. A
deletion marker stops a lookup from returning an older value.

## Checkpoint, compaction and reopen

- A checkpoint can be triggered by live memtable size or by accumulated WAL
  bytes. Counting queued records matters: repeatedly overwriting one key
  can grow the log even while live memory stays small.
- A checkpoint syncs the new table and publishes the active-file manifest
  before clearing the memtable and truncating the log.
- Compaction keeps the newest value for each key, drops tombstones when all
  older tables they shadow are included, and publishes the complete replacement
  manifest in one rename. Old inputs are removed only after publication.
  New v3 tables also store the highest input sequence, so a reopen cannot
  reuse identifiers just because compaction discarded the latest tombstone.
  This build reads existing v2 tables; older builds do not read the new v3
  format, so keep a backup if you may need to downgrade.
- Startup obtains the directory lock, validates the manifest and its tables,
  replays the WAL, and only then removes unreferenced tables. It can trim an
  incomplete final WAL record. It refuses a corrupt complete record, missing
  required table, or untrustworthy manifest rather than opening a partial store.

## Guarantees and limits

Synchronous operations report WAL I/O errors; an async return is not a durable
acknowledgment. Keys are limited to 64 KiB and values to 64 MiB. The engine
loads the WAL and table contents into memory, so the prototype is not designed
for data larger than available memory. The table format validates structure,
not every value byte. POSIX file synchronization and process-interruption
tests are not power-loss certification. Use disposable data for experiments.
