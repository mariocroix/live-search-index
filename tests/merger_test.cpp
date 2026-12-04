#include "lsi/cow_index.hpp"
#include "lsi/segment.hpp"
#include "lsi/snapshot.hpp"
#include "support/brute_force_search.hpp"
#include "support/concurrency_helpers.hpp"
#include "support/workloads.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace std::chrono_literals;
using lsi::Change;
using lsi::ChangeKind;
using lsi::CowIndex;
using lsi::CowIndexOptions;
using lsi::DocumentId;
using lsi::Segment;
using lsi::Snapshot;
using lsi_test::Background;
using lsi_test::Gate;
using lsi_test::ids_of;
using lsi_test::wait_until;
using SnapshotPointer = std::shared_ptr<const Snapshot>;

namespace {

Change add(lsi::SequenceNumber number, DocumentId id, std::string text) {
    return Change{number, ChangeKind::add, id, std::move(text)};
}
Change remove(lsi::SequenceNumber number, DocumentId id) {
    return Change{number, ChangeKind::remove, id, ""};
}

// Three segments: (1, 2), (3, 4), (5), with doc 2 deleted.
SnapshotPointer three_segments() {
    return Snapshot::empty()
        ->with_changes({add(1, 1, "concurrent queue"), add(2, 2, "lock-free queue")})
        ->with_changes({add(3, 3, "concurrent map"), add(4, 4, "binary tree queue")})
        ->with_changes({add(5, 5, "concurrent queue queue"), remove(6, 2)});
}

std::vector<std::shared_ptr<const Segment>> all_segments(const Snapshot& snapshot) {
    std::vector<std::shared_ptr<const Segment>> segments;
    for (const auto& view : snapshot.segments()) segments.push_back(view.segment);
    return segments;
}

std::shared_ptr<const Segment> merge_all(const Snapshot& snapshot) {
    std::vector<lsi::SegmentPart> parts;
    for (const auto& view : snapshot.segments()) {
        parts.push_back(lsi::SegmentPart{view.segment.get(), view.deleted.get()});
    }
    return std::make_shared<const Segment>(Segment::merge(parts));
}

const std::vector<std::string> queries = {"queue", "concurrent", "concurrent AND queue",
                                          "lock-free", "tree", "map AND concurrent", "missing"};

void expect_same_results(const Snapshot& before, const Snapshot& after) {
    for (const std::string& query : queries) {
        const auto expected = before.search(query, 10);
        const auto actual = after.search(query, 10);
        EXPECT_EQ(ids_of(actual.hits), ids_of(expected.hits)) << query;
        for (std::size_t index = 0; index < expected.hits.size() && index < actual.hits.size(); ++index) {
            EXPECT_EQ(actual.hits[index].score, expected.hits[index].score) << query;
        }
        EXPECT_EQ(actual.version, expected.version);
    }
}

}  // namespace

// --------------------------------------------------------- Segment::merge

TEST(SegmentMerge, KeepsOnlyLiveDocumentsWithTheirPostings) {
    const SnapshotPointer snapshot = three_segments();
    const auto merged = merge_all(*snapshot);

    EXPECT_EQ(merged->document_ids(), (std::vector<DocumentId>{1, 3, 4, 5}));  // 2 was deleted
    EXPECT_EQ(merged->document_frequency("queue"), 3u);                       // 1, 4, 5
    EXPECT_EQ(merged->postings("lock-free"), nullptr);                         // only doc 2 had it
    const auto* queue = merged->postings("queue");
    ASSERT_NE(queue, nullptr);
    EXPECT_EQ((*queue)[2].document_id, 5u);
    EXPECT_EQ((*queue)[2].term_frequency, 2u);
}

// ------------------------------------------- installing a merged segment

TEST(MergeInstall, ResultsAreTheSameBeforeAndAfter) {
    const SnapshotPointer before = three_segments();
    const SnapshotPointer after =
        before->with_merged_segment(*before, all_segments(*before), merge_all(*before));

    EXPECT_EQ(after->segments().size(), 1u);
    EXPECT_EQ(after->version(), before->version());
    EXPECT_EQ(after->live_document_count(), before->live_document_count());
    EXPECT_TRUE(after->segments()[0].deleted->empty());
    expect_same_results(*before, *after);
}

TEST(MergeInstall, DeletionMadeDuringTheMergeIsKept) {
    const SnapshotPointer base = three_segments();
    const auto merged = merge_all(*base);  // built from base: doc 3 is still in it

    // While the merge runs: doc 3 is deleted and doc 4 is updated.
    const SnapshotPointer current =
        base->with_changes({remove(7, 3), Change{8, ChangeKind::update, 4, "binary tree stack"}});

    const SnapshotPointer after = current->with_merged_segment(*base, all_segments(*base), merged);

    EXPECT_EQ(after->version(), 8u);
    EXPECT_TRUE(after->search("map", 10).hits.empty());                 // doc 3 stays deleted
    EXPECT_EQ(ids_of(after->search("tree", 10).hits), (std::vector<DocumentId>{4}));  // once, not twice
    EXPECT_TRUE(after->search("tree AND queue", 10).hits.empty());      // old text of doc 4 is gone
    expect_same_results(*current, *after);
}

