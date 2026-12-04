# Live Search Index — Design

## Overview

```
writer threads           refresh thread (one)               searcher threads
add / update / delete    every 100 ms:                      search(query, k):
      |                    1. take all pending changes        1. copy the pointer
      v                    2. build the next snapshot            to the current
 pending changes  ------>     (no lock that searches use)        snapshot
 (numbered under          3. publish: atomic pointer swap --> 2. search it
  one mutex)              4. wake the merger
                                     |
                                     v
                          merger thread: merges small or mostly
                          deleted segments in the background
```

- **Segment** (`segment.hpp`): a small inverted index (word → postings sorted by
  document id) that never changes after it is built.
- **Snapshot** (`snapshot.hpp`): the whole index at one version V — a list of
  segments, each with its own set of deleted ids. Never changes after it is
  built. A new snapshot shares every unchanged segment with the previous one
  (`shared_ptr<const Segment>`), so a change only builds a small new segment and
  copies the deleted sets that changed (copy-on-write).
- **CowIndex** (`cow_index.hpp`): the main version. Writers number their change
  and append it to a list; the refresh thread turns the list into the next
  snapshot and publishes it with `std::atomic_store`; searchers read it with
  `std::atomic_load` and work on it without any other lock.
- **SearchIndex** (`search_index.hpp`): the interface of all versions (Strategy
  pattern). It depends only on the result types (`search_result.hpp`), not on
  segments or snapshots. **RecordingIndex** is a Decorator around any of them
  that records every change for the checker.

## Choice: copy-on-write snapshots vs. a readers–writer lock

Both are implemented behind the same interface and measured with the same
benchmark (`docs/results/`).

| | Copy-on-write (`CowIndex`) | Readers–writer lock (`RwLockIndex`) |
|---|---|---|
| Does a search wait for a writer? | **No.** It copies one pointer. | Yes, while a change is applied. |
| Does a writer wait for searches? | No. It appends to a list (it waits only if 100,000 changes are already pending). | Yes, until the searches in progress finish. |
| When is a change visible? | At the next refresh (≤ ~100 ms + build time). | Immediately. |
| Cost | Building snapshots and merging (two background threads), more segments to search, copying deleted sets. | Every search and every write fights for one lock. |

**Chosen: copy-on-write.** The brief requires that searches never block on
indexing; with a readers–writer lock they do, by design. The measurements
show the price of that blocking: both versions accept the 4,000 changes/s, but
with 4 indexers the readers–writer version keeps only **39%** of its own
search throughput (p99 1.7 ms), while copy-on-write keeps **72%** (p99 0.56 ms).

**Reading the numbers fairly.** The two versions also differ in their data
structures (sorted postings vectors vs. hash maps), so their absolute
throughput differs even with no writer at all (179 k vs. 88 k queries/s).
Only the relative numbers ("% of the same version with 0 indexers") compare
the locking strategies. The benchmark runs the versions in alternating
order, so heat in the fanless laptop does not always hurt the same one.

## Key points

1. **Version = sequence number.** A change gets its number under the same mutex
   that appends it to the pending list, so the list is always in number order
   and each refresh publishes a continuous range. A snapshot at version V holds
   exactly the changes 1..V. (If numbers were given out outside the lock,
   change 8 could be appended before change 7, and a snapshot "up to 8" could
   miss 7.) The number is committed only after the append succeeded, so a
   failed append uses up no number (strong exception guarantee).
2. **Publishing.** Copying a `shared_ptr` is two steps (read the pointer, add 1
   to the count); the snapshot could be freed in between. `std::atomic_load` /
   `std::atomic_store` make it one step. Without them, ThreadSanitizer reports
   data races (we tried). **They are not lock-free**
   (`std::atomic_is_lock_free` is false): the standard library protects them
   with a small internal lock, held for a pointer swap. So "searches never
   wait for indexing" means: never for building a snapshot or merging; at
   most a few nanoseconds for a pointer swap. (C++20 has
   `std::atomic<std::shared_ptr>`, which is not guaranteed lock-free either.)
   Every search also adds and removes 1 on the same reference count, one
   shared cache line; at ~20 µs per query this is not the bottleneck. If it
   became one, each searcher could keep its own copy of the pointer and
   reload it only when an atomic version number changes.
3. **Memory ordering.** All atomics use the default (sequentially
   consistent) order. After `wait_until_visible(n)` returns, a search sees
   version ≥ n: the refresh thread stores the snapshot, *then* sets
   `visible_version_` under `visible_mutex_`; the waiter reads it under the
   same mutex, which orders the store before the waiter's next load.
