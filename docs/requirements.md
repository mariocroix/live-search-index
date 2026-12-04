# Live Search Index — Requirements

**Tested on:** Apple M1 (ARM64), 8 cores (4 performance + 4 efficiency), 8 GB RAM,
macOS (Darwin 25.6.0), Apple Clang 21, fanless MacBook Air, plugged in. Release build.
Every benchmark number is the median of 5 runs.

**Build requirements:** C++17, CMake ≥ 3.16 (≥ 3.21 to use the presets in
`CMakePresets.json`), GoogleTest fetched by CPM.

**Measured values** come from `docs/results/results-2026-12-03-1525.md`. Rows
marked ⟳ were measured with the first version of the benchmark; the benchmark
was then corrected (see "How each number is measured") and those rows must be
updated from the next `bench/run_all.sh` run.

**Benchmark setup:** 50,000 synthetic articles (80–200 words each, Zipf-distributed
vocabulary of 20,000 words; "concurrent" and "queue" each in 10% of articles).
Searchers run a mix of 100 queries (`concurrent AND queue`, the one-word queries
`concurrent` and `queue`, and random pairs of common words), top 10. Indexers make
1,000 changes per second each (70% update, 20% add, 10% delete).

## Functional requirements

| # | Requirement | How it is checked |
|---|---|---|
| F1 | `add_document(id, text)`, `update_document(id, text)`, `delete_document(id)`. Every change gets the next sequence number (1, 2, 3, …). Adding an existing id replaces it; deleting a missing id changes nothing but is still numbered. | `cow_index_test`, `implementations_test` |
| F2 | `search(query, k)` returns the top k documents that contain **all** query words (`AND`), ranked by TF-IDF: score = Σ tf × ln(1 + N/df); equal scores ordered by smaller id. It also returns the version V the result belongs to. | `scoring_test`, `snapshot_test` (hand-computed scores, brute-force comparison) |
| F3 | Every search sees the **exact** state at one version V: all changes numbered ≤ V, none after. N and df are counted over the documents alive at V. | Checker thread: re-runs searches by brute force on the documents alive at V and compares ids, order and scores exactly; the tests also require that the checks covered ≥ 20 different versions and ≥ 100 results with hits (`checker_test`, `implementations_test`, `merger_test`) |
| F4 | A deleted document disappears from results from the version that deleted it; an updated document is found only by its new text. Never half of an update, never two versions of one document. | Checker (deletions and updates at every version). Marker test: one document always holds `marker alpha-N beta-N`; `alpha-N AND beta-(N-1)` must never match (torn update), and `marker` must never return more than one document (old version left alive) |
| F5 | A change becomes searchable within 1 second. | `CowIndex.NewDocumentIsSearchableWithinOneSecond`; benchmark (N4) |
| F6 | Searches never wait for indexing (copy-on-write version): building a new snapshot and merging happen with no lock that searches take. (The only shared lock is the one inside `std::atomic_load`/`atomic_store` of a `shared_ptr`, held for a pointer swap.) | `CowIndex.SearchesAndWritersDoNotWaitForARefreshInProgress` (refresh thread held by a gate, search returns in < 200 ms); `Merger.ChangesMadeDuringAMergeAreNotLost` (same for a merge) |
| F7 | A background thread merges small segments (and rewrites segments that are more than half deleted) without stopping searches; changes made during a merge are not lost. | `merger_test` (merge held by a gate while documents are deleted/updated) |
| F8 | An old version is freed when the last search using it ends. | `CowIndex.OldSnapshotIsFreedWhenTheLastUserLetsGo`, `CowIndex.OnlyTheCurrentSnapshotIsLeftAfterABusyRun`, `Snapshot.SegmentIsFreedWhenNoSnapshotUsesIt`; benchmark (N6) |
| F9 | Three versions behind one interface: copy-on-write (main), readers–writer lock (comparison), naive in-place (shows torn results). | `implementations_test` runs the same tests on all of them |
| F10 | Errors and overload: a failed refresh loses no change (it is retried, and `wait_until_visible` reports the error); a failed merge publishes nothing and is retried; bad options are rejected; writers wait (backpressure) when 100,000 changes are already pending. | `CowIndex.FailedRefreshIsReportedAndRetriedWithoutLosingChanges`, `Merger.FailedMergeIsCountedAndTheMergerKeepsWorking`, `CowIndex.RejectsOptionsThatWouldMisbehave`, `CowIndex.FullPendingListMakesTheWriterWaitForARefreshNotForever` |

## Non-functional requirements

