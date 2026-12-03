// Benchmarks for the live search index.
//
// Usage:  lsi_bench --suite <name> [options]
//   suites: machine, scaling, indexers, merge, memory, correctness, all
//   --impl cow|rwlock|naive   (memory suite: which version to measure)
//   --repeat N       how many times each configuration runs (median reported), default 5
//   --seconds S      measured seconds per run, default 5
//   --documents N    articles loaded before each run, default 50000
//   --cooldown S     pause between runs (lets a fanless laptop cool down), default 3
//   --write-rate R   changes per second per indexer thread, default 1000
//
// Every run: build a fresh index, load the articles, start the threads,
// wait 1 s (warm-up), measure for --seconds, stop. Numbers printed are the
// median over the repeats.

#include "lsi/checker.hpp"
#include "lsi/cow_index.hpp"
#include "lsi/naive_index.hpp"
#include "lsi/recording_index.hpp"
#include "lsi/rwlock_index.hpp"
#include "support/workloads.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <vector>

#if defined(__APPLE__)
#include <mach/mach.h>
#include <sys/sysctl.h>
#include <sys/types.h>
#else
#include <unistd.h>
#include <fstream>
#endif

using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

namespace {

// ---------------------------------------------------------------- options

struct Options {
    std::string suite = "all";
    std::string implementation = "cow";
    int repeat = 5;
    double seconds = 5.0;
    std::size_t documents = 50000;
    double cooldown_seconds = 3.0;
    double write_rate = 1000.0;
};

Options parse_options(int argument_count, char** arguments) {
    Options options;
    for (int index = 1; index + 1 < argument_count; index += 2) {
        const std::string name = arguments[index];
        const std::string value = arguments[index + 1];
        if (name == "--suite") options.suite = value;
        else if (name == "--impl") options.implementation = value;
        else if (name == "--repeat") options.repeat = std::max(1, std::atoi(value.c_str()));
        else if (name == "--seconds") options.seconds = std::atof(value.c_str());
        else if (name == "--documents") options.documents = static_cast<std::size_t>(std::atol(value.c_str()));
        else if (name == "--cooldown") options.cooldown_seconds = std::atof(value.c_str());
        else if (name == "--write-rate") options.write_rate = std::atof(value.c_str());
        else {
            std::fprintf(stderr, "unknown option %s\n", name.c_str());
            std::exit(2);
        }
    }
    return options;
}

// ---------------------------------------------------------------- machine

// Prints the processor, cores, memory and system, for the "Tested on" line.
void print_machine() {
    std::printf("## Machine\n\n");
#if defined(__APPLE__)
    char brand[256] = {0};
    std::size_t size = sizeof(brand);
    sysctlbyname("machdep.cpu.brand_string", brand, &size, nullptr, 0);
    int performance_cores = 0, efficiency_cores = 0;
    size = sizeof(int);
    sysctlbyname("hw.perflevel0.physicalcpu", &performance_cores, &size, nullptr, 0);
    size = sizeof(int);
    sysctlbyname("hw.perflevel1.physicalcpu", &efficiency_cores, &size, nullptr, 0);
    std::uint64_t memory = 0;
    size = sizeof(memory);
    sysctlbyname("hw.memsize", &memory, &size, nullptr, 0);
    std::printf("- Processor: %s\n", brand);
    std::printf("- Cores: %d (%d performance + %d efficiency)\n", performance_cores + efficiency_cores,
                performance_cores, efficiency_cores);
    std::printf("- RAM: %.0f GB\n", static_cast<double>(memory) / (1024.0 * 1024.0 * 1024.0));
    std::printf("- System: macOS\n");
#else
    std::printf("- Cores: %u\n", std::thread::hardware_concurrency());
    const double memory = static_cast<double>(sysconf(_SC_PHYS_PAGES)) * static_cast<double>(sysconf(_SC_PAGESIZE));
    std::printf("- RAM: %.0f GB\n", memory / (1024.0 * 1024.0 * 1024.0));
    std::printf("- System: Linux\n");
#endif
#if defined(__aarch64__) || defined(__arm64__)
    std::printf("- Architecture: ARM64\n");
#else
    std::printf("- Architecture: x86-64\n");
#endif
#if defined(__clang__)
    std::printf("- Compiler: Clang %s\n", __clang_version__);
#elif defined(__GNUC__)
    std::printf("- Compiler: GCC %s\n", __VERSION__);
#endif
#if defined(NDEBUG)
    std::printf("- Build: optimized (NDEBUG)\n\n");
#else
    std::printf("- Build: DEBUG -- numbers are not meaningful, use the release preset\n\n");
#endif
}

// Memory the process uses right now (resident set), in bytes.
double resident_memory_bytes() {
#if defined(__APPLE__)
    mach_task_basic_info_data_t info{};
    mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
    if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO, reinterpret_cast<task_info_t>(&info), &count) !=
        KERN_SUCCESS) {
        return 0.0;
    }
    return static_cast<double>(info.resident_size);
