#include "lsi/change_history.hpp"

#include "lsi/tokenizer.hpp"

#include <algorithm>
#include <stdexcept>

namespace lsi {

// Saves the change in its document's list, kept sorted by number, then
// moves complete_up_to_ forward if this change filled the next gap.
// Writers can record out of order (#9 before #8), which is why numbers
// above a gap wait in recorded_after_gap_.
void ChangeHistory::record(const Change& change) {
    if (change.sequence_number == 0) {
        throw std::invalid_argument("ChangeHistory::record: sequence numbers start at 1");
    }

    // Count the words before taking the lock (it's the slow part).
    std::shared_ptr<const WordCounts> word_counts;
    if (change.kind != ChangeKind::remove) {
        auto counts = std::make_shared<WordCounts>();
        for (std::string& word : tokenize(change.text)) {
            ++(*counts)[std::move(word)];
        }
        word_counts = std::move(counts);
    }

    bool completion_moved = false;
    {
        std::lock_guard lock(mutex_);
        const bool already_recorded = change.sequence_number <= complete_up_to_ ||
                                      recorded_after_gap_.count(change.sequence_number) != 0;
        if (already_recorded) {
            throw std::invalid_argument("ChangeHistory::record: change " +
                                        std::to_string(change.sequence_number) +
                                        " recorded twice");
        }

        std::vector<Entry>& entries = entries_by_id_[change.document_id];
        const auto position = std::upper_bound(
            entries.begin(), entries.end(), change.sequence_number,
            [](SequenceNumber number, const Entry& entry) { return number < entry.sequence_number; });
        entries.insert(position, Entry{change.sequence_number, std::move(word_counts)});

        if (change.sequence_number == complete_up_to_ + 1) {
            ++complete_up_to_;
            while (!recorded_after_gap_.empty() &&
                   *recorded_after_gap_.begin() == complete_up_to_ + 1) {
                recorded_after_gap_.erase(recorded_after_gap_.begin());
                ++complete_up_to_;
            }
            completion_moved = true;
        } else {
            recorded_after_gap_.insert(change.sequence_number);
        }
    }
    if (completion_moved) {
        completed_.notify_all();
    }
}

Version ChangeHistory::complete_up_to() const {
    std::lock_guard lock(mutex_);
    return complete_up_to_;
}

// Sleeps on the condition variable until complete_up_to_ reaches `version`.
bool ChangeHistory::wait_until_complete(Version version, std::chrono::milliseconds timeout) const {
    std::unique_lock lock(mutex_);
    return completed_.wait_for(lock, timeout, [&] { return complete_up_to_ >= version; });
}

// For each document, finds its last entry numbered <= version (binary
// search). If that entry is not a deletion, the document was alive.
std::vector<LiveDocument> ChangeHistory::live_documents_at(Version version) const {
    std::lock_guard lock(mutex_);
    if (version > complete_up_to_) {
        throw std::invalid_argument("ChangeHistory::live_documents_at: version " +
                                    std::to_string(version) + " is not completely recorded");
    }
    std::vector<LiveDocument> documents;
    for (const auto& [document_id, entries] : entries_by_id_) {
        const auto after = std::upper_bound(
            entries.begin(), entries.end(), version,
            [](Version wanted, const Entry& entry) { return wanted < entry.sequence_number; });
        if (after == entries.begin()) {
            continue;  // the document was created after `version`
        }
        const Entry& state = *(after - 1);
        if (state.word_counts != nullptr) {
            documents.push_back(LiveDocument{document_id, state.word_counts});
        }
    }
    return documents;
}

}  // namespace lsi
