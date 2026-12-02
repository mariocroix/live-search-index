# Live Search Index

A concurrent full-text search index in C++17: documents are added, updated and
deleted while other threads search, and every search sees one exact version of
the index. Course project for *Modeling, Design & Collaborative Development*
(UFAR).

## Build and test

Requires CMake ≥ 3.21 for presets (≥ 3.16 without them) and a C++17 compiler.
GoogleTest is downloaded automatically by CPM on the first configure.

```sh
cmake --preset debug          # configure
cmake --build --preset debug  # build
ctest --preset debug          # run the tests
```

Other presets: `release` (benchmarks), `tsan` (ThreadSanitizer: data races),
`asan` (AddressSanitizer + UBSan: memory errors).

## Layout

| Folder | Contents |
|---|---|
| `include/lsi/` | public headers |
| `src/` | implementation |
| `tests/` | GoogleTest unit and concurrency tests |
| `bench/` | benchmarks |
| `docs/` | requirements, design notes, benchmark results |
| `cmake/` | CMake helpers (CPM) |
