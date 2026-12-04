#pragma once
// The copy-on-write index.
//
//   writer threads        refresh thread (one)                 searcher threads
//   add / update /        every refresh_interval:              search():
//   delete                  1. take all pending changes          1. copy the pointer
//       |                   2. build the next snapshot              to the current
//       v                      (no lock that searches take)         snapshot
//   pending changes ---->   3. publish: one atomic store  ---->  2. search it
//   (pending_mutex_)
//
// Writers only append a small Change: microseconds (they wait only if
// max_pending_changes are already waiting -- backpressure). Only the
// refresh thread builds snapshots. Searchers never wait for a build or a
// merge: they copy one pointer and work on an immutable snapshot.
//
// What "never wait" means exactly: std::atomic_load on a shared_ptr is not
// lock-free (the standard library guards it with a small internal lock that
// atomic_store also takes for a pointer swap). So a search can wait a few
// nanoseconds for a swap, never for building or merging.

#include "lsi/bounded_blocking_queue.hpp"
#include "lsi/change.hpp"
#include "lsi/search_index.hpp"
#include "lsi/snapshot.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace lsi {

struct CowIndexOptions {
    // How often pending changes are published. 100 ms is 10x under the
    // 1-second visibility target. Must be > 0.
    std::chrono::milliseconds refresh_interval{100};

    // Backpressure: a writer waits (and asks for an immediate refresh) when
    // this many changes are already waiting to be published, so memory
    // stays bounded if writers are faster than the refresh thread. Must be >= 1.
    std::size_t max_pending_changes = 100'000;

    // TEST HOOK, empty in normal use. Called on the refresh thread after a
    // snapshot is built and BEFORE it is published, with its version. Lets a
    // test hold the refresh thread exactly there (or make it fail).
    std::function<void(Version)> before_publish;

    // Background merging: when there are more than max_segments segments,
    // the merger thread merges the smallest ones. Must be >= 2 (with 0 or 1
    // there would always be "too many" segments and the merger would never stop).
    bool enable_merging = true;
    std::size_t max_segments = 10;

    // TEST HOOK, empty in normal use. Called on the merger thread after the
    // merged segment is built and BEFORE it is installed.
    std::function<void()> before_merge_install;
};

class CowIndex final : public SearchIndex {
public:
    // Throws std::invalid_argument if an option is out of range (see above).
    explicit CowIndex(CowIndexOptions options = {});
    // Publishes the changes still pending, then stops both threads.
    ~CowIndex() override;

    SequenceNumber add_document(DocumentId id, std::string text) override;
    SequenceNumber update_document(DocumentId id, std::string text) override;
    SequenceNumber delete_document(DocumentId id) override;

    SearchResult search(std::string_view query, std::size_t k) const override;

    // Asks for an immediate refresh, then waits for the publish. If a
    // refresh FAILS while waiting (e.g. std::bad_alloc), rethrows that
    // error; the changes are not lost: they stay pending and are retried.
    void wait_until_visible(SequenceNumber sequence_number) override;

    // Asks for an immediate refresh and returns at once (does not wait).
    void refresh_now();

    // The snapshot searches currently use.
    std::shared_ptr<const Snapshot> current_snapshot() const;

    // Statistics for tests and the benchmark.
    std::uint64_t merges_completed() const { return merges_completed_.load(); }
    bool merge_in_progress() const { return merge_in_progress_.load(); }
    std::uint64_t refresh_failures() const { return refresh_failures_.load(); }
    std::uint64_t merge_failures() const { return merge_failures_.load(); }

private:
    SequenceNumber record(ChangeKind kind, DocumentId id, std::string text);
    void refresh_loop();
    void build_and_publish(const std::vector<Change>& batch);
    void put_back(std::vector<Change>& batch);
    void report_refresh_failure(std::exception_ptr error);
    void merge_loop();
    bool merge_once();
    void stop_refresh_thread();

    const CowIndexOptions options_;

    // ---- writers -> refresh thread
    std::mutex pending_mutex_;                  // guards the four fields below
    std::condition_variable refresh_wakeup_;    // refresh thread waits here (pending_mutex_)
    std::condition_variable pending_has_room_;  // writers wait here when the list is full
    std::vector<Change> pending_changes_;       // in sequence-number order
    SequenceNumber last_sequence_number_ = 0;
    bool refresh_requested_ = false;
    bool stopping_ = false;

    // ---- the published snapshot
    // The refresh thread and the merger both publish new snapshots; this
    // mutex makes "read current, build next, publish" one step for each,
    // so neither can overwrite the other's work. Searches never take it.
    std::mutex publish_mutex_;

    // Read and written ONLY through std::atomic_load / std::atomic_store:
    // copying a shared_ptr is two steps (read the pointer, add 1 to the
    // count), and the snapshot could be freed in between.
    std::shared_ptr<const Snapshot> current_snapshot_;

    // ---- refresh thread -> wait_until_visible()
    std::mutex visible_mutex_;  // guards the three fields below
    std::condition_variable visible_changed_;
    Version visible_version_ = 0;
    std::uint64_t failure_generation_ = 0;  // +1 at every failed refresh
    std::exception_ptr last_refresh_error_;

    // ---- refresh thread -> merger thread: "a new snapshot was published"
    // Capacity 1: many signals while the merger is busy become one.
    BoundedBlockingQueue<int> merge_requests_{1};
    std::atomic<std::uint64_t> merges_completed_{0};
    std::atomic<bool> merge_in_progress_{false};
    std::atomic<std::uint64_t> refresh_failures_{0};
    std::atomic<std::uint64_t> merge_failures_{0};

    // Last: destroyed first. Both are joined in the destructor anyway.
    std::thread refresh_thread_;
    std::thread merger_thread_;
};

}  // namespace lsi
