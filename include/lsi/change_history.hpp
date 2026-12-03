#pragma once
// The list of every change ever made, so that the checker can rebuild the
// documents that were alive at any past version V.

#include "lsi/change.hpp"
#include "lsi/types.hpp"

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace lsi {

// word -> how many times it appears in one text
using WordCounts = std::unordered_map<std::string, std::uint32_t>;

// A document alive at some version, with the word counts of its text.
struct LiveDocument {
    DocumentId id = 0;
    std::shared_ptr<const WordCounts> word_counts;
};

class ChangeHistory {
public:
    // Saves one change. Can be called by many threads, in any order.
    void record(const Change& change);

    // The highest N such that changes 1..N are all recorded.
    Version complete_up_to() const;

    // Waits until changes 1..version are all recorded. False on timeout.
    bool wait_until_complete(Version version, std::chrono::milliseconds timeout) const;

    // The documents alive at `version` (all changes up to it must be recorded).
    std::vector<LiveDocument> live_documents_at(Version version) const;

private:
    // One version of one document. word_counts is null if the change deleted it.
    struct Entry {
        SequenceNumber sequence_number = 0;
        std::shared_ptr<const WordCounts> word_counts;
    };

    mutable std::mutex mutex_;
    mutable std::condition_variable completed_;
    std::unordered_map<DocumentId, std::vector<Entry>> entries_by_id_;  // sorted by number
    std::set<SequenceNumber> recorded_after_gap_;  // recorded, but a smaller number is still missing
    Version complete_up_to_ = 0;
};

}  // namespace lsi