#else
    std::ifstream statm("/proc/self/statm");
    long total_pages = 0, resident_pages = 0;
    statm >> total_pages >> resident_pages;
    return static_cast<double>(resident_pages) * static_cast<double>(sysconf(_SC_PAGESIZE));
#endif
}

// ---------------------------------------------------------------- corpus
//
// Synthetic "articles": words w0..w19999 picked with a Zipf distribution
// (a few words are very common, most are rare, like real text), 80 to 200
// words each. "concurrent" and "queue" are each added to 10% of articles,
// so "concurrent AND queue" matches about 1% of them.

class Corpus {
public:
    Corpus() {
        constexpr int vocabulary_size = 20000;
        double total = 0.0;
        for (int rank = 1; rank <= vocabulary_size; ++rank) {
            total += 1.0 / rank;
            cumulative_.push_back(total);
        }
        for (double& value : cumulative_) value /= total;
    }

    // One random article.
    std::string article(std::mt19937& random_generator) const {
        std::uniform_int_distribution<int> length_distribution(80, 200);
        std::uniform_real_distribution<double> uniform(0.0, 1.0);
        std::string text;
        const int length = length_distribution(random_generator);
        for (int index = 0; index < length; ++index) {
            text += word(uniform(random_generator));
            text += ' ';
        }
        if (uniform(random_generator) < 0.10) text += "concurrent ";
        if (uniform(random_generator) < 0.10) text += "queue ";
        return text;
    }

    // The queries searchers run: the brief's example and random pairs of
    // fairly common words.
    std::vector<std::string> queries() const {
        std::vector<std::string> list = {"concurrent AND queue", "concurrent", "queue"};
        std::mt19937 random_generator(7);
        std::uniform_int_distribution<int> rank(10, 2000);
        for (int index = 0; index < 97; ++index) {
            list.push_back("w" + std::to_string(rank(random_generator)) + " AND w" +
                           std::to_string(rank(random_generator)));
        }
        return list;
    }

private:
    std::string word(double probability) const {
        const auto position = std::lower_bound(cumulative_.begin(), cumulative_.end(), probability);
        return "w" + std::to_string(position - cumulative_.begin());
    }
    std::vector<double> cumulative_;
};

const Corpus& corpus() {
    static const Corpus instance;
    return instance;
}

// ---------------------------------------------------------------- helpers

double median(std::vector<double> values) {
    if (values.empty()) return 0.0;
    std::sort(values.begin(), values.end());
    const std::size_t middle = values.size() / 2;
    return values.size() % 2 == 1 ? values[middle] : (values[middle - 1] + values[middle]) / 2.0;
}

// The value below which `fraction` of the samples fall (0.99 -> p99).
double percentile(std::vector<double>& samples, double fraction) {
    if (samples.empty()) return 0.0;
    const std::size_t position = std::min(samples.size() - 1, static_cast<std::size_t>(fraction * static_cast<double>(samples.size())));
    std::nth_element(samples.begin(), samples.begin() + static_cast<std::ptrdiff_t>(position), samples.end());
    return samples[position];
}

std::unique_ptr<lsi::SearchIndex> make_index(const std::string& implementation) {
    if (implementation == "cow") return std::make_unique<lsi::CowIndex>();
    if (implementation == "rwlock") return std::make_unique<lsi::RwLockIndex>();
    if (implementation == "naive") return std::make_unique<lsi::NaiveIndex>();
    std::fprintf(stderr, "unknown implementation %s\n", implementation.c_str());
    std::exit(2);
}

const char* display_name(const std::string& implementation) {
    if (implementation == "cow") return "copy-on-write";
    if (implementation == "rwlock") return "readers-writer lock";
    return "naive";
}

// Loads the articles with ids 1..documents and waits until they are searchable.
void load_documents(lsi::SearchIndex& index, std::size_t documents) {
    std::mt19937 random_generator(42);
    lsi::SequenceNumber last = 0;
    for (std::size_t id = 1; id <= documents; ++id) {
        last = index.add_document(id, corpus().article(random_generator));
    }
    if (last != 0) index.wait_until_visible(last);
}

