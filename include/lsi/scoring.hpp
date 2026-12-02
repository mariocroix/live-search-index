#pragma once
// Ranking: TF-IDF and the top k.
//
//   score(document) = sum over the query's words of  tf * idf(word)
//   tf           = how many times the word appears in the document
//   idf(word)    = ln(1 + N / df)
//   N            = number of documents in the index
//   df           = number of documents that contain the word
//
// Results are ordered by score, highest first; equal scores by the SMALLER
// document id first, so the same state always gives the same order.
//
// N and df are parameters on purpose: they are counted over the
// whole index at one version, not per segment.

#include "lsi/segment.hpp"
#include "lsi/types.hpp"

#include <cstddef>
#include <string_view>
#include <vector>

namespace lsi {

struct SearchHit {
    DocumentId document_id = 0;
    double score = 0.0;
};

// ln(1 + total_documents / documents_with_word).
// Precondition: documents_with_word >= 1.
double inverse_document_frequency(std::size_t total_documents, std::size_t documents_with_word);

// True if `left` comes before `right` in the results.
bool ranks_before(const SearchHit& left, const SearchHit& right);

// Scores every match -- word_weights[i] is the idf of the query's i-th word,
// matching Match::term_frequencies[i] -- and returns the best `k`, in
// result order. Fewer than k matches -> all of them.
std::vector<SearchHit> rank_top_k(const std::vector<Match>& matches,
                                  const std::vector<double>& word_weights, std::size_t k);

// The whole search on ONE segment: parse the query, find the matches,
// weight each word by the segment's own N and df, keep the top k.
// (Part 2 generalizes this to a snapshot made of several segments.)
std::vector<SearchHit> search_single_segment(const Segment& segment, std::string_view query,
                                             std::size_t k);

}  // namespace lsi
