#include "lsi/snapshot.hpp"
#include "support/brute_force_search.hpp"

#include <gtest/gtest.h>

#include <cmath>
#include <map>
#include <memory>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

using lsi::Change;
using lsi::ChangeKind;
using lsi::DocumentId;
using lsi::SearchResult;
using lsi::Snapshot;
using lsi::Version;
using lsi_test::ids_of;
using SnapshotPointer = std::shared_ptr<const Snapshot>;

namespace {

Change add(lsi::SequenceNumber sequence_number, DocumentId id, std::string text) {
    return Change{sequence_number, ChangeKind::add, id, std::move(text)};
}
Change update(lsi::SequenceNumber sequence_number, DocumentId id, std::string text) {
    return Change{sequence_number, ChangeKind::update, id, std::move(text)};
}
Change remove(lsi::SequenceNumber sequence_number, DocumentId id) {
    return Change{sequence_number, ChangeKind::remove, id, ""};
}

// The example from the explanation:
//   v2: segA(docs 1, 2)        (changes #1, #2 in one batch)
//   v3: segA, segB(doc 3)      (change #3)
SnapshotPointer build_v3() {
    return Snapshot::empty()
        ->with_changes({add(1, 1, "concurrent queue"), add(2, 2, "lock-free queue")})
        ->with_changes({add(3, 3, "concurrent map and concurrent queue")});
}

}  // namespace

// ------------------------------------------------------------------ basics

TEST(Snapshot, EmptyIndex) {
    const SnapshotPointer empty = Snapshot::empty();
    EXPECT_EQ(empty->version(), 0u);
    EXPECT_EQ(empty->live_document_count(), 0u);
    EXPECT_TRUE(empty->segments().empty());
    const SearchResult result = empty->search("queue", 10);
    EXPECT_TRUE(result.hits.empty());
    EXPECT_EQ(result.version, 0u);
}

TEST(Snapshot, VersionIsTheLastSequenceNumber) {
    const SnapshotPointer v3 = build_v3();
    EXPECT_EQ(v3->version(), 3u);
    EXPECT_EQ(v3->segments().size(), 2u);  // one segment per batch
    EXPECT_EQ(v3->live_document_count(), 3u);
}

// Same documents as Part 1, now split over two segments: N and df are
// counted over the whole snapshot, so the scores are exactly Part 1's.
TEST(Snapshot, ScoresDoNotDependOnHowDocumentsAreSplitIntoSegments) {
    const SearchResult result = build_v3()->search("concurrent AND queue", 10);
    ASSERT_EQ(ids_of(result.hits), (std::vector<DocumentId>{3, 1}));
    EXPECT_NEAR(result.hits[0].score, 2 * std::log(2.5) + std::log(2.0), 1e-12);
    EXPECT_NEAR(result.hits[1].score, std::log(2.5) + std::log(2.0), 1e-12);
    EXPECT_EQ(result.version, 3u);
}

// ----------------------------------------------------- the worked example

TEST(Snapshot, WorkedExampleV3ToV5) {
    const SnapshotPointer v3 = build_v3();
    const SnapshotPointer v5 =
        v3->with_changes({update(4, 2, "concurrent queue"), remove(5, 3)});

    EXPECT_EQ(v5->version(), 5u);
    EXPECT_EQ(v5->live_document_count(), 2u);  // doc 1, new doc 2

    // segB held only doc 3, now deleted: the segment is dropped.
    // Left: segA (1, 2) with {2} deleted, and the new segC (2).
    ASSERT_EQ(v5->segments().size(), 2u);
    EXPECT_EQ(*v5->segments()[0].deleted, (lsi::DeletedSet{2}));
    EXPECT_TRUE(v5->segments()[1].deleted->empty());
    EXPECT_EQ(v5->segments()[1].segment->document_ids(), (std::vector<DocumentId>{2}));

    // Docs 1 and 2 now have the same text: same score, smaller id first.
    const SearchResult result = v5->search("concurrent AND queue", 10);
    EXPECT_EQ(ids_of(result.hits), (std::vector<DocumentId>{1, 2}));
    EXPECT_EQ(result.hits[0].score, result.hits[1].score);
    EXPECT_EQ(result.version, 5u);
}

TEST(Snapshot, OldSnapshotIsNotChangedByANewOne) {
    const SnapshotPointer v3 = build_v3();
    const SnapshotPointer v5 =
        v3->with_changes({update(4, 2, "concurrent queue"), remove(5, 3)});

    // v3 answers exactly as before v5 existed.
    const SearchResult result = v3->search("concurrent AND queue", 10);
    EXPECT_EQ(ids_of(result.hits), (std::vector<DocumentId>{3, 1}));
    EXPECT_EQ(result.version, 3u);
    EXPECT_EQ(v3->live_document_count(), 3u);
    EXPECT_TRUE(v3->segments()[0].deleted->empty());  // copy-on-write: v3's set untouched
}

