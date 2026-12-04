#include "lsi/change_history.hpp"
#include "lsi/checker.hpp"
#include "lsi/cow_index.hpp"
#include "lsi/snapshot.hpp"
#include "support/brute_force_search.hpp"
#include "support/workloads.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <cmath>
#include <cstdio>
#include <stdexcept>
#include <vector>

using namespace std::chrono_literals;
using lsi::Change;
using lsi::ChangeHistory;
using lsi::ChangeKind;
using lsi::DocumentId;
using lsi::SearchHit;
using lsi_test::ids_of;

namespace {

// The example used since Part 2: #1..#3 add three documents, #4 updates
// doc 2, #5 deletes doc 3.
void record_example(ChangeHistory& history) {
    history.record(Change{1, ChangeKind::add, 1, "concurrent queue"});
    history.record(Change{2, ChangeKind::add, 2, "lock-free queue"});
    history.record(Change{3, ChangeKind::add, 3, "concurrent map and concurrent queue"});
    history.record(Change{4, ChangeKind::update, 2, "concurrent queue"});
    history.record(Change{5, ChangeKind::remove, 3, ""});
}

std::vector<DocumentId> sorted_ids(const std::vector<lsi::LiveDocument>& documents) {
    std::vector<DocumentId> ids;
    for (const auto& document : documents) ids.push_back(document.id);
    std::sort(ids.begin(), ids.end());
    return ids;
}

}  // namespace

// ----------------------------------------------------------------- history

TEST(ChangeHistory, RebuildsTheStateAtEachVersion) {
    ChangeHistory history;
    record_example(history);
    EXPECT_EQ(sorted_ids(history.live_documents_at(0)), (std::vector<DocumentId>{}));
    EXPECT_EQ(sorted_ids(history.live_documents_at(3)), (std::vector<DocumentId>{1, 2, 3}));
    EXPECT_EQ(sorted_ids(history.live_documents_at(5)), (std::vector<DocumentId>{1, 2}));

    // Doc 2 at version 3 has its first text, at version 5 the updated one.
    for (const auto& document : history.live_documents_at(3)) {
        if (document.id == 2) {
            EXPECT_EQ(document.word_counts->count("lock-free"), 1u);
        }
    }
    for (const auto& document : history.live_documents_at(5)) {
        if (document.id == 2) {
            EXPECT_EQ(document.word_counts->count("lock-free"), 0u);
        }
    }
}

TEST(ChangeHistory, CompleteUpToWaitsForTheMissingNumber) {
    ChangeHistory history;
    history.record(Change{1, ChangeKind::add, 1, "a"});
    history.record(Change{3, ChangeKind::add, 3, "c"});  // #2 not recorded yet
    EXPECT_EQ(history.complete_up_to(), 1u);
    EXPECT_FALSE(history.wait_until_complete(3, 10ms));
    EXPECT_THROW(history.live_documents_at(3), std::invalid_argument);

    history.record(Change{2, ChangeKind::add, 2, "b"});  // fills the gap
    EXPECT_EQ(history.complete_up_to(), 3u);
    EXPECT_TRUE(history.wait_until_complete(3, 10ms));
    EXPECT_EQ(sorted_ids(history.live_documents_at(3)), (std::vector<DocumentId>{1, 2, 3}));
}

TEST(ChangeHistory, SameDocumentRecordedOutOfOrder) {
    ChangeHistory history;
    history.record(Change{2, ChangeKind::update, 7, "second"});
    history.record(Change{1, ChangeKind::add, 7, "first"});
    const auto at_1 = history.live_documents_at(1);
    const auto at_2 = history.live_documents_at(2);
    ASSERT_EQ(at_1.size(), 1u);
    ASSERT_EQ(at_2.size(), 1u);
    EXPECT_EQ(at_1[0].word_counts->count("first"), 1u);
    EXPECT_EQ(at_2[0].word_counts->count("second"), 1u);
}

TEST(ChangeHistory, RejectsANumberRecordedTwice) {
    ChangeHistory history;
    history.record(Change{1, ChangeKind::add, 1, "a"});
    history.record(Change{3, ChangeKind::add, 3, "c"});
    EXPECT_THROW(history.record(Change{1, ChangeKind::add, 9, "x"}), std::invalid_argument);
    EXPECT_THROW(history.record(Change{3, ChangeKind::add, 9, "x"}), std::invalid_argument);
    EXPECT_THROW(history.record(Change{0, ChangeKind::add, 9, "x"}), std::invalid_argument);
}

// -------------------------------------------------- brute force at version V

TEST(Checker, BruteForceAgreesWithTheSnapshotsOfTheExample) {
    ChangeHistory history;
    record_example(history);

    const auto v3 = lsi::Snapshot::empty()->with_changes(
        {Change{1, ChangeKind::add, 1, "concurrent queue"},
         Change{2, ChangeKind::add, 2, "lock-free queue"},
         Change{3, ChangeKind::add, 3, "concurrent map and concurrent queue"}});
    const auto v5 = v3->with_changes(
        {Change{4, ChangeKind::update, 2, "concurrent queue"}, Change{5, ChangeKind::remove, 3, ""}});

    for (const char* query : {"concurrent AND queue", "queue", "lock-free", "map", "missing"}) {
        EXPECT_FALSE(lsi::describe_difference(lsi::brute_force_search_at(history, 3, query, 10),
                                              v3->search(query, 10).hits))
            << query;
        EXPECT_FALSE(lsi::describe_difference(lsi::brute_force_search_at(history, 5, query, 10),
                                              v5->search(query, 10).hits))
            << query;
    }
}