void cool_down(const Options& options) {
    std::this_thread::sleep_for(std::chrono::duration<double>(options.cooldown_seconds));
}

// ---------------------------------------------------------------- one run

struct RunConfig {
    std::string implementation = "cow";
    int searchers = 8;
    int indexers = 0;
    bool probe_visibility = false;  // measure how long until a new document is searchable
};

struct RunResult {
    double queries_per_second = 0;
    double p50_microseconds = 0;
    double p99_microseconds = 0;
    double p99_during_merge_microseconds = 0;
    double searches_during_merge = 0;
    double writes_per_second = 0;
    double merges = 0;
    double visibility_p50_ms = 0;
    double visibility_p99_ms = 0;
    double visibility_max_ms = 0;
    double max_snapshots_alive = 0;
};

// One measured run of a configuration on a fresh index.
RunResult run_once(const Options& options, const RunConfig& config) {
    std::unique_ptr<lsi::SearchIndex> index = make_index(config.implementation);
    auto* cow_index = dynamic_cast<lsi::CowIndex*>(index.get());
    load_documents(*index, options.documents);
    const std::vector<std::string> queries = corpus().queries();

    std::atomic<bool> measuring{false};
    std::atomic<bool> stop{false};
    std::atomic<std::uint64_t> writes{0};
    std::atomic<std::size_t> max_snapshots{0};
    std::vector<std::vector<double>> latencies(static_cast<std::size_t>(config.searchers));
    std::vector<std::vector<double>> merge_latencies(static_cast<std::size_t>(config.searchers));
    std::vector<double> visibility_ms;
    const std::uint64_t merges_before = cow_index != nullptr ? cow_index->merges_completed() : 0;

    std::vector<std::thread> threads;
    for (int searcher = 0; searcher < config.searchers; ++searcher) {
        threads.emplace_back([&, searcher] {
            std::mt19937 random_generator(static_cast<std::uint32_t>(100 + searcher));
            std::uniform_int_distribution<std::size_t> pick(0, queries.size() - 1);
            auto& my_latencies = latencies[static_cast<std::size_t>(searcher)];
            auto& my_merge_latencies = merge_latencies[static_cast<std::size_t>(searcher)];
            my_latencies.reserve(1 << 20);
            while (!stop.load(std::memory_order_relaxed)) {
                const std::string& query = queries[pick(random_generator)];
                const bool merging_at_start = cow_index != nullptr && cow_index->merge_in_progress();
                const auto start = Clock::now();
                const lsi::SearchResult result = index->search(query, 10);
                const double microseconds =
                    std::chrono::duration<double, std::micro>(Clock::now() - start).count();
                if (result.hits.size() > 10) std::abort();  // keeps the call from being optimized away
                if (measuring.load(std::memory_order_relaxed)) {
                    my_latencies.push_back(microseconds);
                    if (merging_at_start) my_merge_latencies.push_back(microseconds);
                }
            }
        });
    }
    for (int indexer = 0; indexer < config.indexers; ++indexer) {
        threads.emplace_back([&, indexer] {
            std::mt19937 random_generator(static_cast<std::uint32_t>(500 + indexer));
            std::uniform_real_distribution<double> uniform(0.0, 1.0);
            std::uniform_int_distribution<std::size_t> existing_id(1, options.documents);
            lsi::DocumentId next_new_id = 10'000'000ull * static_cast<lsi::DocumentId>(indexer + 1);
            const auto interval = std::chrono::duration<double>(1.0 / options.write_rate);
            auto next_time = Clock::now();
            while (!stop.load(std::memory_order_relaxed)) {
                const double choice = uniform(random_generator);
                if (choice < 0.7) {
                    index->update_document(existing_id(random_generator), corpus().article(random_generator));
                } else if (choice < 0.9) {
                    index->add_document(next_new_id++, corpus().article(random_generator));
                } else {
                    index->delete_document(existing_id(random_generator));
                }
                if (measuring.load(std::memory_order_relaxed)) writes.fetch_add(1);
                next_time += std::chrono::duration_cast<Clock::duration>(interval);
                std::this_thread::sleep_until(next_time);
            }
        });
    }
    if (config.probe_visibility) {
        threads.emplace_back([&] {
            for (int probe = 0; !stop.load(); ++probe) {
                const std::string word = "probe" + std::to_string(probe);
                const auto start = Clock::now();
                index->add_document(90'000'000ull + static_cast<lsi::DocumentId>(probe), word);
                while (!stop.load() && index->search(word, 1).hits.empty()) {
                    std::this_thread::sleep_for(1ms);
                }
                if (measuring.load()) {
                    visibility_ms.push_back(std::chrono::duration<double, std::milli>(Clock::now() - start).count());
                }
                std::this_thread::sleep_for(50ms);
            }
        });
    }
    threads.emplace_back([&] {  // samples how many snapshots exist
        while (!stop.load()) {
            const std::size_t alive = lsi::Snapshot::alive_count();
            if (measuring.load() && alive > max_snapshots.load()) max_snapshots = alive;
            std::this_thread::sleep_for(200us);
        }
    });

    std::this_thread::sleep_for(1s);  // warm-up
    const std::uint64_t merges_at_start = cow_index != nullptr ? cow_index->merges_completed() : 0;
    measuring = true;
    const auto measure_start = Clock::now();
    std::this_thread::sleep_for(std::chrono::duration<double>(options.seconds));
    measuring = false;
    const double elapsed = std::chrono::duration<double>(Clock::now() - measure_start).count();
    stop = true;
    for (auto& thread : threads) thread.join();

    RunResult result;
    std::vector<double> all_latencies, all_merge_latencies;
    for (auto& list : latencies) all_latencies.insert(all_latencies.end(), list.begin(), list.end());
    for (auto& list : merge_latencies) all_merge_latencies.insert(all_merge_latencies.end(), list.begin(), list.end());
    result.queries_per_second = static_cast<double>(all_latencies.size()) / elapsed;
    result.p50_microseconds = percentile(all_latencies, 0.50);
    result.p99_microseconds = percentile(all_latencies, 0.99);
    result.searches_during_merge = static_cast<double>(all_merge_latencies.size());
    result.p99_during_merge_microseconds = percentile(all_merge_latencies, 0.99);
    result.writes_per_second = static_cast<double>(writes.load()) / elapsed;
    result.merges = cow_index != nullptr ? static_cast<double>(cow_index->merges_completed() - merges_at_start) : 0;
    result.visibility_p50_ms = percentile(visibility_ms, 0.50);
    result.visibility_p99_ms = percentile(visibility_ms, 0.99);
    result.visibility_max_ms = visibility_ms.empty() ? 0 : *std::max_element(visibility_ms.begin(), visibility_ms.end());
    result.max_snapshots_alive = static_cast<double>(max_snapshots.load());
    (void)merges_before;
    return result;
}

