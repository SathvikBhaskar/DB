# Ignis KV Store

Ignis is a high-performance, distributed key-value store built with a Log-Structured Merge (LSM) engine.

## Features
- **LSM Storage Engine**: Efficient writes and reads.
- **WAL (Write-Ahead Log)**: Ensuring durability and crash recovery.
- **Bloom Filters**: Optimized negative lookups (~0.5µs/query).
- **Manifest**: Deterministic, crash-safe metadata management.
- **Level-0 Compaction**: Multi-way merge compaction with version elimination and tombstone cleanup (up to 73% disk reduction).

## Architecture
Ignis uses a classic LSM architecture:
1. **MemTable**: In-memory skip list for fast writes.
2. **SSTables**: Immutable on-disk files.
3. **L0 Compaction**: Merges multiple SSTables into a single one to maintain performance and save space.

## Building and Testing
Requires C++17, CMake, and GoogleTest.

```bash
mkdir build && cd build
cmake ..
make
ctest
```
