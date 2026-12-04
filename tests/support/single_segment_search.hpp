#pragma once
// The whole search on ONE segment, with the segment's own N and df: parse
// the query, find the matches, weight each word, keep the top k. Only the
// scoring tests use it (the index searches whole snapshots).

#include "lsi/scoring.hpp"
#include "lsi/segment.hpp"
#include "lsi/tokenizer.hpp"

#include <string>
#include <string_view>
#include <vector>

namespace lsi_test {

inline std::vector<lsi::SearchHit> search_single_segment(const lsi::Segment& segment,
                                                         std::string_view query, std::size_t k) {
    const std::vector<std::string> words = lsi::parse_query(query);
    const std::vector<lsi::Match> matches = segment.find_all(words);
    if (matches.empty()) {
        return {};
    }
    std::vector<double> word_weights;
    word_weights.reserve(words.size());
    for (const std::string& word : words) {
        // Every word has df >= 1 here: there is at least one match.
        word_weights.push_back(lsi::inverse_document_frequency(segment.document_count(),
                                                               segment.document_frequency(word)));
    }
    return lsi::rank_top_k(matches, word_weights, k);
}

}  // namespace lsi_test
