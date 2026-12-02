#include "lsi/scoring.hpp"

#include "lsi/tokenizer.hpp"

#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace lsi {

double inverse_document_frequency(std::size_t total_documents, std::size_t documents_with_word) {
    if (documents_with_word == 0) {
        throw std::invalid_argument("inverse_document_frequency: documents_with_word must be >= 1");
    }
    return std::log(1.0 + static_cast<double>(total_documents) /
                              static_cast<double>(documents_with_word));
}

bool ranks_before(const SearchHit& left, const SearchHit& right) {
    if (left.score != right.score) {
        return left.score > right.score;
    }
    return left.document_id < right.document_id;
}

std::vector<SearchHit> rank_top_k(const std::vector<Match>& matches,
                                  const std::vector<double>& word_weights, std::size_t k) {
    std::vector<SearchHit> hits;
    hits.reserve(matches.size());
    for (const Match& match : matches) {
        if (match.term_frequencies.size() != word_weights.size()) {
            throw std::invalid_argument("rank_top_k: one weight per query word is required");
        }
        double score = 0.0;
        // Always sum in the query's word order: the same inputs then give
        // bit-for-bit the same score, which the exact checker relies on.
        for (std::size_t word_index = 0; word_index < word_weights.size(); ++word_index) {
            score += static_cast<double>(match.term_frequencies[word_index]) *
                     word_weights[word_index];
        }
        hits.push_back(SearchHit{match.document_id, score});
    }

    const std::size_t result_count = std::min(k, hits.size());
    std::partial_sort(hits.begin(), hits.begin() + static_cast<std::ptrdiff_t>(result_count),
                      hits.end(), ranks_before);
    hits.resize(result_count);
    return hits;
}

std::vector<SearchHit> search_single_segment(const Segment& segment, std::string_view query,
                                             std::size_t k) {
    const std::vector<std::string> words = parse_query(query);
    const std::vector<Match> matches = segment.find_all(words);
    if (matches.empty()) {
        return {};
    }

    std::vector<double> word_weights;
    word_weights.reserve(words.size());
    for (const std::string& word : words) {
        // Every word has df >= 1 here: there is at least one match.
        word_weights.push_back(
            inverse_document_frequency(segment.document_count(), segment.document_frequency(word)));
    }
    return rank_top_k(matches, word_weights, k);
}

}  // namespace lsi
