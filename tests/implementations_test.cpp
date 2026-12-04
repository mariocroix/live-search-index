// The same tests for every version of the index (copy-on-write,
// readers-writer lock, naive). On one thread, all three must behave the
// same. With many threads, the first two must stay exactly right and the
// naive one must show wrong results.

#include "lsi/cow_index.hpp"
#include "lsi/naive_index.hpp"
#include "lsi/rwlock_index.hpp"
#include "support/brute_force_search.hpp"
#include "support/workloads.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <cmath>
#include <cstdio>
#include <functional>
#include <memory>
#include <ostream>
#include <stdexcept>
#include <string>
#include <vector>

using namespace std::chrono_literals;
using lsi::DocumentId;
using lsi::SearchIndex;
using lsi::SearchResult;
using lsi_test::ids_of;

namespace {

struct Implementation {
    std::string name;
    std::function<std::unique_ptr<SearchIndex>()> make;
};

// The copy-on-write index refreshes often here so the concurrent tests see
// many versions.
Implementation copy_on_write() {
    return {"CopyOnWrite", [] {
                lsi::CowIndexOptions options;
                options.refresh_interval = 2ms;
                return std::unique_ptr<SearchIndex>(std::make_unique<lsi::CowIndex>(options));
            }};
}
Implementation readers_writer() {
    return {"ReadersWriterLock", [] { return std::unique_ptr<SearchIndex>(std::make_unique<lsi::RwLockIndex>()); }};
}
Implementation readers_writer_without_turnstile() {
    return {"ReadersWriterLockNoTurnstile",
            [] { return std::unique_ptr<SearchIndex>(std::make_unique<lsi::RwLockIndex>(false)); }};
}
Implementation naive() {
    return {"Naive", [] { return std::unique_ptr<SearchIndex>(std::make_unique<lsi::NaiveIndex>()); }};
}

std::string name_of(const testing::TestParamInfo<Implementation>& info) { return info.param.name; }

// Lets GoogleTest print the parameter by name instead of as raw bytes.
void PrintTo(const Implementation& implementation, std::ostream* output) {
    *output << implementation.name;
}

}  // namespace

// ------------------------------------------------ one thread: all three agree

class EveryIndex : public testing::TestWithParam<Implementation> {};

INSTANTIATE_TEST_SUITE_P(All, EveryIndex,
                         testing::Values(copy_on_write(), readers_writer(),
                                         readers_writer_without_turnstile(), naive()),
                         name_of);

TEST_P(EveryIndex, WorkedExampleScores) {
    const auto index = GetParam().make();
    index->add_document(1, "concurrent queue");
    index->add_document(2, "lock-free queue");
    index->wait_until_visible(index->add_document(3, "concurrent map and concurrent queue"));

    const SearchResult result = index->search("concurrent AND queue", 10);
    ASSERT_EQ(ids_of(result.hits), (std::vector<DocumentId>{3, 1}));
    EXPECT_NEAR(result.hits[0].score, 2 * std::log(2.5) + std::log(2.0), 1e-12);
    EXPECT_NEAR(result.hits[1].score, std::log(2.5) + std::log(2.0), 1e-12);
    EXPECT_EQ(result.version, 3u);
}

TEST_P(EveryIndex, UpdateAndDeleteAreVisible) {
    const auto index = GetParam().make();
    index->add_document(1, "concurrent queue");
    index->add_document(2, "lock-free queue");
    index->update_document(1, "binary tree");
    index->wait_until_visible(index->delete_document(2));

    EXPECT_TRUE(index->search("queue", 10).hits.empty());
    EXPECT_EQ(ids_of(index->search("tree", 10).hits), (std::vector<DocumentId>{1}));
    EXPECT_EQ(index->search("tree", 10).version, 4u);
}

TEST_P(EveryIndex, AddOnExistingIdActsAsUpdateAndDeleteOfMissingIdIsNumbered) {
    const auto index = GetParam().make();
    index->add_document(1, "queue");
    index->add_document(1, "stack");
    index->wait_until_visible(index->delete_document(99));
    EXPECT_TRUE(index->search("queue", 10).hits.empty());
    EXPECT_EQ(ids_of(index->search("stack", 10).hits), (std::vector<DocumentId>{1}));
    EXPECT_EQ(index->search("stack", 10).version, 3u);
}

