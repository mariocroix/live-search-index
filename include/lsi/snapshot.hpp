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
#include "lsi/segment.hpp"
#include "lsi/types.hpp"

#include <cstddef>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace lsi {

using DeletedSet = std::unordered_set<DocumentId>;

// One segment as seen by one snapshot: the segment plus the ids that are
// deleted in it at this snapshot's version.
// Invariant: `deleted` is never null and only holds ids of `segment`.
struct SegmentView {
    std::shared_ptr<const Segment> segment;
    std::shared_ptr<const DeletedSet> deleted;

    bool is_live(DocumentId document_id) const;
    std::size_t live_document_count() const;
    // Live documents of this segment that contain `word`.
    std::size_t live_document_frequency(const std::string& word) const;
};

struct SearchResult {
    std::vector<SearchHit> hits;
    Version version = 0;  // the version the hits were computed on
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

    // The top k live documents containing every word of `query`, scored
    // with N and df counted over the live documents of THIS snapshot.
    SearchResult search(std::string_view query, std::size_t k) const;

    Version version() const { return version_; }
    std::size_t live_document_count() const { return live_document_count_; }
    const std::vector<SegmentView>& segments() const { return segments_; }  // oldest first

private:
    Snapshot(std::vector<SegmentView> segments, Version version);

    std::vector<SegmentView> segments_;
    Version version_ = 0;
    std::size_t live_document_count_ = 0;
};

}  // namespace lsi
