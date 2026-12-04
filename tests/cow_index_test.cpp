#include "lsi/cow_index.hpp"
#include "support/brute_force_search.hpp"
#include "support/concurrency_helpers.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <map>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace std::chrono_literals;
using lsi::CowIndex;
using lsi::CowIndexOptions;
using lsi::DocumentId;
using lsi::SearchResult;
using lsi::SequenceNumber;
using lsi::Version;
using lsi_test::Background;
using lsi_test::Gate;
using lsi_test::ids_of;
using lsi_test::run_together_within;
using lsi_test::wait_until;

namespace {

// Refreshes only when asked (refresh_now / wait_until_visible): the test
// decides exactly when a snapshot is published.
CowIndexOptions manual_refresh() {
    CowIndexOptions options;
    options.refresh_interval = std::chrono::hours(1);
    return options;
}

}  // namespace

// ------------------------------------------------------- one thread, basics

TEST(CowIndex, ChangeIsInvisibleUntilPublished) {
    CowIndex index(manual_refresh());
    const SequenceNumber number = index.add_document(1, "concurrent queue");
    EXPECT_EQ(number, 1u);

    const SearchResult before = index.search("queue", 10);
    EXPECT_TRUE(before.hits.empty());
    EXPECT_EQ(before.version, 0u);

    index.wait_until_visible(number);

    const SearchResult after = index.search("queue", 10);
    EXPECT_EQ(ids_of(after.hits), (std::vector<DocumentId>{1}));
    EXPECT_EQ(after.version, 1u);
}

TEST(CowIndex, EveryChangeGetsTheNextNumber) {
    CowIndex index(manual_refresh());
    EXPECT_EQ(index.add_document(1, "a"), 1u);
    EXPECT_EQ(index.update_document(1, "b"), 2u);
    EXPECT_EQ(index.delete_document(1), 3u);
    EXPECT_EQ(index.delete_document(42), 4u);  // missing id: still numbered
}

TEST(CowIndex, UpdatesAndDeletesBecomeVisible) {
    CowIndex index(manual_refresh());
    index.add_document(1, "concurrent queue");
    index.add_document(2, "lock-free queue");
    index.update_document(1, "binary tree");
    const SequenceNumber last = index.delete_document(2);
    index.wait_until_visible(last);

    EXPECT_TRUE(index.search("queue", 10).hits.empty());
    EXPECT_EQ(ids_of(index.search("tree", 10).hits), (std::vector<DocumentId>{1}));
    EXPECT_EQ(index.search("tree", 10).version, 4u);
}

TEST(CowIndex, WaitingForAChangeNotMadeYetIsRejected) {
    CowIndex index(manual_refresh());
    index.add_document(1, "a");
    EXPECT_THROW(index.wait_until_visible(2), std::invalid_argument);
    EXPECT_NO_THROW(index.wait_until_visible(1));
    EXPECT_NO_THROW(index.wait_until_visible(0));  // nothing to wait for
}

TEST(CowIndex, DestructorPublishesThePendingChanges) {
    std::atomic<Version> last_published{0};
    {
        CowIndexOptions options = manual_refresh();
        options.before_publish = [&](Version version) { last_published = version; };
        CowIndex index(options);
        index.add_document(1, "a");
        index.add_document(2, "b");
        EXPECT_EQ(last_published.load(), 0u);  // nothing refreshed yet
    }  // ~CowIndex
    EXPECT_EQ(last_published.load(), 2u);
}

// ---------------------------------------------------------- the 1 s target

TEST(CowIndex, NewDocumentIsSearchableWithinOneSecond) {
    CowIndex index;  // default: refresh every 100 ms; nobody asks for a refresh
    const auto start = std::chrono::steady_clock::now();
    index.add_document(7, "needle");

    const bool visible =
        wait_until([&] { return !index.search("needle", 1).hits.empty(); }, 1000ms);
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start);

    EXPECT_TRUE(visible) << "not searchable after 1 s";
    std::printf("[ info ] visible after %lld ms\n", static_cast<long long>(elapsed.count()));
}

// --------------------------------------------- searches never wait for a build
//
// The refresh thread is stopped by a Gate AFTER it built version 2 and
// BEFORE it publishes it. While it is held there:
//   - a search must return right away, on version 1;
//   - a writer must not be blocked either.
// Then the gate opens and version 2 appears.

