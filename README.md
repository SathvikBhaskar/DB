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
ctest --test-dir build -R '^(WALTest|EngineTest|RecoveryTest)$' --output-on-failure
```

## Scope

This is a single-node prototype. It has no network API, replication, or standalone server. Use a single caller for engine operations. The experimental concurrent benchmark and durability under concurrent writes are not validated. Do not use it for production data.
