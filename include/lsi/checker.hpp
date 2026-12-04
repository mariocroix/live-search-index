#pragma once
// The checker: verifies that a search result is exactly right for the
// version it was computed on, by redoing the search with brute force
// (no index) on the documents alive at that version.

#include "lsi/bounded_blocking_queue.hpp"
#include "lsi/change_history.hpp"
#include "lsi/scoring.hpp"
#include "lsi/search_result.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace lsi {

// The correct top k for `query` at `version`, computed without any index.
std::vector<SearchHit> brute_force_search_at(const ChangeHistory& history, Version version,
                                             std::string_view query, std::size_t k);

// Returns nullopt if both lists are exactly equal, otherwise a short
// description of the first difference.
std::optional<std::string> describe_difference(const std::vector<SearchHit>& expected,
                                               const std::vector<SearchHit>& actual);

// One search, as a searcher saw it: what was asked and what came back.
struct SearchSample {
    std::string query;
    std::size_t k = 0;
    SearchResult result;
};

struct CheckReport {
    std::uint64_t checked = 0;           // results compared with brute force
    std::uint64_t wrong = 0;             // results that were not exactly right
    std::uint64_t skipped = 0;           // not checked because the checker was busy
    std::uint64_t history_timeouts = 0;  // the version never got completely recorded
    // How much the checks really covered: an exact result on an empty
    // index or on one single version proves little.
    std::uint64_t non_empty = 0;          // checked results with at least one hit
    std::uint64_t distinct_versions = 0;  // different versions among the checked results
    std::vector<std::string> first_errors;  // the first few wrong results, described
};

// Runs the checks on its own thread so searchers are never slowed down.
class CheckerThread {
public:
    explicit CheckerThread(const ChangeHistory& history, std::size_t queue_capacity = 4096);
    ~CheckerThread();

    CheckerThread(const CheckerThread&) = delete;
    CheckerThread& operator=(const CheckerThread&) = delete;

    // Gives a result to the checker. Never waits: if the queue is full,
    // the result is skipped and counted.
    void submit(SearchSample sample);

    // Stops taking results, checks the ones still in the queue, and returns
    // the report. Can be called more than once (later calls return the same report).
    CheckReport finish();

private:
    void check_loop();

    const ChangeHistory& history_;
    BoundedBlockingQueue<SearchSample> samples_;
    std::atomic<std::uint64_t> skipped_{0};
    CheckReport report_;  // only the checker thread writes it
    std::set<Version> versions_checked_;  // only the checker thread touches it
    std::thread thread_;  // declared last so it starts after the members above exist
};

}  // namespace lsi