TEST(Snapshot, UnchangedSegmentsAreSharedNotCopied) {
    const SnapshotPointer v3 = build_v3();
    const SnapshotPointer v4 = v3->with_changes({add(4, 4, "stack")});
    // Same objects in memory, not copies.
    EXPECT_EQ(v4->segments()[0].segment.get(), v3->segments()[0].segment.get());
    EXPECT_EQ(v4->segments()[0].deleted.get(), v3->segments()[0].deleted.get());
    EXPECT_EQ(v4->segments()[1].segment.get(), v3->segments()[1].segment.get());
}

TEST(Snapshot, SegmentIsFreedWhenNoSnapshotUsesIt) {
    SnapshotPointer v3 = build_v3();
    const std::weak_ptr<const lsi::Segment> segment_b = v3->segments()[1].segment;  // doc 3 only
    SnapshotPointer v4 = v3->with_changes({remove(4, 3)});  // v4 drops segB

    EXPECT_FALSE(segment_b.expired());  // v3 still uses it
    v3.reset();                         // last snapshot that uses segB
    EXPECT_TRUE(segment_b.expired());   // freed automatically
}

// -------------------------------------------------------- deletions and df

TEST(Snapshot, DeletedDocumentDisappearsAndNoLongerCountsInDf) {
    const SnapshotPointer v4 = build_v3()->with_changes({remove(4, 2)});
    // Live: doc 1 "concurrent queue", doc 3 "concurrent map and concurrent queue".
    // N = 2, df(concurrent) = 2, df(queue) = 2: idf = ln(2) for both.
    const SearchResult result = v4->search("queue", 10);
    ASSERT_EQ(ids_of(result.hits), (std::vector<DocumentId>{1, 3}));
    EXPECT_NEAR(result.hits[0].score, std::log(2.0), 1e-12);
    EXPECT_TRUE(v4->search("lock-free", 10).hits.empty());
}

TEST(Snapshot, UpdatedDocumentIsFoundOnlyByItsNewText) {
    const SnapshotPointer v4 = build_v3()->with_changes({update(4, 1, "binary tree")});
    EXPECT_EQ(ids_of(v4->search("tree", 10).hits), (std::vector<DocumentId>{1}));
    EXPECT_EQ(ids_of(v4->search("concurrent", 10).hits), (std::vector<DocumentId>{3}));
}

// ------------------------------------------- the two rules you confirmed

TEST(Snapshot, AddOnAnExistingIdActsAsUpdate) {
    const SnapshotPointer v4 = build_v3()->with_changes({add(4, 1, "binary tree")});
    EXPECT_EQ(v4->live_document_count(), 3u);  // still 3, not 4
    EXPECT_TRUE(v4->search("concurrent AND queue", 10).hits.size() == 1u);  // only doc 3
}

TEST(Snapshot, RemoveOfAMissingIdChangesNothingButTheVersion) {
    const SnapshotPointer v3 = build_v3();
    const SnapshotPointer v4 = v3->with_changes({remove(4, 999)});
    EXPECT_EQ(v4->version(), 4u);
    EXPECT_EQ(v4->live_document_count(), 3u);
    EXPECT_EQ(v4->segments().size(), v3->segments().size());
}

// ---------------------------------------------- several changes, one batch

TEST(Snapshot, LastChangeInABatchWins) {
    const SnapshotPointer v3 = Snapshot::empty()->with_changes(
        {add(1, 7, "first"), update(2, 7, "second"), update(3, 7, "third")});
    EXPECT_EQ(v3->live_document_count(), 1u);
    EXPECT_TRUE(v3->search("first", 10).hits.empty());
    EXPECT_EQ(ids_of(v3->search("third", 10).hits), (std::vector<DocumentId>{7}));
}

TEST(Snapshot, AddThenRemoveInOneBatchLeavesNothing) {
    const SnapshotPointer v2 = Snapshot::empty()->with_changes({add(1, 7, "queue"), remove(2, 7)});
    EXPECT_EQ(v2->version(), 2u);
    EXPECT_EQ(v2->live_document_count(), 0u);
    EXPECT_TRUE(v2->segments().empty());
}

TEST(Snapshot, RemoveThenAddInOneBatchKeepsTheNewText) {
    const SnapshotPointer v5 = build_v3()->with_changes({remove(4, 1), add(5, 1, "binary tree")});
    EXPECT_EQ(v5->live_document_count(), 3u);
    EXPECT_EQ(ids_of(v5->search("tree", 10).hits), (std::vector<DocumentId>{1}));
}

// ------------------------------------------------------------- contract

TEST(Snapshot, RejectsBadSequenceNumbers) {
    const SnapshotPointer v3 = build_v3();
    EXPECT_THROW(v3->with_changes({}), std::invalid_argument);
    EXPECT_THROW(v3->with_changes({add(3, 9, "x")}), std::invalid_argument);  // not > 3
    EXPECT_THROW(v3->with_changes({add(5, 9, "x"), add(4, 8, "y")}), std::invalid_argument);
    EXPECT_THROW(v3->with_changes({add(5, 9, "x"), add(5, 8, "y")}), std::invalid_argument);
    EXPECT_NO_THROW(v3->with_changes({add(10, 9, "x")}));  // gaps are allowed
}

