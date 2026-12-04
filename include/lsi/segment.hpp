#pragma once
// A segment: a small inverted index that NEVER changes after it is built.
//
// Built once from a group of documents (Segment::build). After that, every
// method is const and the data is never modified -- which is what will let
// many search threads read one segment at the same time without any lock.
//
// Example, built from
//     doc 1: "concurrent queue"
//     doc 2: "lock-free queue"
//     doc 3: "concurrent map and concurrent queue"
// gives
//     concurrent -> [(1,1), (3,2)]          (document id, term frequency)
//     queue      -> [(1,1), (2,1), (3,1)]
//     lock-free  -> [(2,1)]   map -> [(3,1)]   and -> [(3,1)]
// Every postings list is sorted by document id.
//
// The segment does not know about versions, deletions or scores: it only
// finds which of ITS documents contain all the words, and how often.

#include "lsi/types.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace lsi {

// One entry of a postings list: this document contains the word this many
// times.
struct Posting {
    DocumentId document_id = 0;
    std::uint32_t term_frequency = 0;
};

// A document that contains every word of a query, with how often each word
// appears in it: term_frequencies[i] belongs to the query's i-th word.
struct Match {
    DocumentId document_id = 0;
    std::vector<std::uint32_t> term_frequencies;
};

class Segment;

// One input of Segment::merge: a segment and the ids deleted in it.
struct SegmentPart {
    const Segment* segment = nullptr;
    const std::unordered_set<DocumentId>* deleted = nullptr;
};

class Segment {
public:
    // Builds the index of `documents`.
    // Precondition: no document id appears twice -- otherwise throws
    // std::invalid_argument and builds nothing.
    static Segment build(const std::vector<Document>& documents);

    // Builds one segment from the live documents of several segments: copies
    // every posting whose document is not deleted, then sorts each list.
    // The texts are not needed. Used by the background merger.
    // Precondition: a live id is in at most one part (checked; throws
    // std::invalid_argument otherwise, like build()).
    static Segment merge(const std::vector<SegmentPart>& parts);

    // Copying a whole index by accident would be slow: only moves allowed.
    Segment(const Segment&) = delete;
    Segment& operator=(const Segment&) = delete;
    Segment(Segment&&) = default;
    Segment& operator=(Segment&&) = default;

    // The postings list of `word`, or nullptr if no document here has it.
    const std::vector<Posting>* postings(const std::string& word) const;

    // How many of this segment's documents contain `word`.
    std::size_t document_frequency(const std::string& word) const;

    // The documents of this segment that contain EVERY word of `words`,
    // sorted by document id. An empty `words` matches nothing. Documents in
    // `skip` (if given: the deleted ids) are left out before any work is
    // done for them.
    std::vector<Match> find_all(const std::vector<std::string>& words,
                                const std::unordered_set<DocumentId>* skip = nullptr) const;

    // The words of one document of this segment, as pointers to the words
    // stored in this segment (empty if the id is not here). Lets the
    // snapshot know which df to lower when a document is deleted.
    const std::vector<const std::string*>& words_of(DocumentId document_id) const;

    // The address of `word` as stored in this segment, or nullptr. Two
    // lookups of the same word give the same address, so it can be used
    // as a cheap key.
    const std::string* stored_word(const std::string& word) const;

    std::size_t document_count() const { return document_ids_.size(); }
    const std::vector<DocumentId>& document_ids() const { return document_ids_; }  // sorted
    bool contains(DocumentId document_id) const;

private:
    Segment() = default;
    void build_words_of_documents();

    std::unordered_map<std::string, std::vector<Posting>> postings_by_word_;
    std::vector<DocumentId> document_ids_;
    // words_of_documents_[i]: the words of document_ids_[i]. The pointers
    // point at the keys of postings_by_word_; an unordered_map never moves
    // its elements (not on rehash, not when the map itself is moved), so
    // they stay valid as long as the segment exists.
    std::vector<std::vector<const std::string*>> words_of_documents_;
};

}  // namespace lsi
