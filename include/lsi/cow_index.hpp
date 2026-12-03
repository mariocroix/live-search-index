#pragma once
// The copy-on-write index.
//
//   writer threads        refresh thread (one)                 searcher threads
//   add / update /        every refresh_interval:              search():
//   delete                  1. take all pending changes          1. copy the pointer
//       |                   2. build the next snapshot              to the current
//       v                      (no lock held)                       snapshot
//   pending changes ---->   3. publish: one atomic store  ---->  2. search it
//   (pending_mutex_)
//
// Writers only append a small Change: microseconds. Only the refresh thread
// builds snapshots. Searchers never wait for a build: they copy one pointer
// and work on an immutable snapshot.

#include "lsi/bounded_blocking_queue.hpp"
#include "lsi/change.hpp"
#include "lsi/search_index.hpp"
#include "lsi/snapshot.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace lsi {

struct CowIndexOptions {
    // How often pending changes are published. 100 ms is 10x under the
    // 1-second visibility target.
    std::chrono::milliseconds refresh_interval{100};

    // TEST HOOK, empty in normal use. Called on the refresh thread after a
    // snapshot is built and BEFORE it is published, with its version. Lets a
    // test hold the refresh thread exactly there.
    std::function<void(Version)> before_publish;

    // Background merging: when there are more than max_segments segments,
    // the merger thread merges the smallest ones.
    bool enable_merging = true;
    std::size_t max_segments = 10;

    // TEST HOOK, empty in normal use. Called on the merger thread after the
    // merged segment is built and BEFORE it is installed.
    std::function<void()> before_merge_install;
};

class CowIndex final : public SearchIndex {
public:
    explicit CowIndex(CowIndexOptions options = {});
    // Publishes the changes still pending, then stops the refresh thread.
    ~CowIndex() override;

    SequenceNumber add_document(DocumentId id, std::string text) override;
    SequenceNumber update_document(DocumentId id, std::string text) override;
    SequenceNumber delete_document(DocumentId id) override;

    SearchResult search(std::string_view query, std::size_t k) const override;

    // Asks for an immediate refresh, then waits for the publish.
    void wait_until_visible(SequenceNumber sequence_number) override;

    // Asks for an immediate refresh and returns at once (does not wait).
    void refresh_now();

    // The snapshot searches currently use.
    std::shared_ptr<const Snapshot> current_snapshot() const;

    // How many merges were installed so far, and is one running right now
    // (used by tests and by the benchmark for the "p99 during a merge").
    std::uint64_t merges_completed() const { return merges_completed_.load(); }
    bool merge_in_progress() const { return merge_in_progress_.load(); }

private:
    SequenceNumber record(ChangeKind kind, DocumentId id, std::string text);
    void refresh_loop();
    void build_and_publish(const std::vector<Change>& batch);
    void merge_loop();
    bool merge_once();

    const CowIndexOptions options_;

    // ---- writers -> refresh thread
    std::mutex pending_mutex_;                // guards the four fields below
    std::condition_variable refresh_wakeup_;  // waited on with pending_mutex_
    std::vector<Change> pending_changes_;     // in sequence-number order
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
    std::mutex visible_mutex_;  // guards visible_version_
    std::condition_variable visible_changed_;
    Version visible_version_ = 0;

    // ---- refresh thread -> merger thread: "a new snapshot was published"
    // Capacity 1: many signals while the merger is busy become one.
    BoundedBlockingQueue<int> merge_requests_{1};
    std::atomic<std::uint64_t> merges_completed_{0};
    std::atomic<bool> merge_in_progress_{false};

    // Declared last: the threads start after every field above exists.
    std::thread refresh_thread_;
    std::thread merger_thread_;
};

}  // namespace lsi
