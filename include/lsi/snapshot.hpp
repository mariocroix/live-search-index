#pragma once
// A snapshot: the whole index at ONE version. Never changes once created.
//
//   Snapshot v5
//   ├── version 5
//   ├── segments, oldest -> newest, each with ITS OWN deleted ids:
//   │     segA (docs 1, 2)   deleted {2}    <- the old text of doc 2
//   │     segC (doc 2)       deleted {}     <- the new text of doc 2
//   └── live documents: 2
//
// Segments and deleted sets are held through shared_ptr<const ...>: a new
// snapshot SHARES everything it did not change with the previous one, and
// a piece is freed when the last snapshot using it is gone.
//
// Invariant: every live document id appears, not deleted, in AT MOST one
// segment. A segment whose documents are all deleted is dropped.

#include "lsi/change.hpp"
#include "lsi/scoring.hpp"
#include "lsi/search_result.hpp"
#include "lsi/segment.hpp"
#include "lsi/types.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace lsi {

using DeletedSet = std::unordered_set<DocumentId>;

// For one segment: word (as stored in the segment) -> how many of the
// deleted documents contain it. Kept up to date with the deleted set, so
// the live df of a word is just "postings size - this count".
using DeletedWordCounts = std::unordered_map<const std::string*, std::uint32_t>;

// One segment as seen by one snapshot: the segment plus the ids that are
// deleted in it at this snapshot's version.
// Invariant: `deleted` and `deleted_word_counts` are never null, `deleted`
// only holds ids of `segment`, and the counts match `deleted`.
struct SegmentView {
    std::shared_ptr<const Segment> segment;
    std::shared_ptr<const DeletedSet> deleted;
    std::shared_ptr<const DeletedWordCounts> deleted_word_counts;

    bool is_live(DocumentId document_id) const;
    std::size_t live_document_count() const;
    // Live documents of this segment that contain `word`.
    std::size_t live_document_frequency(const std::string& word) const;
};

class Snapshot {
public:
    // The empty index: version 0, no segments.
    static std::shared_ptr<const Snapshot> empty();

    // A NEW snapshot = this one + `changes`. This snapshot is not modified.
    // Preconditions (std::invalid_argument otherwise, nothing is built):
    //   - `changes` is not empty;
    //   - sequence numbers strictly increase, the first one > version().
    // The new snapshot's version is the last change's sequence number.
    std::shared_ptr<const Snapshot> with_changes(const std::vector<Change>& changes) const;

    // A NEW snapshot where the segments `inputs` are replaced by `merged`.
    // `merged` was built from `inputs` as they were in `base` (an older or
    // equal snapshot). Documents deleted in `inputs` since `base` (because of
    // changes made during the merge) are marked deleted in `merged` too.
    // The version stays the same: the documents are the same.
    std::shared_ptr<const Snapshot> with_merged_segment(
        const Snapshot& base, const std::vector<std::shared_ptr<const Segment>>& inputs,
        std::shared_ptr<const Segment> merged) const;

    // The top k live documents containing every word of `query`, scored
    // with N and df counted over the live documents of THIS snapshot.
    SearchResult search(std::string_view query, std::size_t k) const;

    ~Snapshot();
    Snapshot(const Snapshot&) = delete;
    Snapshot& operator=(const Snapshot&) = delete;

    // How many Snapshot objects exist right now in the whole program (the
    // published one, plus old ones still used by a search or the merger).
    // Used by the benchmark to check that old versions are really freed.
    static std::size_t alive_count() { return alive_count_.load(); }

    // The highest alive_count() since the last reset_max_alive_count().
    // Exact (updated by every constructor), unlike sampling alive_count().
    static std::size_t max_alive_count() { return max_alive_count_.load(); }
    static void reset_max_alive_count() { max_alive_count_.store(alive_count_.load()); }

    Version version() const { return version_; }
    std::size_t live_document_count() const { return live_document_count_; }
    const std::vector<SegmentView>& segments() const { return segments_; }  // oldest first

private:
    Snapshot(std::vector<SegmentView> segments, Version version);

    std::vector<SegmentView> segments_;
    Version version_ = 0;
    std::size_t live_document_count_ = 0;

    inline static std::atomic<std::size_t> alive_count_{0};
    inline static std::atomic<std::size_t> max_alive_count_{0};
};

// Which segments the merger should merge now (empty: nothing to do).
// If there are more than `max_segments`, picks the smallest ones so that
// about max_segments / 2 remain. A segment with more deleted documents than
// live ones is always picked, to free the space of the deleted ones.
std::vector<std::shared_ptr<const Segment>> choose_segments_to_merge(const Snapshot& snapshot,
                                                                     std::size_t max_segments);

}  // namespace lsi
