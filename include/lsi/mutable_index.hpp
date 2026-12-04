#pragma once
// A normal inverted index that is changed in place: word -> {doc -> count}.
// It is NOT thread-safe by itself; RwLockIndex and NaiveIndex add the
// locking around it (in two different ways).
//
// Invariant (after every public call): a document is in words_by_document_
// exactly when it has a posting for each of its words, with the same counts.

#include "lsi/scoring.hpp"
#include "lsi/tokenizer.hpp"
#include "lsi/types.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace lsi {

// doc id -> how many times the word appears in it
using PostingsMap = std::unordered_map<DocumentId, std::uint32_t>;

class MutableIndex {
public:
    // Adds the document, or replaces its words if it already exists.
    void set_document(DocumentId id, const WordCounts& word_counts);

    // Removes the document. Does nothing if it does not exist.
    void remove_document(DocumentId id);

    // Top k documents that contain every word, scored like the other
    // versions (N and df over the current documents).
    std::vector<SearchHit> search(const std::vector<std::string>& words, std::size_t k) const;

    std::size_t document_count() const { return words_by_document_.size(); }

private:
    // --- single steps, for NaiveIndex only. Each one alone can leave the
    // two maps below disagreeing (that is the point of NaiveIndex), so they
    // are private: no other caller can break the invariant.
    friend class NaiveIndex;

    // The words of a document right now (empty if it does not exist).
    WordCounts words_of(DocumentId id) const;
    // Puts (id, count) in the word's postings.
    void add_posting(const std::string& word, DocumentId id, std::uint32_t count);
    // Takes id out of the word's postings.
    void remove_posting(const std::string& word, DocumentId id);
    // Saves the document's word list, or forgets the document if `exists` is false.
    void set_words_of(DocumentId id, const WordCounts& word_counts, bool exists);
    // A copy of the word's postings (empty if no document has the word).
    PostingsMap postings_copy(const std::string& word) const;
    // Does the document contain the word, and how many times (0 = no).
    std::uint32_t count_in(const std::string& word, DocumentId id) const;
    std::size_t document_frequency(const std::string& word) const;

    std::unordered_map<std::string, PostingsMap> postings_by_word_;
    std::unordered_map<DocumentId, WordCounts> words_by_document_;
};

}  // namespace lsi