// Runs a configuration --repeat times and returns the median of each number.
RunResult run_median(const Options& options, const RunConfig& config) {
    std::vector<RunResult> results;
    for (int repeat = 0; repeat < options.repeat; ++repeat) {
        results.push_back(run_once(options, config));
        std::fprintf(stderr, "  %s, %d searchers, %d indexers: run %d/%d -> %.0f queries/s\n",
                     config.implementation.c_str(), config.searchers, config.indexers, repeat + 1,
                     options.repeat, results.back().queries_per_second);
        cool_down(options);
    }
    auto median_of = [&](double RunResult::*field) {
        std::vector<double> values;
        for (const RunResult& result : results) values.push_back(result.*field);
        return median(values);
    };
    RunResult summary;
    for (double RunResult::*field :
         {&RunResult::queries_per_second, &RunResult::p50_microseconds, &RunResult::p99_microseconds,
          &RunResult::p99_during_merge_microseconds, &RunResult::searches_during_merge,
          &RunResult::writes_per_second, &RunResult::merges, &RunResult::visibility_p50_ms,
          &RunResult::visibility_p99_ms, &RunResult::visibility_max_ms, &RunResult::max_snapshots_alive}) {
        summary.*field = median_of(field);
    }
    return summary;
}

// ---------------------------------------------------------------- suites

void suite_scaling(const Options& options) {
    std::printf("## Scaling: copy-on-write, no indexer\n\n");
    std::printf("| searchers | queries/s | speed-up vs 1 | p50 (us) | p99 (us) |\n|---|---|---|---|---|\n");
    double single = 0;
    for (int searchers : {1, 2, 4, 8}) {
        const RunResult result = run_median(options, RunConfig{"cow", searchers, 0, false});
        if (searchers == 1) single = result.queries_per_second;
        std::printf("| %d | %.0f | %.2fx | %.1f | %.1f |\n", searchers, result.queries_per_second,
                    single > 0 ? result.queries_per_second / single : 0.0, result.p50_microseconds,
                    result.p99_microseconds);
        std::fflush(stdout);
    }
    std::printf("\n");
}

