# Live Search Index — Requirements

Measured values marked **TBD** are filled in from `docs/results/` after running
`bench/run_all.sh` on the test machine.

**Tested on:** Apple M1 (ARM64), 8 cores (4 performance + 4 efficiency), 8 GB RAM,
macOS (Darwin 25.6.0), fanless MacBook Air, plugged in. Release build.
Every benchmark number is the median of 5 runs.

**Benchmark setup:** 50,000 synthetic articles (80–200 words each, Zipf-distributed
vocabulary of 20,000 words; "concurrent" and "queue" each in 10% of articles).
Searchers run a mix of 100 queries (`concurrent AND queue` and random pairs of
common words), top 10. Indexers make 1,000 changes per second each
(70% update, 20% add, 10% delete).

## Functional requirements

| # | Requirement | How it is checked |
|---|---|---|
| F1 | `add_document(id, text)`, `update_document(id, text)`, `delete_document(id)`. Every change gets the next sequence number (1, 2, 3, …). Adding an existing id replaces it; deleting a missing id changes nothing but is still numbered. | `cow_index_test`, `implementations_test` |
| F2 | `search(query, k)` returns the top k documents that contain **all** query words (`AND`), ranked by TF-IDF: score = Σ tf × ln(1 + N/df); equal scores ordered by smaller id. It also returns the version V the result belongs to. | `scoring_test`, `snapshot_test` (hand-computed scores, brute-force comparison) |
| F3 | Every search sees the **exact** state at one version V: all changes numbered ≤ V, none after. N and df are counted over the documents alive at V. | Checker thread: re-runs searches by brute force on the documents alive at V and compares ids, order and scores exactly (`checker_test`, `implementations_test`, `merger_test`) |
| F4 | A deleted document disappears from results from the version that deleted it; an updated document is found only by its new text. Never half of an update. | Marker test: one document always holds `alpha-N beta-N`; a search for `alpha-N AND beta-(N-1)` must never match |
| F5 | A change becomes searchable within 1 second. | `CowIndex.NewDocumentIsSearchableWithinOneSecond`; benchmark (N4) |
| F6 | Searches never wait for indexing (copy-on-write version): building a new snapshot happens with no lock that searches take. | `CowIndex.SearchesAndWritersDoNotWaitForARefreshInProgress` (refresh thread held by a gate, search returns in < 200 ms) |
| F7 | A background thread merges small segments (and rewrites segments that are more than half deleted) without stopping searches; changes made during a merge are not lost. | `merger_test` (merge held by a gate while documents are deleted/updated) |
| F8 | An old version is freed when the last search using it ends. | `Snapshot.SegmentIsFreedWhenNoSnapshotUsesIt`; benchmark (N6) |
| F9 | Three versions behind one interface: copy-on-write (main), readers–writer lock (comparison), naive in-place (shows torn results). | `implementations_test` runs the same tests on all three |

## Non-functional requirements

| # | Type | Requirement (target) | Measured |
|---|---|---|---|
| N1 | Performance | ≥ 20,000 queries/s with 8 searchers and no indexer | **TBD** |
| N2 | Performance under writes | With 4 indexers (4,000 changes/s), copy-on-write keeps ≥ 50% of the N1 throughput | **TBD** |
| N3 | Latency | p99 search latency ≤ 10 ms with 4 indexers; ≤ 20 ms for searches started during a merge | **TBD** / **TBD** |
| N4 | Freshness | A new document is searchable after ≤ 1 s (p99 and max) | **TBD** |
| N5 | Scalability | ≥ 3× higher throughput with 8 searchers than with 1 (the M1's 4 efficiency cores are slower, so 8× is not possible) | **TBD** |
| N6 | Memory (old versions) | Snapshots alive at once ≤ searchers + 2 (= 10) | **TBD** |
| N7 | Memory (index) | Copy-on-write index ≤ 10 KB per document | **TBD** |
| N8 | Reliability | 0 wrong results among ≥ 100,000 checked searches, and 0 torn among ≥ 1,000,000 marker searches, for copy-on-write and readers–writer. The naive version must show wrong and torn results. | **TBD** |
| N9 | Write throughput | Copy-on-write sustains the 4,000 changes/s asked for | **TBD** |

### How each number is measured

- **N1, N2, N3, N9** — `lsi_bench --suite indexers`: fresh index, 50,000 articles
  loaded, 1 s warm-up, 5 s measured. Each search is timed with `steady_clock`.
- **N3 during a merge** — `lsi_bench --suite merge`: searches that started while
  the merger was running (`CowIndex::merge_in_progress()`) are timed separately.
- **N4** — a probe thread adds a document with a unique word every ~50 ms and
  searches for it every 1 ms until it is found.
- **N5** — `lsi_bench --suite scaling`: 1, 2, 4, 8 searchers, no indexer.
- **N6** — a counter of live `Snapshot` objects, sampled every 0.2 ms.
- **N7** — resident memory of the process before and after loading the
  articles, one process per version.
- **N8** — `lsi_bench --suite correctness`: the checked workload and the marker
  workload from the tests, repeated for 10 s per version.
- Data races: the whole test suite also runs under ThreadSanitizer
  (`cmake --preset tsan`), with no reports.