TEST(CowIndex, SearchesAndWritersDoNotWaitForARefreshInProgress) {
    Gate hold_publish;
    std::atomic<bool> refresh_is_held{false};

    CowIndexOptions options = manual_refresh();
    options.before_publish = [&](Version version) {
        if (version == 2) {
            refresh_is_held = true;
            hold_publish.wait();
        }
    };
    CowIndex index(options);

    index.wait_until_visible(index.add_document(1, "queue"));  // version 1 published
    const SequenceNumber second = index.add_document(2, "queue");
    index.refresh_now();
    ASSERT_TRUE(wait_until([&] { return refresh_is_held.load(); }, 5000ms));

    // The refresh thread is now stopped in the middle of its work.
    Background<SearchResult> search([&] { return index.search("queue", 10); });
    ASSERT_TRUE(search.wait_for(200ms)) << "search waited for the refresh";
    EXPECT_EQ(search.result().version, 1u);
    EXPECT_EQ(ids_of(search.result().hits), (std::vector<DocumentId>{1}));

    Background<SequenceNumber> write([&] { return index.add_document(3, "queue"); });
    ASSERT_TRUE(write.wait_for(200ms)) << "writer waited for the refresh";
    EXPECT_EQ(write.result(), 3u);

    hold_publish.open();
    index.wait_until_visible(second);
    EXPECT_GE(index.search("queue", 10).version, 2u);
}

// --------------------------------------------- many writers, many searchers
//
// 4 writers, each on its own ids, and 8 searchers, all at the same time,
// with a refresh every 2 ms so that many versions are published during the
// run. Checks:
//   - every search sees versions that never go back in time;
//   - searches really overlapped with publishing (a searcher saw >= 2 versions);
//   - at the end, the index holds exactly the documents expected.

TEST(CowIndex, ManyWritersAndSearchersTogether) {
    constexpr int writer_count = 4;
    constexpr int searcher_count = 8;
    constexpr int changes_per_writer = 2000;
    constexpr DocumentId ids_per_writer = 300;

    CowIndexOptions options;
    options.refresh_interval = 2ms;
    CowIndex index(options);

    std::atomic<int> writers_done{0};
    std::atomic<int> versions_going_back{0};
    std::atomic<long> searches_done{0};
    std::vector<std::vector<Version>> versions_seen(searcher_count);

    // What each writer leaves behind: id -> alive?
    std::vector<std::map<DocumentId, bool>> final_state(writer_count);

    run_together_within(60, writer_count + searcher_count, [&](int thread_index) {
        if (thread_index < writer_count) {
            const auto writer = static_cast<std::size_t>(thread_index);
            for (int step = 0; step < changes_per_writer; ++step) {
                const DocumentId id =
                    writer * 1000 + static_cast<DocumentId>(step) % ids_per_writer;
                const std::string text = "common writer" + std::to_string(writer);
                switch (step % 5) {
                    case 0:
                    case 1: index.add_document(id, text); final_state[writer][id] = true; break;
                    case 2:
                    case 3: index.update_document(id, text); final_state[writer][id] = true; break;
                    default: index.delete_document(id); final_state[writer][id] = false; break;
                }
                if (step % 20 == 0) std::this_thread::sleep_for(1ms);  // >= 100 ms of writing: many refreshes
            }
            writers_done.fetch_add(1);
        } else {
            const int searcher = thread_index - writer_count;
            Version previous = 0;
            while (writers_done.load() < writer_count) {
                const SearchResult result = index.search("common", 10);
                if (result.version < previous) versions_going_back.fetch_add(1);
                previous = result.version;
                if (versions_seen[static_cast<std::size_t>(searcher)].empty() ||
                    versions_seen[static_cast<std::size_t>(searcher)].back() != result.version) {
                    versions_seen[static_cast<std::size_t>(searcher)].push_back(result.version);
                }
                searches_done.fetch_add(1);
            }
        }
    });

    const SequenceNumber total_changes = writer_count * changes_per_writer;
    index.wait_until_visible(total_changes);

    EXPECT_EQ(versions_going_back.load(), 0);
    std::size_t most_versions_seen = 0;
    for (const auto& versions : versions_seen) {
        most_versions_seen = std::max(most_versions_seen, versions.size());
    }
    // At least one searcher saw a new version appear while it was searching.
    EXPECT_GE(most_versions_seen, 2u) << "searches did not overlap with publishing";

    std::vector<DocumentId> expected_ids;
    for (const auto& writer_state : final_state) {
        for (const auto& [id, alive] : writer_state) {
            if (alive) expected_ids.push_back(id);
        }
    }
    std::sort(expected_ids.begin(), expected_ids.end());

    const SearchResult final_result = index.search("common", expected_ids.size() + 10);
    std::vector<DocumentId> actual_ids = ids_of(final_result.hits);
    std::sort(actual_ids.begin(), actual_ids.end());
    EXPECT_EQ(actual_ids, expected_ids);
    EXPECT_EQ(final_result.version, total_changes);
    EXPECT_EQ(index.current_snapshot()->live_document_count(), expected_ids.size());

    std::printf("[ info ] %ld searches, up to %zu distinct versions seen by one searcher, %zu segments\n",
                searches_done.load(), most_versions_seen, index.current_snapshot()->segments().size());
}

// ------------------------------------------------------ options and failures

