// Benchmarks for the live search index.
//
// Usage:  lsi_bench --suite <name> [options]
//   suites: machine, scaling, indexers, merge, memory, correctness, all
//   --impl cow|rwlock|rwlock-noturnstile|naive   (memory suite: which version)
//   --repeat N       how many times each configuration runs (median reported), default 5
//   --seconds S      measured seconds per run, default 5
//   --documents N    articles loaded before each run, default 50000
//   --cooldown S     pause between runs (lets a fanless laptop cool down), default 3
//   --write-rate R   changes per second per indexer thread, default 1000
//
// Every run: build a fresh index, load the articles, start the threads,
// wait 1 s (warm-up), measure for --seconds, stop. Numbers printed are the
// median over the repeats.
//
// Fairness rules used below:
//   - configurations that are compared are run in ALTERNATING order
//     (cow, rwlock, cow, rwlock, ...), so heat building up in a fanless
//     laptop does not always hurt the same version;
//   - the readers-writer version is measured with and without its
//     turnstile (on macOS the turnstile is not needed and costs a lock per search);
//   - the two versions use different data structures (sorted vectors vs.
//     hash maps), so only RELATIVE numbers (% of the same version without
//     indexers) compare the locking strategies;
//   - latency percentiles are also given per query kind: one-word queries
//     ("concurrent", 10% of the articles) cost far more than two-word ones.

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
#include <map>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <vector>

#if defined(__APPLE__)
#include <mach/mach.h>
#include <malloc/malloc.h>
#include <sys/sysctl.h>
#include <sys/types.h>
#else
#include <malloc.h>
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

// Reads "--name value" pairs; an unknown name stops the program.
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

// ---------------------------------------------------------------- memory

// Bytes the program has allocated and not freed yet (heap in use). Unlike
// the resident memory (RSS), it does not count memory that was freed but
// that malloc keeps for later, so it measures the index itself.
double heap_bytes_in_use() {
#if defined(__APPLE__)
    malloc_statistics_t statistics{};
    malloc_zone_statistics(nullptr, &statistics);  // nullptr: all zones together
    return static_cast<double>(statistics.size_in_use);
#else
    return static_cast<double>(mallinfo2().uordblks);
#endif
}

// Memory the process uses right now (resident set), in bytes. Shown next
// to the heap number only for comparison: it includes freed memory that
// was not given back to the system.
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

    // The queries searchers run: the brief's example, two one-word queries,
    // and random pairs of fairly common words.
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

bool is_one_word(const std::string& query) { return query.find(' ') == std::string::npos; }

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

// Puts several per-thread lists into one.
std::vector<double> concatenate(const std::vector<std::vector<double>>& lists) {
    std::vector<double> all;
    for (const auto& list : lists) all.insert(all.end(), list.begin(), list.end());
    return all;
}

// The copy-on-write index for the benchmark. `refresh_interval` is the
// default (100 ms) except in the correctness suite.
std::unique_ptr<lsi::SearchIndex> make_index(const std::string& implementation,
                                             std::chrono::milliseconds refresh_interval = 100ms) {
    if (implementation == "cow") {
        lsi::CowIndexOptions options;
        options.refresh_interval = refresh_interval;
        return std::make_unique<lsi::CowIndex>(options);
    }
    if (implementation == "rwlock") return std::make_unique<lsi::RwLockIndex>(true);
    if (implementation == "rwlock-noturnstile") return std::make_unique<lsi::RwLockIndex>(false);
    if (implementation == "naive") return std::make_unique<lsi::NaiveIndex>();
    std::fprintf(stderr, "unknown implementation %s\n", implementation.c_str());
    std::exit(2);
}

