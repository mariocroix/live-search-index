#include "lsi/scoring.hpp"
#include "lsi/segment.hpp"
#include "lsi/tokenizer.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <map>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

using lsi::Document;
using lsi::DocumentId;
using lsi::SearchHit;
using lsi::Segment;
using lsi::inverse_document_frequency;
using lsi::search_single_segment;

namespace {

Segment build_example_segment() {
    return Segment::build({
        Document{1, "concurrent queue"},
        Document{2, "lock-free queue"},
        Document{3, "concurrent map and concurrent queue"},
    });
}

std::vector<DocumentId> ids_of(const std::vector<SearchHit>& hits) {
    std::vector<DocumentId> ids;
    for (const SearchHit& hit : hits) {
        ids.push_back(hit.document_id);
    }
    return ids;
}

}  // namespace

TEST(Idf, ValuesFromTheExplanation) {
    EXPECT_NEAR(inverse_document_frequency(3, 2), std::log(2.5), 1e-12);  // concurrent: 0.916
    EXPECT_NEAR(inverse_document_frequency(3, 3), std::log(2.0), 1e-12);  // queue: 0.693
}

TEST(Idf, RarerWordWeighsMore) {
    EXPECT_GT(inverse_document_frequency(1000, 1), inverse_document_frequency(1000, 500));
}

TEST(Idf, ZeroDocumentFrequencyIsRejected) {
    EXPECT_THROW(inverse_document_frequency(3, 0), std::invalid_argument);
}

// The worked example: doc 3 = 2 x 0.916 + 0.693 = 2.525, doc 1 = 1.609.
TEST(SearchSingleSegment, WorkedExample) {
    const std::vector<SearchHit> hits =
        search_single_segment(build_example_segment(), "concurrent AND queue", 10);
    ASSERT_EQ(ids_of(hits), (std::vector<DocumentId>{3, 1}));
    EXPECT_NEAR(hits[0].score, 2 * std::log(2.5) + std::log(2.0), 1e-12);
    EXPECT_NEAR(hits[1].score, std::log(2.5) + std::log(2.0), 1e-12);
    EXPECT_NEAR(hits[0].score, 2.525, 1e-3);
    EXPECT_NEAR(hits[1].score, 1.609, 1e-3);
}

TEST(SearchSingleSegment, QueryIsCaseInsensitive) {
    EXPECT_EQ(ids_of(search_single_segment(build_example_segment(), "Concurrent AND QUEUE", 10)),
              (std::vector<DocumentId>{3, 1}));
}

TEST(SearchSingleSegment, KeepsOnlyTheTopK) {
    EXPECT_EQ(ids_of(search_single_segment(build_example_segment(), "concurrent AND queue", 1)),
              (std::vector<DocumentId>{3}));
}

TEST(SearchSingleSegment, KLargerThanTheResultsReturnsAll) {
    EXPECT_EQ(search_single_segment(build_example_segment(), "queue", 100).size(), 3u);
}

TEST(SearchSingleSegment, KZeroReturnsNothing) {
    EXPECT_TRUE(search_single_segment(build_example_segment(), "queue", 0).empty());
}

TEST(SearchSingleSegment, EmptyOrUnknownQueryReturnsNothing) {
    EXPECT_TRUE(search_single_segment(build_example_segment(), "", 10).empty());
    EXPECT_TRUE(search_single_segment(build_example_segment(), "AND", 10).empty());
    EXPECT_TRUE(search_single_segment(build_example_segment(), "queue AND stack", 10).empty());
}

TEST(SearchSingleSegment, EqualScoresAreOrderedBySmallerId) {
    const Segment segment = Segment::build({
        Document{7, "queue"},
        Document{2, "queue"},
        Document{5, "queue"},
    });
    EXPECT_EQ(ids_of(search_single_segment(segment, "queue", 10)),
              (std::vector<DocumentId>{2, 5, 7}));
    EXPECT_EQ(ids_of(search_single_segment(segment, "queue", 2)), (std::vector<DocumentId>{2, 5}));
}

TEST(SearchSingleSegment, FindsTheMarkerWordsAsWholeWords) {
    const Segment segment = Segment::build({Document{1, "alpha-5 beta-5"}});
    EXPECT_EQ(search_single_segment(segment, "alpha-5 AND beta-5", 10).size(), 1u);
    EXPECT_TRUE(search_single_segment(segment, "alpha-5 AND beta-4", 10).empty());
    EXPECT_TRUE(search_single_segment(segment, "alpha", 10).empty());
}

// --------------------------------------------------------------------------
// Brute force: no index at all. Read every document, count its words, keep
// the ones that contain every query word, score them with the same formula.
// This is the seed of the Part 4 checker.
// --------------------------------------------------------------------------
namespace {

std::vector<SearchHit> brute_force_search(const std::vector<Document>& documents,
                                          const std::string& query, std::size_t k) {
    const std::vector<std::string> words = lsi::parse_query(query);
    if (words.empty()) {
        return {};
    }

    std::vector<std::map<std::string, std::uint32_t>> counts_per_document;
    for (const Document& document : documents) {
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
        word_weights.push_back(inverse_document_frequency(documents.size(), documents_with_word));
    }

    std::vector<SearchHit> hits;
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
            hits.push_back(SearchHit{documents[index].id, score});
        }
    }
    std::sort(hits.begin(), hits.end(), lsi::ranks_before);
    if (hits.size() > k) {
        hits.resize(k);
    }
    return hits;
}

}  // namespace

TEST(SearchSingleSegment, AgreesWithBruteForceOnRandomDocuments) {
    const std::vector<std::string> vocabulary = {"alpha", "beta", "gamma", "delta", "queue",
                                                 "stack", "lock-free", "map", "tree", "graph"};
    std::mt19937 random_generator(12345);  // fixed seed: the test is repeatable
    std::uniform_int_distribution<std::size_t> pick_word(0, vocabulary.size() - 1);
    std::uniform_int_distribution<int> pick_length(0, 12);

    std::vector<Document> documents;
    for (DocumentId id = 1; id <= 500; ++id) {
        std::string text;
        const int length = pick_length(random_generator);
        for (int word_index = 0; word_index < length; ++word_index) {
            text += vocabulary[pick_word(random_generator)] + " ";
        }
        documents.push_back(Document{id * 7 % 1009, text});  // ids not in order
    }
    const Segment segment = Segment::build(documents);

    std::uniform_int_distribution<int> pick_query_length(1, 3);
    for (int query_index = 0; query_index < 300; ++query_index) {
        std::string query;
        const int query_length = pick_query_length(random_generator);
        for (int word_index = 0; word_index < query_length; ++word_index) {
            if (word_index > 0) query += " AND ";
            query += vocabulary[pick_word(random_generator)];
        }

        const std::vector<SearchHit> expected = brute_force_search(documents, query, 20);
        const std::vector<SearchHit> actual = search_single_segment(segment, query, 20);

        ASSERT_EQ(ids_of(actual), ids_of(expected)) << "query: " << query;
        for (std::size_t index = 0; index < actual.size(); ++index) {
            // Same formula, same order of additions -> exactly the same double.
            EXPECT_EQ(actual[index].score, expected[index].score) << "query: " << query;
        }
    }
}