TEST_P(EveryIndex, RejectsWaitingForAChangeNotMadeYet) {
    const auto index = GetParam().make();
    index->add_document(1, "a");
    EXPECT_THROW(index->wait_until_visible(2), std::invalid_argument);
}

TEST_P(EveryIndex, EmptyQueriesAndUnknownWords) {
    const auto index = GetParam().make();
    index->wait_until_visible(index->add_document(1, "queue"));
    EXPECT_TRUE(index->search("", 10).hits.empty());
    EXPECT_TRUE(index->search("AND", 10).hits.empty());
    EXPECT_TRUE(index->search("queue AND stack", 10).hits.empty());
    EXPECT_TRUE(index->search("queue", 0).hits.empty());
}

// ------------------------------- many threads: the two correct versions

class CorrectIndex : public testing::TestWithParam<Implementation> {};

INSTANTIATE_TEST_SUITE_P(Correct, CorrectIndex, testing::Values(copy_on_write(), readers_writer()),
                         name_of);

TEST_P(CorrectIndex, EverySearchIsExactlyRightForItsVersion) {
    const auto index = GetParam().make();
    const lsi::CheckReport report = lsi_test::run_checked_workload(*index, {});
    std::printf("[ info ] %s: checked %llu (%llu non-empty, %llu versions), wrong %llu\n",
                GetParam().name.c_str(), static_cast<unsigned long long>(report.checked),
                static_cast<unsigned long long>(report.non_empty),
                static_cast<unsigned long long>(report.distinct_versions),
                static_cast<unsigned long long>(report.wrong));
    for (const auto& error : report.first_errors) std::printf("[ error ] %s\n", error.c_str());
    EXPECT_EQ(report.wrong, 0u);
    EXPECT_EQ(report.history_timeouts, 0u);
    // The check must have covered something: many versions, real hits.
    EXPECT_GT(report.checked, 100u);
    EXPECT_GT(report.non_empty, 100u);
    EXPECT_GE(report.distinct_versions, 20u);
}

TEST_P(CorrectIndex, MarkerIsNeverTorn) {
    const auto index = GetParam().make();
    const lsi_test::MarkerReport report = lsi_test::run_marker_workload(*index, 3000, 4);
    std::printf("[ info ] %s: %llu searches, %llu found the real pair, %llu torn, %llu duplicated\n",
                GetParam().name.c_str(), static_cast<unsigned long long>(report.searches),
                static_cast<unsigned long long>(report.matched),
                static_cast<unsigned long long>(report.torn),
                static_cast<unsigned long long>(report.duplicated));
    EXPECT_EQ(report.torn, 0u);
    EXPECT_EQ(report.duplicated, 0u);
    EXPECT_GT(report.matched, 0u);
}

// ------------------------------------------ many threads: the naive version
//
// The naive index must give wrong results under concurrency -- that is the
// point of it. Timing decides how many, so we try up to 5 rounds and only
// require that it happens at least once.

TEST(NaiveIndex, GivesTornAndWrongResultsUnderConcurrency) {
    std::uint64_t torn = 0;
    std::uint64_t wrong = 0;
    for (int round = 0; round < 5 && (torn == 0 || wrong == 0); ++round) {
        lsi::NaiveIndex marker_index;
        torn += lsi_test::run_marker_workload(marker_index, 3000, 4).torn;

        lsi::NaiveIndex checked_index;
        wrong += lsi_test::run_checked_workload(checked_index, {}).wrong;
    }
    std::printf("[ info ] naive: %llu torn marker searches, %llu wrong checked results\n",
                static_cast<unsigned long long>(torn), static_cast<unsigned long long>(wrong));
    EXPECT_GT(torn, 0u) << "the naive index never showed alpha-N with beta-(N-1)";
    EXPECT_GT(wrong, 0u) << "the checker never caught the naive index";
}
