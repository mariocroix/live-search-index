#include "lsi/checker.hpp"

#include "lsi/tokenizer.hpp"

#include <algorithm>
#include <chrono>
#include <sstream>

namespace lsi {

// Gets the documents alive at `version`, counts N and df on them, keeps
// those that contain every query word, and scores them with the same
// formula as the index (adding in the same order, so the doubles match
// exactly). Then sorts and keeps the top k.
std::vector<SearchHit> brute_force_search_at(const ChangeHistory& history, Version version,
                                             std::string_view query, std::size_t k) {
    const std::vector<std::string> words = parse_query(query);
    if (words.empty() || k == 0) {
        return {};
    }
    const std::vector<LiveDocument> documents = history.live_documents_at(version);

    std::vector<double> word_weights;
    word_weights.reserve(words.size());
    for (const std::string& word : words) {
        std::size_t documents_with_word = 0;
        for (const LiveDocument& document : documents) {
            documents_with_word += document.word_counts->count(word);
        }
        if (documents_with_word == 0) {
            return {};
        }
        word_weights.push_back(inverse_document_frequency(documents.size(), documents_with_word));
    }

    std::vector<SearchHit> hits;
    for (const LiveDocument& document : documents) {
        double score = 0.0;
        bool has_every_word = true;
        for (std::size_t word_index = 0; word_index < words.size(); ++word_index) {
            const auto found = document.word_counts->find(words[word_index]);
            if (found == document.word_counts->end()) {
                has_every_word = false;
                break;
            }
            score += static_cast<double>(found->second) * word_weights[word_index];
        }
        if (has_every_word) {
            hits.push_back(SearchHit{document.id, score});
        }
    }

    const std::size_t result_count = std::min(k, hits.size());
    std::partial_sort(hits.begin(), hits.begin() + static_cast<std::ptrdiff_t>(result_count),
                      hits.end(), ranks_before);
    hits.resize(result_count);
    return hits;
}

// Walks both lists side by side and reports the first position where the
// id or the score differs, then a difference in length if there is one.
std::optional<std::string> describe_difference(const std::vector<SearchHit>& expected,
                                               const std::vector<SearchHit>& actual) {
    const std::size_t common = std::min(expected.size(), actual.size());
    for (std::size_t index = 0; index < common; ++index) {
        if (expected[index].document_id != actual[index].document_id ||
            expected[index].score != actual[index].score) {
            std::ostringstream description;
            description.precision(17);
            description << "hit " << index << ": expected doc " << expected[index].document_id
                        << " (score " << expected[index].score << "), got doc "
                        << actual[index].document_id << " (score " << actual[index].score << ")";
            return description.str();
        }
    }
    if (expected.size() != actual.size()) {
        std::ostringstream description;
        description << "expected " << expected.size() << " hits, got " << actual.size();
        if (actual.size() > expected.size()) {
            description << " (first extra: doc " << actual[common].document_id << ")";
        } else {
            description << " (first missing: doc " << expected[common].document_id << ")";
        }
        return description.str();
    }
    return std::nullopt;
}

// Starts the checker thread.
CheckerThread::CheckerThread(const ChangeHistory& history, std::size_t queue_capacity)
    : history_(history), samples_(queue_capacity) {
    thread_ = std::thread([this] { check_loop(); });
}

// Makes sure the thread is stopped if finish() was not called.
CheckerThread::~CheckerThread() {
    if (thread_.joinable()) {
        finish();
    }
}

// try_push never blocks: when the queue is full we only count a skip.
void CheckerThread::submit(SearchSample sample) {
    if (!samples_.try_push(std::move(sample))) {
        skipped_.fetch_add(1, std::memory_order_relaxed);
    }
}

// Closing the queue makes check_loop() end once the queue is empty.
CheckReport CheckerThread::finish() {
    samples_.close();
    if (thread_.joinable()) {
        thread_.join();
    }
    CheckReport report = report_;
    report.skipped = skipped_.load();
    return report;
}

// Takes results one by one. For each one, waits until its version is
// completely recorded, computes the right answer by brute force and
// compares.
void CheckerThread::check_loop() {
    constexpr std::size_t errors_kept = 5;
    while (std::optional<SearchSample> sample = samples_.pop()) {
        const Version version = sample->result.version;
        if (!history_.wait_until_complete(version, std::chrono::seconds(10))) {
            ++report_.history_timeouts;
            continue;
        }
        const std::vector<SearchHit> expected =
            brute_force_search_at(history_, version, sample->query, sample->k);
        ++report_.checked;
        if (!expected.empty()) {
            ++report_.non_empty;
        }
        if (versions_checked_.insert(version).second) {
            ++report_.distinct_versions;
        }
        if (std::optional<std::string> difference =
                describe_difference(expected, sample->result.hits)) {
            ++report_.wrong;
            if (report_.first_errors.size() < errors_kept) {
                report_.first_errors.push_back("version " + std::to_string(version) + ", query \"" +
                                               sample->query + "\": " + *difference);
            }
        }
    }
}

}  // namespace lsi