void suite_indexers(const Options& options) {
    std::printf("## Searches with indexers running (8 searchers, %.0f changes/s per indexer)\n\n",
                options.write_rate);
    std::printf("| version | indexers | queries/s | %% of 0 indexers | p50 (us) | p99 (us) | changes/s |\n");
    std::printf("|---|---|---|---|---|---|---|\n");
    for (const std::string implementation : {"cow", "rwlock"}) {
        double without_indexers = 0;
        for (int indexers : {0, 1, 4}) {
            const RunResult result = run_median(options, RunConfig{implementation, 8, indexers, false});
            if (indexers == 0) without_indexers = result.queries_per_second;
            std::printf("| %s | %d | %.0f | %.0f%% | %.1f | %.1f | %.0f |\n", display_name(implementation),
                        indexers, result.queries_per_second,
                        without_indexers > 0 ? 100.0 * result.queries_per_second / without_indexers : 0.0,
                        result.p50_microseconds, result.p99_microseconds, result.writes_per_second);
            std::fflush(stdout);
        }
    }
    std::printf("\n");
}

void suite_merge(const Options& options) {
    std::printf("## Merging, visibility and snapshots (copy-on-write, 8 searchers, 4 indexers)\n\n");
    const RunResult result = run_median(options, RunConfig{"cow", 8, 4, true});
    std::printf("| measure | value (median of %d runs) |\n|---|---|\n", options.repeat);
    std::printf("| queries/s | %.0f |\n", result.queries_per_second);
    std::printf("| p99 latency, all searches | %.1f us |\n", result.p99_microseconds);
    std::printf("| p99 latency, searches started during a merge | %.1f us |\n", result.p99_during_merge_microseconds);
    std::printf("| searches started during a merge | %.0f |\n", result.searches_during_merge);
    std::printf("| merges during the measured %.0f s | %.0f |\n", options.seconds, result.merges);
    std::printf("| new document searchable after: p50 / p99 / max | %.0f / %.0f / %.0f ms |\n",
                result.visibility_p50_ms, result.visibility_p99_ms, result.visibility_max_ms);
    std::printf("| most snapshots alive at once | %.0f |\n\n", result.max_snapshots_alive);
}

// Memory used by the loaded index: resident memory after loading minus
// before. Run once per process (--impl), because freed memory is not
// always given back to the system.
void suite_memory(const Options& options) {
    const double before = resident_memory_bytes();
    std::unique_ptr<lsi::SearchIndex> index = make_index(options.implementation);
    load_documents(*index, options.documents);
    std::this_thread::sleep_for(500ms);
    const double after = resident_memory_bytes();
    const double megabytes = (after - before) / (1024.0 * 1024.0);
    std::printf("| %s | %zu documents | %.0f MB | %.0f bytes per document |\n", display_name(options.implementation),
                options.documents, megabytes, (after - before) / static_cast<double>(options.documents));
}

// Correctness under load: the checked workload and the marker workload
// from the tests, run again and again for --seconds per version.
void suite_correctness(const Options& options) {
    std::printf("## Correctness under concurrency (%.0f s per version)\n\n", options.seconds);
    std::printf("| version | checked searches | wrong | marker searches | torn |\n|---|---|---|---|---|\n");
    for (const std::string implementation : {"cow", "rwlock", "naive"}) {
        std::uint64_t checked = 0, wrong = 0, marker_searches = 0, torn = 0;
        const auto end = Clock::now() + std::chrono::duration<double>(options.seconds);
        do {
            {
                auto index = make_index(implementation);
                const lsi::CheckReport report = lsi_test::run_checked_workload(*index, {});
                checked += report.checked;
                wrong += report.wrong;
            }
            {
                auto index = make_index(implementation);
                const lsi_test::MarkerReport report = lsi_test::run_marker_workload(*index, 3000, 8);
                marker_searches += report.searches;
                torn += report.torn;
            }
        } while (Clock::now() < end);
        std::printf("| %s | %llu | %llu | %llu | %llu |\n", display_name(implementation),
                    static_cast<unsigned long long>(checked), static_cast<unsigned long long>(wrong),
                    static_cast<unsigned long long>(marker_searches), static_cast<unsigned long long>(torn));
        std::fflush(stdout);
    }
    std::printf("\n");
}

}  // namespace

int main(int argument_count, char** arguments) {
    const Options options = parse_options(argument_count, arguments);
    const bool all = options.suite == "all";
    if (all || options.suite == "machine") print_machine();
    if (all || options.suite == "scaling") suite_scaling(options);
    if (all || options.suite == "indexers") suite_indexers(options);
    if (all || options.suite == "merge") suite_merge(options);
    if (options.suite == "memory") suite_memory(options);
    if (all || options.suite == "correctness") suite_correctness(options);
    return 0;
}
