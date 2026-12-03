#include "lsi/segment.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <stdexcept>
#include <string>
#include <vector>

using lsi::Document;
using lsi::DocumentId;
using lsi::Match;
using lsi::Posting;
using lsi::Segment;

namespace {

// The example from the explanation (documents given out of id order on
// purpose: the segment must sort them).
Segment build_example_segment() {
    return Segment::build({
        Document{3, "concurrent map and concurrent queue"},
        Document{1, "concurrent queue"},
        Document{2, "lock-free queue"},
    });
}

std::vector<DocumentId> ids_of(const std::vector<Match>& matches) {
    std::vector<DocumentId> ids;
    for (const Match& match : matches) {
        ids.push_back(match.document_id);
    }
    return ids;
}

void expect_postings(const Segment& segment, const std::string& word,
                     const std::vector<std::pair<DocumentId, std::uint32_t>>& expected) {
    const std::vector<Posting>* postings_list = segment.postings(word);
    ASSERT_NE(postings_list, nullptr) << "no postings for '" << word << "'";
    ASSERT_EQ(postings_list->size(), expected.size()) << "word '" << word << "'";
    for (std::size_t index = 0; index < expected.size(); ++index) {
        EXPECT_EQ((*postings_list)[index].document_id, expected[index].first);
        EXPECT_EQ((*postings_list)[index].term_frequency, expected[index].second);
    }
}

}  // namespace

TEST(Segment, BuildsThePostingsOfTheExample) {
    const Segment segment = build_example_segment();
    expect_postings(segment, "concurrent", {{1, 1}, {3, 2}});
    expect_postings(segment, "queue", {{1, 1}, {2, 1}, {3, 1}});
    expect_postings(segment, "lock-free", {{2, 1}});
    expect_postings(segment, "map", {{3, 1}});
    expect_postings(segment, "and", {{3, 1}});
}

TEST(Segment, CountsDocuments) {
    const Segment segment = build_example_segment();
    EXPECT_EQ(segment.document_count(), 3u);
    EXPECT_EQ(segment.document_ids(), (std::vector<DocumentId>{1, 2, 3}));
    EXPECT_TRUE(segment.contains(2));
    EXPECT_FALSE(segment.contains(4));
    EXPECT_EQ(segment.document_frequency("queue"), 3u);
    EXPECT_EQ(segment.document_frequency("concurrent"), 2u);
    EXPECT_EQ(segment.document_frequency("missing"), 0u);
}

TEST(Segment, UnknownWordHasNoPostings) {
    EXPECT_EQ(build_example_segment().postings("stack"), nullptr);
}

TEST(Segment, EmptySegmentIsValid) {
    const Segment segment = Segment::build({});
    EXPECT_EQ(segment.document_count(), 0u);
    EXPECT_TRUE(segment.find_all({"queue"}).empty());
}

TEST(Segment, DocumentWithNoWordsIsCountedButMatchesNothing) {
    const Segment segment = Segment::build({Document{1, "!!!"}, Document{2, "queue"}});
    EXPECT_EQ(segment.document_count(), 2u);
    EXPECT_EQ(ids_of(segment.find_all({"queue"})), (std::vector<DocumentId>{2}));
}

TEST(Segment, DuplicateIdIsRejected) {
    EXPECT_THROW(Segment::build({Document{7, "a"}, Document{7, "b"}}), std::invalid_argument);
}

TEST(SegmentFindAll, IntersectsTheExample) {
    const std::vector<Match> matches = build_example_segment().find_all({"concurrent", "queue"});
    ASSERT_EQ(ids_of(matches), (std::vector<DocumentId>{1, 3}));
    // term_frequencies follow the order of the query's words.
    EXPECT_EQ(matches[0].term_frequencies, (std::vector<std::uint32_t>{1, 1}));
    EXPECT_EQ(matches[1].term_frequencies, (std::vector<std::uint32_t>{2, 1}));
}

TEST(SegmentFindAll, WordOrderDoesNotChangeTheMatchesOnlyTheFrequencyOrder) {
    const std::vector<Match> matches = build_example_segment().find_all({"queue", "concurrent"});
    ASSERT_EQ(ids_of(matches), (std::vector<DocumentId>{1, 3}));
    EXPECT_EQ(matches[1].term_frequencies, (std::vector<std::uint32_t>{1, 2}));
}

TEST(SegmentFindAll, OneWord) {
    EXPECT_EQ(ids_of(build_example_segment().find_all({"queue"})),
              (std::vector<DocumentId>{1, 2, 3}));
}

TEST(SegmentFindAll, AnyUnknownWordMeansNoMatch) {
    EXPECT_TRUE(build_example_segment().find_all({"queue", "stack"}).empty());
}

TEST(SegmentFindAll, NoWordsMeansNoMatch) {
    EXPECT_TRUE(build_example_segment().find_all({}).empty());
}

TEST(SegmentFindAll, WordsThatNeverAppearTogether) {
    EXPECT_TRUE(build_example_segment().find_all({"lock-free", "map"}).empty());
}

// A bigger case where the lists have very different lengths, so the binary
// search really skips: "even" is in every even document, "sixth" in every
// sixth, "third" in every third. All three together: multiples of 6.
TEST(SegmentFindAll, LongListsAgreeWithBruteForce) {
    std::vector<Document> documents;
    for (DocumentId id = 1; id <= 3000; ++id) {
        std::string text = "word";
        if (id % 2 == 0) text += " even";
        if (id % 3 == 0) text += " third third";
        if (id % 6 == 0) text += " sixth";
        documents.push_back(Document{id, text});
    }
    const Segment segment = Segment::build(documents);

    const std::vector<Match> matches = segment.find_all({"even", "third", "sixth"});

    std::vector<DocumentId> expected_ids;
    for (DocumentId id = 6; id <= 3000; id += 6) {
        expected_ids.push_back(id);
    }
    ASSERT_EQ(ids_of(matches), expected_ids);
    for (const Match& match : matches) {
        EXPECT_EQ(match.term_frequencies, (std::vector<std::uint32_t>{1, 2, 1}));
    }
}

TEST(Segment, KnowsTheWordsOfEachDocument) {
    const Segment segment = build_example_segment();
    std::vector<std::string> words;
    for (const std::string* word : segment.words_of(3)) words.push_back(*word);
    std::sort(words.begin(), words.end());
    EXPECT_EQ(words, (std::vector<std::string>{"and", "concurrent", "map", "queue"}));
    EXPECT_TRUE(segment.words_of(99).empty());
    // Same address for the same word: usable as a key.
    EXPECT_EQ(segment.stored_word("queue"), segment.stored_word(std::string("queue")));
    EXPECT_EQ(segment.stored_word("missing"), nullptr);
}
