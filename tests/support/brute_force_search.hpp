#pragma once
// Brute-force search for tests: NO index at all. Read every document, count
// its words, keep the ones that contain every query word, score them with
// the same formula as the index. If the index is right, both agree exactly
// -- ids, order, and scores bit for bit.
//
// Used by scoring_test (one segment) and snapshot_test (many segments with
// deletions); it is the seed of the Part 4 checker.

#include "lsi/scoring.hpp"
#include "lsi/tokenizer.hpp"
#include "lsi/types.hpp"

#include <algorithm>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace lsi_test {

inline std::vector<lsi::SearchHit> brute_force_search(const std::vector<lsi::Document>& documents,
                                                      const std::string& query, std::size_t k) {
    const std::vector<std::string> words = lsi::parse_query(query);
    if (words.empty() || k == 0) {
        return {};
    }

    std::vector<std::map<std::string, std::uint32_t>> counts_per_document;
    counts_per_document.reserve(documents.size());
    for (const lsi::Document& document : documents) {
        std::map<std::string, std::uint32_t> counts;
        for (const std::string& word : lsi::tokenize(document.text)) {
            ++counts[word];
        }
        counts_per_document.push_back(std::move(counts));
    }

    std::vector<double> word_weights;
    for (const std::string& word : words) {
        std::size_t documents_with_word = 0;
        for (const auto& counts : counts_per_document) {
            documents_with_word += counts.count(word);
        }
        if (documents_with_word == 0) {
            return {};
        }
        word_weights.push_back(
            lsi::inverse_document_frequency(documents.size(), documents_with_word));
    }

    std::vector<lsi::SearchHit> hits;
    for (std::size_t index = 0; index < documents.size(); ++index) {
        const auto& counts = counts_per_document[index];
        double score = 0.0;
        bool has_every_word = true;
        for (std::size_t word_index = 0; word_index < words.size(); ++word_index) {
            const auto found = counts.find(words[word_index]);
            if (found == counts.end()) {
                has_every_word = false;
                break;
            }
            score += static_cast<double>(found->second) * word_weights[word_index];
        }
        if (has_every_word) {
            hits.push_back(lsi::SearchHit{documents[index].id, score});
        }
    }
    std::sort(hits.begin(), hits.end(), lsi::ranks_before);
    if (hits.size() > k) {
        hits.resize(k);
    }
    return hits;
}

inline std::vector<lsi::DocumentId> ids_of(const std::vector<lsi::SearchHit>& hits) {
    std::vector<lsi::DocumentId> ids;
    ids.reserve(hits.size());
    for (const lsi::SearchHit& hit : hits) {
        ids.push_back(hit.document_id);
    }
    return ids;
}

}  // namespace lsi_test