// ---------------------------------------------- random, against brute force
//
// 300 random batches of changes over 60 ids, with a small vocabulary so
// that searches match often. After every batch:
//   - every search equals the brute-force search on the documents alive at
//     that version (ids, order, and scores exactly);
//   - the invariant holds: each live id lives in exactly one segment.
// Every 50th snapshot is kept, and re-checked at the end against the state
// of ITS version: old snapshots must not have changed.

namespace {

std::vector<lsi::Document> as_documents(const std::map<DocumentId, std::string>& live_texts) {
    std::vector<lsi::Document> documents;
    for (const auto& [id, text] : live_texts) {
        documents.push_back(lsi::Document{id, text});
    }
    return documents;
}

void expect_same_as_brute_force(const Snapshot& snapshot,
                                const std::map<DocumentId, std::string>& live_texts,
                                const std::string& query) {
    const SearchResult actual = snapshot.search(query, 10);
    const std::vector<lsi::SearchHit> expected =
        lsi_test::brute_force_search(as_documents(live_texts), query, 10);
    ASSERT_EQ(ids_of(actual.hits), ids_of(expected))
        << "version " << snapshot.version() << ", query: " << query;
    for (std::size_t index = 0; index < expected.size(); ++index) {
        EXPECT_EQ(actual.hits[index].score, expected[index].score)
            << "version " << snapshot.version() << ", query: " << query;
    }
}

void expect_each_live_id_in_exactly_one_segment(
    const Snapshot& snapshot, const std::map<DocumentId, std::string>& live_texts) {
    std::size_t live_total = 0;
    for (const lsi::SegmentView& view : snapshot.segments()) {
        EXPECT_GT(view.live_document_count(), 0u) << "a fully deleted segment was kept";
        live_total += view.live_document_count();

        // The deleted-word counts must match the deleted set exactly.
        lsi::DeletedWordCounts expected_counts;
        for (const DocumentId id : *view.deleted) {
            for (const std::string* word : view.segment->words_of(id)) ++expected_counts[word];
        }
        EXPECT_EQ(*view.deleted_word_counts, expected_counts);
    }
    EXPECT_EQ(live_total, live_texts.size());
    EXPECT_EQ(snapshot.live_document_count(), live_texts.size());
    for (const auto& [id, text] : live_texts) {
        int segments_holding_id = 0;
        for (const lsi::SegmentView& view : snapshot.segments()) {
            segments_holding_id += view.is_live(id) ? 1 : 0;
        }
        EXPECT_EQ(segments_holding_id, 1) << "id " << id;
    }
}

}  // namespace

TEST(Snapshot, RandomChangesAgreeWithBruteForce) {
    const std::vector<std::string> vocabulary = {"alpha", "beta", "gamma", "queue", "stack",
                                                 "lock-free", "map", "tree"};
    std::mt19937 random_generator(2026);
    auto random_below = [&random_generator](std::size_t limit) {
        return std::uniform_int_distribution<std::size_t>(0, limit - 1)(random_generator);
    };
    auto random_text = [&] {
        std::string text;
        const std::size_t length = 1 + random_below(6);
        for (std::size_t index = 0; index < length; ++index) {
            text += vocabulary[random_below(vocabulary.size())] + " ";
        }
        return text;
    };
    auto random_query = [&] {
        std::string query = vocabulary[random_below(vocabulary.size())];
        if (random_below(2) == 0) {
            query += " AND " + vocabulary[random_below(vocabulary.size())];
        }
        return query;
    };

    SnapshotPointer snapshot = Snapshot::empty();
    std::map<DocumentId, std::string> live_texts;  // the truth, kept by hand
    lsi::SequenceNumber next_sequence_number = 1;

    struct KeptSnapshot {
        SnapshotPointer snapshot;
        std::map<DocumentId, std::string> live_texts;
    };
    std::vector<KeptSnapshot> kept;

    for (int batch_index = 0; batch_index < 300; ++batch_index) {
        std::vector<Change> batch;
        const std::size_t batch_size = 1 + random_below(8);
        for (std::size_t index = 0; index < batch_size; ++index) {
            const DocumentId id = 1 + random_below(60);
            const std::size_t kind = random_below(3);
            if (kind == 2) {
                batch.push_back(remove(next_sequence_number++, id));
                live_texts.erase(id);
            } else {
                std::string text = random_text();
                live_texts[id] = text;
                batch.push_back(kind == 0 ? add(next_sequence_number++, id, std::move(text))
                                          : update(next_sequence_number++, id, std::move(text)));
            }
        }
        snapshot = snapshot->with_changes(batch);

        ASSERT_EQ(snapshot->version(), next_sequence_number - 1);
        expect_each_live_id_in_exactly_one_segment(*snapshot, live_texts);
        for (int query_index = 0; query_index < 10; ++query_index) {
            expect_same_as_brute_force(*snapshot, live_texts, random_query());
        }
        if (batch_index % 50 == 0) {
            kept.push_back(KeptSnapshot{snapshot, live_texts});
        }
    }

    for (const KeptSnapshot& old : kept) {
        for (const std::string& word : vocabulary) {
            expect_same_as_brute_force(*old.snapshot, old.live_texts, word);
        }
    }
}
