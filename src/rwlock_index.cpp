#include "lsi/rwlock_index.hpp"

#include <mutex>
#include <stdexcept>

namespace lsi {

SequenceNumber RwLockIndex::add_document(DocumentId id, std::string text) {
    return apply(ChangeKind::add, id, text);
}

SequenceNumber RwLockIndex::update_document(DocumentId id, std::string text) {
    return apply(ChangeKind::update, id, text);
}

SequenceNumber RwLockIndex::delete_document(DocumentId id) {
    return apply(ChangeKind::remove, id, std::string{});
}

// Counts the words first (no lock needed), then takes the turnstile if it
// is used (so no new search can start) and the exclusive lock, to give the change its
// number and apply it. Number and change happen under the same lock, so
// version V always means "changes 1..V applied".
SequenceNumber RwLockIndex::apply(ChangeKind kind, DocumentId id, const std::string& text) {
    const WordCounts word_counts = kind == ChangeKind::remove ? WordCounts{} : count_words(text);

    std::unique_lock<std::mutex> turnstile(turnstile_, std::defer_lock);
    if (use_turnstile_) {
        turnstile.lock();
    }
    std::unique_lock lock(mutex_);
    const SequenceNumber number = ++last_sequence_number_;
    if (kind == ChangeKind::remove) {
        index_.remove_document(id);
    } else {
        index_.set_document(id, word_counts);
    }
    return number;
}

// Parses the query without the lock, passes the turnstile if it is used
// (waits here if a writer is waiting), then searches under the shared lock. The version is
// read under the same lock, so it matches the hits.
SearchResult RwLockIndex::search(std::string_view query, std::size_t k) const {
    const std::vector<std::string> words = parse_query(query);
    if (use_turnstile_) {
        std::lock_guard turnstile(turnstile_);
    }
    std::shared_lock lock(mutex_);
    return SearchResult{index_.search(words, k), last_sequence_number_};
}

// Changes are visible as soon as they are applied: only checks the number.
void RwLockIndex::wait_until_visible(SequenceNumber sequence_number) {
    std::shared_lock lock(mutex_);
    if (sequence_number > last_sequence_number_) {
        throw std::invalid_argument("wait_until_visible: change " +
                                    std::to_string(sequence_number) + " has not been made yet");
    }
}

}  // namespace lsi
