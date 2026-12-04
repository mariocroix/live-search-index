# Live Search Index

A concurrent full-text search index in C++17. Documents are added, updated and
deleted while other threads search, and every search sees one exact version of
the index. Course project for *Modeling, Design & Collaborative Development*
(UFAR).

- Copy-on-write snapshots of immutable segments, published with an atomic
  pointer swap: searches never wait for indexing.
- A refresh thread makes changes searchable within ~100 ms; a background
  thread merges small segments while searches run.
- For comparison: the same index behind a readers–writer lock, and a naive
  version updated in place that shows torn results.

Documentation: [requirements](docs/requirements.md) (functional and
non-functional, with measured numbers), [design](docs/design.md),
[benchmark results](docs/results/).

## Build and test

Requires CMake ≥ 3.21 for presets (≥ 3.16 without them) and a C++17 compiler.
GoogleTest is downloaded automatically by CPM on the first configure.

```sh
cmake --preset debug && cmake --build --preset debug && ctest --preset debug
```

Other presets: `release` (benchmarks), `tsan` (ThreadSanitizer: data races),
`asan` (AddressSanitizer + UBSan: memory errors).

## Benchmarks

```sh
bench/run_all.sh          # ~20 minutes; plug the laptop in, close other apps
```

Results are saved in `docs/results/`. A single suite can be run with
`build/release/bench/lsi_bench --suite <machine|scaling|indexers|merge|memory|correctness>`.

To hand the project in, package only what is committed (no build folders,
no IDE files):

```sh
git archive -o live-search-index.zip HEAD
```

## Layout

| Folder | Contents |
|---|---|
| `include/lsi/` | public headers |
| `src/` | implementation |
| `tests/` | GoogleTest unit and concurrency tests; `tests/support/` test helpers |
| `bench/` | benchmark program and script |
| `docs/` | requirements, design, benchmark results |
| `cmake/` | CMake helpers (CPM) |

## Main classes

| Class | Role |
|---|---|
| `Segment` | immutable inverted index of a group of documents |
| `Snapshot` | the index at one version: segments + deleted ids |
| `CowIndex` | copy-on-write index: writers, refresh thread, merger thread |
| `RwLockIndex` | one mutable index behind a readers–writer lock (optional turnstile against writer starvation) |
| `NaiveIndex` | updated in place step by step (wrong on purpose) |
| `ChangeHistory`, `CheckerThread` | rebuild any past version and check results by brute force |
| `RecordingIndex` | decorator that records every change for the checker |
| `BoundedBlockingQueue` | bounded blocking queue; used by the checker and as the merger's wake-up signal |
