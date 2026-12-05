# Ignis

**An embedded key-value storage engine in C++20.** Ignis implements the core of a
log-structured merge (LSM) store: a checksummed write-ahead log (WAL), a skip-list
memtable, sorted disk tables with Bloom filters, and compaction.

The interesting problem is not storing a key. It is making sure the **latest
value or deletion survives reopening**, even when a write or checkpoint was
interrupted.

[Take the 60-second tour](https://ignis-playground.onrender.com/#tour) · [Run the CLI demo](#run-the-demo) · [Read the architecture](docs/architecture.md) · [Linux CI](https://github.com/SathvikBhaskar/DB/actions/workflows/linux.yml)

## Browser playground

Try Put, Get, Delete, and Flush in the [live Ignis Playground](https://ignis-playground.onrender.com/).
The **Engine Inspector** shows ten real C++ snapshots: WAL and memtable state,
sorted table contents, Bloom probes, tombstones, before/after compaction, and
the sequence watermark that survives reopening. A separate sample demonstrates
WAL replay after abrupt process exit, without claiming power-loss validation.

| Recorded sample | Before compaction | After compaction |
| --- | --- | --- |
| Manifest-selected tables | 3 | 1 |
| Stored table rows | 5 | 2 |

On reopen, `planet` is still `Jupiter`, `moon` is still absent, and the next
write sequence remains 6. These are results from one deterministic sample,
not benchmark claims. You can read this preview even while Render is waking.
The free Render service may take a minute to wake up. Sessions are temporary;
use sample data only. [Local setup and deployment](playground/README.md).

## Run the demo

Build on Linux or WSL using a C++20 compiler and CMake 3.20 or later. For a WSL
demo, use the Linux filesystem rather than a Windows-mounted folder.

```bash
sudo apt-get update
sudo apt-get install -y build-essential cmake libfmt-dev libspdlog-dev
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF
cmake --build build --parallel
bash scripts/demo.sh
```

The script uses a disposable data directory and opens it in a new process for
each command. It verifies three outcomes:

```text
Reopened from the write log: Saturn
Reopened after flushing an overwrite: Jupiter
Reopened after deletion: key not found
```

Use `./build/ignis --help` for the individual commands.

## What the code demonstrates

| Design choice | Implementation |
| --- | --- |
| Acknowledge synchronous writes after the WAL has synced | [WAL writer and recovery](wal/wal.cpp) |
| Publish the full table set before removing old files | [Flush and compaction](storage/engine.cpp), [manifest replacement](storage/manifest.cpp) |
| Keep the log from growing indefinitely when the same keys are overwritten | [WAL-based checkpoint trigger](storage/engine.cpp) |
| Reject an unsafe reopen rather than serve incomplete data | [Directory locking and startup](storage/engine.cpp), [table validation](storage/sstable.cpp) |

## Verify the implementation

```bash
sudo apt-get install -y libgtest-dev
cmake -S . -B build-test -DCMAKE_BUILD_TYPE=Release
cmake --build build-test --parallel
ctest --test-dir build-test --output-on-failure --timeout 300
```

The test suites cover data structures, concurrent callers, write errors,
compaction, and recovery after process interruptions. CI runs the C++ suites
and the same CLI script shown above. The WAL benchmarks are not end-to-end
database benchmarks: an asynchronous write and a synchronous write do not
offer the same durability.

**Scope:** A single-node learning project, not a distributed database or a
production storage engine. It does not claim power-loss certification.

## License

[MIT](LICENSE)