TEST(CowIndex, RejectsOptionsThatWouldMisbehave) {
    CowIndexOptions no_segments;
    no_segments.max_segments = 0;  // used to make the merger loop forever
    EXPECT_THROW(CowIndex{no_segments}, std::invalid_argument);

    CowIndexOptions one_segment;
    one_segment.max_segments = 1;
    EXPECT_THROW(CowIndex{one_segment}, std::invalid_argument);

    CowIndexOptions no_interval;
    no_interval.refresh_interval = 0ms;
    EXPECT_THROW(CowIndex{no_interval}, std::invalid_argument);

    CowIndexOptions no_room;
    no_room.max_pending_changes = 0;
    EXPECT_THROW(CowIndex{no_room}, std::invalid_argument);
}

// A refresh that throws (here: the test hook, standing in for bad_alloc)
// must not lose the changes: the waiter gets the error, the batch goes back
// to the pending list, and the next refresh publishes it.
TEST(CowIndex, FailedRefreshIsReportedAndRetriedWithoutLosingChanges) {
    std::atomic<bool> fail_next{true};
    CowIndexOptions options = manual_refresh();
    options.before_publish = [&](Version) {
        if (fail_next.exchange(false)) throw std::runtime_error("simulated failure");
    };
    CowIndex index(options);

    index.add_document(1, "queue");
    const SequenceNumber second = index.add_document(2, "queue");
    EXPECT_THROW(index.wait_until_visible(second), std::runtime_error);
    EXPECT_EQ(index.refresh_failures(), 1u);
    EXPECT_EQ(index.search("queue", 10).version, 0u);  // nothing was published

    const SequenceNumber third = index.add_document(3, "queue");  // arrives after the failure
    index.wait_until_visible(third);                              // retried: now it works
    const SearchResult result = index.search("queue", 10);
    EXPECT_EQ(result.version, 3u);
    EXPECT_EQ(ids_of(result.hits), (std::vector<DocumentId>{1, 2, 3}));
}

// With room for only 2 pending changes and no automatic refresh, the third
// writer must ask for a refresh and continue -- not wait forever.
TEST(CowIndex, FullPendingListMakesTheWriterWaitForARefreshNotForever) {
    CowIndexOptions options = manual_refresh();
    options.max_pending_changes = 2;
    CowIndex index(options);

    index.add_document(1, "queue");
    index.add_document(2, "queue");
    Background<SequenceNumber> third([&] { return index.add_document(3, "queue"); });
    ASSERT_TRUE(third.wait_for(5000ms)) << "the writer was never let through";
    EXPECT_EQ(third.result(), 3u);
    // The full list was published to make room.
    EXPECT_TRUE(wait_until([&] { return index.search("queue", 10).version >= 2; }, 5000ms));
    index.wait_until_visible(3);
    EXPECT_EQ(index.search("queue", 10).hits.size(), 3u);
}

// --------------------------------------------- old versions are freed (claim d)

TEST(CowIndex, OldSnapshotIsFreedWhenTheLastUserLetsGo) {
    CowIndexOptions options = manual_refresh();
    options.enable_merging = false;  // the merger also holds snapshots for a moment
    CowIndex index(options);
    index.wait_until_visible(index.add_document(1, "queue"));
    ASSERT_TRUE(wait_until([] { return lsi::Snapshot::alive_count() == 1; }, 5000ms));

    std::shared_ptr<const lsi::Snapshot> held = index.current_snapshot();  // like a long search
    index.wait_until_visible(index.add_document(2, "queue"));
    EXPECT_EQ(lsi::Snapshot::alive_count(), 2u);  // version 1 kept alive by `held`
    EXPECT_EQ(held->version(), 1u);

    held.reset();  // the "search" ends
    EXPECT_EQ(lsi::Snapshot::alive_count(), 1u);
}

TEST(CowIndex, OnlyTheCurrentSnapshotIsLeftAfterABusyRun) {
    CowIndexOptions options;
    options.refresh_interval = 2ms;
    options.max_segments = 3;  // many merges too
    CowIndex index(options);

    lsi::Snapshot::reset_max_alive_count();
    lsi_test::run_together_within(60, 6, [&](int thread_index) {
        for (int step = 0; step < 500; ++step) {
            if (thread_index < 2) {
                index.update_document(static_cast<DocumentId>(step % 50), "queue " + std::to_string(step));
                std::this_thread::sleep_for(100us);
            } else {
                index.search("queue", 10);
            }
        }
    });
    index.wait_until_visible(1000);
    // When nobody searches and the merger is idle, only the current one is alive.
    const bool settled = wait_until(
        [&] { return !index.merge_in_progress() && lsi::Snapshot::alive_count() == 1; }, 5000ms);
    EXPECT_TRUE(settled) << lsi::Snapshot::alive_count() << " snapshots still alive";
    std::printf("[ info ] at most %zu snapshots alive at once during the run\n",
                lsi::Snapshot::max_alive_count());
}