TEST(MergeInstall, InputSegmentGoneMeansAllItsDocumentsWereDeleted) {
    const SnapshotPointer base = three_segments();
    const auto merged = merge_all(*base);
    // Segment (5) disappears completely while merging.
    const SnapshotPointer current = base->with_changes({remove(7, 5)});
    ASSERT_EQ(current->segments().size(), 2u);

    const SnapshotPointer after = current->with_merged_segment(*base, all_segments(*base), merged);
    EXPECT_EQ(after->live_document_count(), 3u);  // 1, 3, 4
    expect_same_results(*current, *after);
}

// --------------------------------------------- choosing what to merge

TEST(ChooseSegments, NothingToDoWithFewCleanSegments) {
    EXPECT_TRUE(lsi::choose_segments_to_merge(*three_segments(), 10).empty());
}

TEST(ChooseSegments, MergesTheSmallestWhenThereAreTooMany) {
    SnapshotPointer snapshot = Snapshot::empty();
    lsi::SequenceNumber number = 1;
    for (DocumentId id = 1; id <= 12; ++id) {
        snapshot = snapshot->with_changes({add(number++, id, "queue")});  // one segment each
    }
    const auto chosen = lsi::choose_segments_to_merge(*snapshot, 10);
    EXPECT_EQ(chosen.size(), 12u - 10u / 2u + 1u);  // leaves max_segments / 2 = 5
}

TEST(ChooseSegments, RewritesAMostlyDeletedSegment) {
    const SnapshotPointer snapshot = Snapshot::empty()
        ->with_changes({add(1, 1, "a"), add(2, 2, "b"), add(3, 3, "c")})
        ->with_changes({remove(4, 1), remove(5, 2)});  // 2 of 3 deleted
    const auto chosen = lsi::choose_segments_to_merge(*snapshot, 10);
    ASSERT_EQ(chosen.size(), 1u);
    EXPECT_EQ(chosen[0], snapshot->segments()[0].segment);
}

// ----------------------------------------------------- the merger thread

TEST(Merger, KeepsTheNumberOfSegmentsSmall) {
    CowIndexOptions options;
    options.refresh_interval = std::chrono::hours(1);  // refresh only when we ask
    options.max_segments = 4;
    CowIndex index(options);

    for (DocumentId id = 1; id <= 30; ++id) {
        index.wait_until_visible(index.add_document(id, "queue number" + std::to_string(id)));
    }
    ASSERT_TRUE(wait_until([&] { return index.current_snapshot()->segments().size() <= 4; }, 5000ms));
    EXPECT_GT(index.merges_completed(), 0u);
    EXPECT_EQ(index.search("queue", 100).hits.size(), 30u);
}

// The hard case from the brief: changes arrive WHILE a merge is running.
// The merger is held by a Gate after building the merged segment and
// before installing it; meanwhile a document in it is deleted and another
// is updated, and searches keep working. Then the gate opens.
TEST(Merger, ChangesMadeDuringAMergeAreNotLost) {
    Gate hold_install;
    std::atomic<bool> merger_is_held{false};

    CowIndexOptions options;
    options.refresh_interval = std::chrono::hours(1);
    options.max_segments = 2;
    options.before_merge_install = [&] {
        merger_is_held = true;
        hold_install.wait();
    };
    CowIndex index(options);

    index.wait_until_visible(index.add_document(1, "concurrent queue"));
    index.wait_until_visible(index.add_document(2, "lock-free queue"));
    index.wait_until_visible(index.add_document(3, "binary tree"));  // 3 segments > 2: merge starts
    ASSERT_TRUE(wait_until([&] { return merger_is_held.load(); }, 5000ms));

    index.delete_document(1);
    index.wait_until_visible(index.update_document(2, "lock-free stack"));

    // Searches are not blocked by the merge.
    Background<lsi::SearchResult> search([&] { return index.search("stack", 10); });
    ASSERT_TRUE(search.wait_for(200ms));
    EXPECT_EQ(ids_of(search.result().hits), (std::vector<DocumentId>{2}));

    hold_install.open();
    ASSERT_TRUE(wait_until([&] { return index.merges_completed() >= 1; }, 5000ms));

    EXPECT_TRUE(index.search("concurrent", 10).hits.empty());  // doc 1 stays deleted
    EXPECT_TRUE(index.search("queue", 10).hits.empty());       // old text of doc 2 is gone
    EXPECT_EQ(ids_of(index.search("lock-free", 10).hits), (std::vector<DocumentId>{2}));
    EXPECT_EQ(index.current_snapshot()->live_document_count(), 2u);
}

