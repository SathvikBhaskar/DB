# Ignis Playground

A small browser console for the actual Ignis C++20 engine. The HTTP adapter
calls the same `ignis` executable that the command-line demo uses. Each
command opens the database in a new process, so neither a JS simulation nor a
long-running process's memory can make the reopen demo pass.

- **[60-second tour](https://ignis-playground.onrender.com/#tour):** Write,
  compact, and recover in three views of the same native trace. The homepage
  includes a labeled recorded preview of this sample, not a benchmark.
- **Engine Inspector:** Ten real C++ storage snapshots, from write and
  checkpoint through tombstones, full compaction, and reopen. Disk cards are
  decoded with the native SSTable reader; their active set comes from the
  manifest. A separate subprocess exits without cleanup after an acknowledged
  write so you can observe WAL replay without any sorted tables.
- **Console:** Put, Get, Delete, and Flush in your temporary session.
- **Recovery walkthrough:** See Saturn after a write, Jupiter after an
  overwrite and flush, and no key after a deletion. The walkthrough runs in
  its own scratch directory and leaves your console alone.
- **Limits:** One service instance, 15 minutes per session, 80 engine commands
  per session, and up to 24 active sessions. Don't enter real or sensitive
  data. Service restart or redeploy loses all sessions; the demo proves engine
  reopen behavior, not hardware power-loss durability.

## Run it locally

From the repository root, with Python 3.10+ and the [build prerequisites](../README.md):

```sh
cmake -S . -B build -DBUILD_TESTING=OFF -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel 2
python3 playground/server.py
```

Open <http://127.0.0.1:8080>. From another terminal, run the HTTP smoke tests
with `python3 playground/smoke_test.py -v`.

## Deploy on Render

Use a **Docker Web Service** for the repository's `main` branch and leave the
root directory at the repository root. Set the Dockerfile path to
`./Dockerfile` and the health-check path to `/healthz`. No build or start
command overrides, environment secrets, or persistent disk are needed. The
image binds to the platform's `PORT`. Use a single instance; session state is
local to it. The image includes both the CLI and the native inspection runner. If a previous service was configured as a Static Site, create a
Docker Web Service instead. Do not repurpose the EasyPDF service.

After deployment, open the service URL, run the Engine Inspector, and verify
that the compaction, reopen, and process-exit steps render correctly.