4. **Freeing old versions.** A search keeps its own `shared_ptr` to the
   snapshot it started on. When the last one is released, the snapshot (and any
   segment no other snapshot uses) is freed — on that thread, so a search can
   occasionally pay for freeing a large old segment. The merger also keeps its
   base snapshot alive during a merge.
5. **Exact df.** N and df count only live documents, so results equal a
   brute-force search exactly (bit for bit; `-ffp-contract=off` makes sure the
   score sums are rounded the same way everywhere). To keep this cheap, each
   segment knows the words of each of its documents, and each snapshot keeps,
   per segment, how many deleted documents contain each word: df = postings
   size − deleted count. (Counting by walking the postings halved search
   throughput with indexers.) Lucene does the opposite: deleted documents
   still count in df until a merge removes them — cheaper, but approximate.
6. **Merging while changes arrive.** The merger builds the merged segment from
   snapshot V0 without any lock. To install it, it takes the snapshot that is
   current now and marks as deleted in the merged segment every document that
   was live in V0 but is not live now (deleted, updated, or its whole segment
   dropped). A publish mutex (never taken by searches) stops the refresh
   thread and the merger from overwriting each other's snapshot. Comparing
   segments by pointer is safe (no ABA): the merger owns `shared_ptr`s to its
   input segments, so their addresses cannot be reused meanwhile.
7. **Errors and overload.** A refresh that throws (e.g. `std::bad_alloc`)
   publishes nothing; its batch goes back in front of the pending list, so no
   change is lost, and `wait_until_visible` rethrows the error; the next
   refresh retries. A merge that throws publishes nothing and is retried at
   the next publish. Options that would misbehave (e.g. `max_segments < 2`,
   which made the merger loop forever) are rejected by the constructor.
   Writers wait when 100,000 changes are pending (backpressure), so memory
   stays bounded if writers are faster than the refresh thread.
8. **Readers–writer lock and starvation.** On Linux (glibc),
   `std::shared_mutex` lets new readers in while a writer waits, so writers
   starved: a test took over 60 s, and in the benchmark on Linux the version
   without turnstile accepted 0 changes/s with 8 searchers. A "turnstile"
   mutex makes new searches wait behind a waiting writer. On macOS (libc++)
   `shared_mutex` is designed to let a waiting writer in first, so writers
   are not completely starved there — but in a test with libc++ on Linux
   (2 cores, 8 searchers) writers still got only 114 of the 1,000 changes/s
   asked for without the turnstile. The turnstile costs one extra lock per
   search; the benchmark measures both variants so the choice rests on the
   M1 numbers.
9. **The naive version** locks every single step, so ThreadSanitizer finds no
   data race — but an update is many steps, so searches see mixed states
   (torn reads: a race condition without a data race). Two writers updating
   the same id can also leave postings behind for good (lost updates), which
   is why most of its checked results are wrong, not only the torn ones.

## Known limits (trade-offs kept on purpose)

- **Copying deleted sets.** A delete in a big segment copies that segment's
  whole deleted-id set and deleted-word counts, so a refresh costs
  O(deleted documents in the touched segments), not O(batch). The merger
  rewrites a segment once more than half of it is deleted, which bounds this.
  Lucene uses a bitset of live documents per segment instead.
- **Merge policy.** The smallest segments are merged until about
  `max_segments / 2` remain; a real system uses a tiered policy to avoid
  rewriting the same large segment many times.
- **Visibility is not immediate:** up to ≈ refresh interval + 2 × build time.

## Verification

- 119 GoogleTest tests, run in debug, release, AddressSanitizer + UBSan and
  ThreadSanitizer builds.
- A checker re-runs searches by brute force on the documents alive at the
  result's version (`change_history.hpp`, `checker.hpp`); it is tested by
  feeding it wrong results on purpose, and it reports how much it covered
  (results with hits, number of different versions) so a test cannot pass by
  checking only empty or identical states. It reuses the tokenizer, the idf
  formula and the tie-break rule of the index; those are checked separately
  against hand-computed values (`scoring_test`).
- The marker test (`alpha-N` / `beta-(N-1)`) detects torn reads, and its
  `marker` query detects a document present twice.
- Bugs were injected on purpose (df counting deleted documents, no
  copy-on-write of deleted sets, forgetting deletions made during a merge,
  plain `shared_ptr` copy instead of `atomic_load`, old versions never
  deleted) to check that the tests catch them.