// Everything at once: writers, searchers, the checker, and the merger
// running very often (max 3 segments, refresh every 2 ms).
TEST(Merger, SearchesStayExactlyRightWhileMerging) {
    CowIndexOptions options;
    options.refresh_interval = 2ms;
    options.max_segments = 3;
    CowIndex index(options);

    // Slower writers and more ids, so that segments pile up and merges
    // happen during the run (without the pause, a fast build can finish
    // before the first merge).
    lsi_test::CheckedWorkload workload;
    workload.id_count = 2000;
    workload.pause_between_changes = 50us;
    const lsi::CheckReport report = lsi_test::run_checked_workload(index, workload);
    std::printf("[ info ] checked %llu (%llu versions), wrong %llu, merges %llu\n",
                static_cast<unsigned long long>(report.checked),
                static_cast<unsigned long long>(report.distinct_versions),
                static_cast<unsigned long long>(report.wrong),
                static_cast<unsigned long long>(index.merges_completed()));
    for (const auto& error : report.first_errors) std::printf("[ error ] %s\n", error.c_str());
    EXPECT_EQ(report.wrong, 0u);
    EXPECT_GT(index.merges_completed(), 0u);
}

// The marker document alone never creates more than one segment, so a
// second writer keeps adding other documents: that makes segments pile up
// and the merger run during the marker test.
TEST(Merger, MarkerIsNeverTornWhileMerging) {
    CowIndexOptions options;
    options.refresh_interval = 1ms;
    options.max_segments = 3;
    CowIndex index(options);

    std::atomic<bool> marker_done{false};
    std::thread filler([&] {
        for (DocumentId id = 1000; !marker_done.load(); ++id) {
            index.add_document(id, "filler text number" + std::to_string(id));
            std::this_thread::sleep_for(100us);
        }
    });
    const lsi_test::MarkerReport report = lsi_test::run_marker_workload(index, 3000, 4);
    marker_done = true;
    filler.join();
    std::printf("[ info ] %llu searches, %llu found the real pair, %llu torn, %llu duplicated, merges %llu\n",
                static_cast<unsigned long long>(report.searches),
                static_cast<unsigned long long>(report.matched),
                static_cast<unsigned long long>(report.torn),
                static_cast<unsigned long long>(report.duplicated),
                static_cast<unsigned long long>(index.merges_completed()));
    EXPECT_EQ(report.torn, 0u);
    EXPECT_EQ(report.duplicated, 0u);
    EXPECT_GT(report.matched, 0u);
    EXPECT_GT(index.merges_completed(), 0u) << "no merge happened during the marker test";
}

// A merge that throws (here: the test hook) publishes nothing, is counted,
// and the merger keeps working: the next merges succeed and no document is
// lost or duplicated.
TEST(Merger, FailedMergeIsCountedAndTheMergerKeepsWorking) {
    std::atomic<bool> fail_next{true};
    CowIndexOptions options;
    options.refresh_interval = std::chrono::hours(1);
    options.max_segments = 2;
    options.before_merge_install = [&] {
        if (fail_next.exchange(false)) throw std::runtime_error("simulated failure");
    };
    CowIndex index(options);

    for (DocumentId id = 1; id <= 6; ++id) {
        index.wait_until_visible(index.add_document(id, "queue number" + std::to_string(id)));
    }
    ASSERT_TRUE(wait_until([&] { return index.merge_failures() == 1; }, 5000ms));
    // A failed merge is retried at the next publish.
    index.wait_until_visible(index.add_document(7, "queue number7"));
    ASSERT_TRUE(wait_until([&] { return index.merges_completed() > 0; }, 5000ms));
    ASSERT_TRUE(wait_until([&] { return index.current_snapshot()->segments().size() <= 2; }, 5000ms));
    EXPECT_EQ(index.search("queue", 100).hits.size(), 7u);
}

// ----------------------------------------------- merge input checks, skipping

TEST(SegmentMerge, RejectsALiveIdInTwoParts) {
    const auto first = Segment::build({lsi::Document{1, "queue"}});
    const auto second = Segment::build({lsi::Document{1, "stack"}});
    const lsi::DeletedSet none;
    EXPECT_THROW(Segment::merge({{&first, &none}, {&second, &none}}), std::invalid_argument);
}

TEST(SegmentFindAll, SkipsTheGivenIds) {
    const auto segment = Segment::build(
        {lsi::Document{1, "queue"}, lsi::Document{2, "queue"}, lsi::Document{3, "queue"}});
    const lsi::DeletedSet deleted = {2};
    std::vector<DocumentId> found;
    for (const auto& match : segment.find_all({"queue"}, &deleted)) found.push_back(match.document_id);
    EXPECT_EQ(found, (std::vector<DocumentId>{1, 3}));
}
