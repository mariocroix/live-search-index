#pragma once
// Two concurrent workloads that run on any SearchIndex, so the same test
// can be used for the copy-on-write, readers-writer and naive versions.

#include "lsi/checker.hpp"
#include "lsi/recording_index.hpp"
#include "lsi/search_index.hpp"
#include "concurrency_helpers.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <random>
#include <string>
#include <thread>
#include <vector>

namespace lsi_test {

// ---------------------------------------------------------------------------
// Checked workload: writers make random changes, searchers run random
// queries, and every search result goes to the checker thread.
// ---------------------------------------------------------------------------

struct CheckedWorkload {
    int writer_count = 4;
    int searcher_count = 4;
    int changes_per_writer = 3000;
    lsi::DocumentId id_count = 200;  // all writers share these ids
    // The pause makes the run last long enough for MANY versions to be
    // published while searchers run. Without it, the writers finish in a
    // few milliseconds and the checker sees only 1-10 versions, most of
    // them empty -- too little to catch a real bug (we tried: an injected
    // bug went unnoticed in 1 run out of 3). Check CheckReport::distinct_versions.
    std::chrono::microseconds pause_between_changes{50};
};

// Runs the writers and searchers together until the writers are done,
// then returns the checker's report.
inline lsi::CheckReport run_checked_workload(lsi::SearchIndex& index, const CheckedWorkload& workload) {
    static const std::vector<std::string> vocabulary = {"alpha", "beta",  "gamma", "delta",
                                                        "queue", "stack", "map",   "tree"};
    lsi::ChangeHistory history;
    lsi::RecordingIndex recording(index, history);
    lsi::CheckerThread checker(history);
    std::atomic<int> writers_done{0};

    run_together_within(120, workload.writer_count + workload.searcher_count, [&](int thread_index) {
        std::mt19937 random_generator(static_cast<std::uint32_t>(1000 + thread_index));
        auto random_below = [&](std::size_t limit) {
            return std::uniform_int_distribution<std::size_t>(0, limit - 1)(random_generator);
        };

        if (thread_index < workload.writer_count) {
            for (int step = 0; step < workload.changes_per_writer; ++step) {
                const lsi::DocumentId id = 1 + random_below(workload.id_count);
                std::string text;
                const std::size_t length = 1 + random_below(6);
                for (std::size_t word = 0; word < length; ++word) {
                    text += vocabulary[random_below(vocabulary.size())] + " ";
                }
                switch (random_below(3)) {
                    case 0: recording.add_document(id, text); break;
                    case 1: recording.update_document(id, text); break;
                    default: recording.delete_document(id); break;
                }
                if (workload.pause_between_changes.count() > 0) {
                    std::this_thread::sleep_for(workload.pause_between_changes);
                }
            }
            writers_done.fetch_add(1);
        } else {
            while (writers_done.load() < workload.writer_count) {
                std::string query = vocabulary[random_below(vocabulary.size())];
                if (random_below(2) == 0) {
                    query += " AND " + vocabulary[random_below(vocabulary.size())];
                }
                checker.submit(lsi::SearchSample{query, 10, recording.search(query, 10)});
            }
        }
    });
    return checker.finish();
}

// ---------------------------------------------------------------------------
// Marker workload: one writer keeps updating document 1 to
// "marker alpha-N beta-N" with N = 1, 2, 3, ... while searchers ask for
// "alpha-N AND beta-(N-1)". Those two words are never in the document
// together at any version, so every such search must return nothing.
// A result there is a torn read: half of an update was visible.
//
// That check alone cannot see an OLD version of the document staying
// alive next to the new one (a missed deletion): AND is checked inside one
// segment, and the two versions are in different segments. So searchers
// also ask for "marker": document 1 is the only document, so more than one
// hit means it is there twice.
// ---------------------------------------------------------------------------

struct MarkerReport {
    std::uint64_t torn = 0;        // searches that found alpha-N together with beta-(N-1)
    std::uint64_t duplicated = 0;  // "marker" searches that found more than one document
    std::uint64_t matched = 0;     // searches that found the real pair alpha-N AND beta-N
    std::uint64_t searches = 0;
};

inline MarkerReport run_marker_workload(lsi::SearchIndex& index, int updates, int searcher_count) {
    std::atomic<int> latest_marker{0};
    std::atomic<bool> writer_done{false};
    std::atomic<std::uint64_t> torn{0};
    std::atomic<std::uint64_t> duplicated{0};
    std::atomic<std::uint64_t> matched{0};
    std::atomic<std::uint64_t> searches{0};

    run_together_within(120, 1 + searcher_count, [&](int thread_index) {
        if (thread_index == 0) {
            for (int marker = 1; marker <= updates; ++marker) {
                index.update_document(1, "marker alpha-" + std::to_string(marker) + " beta-" +
                                             std::to_string(marker));
                latest_marker.store(marker);
                // A short pause so that searches overlap with many published versions.
                std::this_thread::sleep_for(std::chrono::microseconds(50));
            }
            writer_done.store(true);
            return;
        }
        std::mt19937 random_generator(static_cast<std::uint32_t>(thread_index));
        while (!writer_done.load()) {
            // Ask about the recent markers: the published version may be a
            // little behind the writer, so we look at a window of 50.
            const int newest = latest_marker.load();
            if (newest < 2) continue;
            const int lowest = std::max(2, newest - 50);
            const int marker = std::uniform_int_distribution<int>(lowest, newest + 1)(random_generator);
            const std::string number = std::to_string(marker);
            const std::string previous = std::to_string(marker - 1);

            if (!index.search("alpha-" + number + " AND beta-" + previous, 1).hits.empty()) {
                torn.fetch_add(1);
            }
            if (!index.search("alpha-" + number + " AND beta-" + number, 1).hits.empty()) {
                matched.fetch_add(1);
            }
            if (index.search("marker", 10).hits.size() > 1) {
                duplicated.fetch_add(1);
            }
            searches.fetch_add(3);
        }
    });
    return MarkerReport{torn.load(), duplicated.load(), matched.load(), searches.load()};
}

}  // namespace lsi_test