| # | Type | Requirement (target) | Measured |
|---|---|---|---|
| N1 | Performance | ≥ 20,000 queries/s with 8 searchers and no indexer | **181,753 queries/s** ✅ |
| N2 | Performance under writes | With 4 indexers (4,000 changes/s), copy-on-write keeps ≥ 50% of the N1 throughput | **72%** (129,008 / 178,631 queries/s) ✅ — readers–writer lock: 39% |
| N3 | Latency | p99 search latency ≤ 10 ms with 4 indexers; ≤ 20 ms for searches started during a merge | **558 µs** ✅ / **714 µs** ✅ |
| N4 ⟳ | Freshness | A new document is searchable after ≤ 1 s (p99 and max) | p50 67 ms, p99 80 ms, **max 87 ms** ✅ — see note: the true worst case is ≈ 100 ms + 2 × build time |
| N5 | Scalability | ≥ 3× higher throughput with 8 searchers than with 1 (the M1's 4 efficiency cores are slower, so 8× is not possible) | **5.11×** ✅ |
| N6 ⟳ | Memory (old versions) | Snapshots alive at once ≤ searchers + 2 (= 10) | **3** ✅ (sampled every 0.2 ms: a lower bound; now counted exactly) |
| N7 ⟳ | Memory (index) | Copy-on-write index ≤ 10 KB per document | **5,162 bytes/document** ✅ (resident memory; now measured as heap bytes in use) |
| N8 ⟳ | Reliability | 0 wrong results among ≥ 100,000 checked searches covering many versions, 0 torn and 0 duplicated among ≥ 1,000,000 marker searches, for copy-on-write and readers–writer. The naive version must show wrong and torn results. | Copy-on-write: 211,636 checked / **0 wrong**, 21,486,486 marker / **0 torn**; readers–writer: 197,200 / **0**, 10,326,594 / **0**; naive: 455,508 wrong, 59 torn ✅ — see note on coverage |
| N9 | Write throughput | Copy-on-write sustains the 4,000 changes/s asked for | **4,000 changes/s** accepted ✅; that they are also *published* in time is shown by N4 |

Notes on the ⟳ rows (what changed in the benchmark and why):

- **N4.** The first probe waited a fixed 50 ms between probes, which put it in step
  with the 100 ms refresh cycle, so it always measured the same point of the
  cycle; a measured maximum (87 ms) *below* the refresh interval shows this.
  The probe now waits a random 0–150 ms. Worst case by reasoning: a change
  that arrives just after the refresh thread took the list waits for that
  build, then the 100 ms interval, then its own build.
- **N6.** Now counted exactly: every `Snapshot` constructor raises a maximum
  with compare-and-swap (`Snapshot::max_alive_count`).
- **N7.** Resident memory also counts memory that was freed but kept by
  `malloc` (for copy-on-write, the 50,000 article texts waiting in the pending
  list). Now measured as heap bytes in use (`malloc_zone_statistics`) after
  merges have settled; resident memory is printed next to it for comparison.
- **N8.** In the first benchmark, the copy-on-write index refreshed every
  100 ms while the writers finished in a few milliseconds, so most checked
  results were empty results at 1–2 versions. The correctness suite now uses
  a 2 ms refresh and a 50 µs pause between changes, and reports how many
  results had hits and how many versions were checked. (An injected bug —
  old versions never deleted — went unnoticed by the old workload in 1 run
  out of 3, and is caught by the new one every time.)

### How each number is measured

- **N1, N2, N3, N9** — `lsi_bench --suite indexers`: fresh index, 50,000 articles
  loaded, merges settled, 1 s warm-up, 5 s measured. Each search is timed with
  `steady_clock`. The versions run in alternating order (copy-on-write,
  readers–writer, readers–writer without turnstile, …) so heat in the fanless
  laptop does not always hurt the same one. p99 is also given separately for
  one-word queries (expensive: 10% of the articles match) and two-word queries.
- **N3 during a merge** — `lsi_bench --suite merge`: searches that started while
  the merger was running (`CowIndex::merge_in_progress()`) are timed separately.
- **N4** — a probe thread adds a document with a unique word, searches for it
  every 1 ms until it is found, then waits a random 0–150 ms.
- **N5** — `lsi_bench --suite scaling`: 1, 2, 4, 8 searchers, no indexer.
- **N6** — exact maximum of live `Snapshot` objects during the measured time.
- **N7** — heap bytes in use before and after loading the articles, one
  process per version.
- **N8** — `lsi_bench --suite correctness`: the checked workload and the marker
  workload from the tests, repeated for 10 s per version.
- Data races: the whole test suite also runs under ThreadSanitizer
  (`cmake --preset tsan`), with no reports, and under AddressSanitizer + UBSan.
