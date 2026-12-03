#include "lsi/mutable_index.hpp"

#include <algorithm>

namespace lsi {

// Removes the old postings of the document (if any), then adds one posting
// per word of the new text, and remembers the new word list.
void MutableIndex::set_document(DocumentId id, const WordCounts& word_counts) {
    remove_document(id);
    for (const auto& [word, count] : word_counts) {
        postings_by_word_[word][id] = count;
    }
    words_by_document_[id] = word_counts;
}

// Uses the saved word list to find every postings list the document is in.
void MutableIndex::remove_document(DocumentId id) {
    const auto found = words_by_document_.find(id);
    if (found == words_by_document_.end()) {
        return;
    }
    for (const auto& [word, count] : found->second) {
        remove_posting(word, id);
    }
    words_by_document_.erase(found);
}

// Walks the shortest postings list and keeps the documents found in all the
// others (hash lookups). Builds the same Match / weights as the segments do
// and reuses rank_top_k, so the scores are the same doubles.
std::vector<SearchHit> MutableIndex::search(const std::vector<std::string>& words,
                                            std::size_t k) const {
    if (words.empty() || k == 0) {
        return {};
    }
    std::vector<const PostingsMap*> postings_lists;
    std::vector<double> word_weights;
    for (const std::string& word : words) {
        const auto found = postings_by_word_.find(word);
        if (found == postings_by_word_.end() || found->second.empty()) {
            return {};
        }
        postings_lists.push_back(&found->second);
        word_weights.push_back(inverse_document_frequency(document_count(), found->second.size()));
    }

    std::size_t shortest = 0;
    for (std::size_t index = 1; index < postings_lists.size(); ++index) {
        if (postings_lists[index]->size() < postings_lists[shortest]->size()) {
            shortest = index;
        }
    }

    std::vector<Match> matches;
    for (const auto& [id, count] : *postings_lists[shortest]) {
        Match match{id, std::vector<std::uint32_t>(words.size(), 0)};
        bool in_every_list = true;
        for (std::size_t index = 0; index < postings_lists.size(); ++index) {
            const auto found = postings_lists[index]->find(id);
            if (found == postings_lists[index]->end()) {
                in_every_list = false;
                break;
            }
            match.term_frequencies[index] = found->second;
        }
        if (in_every_list) {
            matches.push_back(std::move(match));
        }
    }
    return rank_top_k(matches, word_weights, k);
}

WordCounts MutableIndex::words_of(DocumentId id) const {
    const auto found = words_by_document_.find(id);
    return found == words_by_document_.end() ? WordCounts{} : found->second;
}

void MutableIndex::add_posting(const std::string& word, DocumentId id, std::uint32_t count) {
    postings_by_word_[word][id] = count;
}

// Also drops the word completely once no document has it.
void MutableIndex::remove_posting(const std::string& word, DocumentId id) {
    const auto found = postings_by_word_.find(word);
    if (found == postings_by_word_.end()) {
        return;
    }
    found->second.erase(id);
    if (found->second.empty()) {
        postings_by_word_.erase(found);
    }
}

void MutableIndex::set_words_of(DocumentId id, const WordCounts& word_counts, bool exists) {
    if (exists) {
        words_by_document_[id] = word_counts;
    } else {
        words_by_document_.erase(id);
    }
}

PostingsMap MutableIndex::postings_copy(const std::string& word) const {
    const auto found = postings_by_word_.find(word);
    return found == postings_by_word_.end() ? PostingsMap{} : found->second;
}

std::uint32_t MutableIndex::count_in(const std::string& word, DocumentId id) const {
    const auto found_word = postings_by_word_.find(word);
    if (found_word == postings_by_word_.end()) {
        return 0;
    }
    const auto found_id = found_word->second.find(id);
    return found_id == found_word->second.end() ? 0 : found_id->second;
}

std::size_t MutableIndex::document_frequency(const std::string& word) const {
    const auto found = postings_by_word_.find(word);
    return found == postings_by_word_.end() ? 0 : found->second.size();
}

}  // namespace lsi
