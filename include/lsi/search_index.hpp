#pragma once
// The interface every version of the index implements:
//   - CowIndex      copy-on-write snapshots (the main one, Part 3)
//   - RwLockIndex   one index behind a readers-writer lock (Part 5)
//   - NaiveIndex    changed in place, no protection: broken on purpose (Part 5)
// Tests and benchmarks are written once, against this interface (Strategy
// pattern, Day 1).
//
// Names follow the project style: add_document is the brief's addDocument.

#include "lsi/snapshot.hpp"
#include "lsi/types.hpp"

#include <cstddef>
#include <string>
#include <string_view>

namespace lsi {

class SearchIndex {
public:
    virtual ~SearchIndex() = default;

    SearchIndex(const SearchIndex&) = delete;
    SearchIndex& operator=(const SearchIndex&) = delete;

    // Each change gets the next sequence number (1, 2, 3, ...), returned to
    // the caller. Safe to call from any number of threads.
    virtual SequenceNumber add_document(DocumentId id, std::string text) = 0;
    virtual SequenceNumber update_document(DocumentId id, std::string text) = 0;
    virtual SequenceNumber delete_document(DocumentId id) = 0;

    // Top k for `query`, and the version V they were computed on: every
    // change numbered <= V is included, none after. Safe from any thread.
    virtual SearchResult search(std::string_view query, std::size_t k) const = 0;

    // Returns when every change numbered <= `sequence_number` is visible to
    // search(). Throws std::invalid_argument for a number not given out yet
    // (it would wait forever).
    virtual void wait_until_visible(SequenceNumber sequence_number) = 0;

protected:
    SearchIndex() = default;
};

}  // namespace lsi
