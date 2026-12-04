#include "lsi/segment.hpp"

#include "lsi/tokenizer.hpp"

#include <algorithm>
#include <numeric>
#include <stdexcept>

namespace lsi {

Segment Segment::build(const std::vector<Document>& documents) {
    Segment segment;

    segment.document_ids_.reserve(documents.size());
    for (const Document& document : documents) {
        segment.document_ids_.push_back(document.id);
    }
    std::sort(segment.document_ids_.begin(), segment.document_ids_.end());
    const auto first_duplicate = std::adjacent_find(segment.document_ids_.begin(),
                                                    segment.document_ids_.end());
    if (first_duplicate != segment.document_ids_.end()) {
        throw std::invalid_argument("Segment::build: document id " +
                                    std::to_string(*first_duplicate) + " appears twice");
    }

    // Count each word per document, then append one posting per word.
    std::unordered_map<std::string, std::uint32_t> frequency_in_document;
    for (const Document& document : documents) {
        frequency_in_document.clear();
        for (std::string& word : tokenize(document.text)) {
            ++frequency_in_document[std::move(word)];
        }
        for (const auto& [word, term_frequency] : frequency_in_document) {
            segment.postings_by_word_[word].push_back(Posting{document.id, term_frequency});
        }
    }

    // Documents were visited in the caller's order: sort every list by id.
    for (auto& [word, postings_list] : segment.postings_by_word_) {
        std::sort(postings_list.begin(), postings_list.end(),
                  [](const Posting& left, const Posting& right) {
                      return left.document_id < right.document_id;
                  });
    }
    segment.build_words_of_documents();
    return segment;
}

Segment Segment::merge(const std::vector<SegmentPart>& parts) {
    Segment merged;
    for (const SegmentPart& part : parts) {
        for (const DocumentId id : part.segment->document_ids_) {
            if (part.deleted->count(id) == 0) {
                merged.document_ids_.push_back(id);
            }
        }
        for (const auto& [word, postings_list] : part.segment->postings_by_word_) {
            for (const Posting& posting : postings_list) {
                if (part.deleted->count(posting.document_id) == 0) {
                    merged.postings_by_word_[word].push_back(posting);
                }
            }
        }
    }

    std::sort(merged.document_ids_.begin(), merged.document_ids_.end());
    const auto first_duplicate = std::adjacent_find(merged.document_ids_.begin(),
                                                    merged.document_ids_.end());
    if (first_duplicate != merged.document_ids_.end()) {
        throw std::invalid_argument("Segment::merge: live document id " +
                                    std::to_string(*first_duplicate) + " is in two parts");
    }
    for (auto& [word, postings_list] : merged.postings_by_word_) {
        std::sort(postings_list.begin(), postings_list.end(),
                  [](const Posting& left, const Posting& right) {
                      return left.document_id < right.document_id;
                  });
    }
    merged.build_words_of_documents();
    return merged;
}

// Goes through every postings list once and adds the word to each document
// of the list, at the document's position in document_ids_.
void Segment::build_words_of_documents() {
    words_of_documents_.assign(document_ids_.size(), {});
    for (const auto& [word, postings_list] : postings_by_word_) {
        for (const Posting& posting : postings_list) {
            const auto position = std::lower_bound(document_ids_.begin(), document_ids_.end(),
                                                   posting.document_id);
            words_of_documents_[static_cast<std::size_t>(position - document_ids_.begin())]
                .push_back(&word);
        }
    }
}

const std::vector<const std::string*>& Segment::words_of(DocumentId document_id) const {
    static const std::vector<const std::string*> no_words;
    const auto position = std::lower_bound(document_ids_.begin(), document_ids_.end(), document_id);
    if (position == document_ids_.end() || *position != document_id) {
        return no_words;
    }
    return words_of_documents_[static_cast<std::size_t>(position - document_ids_.begin())];
}

const std::string* Segment::stored_word(const std::string& word) const {
    const auto found = postings_by_word_.find(word);
    return found == postings_by_word_.end() ? nullptr : &found->first;
}

const std::vector<Posting>* Segment::postings(const std::string& word) const {
    const auto found = postings_by_word_.find(word);
    return found == postings_by_word_.end() ? nullptr : &found->second;
}

std::size_t Segment::document_frequency(const std::string& word) const {
    const std::vector<Posting>* postings_list = postings(word);
    return postings_list == nullptr ? 0 : postings_list->size();
}

bool Segment::contains(DocumentId document_id) const {
    return std::binary_search(document_ids_.begin(), document_ids_.end(), document_id);
}

// Walks the shortest postings list; each candidate is looked up in the
// other lists (binary search from a cursor that only moves forward). The
// term frequencies are collected in one reused buffer, and a Match (with
// its own vector) is created only for a document that matches every word.
std::vector<Match> Segment::find_all(const std::vector<std::string>& words,
                                     const std::unordered_set<DocumentId>* skip) const {
    std::vector<Match> matches;
    if (words.empty()) {
        return matches;
    }

    // postings_lists[i] belongs to words[i]. A missing word -> no match.
    std::vector<const std::vector<Posting>*> postings_lists;
    postings_lists.reserve(words.size());
    for (const std::string& word : words) {
        const std::vector<Posting>* postings_list = postings(word);
        if (postings_list == nullptr) {
            return matches;
        }
        postings_lists.push_back(postings_list);
    }

    // word_order lists the word indexes from the shortest list to the longest.
    std::vector<std::size_t> word_order(words.size());
    std::iota(word_order.begin(), word_order.end(), std::size_t{0});
    std::sort(word_order.begin(), word_order.end(),
              [&postings_lists](std::size_t left, std::size_t right) {
                  return postings_lists[left]->size() < postings_lists[right]->size();
              });

    const std::vector<Posting>& shortest_list = *postings_lists[word_order.front()];
    // cursors[i]: where to continue searching in postings_lists[i]. Candidates
    // only grow, so a cursor never has to move back.
    std::vector<std::size_t> cursors(words.size(), 0);
    std::vector<std::uint32_t> term_frequencies(words.size(), 0);  // reused for every candidate

    for (const Posting& candidate : shortest_list) {
        if (skip != nullptr && skip->count(candidate.document_id) != 0) {
            continue;
        }
        term_frequencies[word_order.front()] = candidate.term_frequency;

        bool found_in_every_list = true;
        for (std::size_t order_index = 1; order_index < word_order.size(); ++order_index) {
            const std::size_t word_index = word_order[order_index];
            const std::vector<Posting>& postings_list = *postings_lists[word_index];

            const auto search_from =
                postings_list.begin() + static_cast<std::ptrdiff_t>(cursors[word_index]);
            const auto found = std::lower_bound(
                search_from, postings_list.end(), candidate.document_id,
                [](const Posting& posting, DocumentId id) { return posting.document_id < id; });
            cursors[word_index] = static_cast<std::size_t>(found - postings_list.begin());

            if (found == postings_list.end()) {
                return matches;  // this list is used up: no later candidate can match
            }
            if (found->document_id != candidate.document_id) {
                found_in_every_list = false;
                break;
            }
            term_frequencies[word_index] = found->term_frequency;
        }

        if (found_in_every_list) {
            matches.push_back(Match{candidate.document_id, term_frequencies});
        }
    }
    return matches;
}

}  // namespace lsi