// --------------------------------------------- test the tester: wrong results
//
// A checker that always says "fine" proves nothing, so we give it results
// that are wrong in different ways and make sure it notices each one.

TEST(Checker, CatchesEveryKindOfWrongResult) {
    ChangeHistory history;
    record_example(history);
    const std::vector<SearchHit> right = lsi::brute_force_search_at(history, 5, "queue", 10);
    ASSERT_EQ(ids_of(right), (std::vector<DocumentId>{1, 2}));
    EXPECT_FALSE(lsi::describe_difference(right, right));

    std::vector<SearchHit> deleted_document_included = right;
    deleted_document_included.push_back(SearchHit{3, right.back().score});
    EXPECT_TRUE(lsi::describe_difference(right, deleted_document_included));

    std::vector<SearchHit> missing_hit = right;
    missing_hit.pop_back();
    EXPECT_TRUE(lsi::describe_difference(right, missing_hit));

    std::vector<SearchHit> wrong_order = {right[1], right[0]};
    EXPECT_TRUE(lsi::describe_difference(right, wrong_order));

    std::vector<SearchHit> score_off_by_one_bit = right;
    score_off_by_one_bit[0].score = std::nextafter(right[0].score, 100.0);
    EXPECT_TRUE(lsi::describe_difference(right, score_off_by_one_bit));

    // Results of version 3 labelled as version 5: doc 3 is still there.
    const std::vector<SearchHit> old_version = lsi::brute_force_search_at(history, 3, "queue", 10);
    EXPECT_TRUE(lsi::describe_difference(right, old_version));
}

TEST(Checker, CheckerThreadReportsWrongResults) {
    ChangeHistory history;
    record_example(history);
    lsi::CheckerThread checker(history);

    lsi::SearchResult right{lsi::brute_force_search_at(history, 5, "queue", 10), 5};
    lsi::SearchResult wrong{lsi::brute_force_search_at(history, 3, "queue", 10), 5};
    checker.submit(lsi::SearchSample{"queue", 10, right});
    checker.submit(lsi::SearchSample{"queue", 10, wrong});

    const lsi::CheckReport report = checker.finish();
    EXPECT_EQ(report.checked, 2u);
    EXPECT_EQ(report.wrong, 1u);
    ASSERT_EQ(report.first_errors.size(), 1u);
    std::printf("[ info ] example error: %s\n", report.first_errors[0].c_str());
}

TEST(Checker, ReportsWhatItCoveredAndCanFinishTwice) {
    ChangeHistory history;
    record_example(history);
    lsi::CheckerThread checker(history);
    checker.submit(lsi::SearchSample{"queue", 10, {lsi::brute_force_search_at(history, 3, "queue", 10), 3}});
    checker.submit(lsi::SearchSample{"queue", 10, {lsi::brute_force_search_at(history, 5, "queue", 10), 5}});
    checker.submit(lsi::SearchSample{"missing", 10, {{}, 5}});

    const lsi::CheckReport report = checker.finish();
    EXPECT_EQ(report.checked, 3u);
    EXPECT_EQ(report.non_empty, 2u);         // "missing" has no hits
    EXPECT_EQ(report.distinct_versions, 2u);  // versions 3 and 5
    EXPECT_EQ(checker.finish().checked, 3u);  // a second finish() is harmless
}

// --------------------------------------------------- the copy-on-write index

TEST(Checker, CowIndexIsAlwaysExactlyRight) {
    lsi::CowIndexOptions options;
    options.refresh_interval = 2ms;  // many versions during the run
    lsi::CowIndex index(options);

    const lsi::CheckReport report = lsi_test::run_checked_workload(index, {});

    std::printf("[ info ] checked %llu (%llu non-empty, %llu versions), wrong %llu, skipped %llu\n",
                static_cast<unsigned long long>(report.checked),
                static_cast<unsigned long long>(report.non_empty),
                static_cast<unsigned long long>(report.distinct_versions),
                static_cast<unsigned long long>(report.wrong),
                static_cast<unsigned long long>(report.skipped));
    for (const auto& error : report.first_errors) std::printf("[ error ] %s\n", error.c_str());
    EXPECT_EQ(report.wrong, 0u);
    EXPECT_EQ(report.history_timeouts, 0u);
    EXPECT_GT(report.checked, 100u);
    EXPECT_GT(report.non_empty, 100u);
    EXPECT_GE(report.distinct_versions, 20u);
}

TEST(Checker, CowIndexMarkerIsNeverTorn) {
    lsi::CowIndexOptions options;
    options.refresh_interval = 1ms;
    lsi::CowIndex index(options);

    const lsi_test::MarkerReport report = lsi_test::run_marker_workload(index, 3000, 4);

    std::printf("[ info ] %llu searches, %llu found the real pair, %llu torn, %llu duplicated\n",
                static_cast<unsigned long long>(report.searches),
                static_cast<unsigned long long>(report.matched),
                static_cast<unsigned long long>(report.torn),
                static_cast<unsigned long long>(report.duplicated));
    EXPECT_EQ(report.torn, 0u);
    EXPECT_EQ(report.duplicated, 0u);
    EXPECT_GT(report.matched, 0u) << "the searches never saw the marker: the test checked nothing";
}
