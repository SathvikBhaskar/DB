# Ignis KV Store

Ignis is an embedded key-value store written in C++20. It implements a small log-structured merge (LSM) engine for studying writes, compaction, and recovery.

- Writes go into a write-ahead log and a skip-list memtable.
- Reads check the memtable before looking through sorted on-disk tables. Bloom filters help skip tables that do not contain the key.
- Level-0 compaction merges tables and removes older versions. The manifest records active tables, and reopening the store replays the log.

## Build on Linux or WSL

Use a C++20 compiler and CMake 3.20 or later. On Ubuntu or Debian:

```sh
sudo apt-get install build-essential cmake libfmt-dev libspdlog-dev libgtest-dev
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

## Try the CLI

Each invocation opens the same local store. The example writes a key, flushes it to
disk, reads it back after reopening, and removes it.

```sh
data="$(mktemp -d)"
./build/ignis "$data" put planet Saturn
./build/ignis "$data" flush
./build/ignis "$data" get planet  # prints Saturn
./build/ignis "$data" delete planet
./build/ignis "$data" get planet  # reports a missing key and exits 2
```

## Scope

This is a single-node prototype. It has no network API, replication, or standalone server. The data-directory lock rejects a second opener on local Linux filesystems. Calls
on one engine instance are serialized.

Synchronous writes wait for a successful WAL sync. Asynchronous calls return once
enqueued and can lose recent writes after an interruption. The concurrent batch-window
measurements exercise the WAL directly, not end-to-end engine throughput.
Compaction replaces the active-table manifest in one filesystem rename before deleting
old tables. These checks cover the supported local Linux/WSL setup, not power-loss
certification. Keys are limited to 64 KiB and values to 64 MiB, checked before
writes enter the log. Startup repairs an incomplete final WAL record, but
rejects a corrupt complete record, untrusted manifest, or invalid active table
rather than opening a partial store. Keep a separate backup of data; the
SSTable format validates structure, not every byte of every value. Do not use
this prototype for production data.
