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

## Choice: copy-on-write snapshots vs. a readers–writer lock

Both are implemented behind the same interface (`search_index.hpp`) and
measured with the same benchmark (`docs/results/`).

| | Copy-on-write (`CowIndex`) | Readers–writer lock (`RwLockIndex`) |
|---|---|---|
| Does a search wait for a writer? | **No.** It copies one pointer. | Yes, while a change is applied. |
| Does a writer wait for searches? | No. It appends to a list. | Yes, until the searches in progress finish. |
| When is a change visible? | At the next refresh (≤ ~100 ms). | Immediately. |
| Cost | Building snapshots and merging (background threads), more segments to search. | Every search and every write fights for one lock. |

**Chosen: copy-on-write.** The brief requires that searches never block on
indexing; with a readers–writer lock they do, by design. The benchmark also
shows the readers–writer version cannot keep up with the requested write rate
while 8 searchers run (see "changes/s" in the indexers table), while
copy-on-write keeps up. Numbers: see `docs/results/`.

## Key points

1. **Version = sequence number.** A change gets its number under the same mutex
   that appends it to the pending list, so the list is always in number order
   and each refresh publishes a continuous range. A snapshot at version V holds
   exactly the changes 1..V.
2. **Publishing.** Copying a `shared_ptr` is two steps (read the pointer, add 1
   to the count); the snapshot could be freed in between. `std::atomic_load` /
   `std::atomic_store` make it one step. (C++20 has `std::atomic<std::shared_ptr>`.)
   Without them, ThreadSanitizer reports data races (we tried).
3. **Freeing old versions.** A search keeps its own `shared_ptr` to the
   snapshot it started on. When the last one is released, the snapshot (and any
   segment no other snapshot uses) is freed automatically.
4. **Exact df.** N and df count only live documents, so results equal a
   brute-force search exactly. To keep this cheap, each segment knows the words
   of each of its documents, and each snapshot keeps, per segment, how many
   deleted documents contain each word: df = postings size − deleted count.
   (Counting by walking the postings halved search throughput with indexers.)
5. **Merging while changes arrive.** The merger builds the merged segment from
   snapshot V0 without any lock. To install it, it takes the snapshot that is
   current now and marks as deleted in the merged segment every document that
   was deleted since V0. A publish mutex (never taken by searches) stops the
   refresh thread and the merger from overwriting each other's snapshot.
6. **Readers–writer lock and starvation.** On Linux, `std::shared_mutex` lets
   new readers in while a writer waits, so writers starved (a test took over
   60 s). A "turnstile" mutex makes new searches wait behind a waiting writer.
7. **The naive version** locks every single step, so ThreadSanitizer finds no
   data race — but an update is many steps, and searches see mixed states.
   Thread-safe pieces do not make an update atomic.

## Verification

- 104 GoogleTest tests, run in debug, release, AddressSanitizer and
  ThreadSanitizer builds.
- A checker re-runs searches by brute force on the documents alive at the
  result's version (`change_history.hpp`, `checker.hpp`); it is tested by
  feeding it wrong results on purpose.
- The marker test (`alpha-N` / `beta-(N-1)`) detects torn reads.
- Bugs were injected on purpose (df counting deleted documents, no
  copy-on-write of deleted sets, forgetting deletions made during a merge,
  plain `shared_ptr` copy instead of `atomic_load`) to check that the tests
  catch them.