const char* display_name(const std::string& implementation) {
    if (implementation == "cow") return "copy-on-write";
    if (implementation == "rwlock") return "readers-writer lock";
    if (implementation == "rwlock-noturnstile") return "readers-writer lock, no turnstile";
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

// For the copy-on-write index: waits until the merger has had nothing to do
// for 300 ms, so a measurement does not catch a merge half-way.
void wait_for_merges_to_settle(lsi::SearchIndex& index) {
    auto* cow_index = dynamic_cast<lsi::CowIndex*>(&index);
    if (cow_index == nullptr) return;
    auto quiet_since = Clock::now();
    while (Clock::now() - quiet_since < 300ms) {
        if (cow_index->merge_in_progress()) quiet_since = Clock::now();
        std::this_thread::sleep_for(5ms);
    }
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
    double p99_one_word_microseconds = 0;
    double p99_two_words_microseconds = 0;
    double p99_during_merge_microseconds = 0;
    double searches_during_merge = 0;
    double writes_per_second = 0;
    double merges = 0;
    double visibility_p50_ms = 0;
    double visibility_p99_ms = 0;
    double visibility_max_ms = 0;
    double max_snapshots_alive = 0;
};

// What the threads of one run share.
struct RunState {
    lsi::SearchIndex* index = nullptr;
    lsi::CowIndex* cow_index = nullptr;  // null for the other versions
    std::vector<std::string> queries;
    std::atomic<bool> measuring{false};
    std::atomic<bool> stop{false};
    std::atomic<std::uint64_t> writes{0};
    // One list per searcher (no sharing, no lock while measuring).
    std::vector<std::vector<double>> one_word_latencies;
    std::vector<std::vector<double>> two_word_latencies;
    std::vector<std::vector<double>> merge_latencies;
    std::vector<double> visibility_ms;  // only the probe thread writes it
};

// A searcher: random queries from the list, each one timed; a search that
// started while the merger was running is also put in merge_latencies.
void searcher_loop(RunState& state, int searcher) {
    std::mt19937 random_generator(static_cast<std::uint32_t>(100 + searcher));
    std::uniform_int_distribution<std::size_t> pick(0, state.queries.size() - 1);
    auto& one_word = state.one_word_latencies[static_cast<std::size_t>(searcher)];
    auto& two_words = state.two_word_latencies[static_cast<std::size_t>(searcher)];
    auto& during_merge = state.merge_latencies[static_cast<std::size_t>(searcher)];
    one_word.reserve(1 << 18);
    two_words.reserve(1 << 20);
    while (!state.stop.load(std::memory_order_relaxed)) {
        const std::string& query = state.queries[pick(random_generator)];
        const bool merging_at_start = state.cow_index != nullptr && state.cow_index->merge_in_progress();
        const auto start = Clock::now();
        const lsi::SearchResult result = state.index->search(query, 10);
        const double microseconds = std::chrono::duration<double, std::micro>(Clock::now() - start).count();
        if (result.hits.size() > 10) std::abort();  // keeps the call from being optimized away
        if (state.measuring.load(std::memory_order_relaxed)) {
            (is_one_word(query) ? one_word : two_words).push_back(microseconds);
            if (merging_at_start) during_merge.push_back(microseconds);
        }
    }
}

// An indexer: a fixed rate of changes (70% update, 20% add, 10% delete).
void indexer_loop(RunState& state, const Options& options, int indexer) {
    std::mt19937 random_generator(static_cast<std::uint32_t>(500 + indexer));
    std::uniform_real_distribution<double> uniform(0.0, 1.0);
    std::uniform_int_distribution<std::size_t> existing_id(1, options.documents);
    lsi::DocumentId next_new_id = 10'000'000ull * static_cast<lsi::DocumentId>(indexer + 1);
    const auto interval = std::chrono::duration<double>(1.0 / options.write_rate);
    auto next_time = Clock::now();
    while (!state.stop.load(std::memory_order_relaxed)) {
        const double choice = uniform(random_generator);
        if (choice < 0.7) {
            state.index->update_document(existing_id(random_generator), corpus().article(random_generator));
        } else if (choice < 0.9) {
            state.index->add_document(next_new_id++, corpus().article(random_generator));
        } else {
            state.index->delete_document(existing_id(random_generator));
        }
        if (state.measuring.load(std::memory_order_relaxed)) state.writes.fetch_add(1);
        next_time += std::chrono::duration_cast<Clock::duration>(interval);
        std::this_thread::sleep_until(next_time);
    }
}

// The visibility probe: adds a document with a unique word and searches
// for it every 1 ms until it is found. The pause between probes is RANDOM
// (0-150 ms): with a fixed pause, the probe falls into step with the
// refresh thread and always measures the same point of its cycle -- it
// would never see the worst case.
void probe_loop(RunState& state) {
    std::mt19937 random_generator(9);
    std::uniform_int_distribution<int> pause_ms(0, 150);
    for (int probe = 0; !state.stop.load(); ++probe) {
        const std::string word = "probe" + std::to_string(probe);
        const auto start = Clock::now();
        state.index->add_document(90'000'000ull + static_cast<lsi::DocumentId>(probe), word);
        while (!state.stop.load() && state.index->search(word, 1).hits.empty()) {
            std::this_thread::sleep_for(1ms);
        }
        if (state.measuring.load()) {
            state.visibility_ms.push_back(std::chrono::duration<double, std::milli>(Clock::now() - start).count());
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(pause_ms(random_generator)));
    }
}

// Turns what the threads collected into the numbers of one run.
RunResult summarize(RunState& state, double elapsed_seconds, std::uint64_t merges_at_start) {
    RunResult result;
    std::vector<double> one_word = concatenate(state.one_word_latencies);
    std::vector<double> two_words = concatenate(state.two_word_latencies);
    std::vector<double> during_merge = concatenate(state.merge_latencies);
    std::vector<double> all = one_word;
    all.insert(all.end(), two_words.begin(), two_words.end());

    result.queries_per_second = static_cast<double>(all.size()) / elapsed_seconds;
    result.p50_microseconds = percentile(all, 0.50);
    result.p99_microseconds = percentile(all, 0.99);
    result.p99_one_word_microseconds = percentile(one_word, 0.99);
    result.p99_two_words_microseconds = percentile(two_words, 0.99);
    result.searches_during_merge = static_cast<double>(during_merge.size());
    result.p99_during_merge_microseconds = percentile(during_merge, 0.99);
    result.writes_per_second = static_cast<double>(state.writes.load()) / elapsed_seconds;
    result.merges = state.cow_index != nullptr
                        ? static_cast<double>(state.cow_index->merges_completed() - merges_at_start)
                        : 0;
    result.visibility_p50_ms = percentile(state.visibility_ms, 0.50);
    result.visibility_p99_ms = percentile(state.visibility_ms, 0.99);
    result.visibility_max_ms = state.visibility_ms.empty()
                                   ? 0
                                   : *std::max_element(state.visibility_ms.begin(), state.visibility_ms.end());
    result.max_snapshots_alive = static_cast<double>(lsi::Snapshot::max_alive_count());
    return result;
}

// One measured run of a configuration on a fresh index.
RunResult run_once(const Options& options, const RunConfig& config) {
    std::unique_ptr<lsi::SearchIndex> index = make_index(config.implementation);
    load_documents(*index, options.documents);
    wait_for_merges_to_settle(*index);

    RunState state;
    state.index = index.get();
    state.cow_index = dynamic_cast<lsi::CowIndex*>(index.get());
    state.queries = corpus().queries();
    const auto searchers = static_cast<std::size_t>(config.searchers);
    state.one_word_latencies.resize(searchers);
    state.two_word_latencies.resize(searchers);
    state.merge_latencies.resize(searchers);

    std::vector<std::thread> threads;
    for (int searcher = 0; searcher < config.searchers; ++searcher) {
        threads.emplace_back([&state, searcher] { searcher_loop(state, searcher); });
    }
    for (int indexer = 0; indexer < config.indexers; ++indexer) {
        threads.emplace_back([&state, &options, indexer] { indexer_loop(state, options, indexer); });
    }
    if (config.probe_visibility) {
        threads.emplace_back([&state] { probe_loop(state); });
    }

    std::this_thread::sleep_for(1s);  // warm-up
    const std::uint64_t merges_at_start = state.cow_index != nullptr ? state.cow_index->merges_completed() : 0;
    lsi::Snapshot::reset_max_alive_count();  // exact maximum from here on (no sampling)
    state.measuring = true;
    const auto measure_start = Clock::now();
    std::this_thread::sleep_for(std::chrono::duration<double>(options.seconds));
    state.measuring = false;
    const double elapsed = std::chrono::duration<double>(Clock::now() - measure_start).count();
    state.stop = true;
    for (auto& thread : threads) thread.join();
    return summarize(state, elapsed, merges_at_start);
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
          &RunResult::p99_one_word_microseconds, &RunResult::p99_two_words_microseconds,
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

// The versions are run in alternating order inside each repeat, so heat
// does not always fall on the same one; then the medians are printed.
void suite_indexers(const Options& options) {
    const std::vector<std::string> implementations = {"cow", "rwlock", "rwlock-noturnstile"};
    const std::vector<int> indexer_counts = {0, 1, 4};

    std::map<std::pair<std::string, int>, std::vector<RunResult>> runs;
    Options one_run = options;
    one_run.repeat = 1;
    for (int repeat = 0; repeat < options.repeat; ++repeat) {
        for (int indexers : indexer_counts) {
            for (const std::string& implementation : implementations) {
                runs[{implementation, indexers}].push_back(
                    run_median(one_run, RunConfig{implementation, 8, indexers, false}));
            }
        }
    }
    auto median_of = [](const std::vector<RunResult>& results, double RunResult::*field) {
        std::vector<double> values;
        for (const RunResult& result : results) values.push_back(result.*field);
        return median(values);
    };

    std::printf("## Searches with indexers running (8 searchers, %.0f changes/s per indexer)\n\n",
                options.write_rate);
    std::printf("Only the %% column compares the locking strategies: the two versions use\n"
                "different data structures, so their absolute queries/s also differ without any writer.\n\n");
    std::printf("| version | indexers | queries/s | %% of 0 indexers | p50 (us) | p99 (us) | "
                "p99 one-word (us) | p99 two-word (us) | changes/s |\n");
    std::printf("|---|---|---|---|---|---|---|---|---|\n");
    for (const std::string& implementation : implementations) {
        const double without_indexers =
            median_of(runs[{implementation, 0}], &RunResult::queries_per_second);
        for (int indexers : indexer_counts) {
            const auto& results = runs[{implementation, indexers}];
            const double queries = median_of(results, &RunResult::queries_per_second);
            std::printf("| %s | %d | %.0f | %.0f%% | %.1f | %.1f | %.1f | %.1f | %.0f |\n",
                        display_name(implementation), indexers, queries,
                        without_indexers > 0 ? 100.0 * queries / without_indexers : 0.0,
                        median_of(results, &RunResult::p50_microseconds),
                        median_of(results, &RunResult::p99_microseconds),
                        median_of(results, &RunResult::p99_one_word_microseconds),
                        median_of(results, &RunResult::p99_two_words_microseconds),
                        median_of(results, &RunResult::writes_per_second));
        }
    }
    std::printf("\n");
    std::fflush(stdout);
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
    std::printf("| new document searchable after: p50 / p99 / max (random probe times) | %.0f / %.0f / %.0f ms |\n",
                result.visibility_p50_ms, result.visibility_p99_ms, result.visibility_max_ms);
    std::printf("| most snapshots alive at once (exact, counted at creation) | %.0f |\n\n", result.max_snapshots_alive);
}

// Memory used by the loaded index: heap bytes in use after loading minus
// before (after merges have settled). Resident memory is shown too, for
// comparison. Run once per process (--impl), because freed memory is not
// always given back to the system.
void suite_memory(const Options& options) {
    const double heap_before = heap_bytes_in_use();
    const double resident_before = resident_memory_bytes();
    std::unique_ptr<lsi::SearchIndex> index = make_index(options.implementation);
    load_documents(*index, options.documents);
    wait_for_merges_to_settle(*index);
    const double heap = heap_bytes_in_use() - heap_before;
    const double resident = resident_memory_bytes() - resident_before;
    std::printf("| %s | %zu | %.0f MB | %.0f bytes | %.0f MB |\n", display_name(options.implementation),
                options.documents, heap / (1024.0 * 1024.0), heap / static_cast<double>(options.documents),
                resident / (1024.0 * 1024.0));
}

// Correctness under load: the checked workload and the marker workload
// from the tests, run again and again for --seconds per version. The
// copy-on-write index refreshes every 2 ms here (as in the tests), and the
// report says how much was really covered: results with hits, and how
// many different versions were checked.
void suite_correctness(const Options& options) {
    std::printf("## Correctness under concurrency (%.0f s per version)\n\n", options.seconds);
    std::printf("| version | checked searches | with hits | versions checked | wrong | "
                "marker searches | torn | duplicated |\n|---|---|---|---|---|---|---|---|\n");
    for (const std::string implementation : {"cow", "rwlock", "naive"}) {
        std::uint64_t checked = 0, non_empty = 0, versions = 0, wrong = 0;
        std::uint64_t marker_searches = 0, torn = 0, duplicated = 0;
        const auto end = Clock::now() + std::chrono::duration<double>(options.seconds);
        do {
            {
                auto index = make_index(implementation, 2ms);
                const lsi::CheckReport report = lsi_test::run_checked_workload(*index, {});
                checked += report.checked;
                non_empty += report.non_empty;
                versions += report.distinct_versions;  // each run has its own versions
                wrong += report.wrong;
            }
            {
                auto index = make_index(implementation, 1ms);
                const lsi_test::MarkerReport report = lsi_test::run_marker_workload(*index, 3000, 8);
                marker_searches += report.searches;
                torn += report.torn;
                duplicated += report.duplicated;
            }
        } while (Clock::now() < end);
        std::printf("| %s | %llu | %llu | %llu | %llu | %llu | %llu | %llu |\n", display_name(implementation),
                    static_cast<unsigned long long>(checked), static_cast<unsigned long long>(non_empty),
                    static_cast<unsigned long long>(versions), static_cast<unsigned long long>(wrong),
                    static_cast<unsigned long long>(marker_searches), static_cast<unsigned long long>(torn),
                    static_cast<unsigned long long>(duplicated));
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
