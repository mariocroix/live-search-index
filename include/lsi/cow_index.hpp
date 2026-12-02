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

#include "lsi/change.hpp"
#include "lsi/search_index.hpp"
#include "lsi/snapshot.hpp"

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

private:
    SequenceNumber record(ChangeKind kind, DocumentId id, std::string text);
    void refresh_loop();
    void build_and_publish(const std::vector<Change>& batch);

    const CowIndexOptions options_;

    // ---- writers -> refresh thread
    std::mutex pending_mutex_;                // guards the four fields below
    std::condition_variable refresh_wakeup_;  // waited on with pending_mutex_
    std::vector<Change> pending_changes_;     // in sequence-number order
    SequenceNumber last_sequence_number_ = 0;
    bool refresh_requested_ = false;
    bool stopping_ = false;

    // ---- the published snapshot
    // Read and written ONLY through std::atomic_load / std::atomic_store:
    // copying a shared_ptr is two steps (read the pointer, add 1 to the
    // count), and the snapshot could be freed in between.
    std::shared_ptr<const Snapshot> current_snapshot_;

    // ---- refresh thread -> wait_until_visible()
    std::mutex visible_mutex_;  // guards visible_version_
    std::condition_variable visible_changed_;
    Version visible_version_ = 0;

    // Declared last: the thread starts after every field above exists.
    std::thread refresh_thread_;
};

}  // namespace lsi
