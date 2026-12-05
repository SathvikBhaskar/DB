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

## Scope

This is a single-node prototype. It has no network API, replication, or standalone server. Keep one engine instance per data directory; calls on that instance are serialized.

Synchronous writes wait for a successful WAL sync. Asynchronous calls return once
enqueued and can lose recent writes after an interruption. The concurrent batch-window
measurements exercise the WAL directly, not end-to-end engine throughput.
Compaction replaces the active-table manifest in one filesystem rename before deleting
old tables. These checks cover the supported local Linux/WSL setup, not power-loss
certification. Do not use this prototype for production data.
