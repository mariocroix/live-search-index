#include "lsi/cow_index.hpp"

#include <stdexcept>
#include <utility>

namespace lsi {

CowIndex::CowIndex(CowIndexOptions options)
    : options_(std::move(options)), current_snapshot_(Snapshot::empty()) {
    refresh_thread_ = std::thread([this] { refresh_loop(); });
}

CowIndex::~CowIndex() {
    {
        std::lock_guard lock(pending_mutex_);
        stopping_ = true;
    }
    refresh_wakeup_.notify_one();
    refresh_thread_.join();
}

// ------------------------------------------------------------------ writers

SequenceNumber CowIndex::add_document(DocumentId id, std::string text) {
    return record(ChangeKind::add, id, std::move(text));
}

SequenceNumber CowIndex::update_document(DocumentId id, std::string text) {
    return record(ChangeKind::update, id, std::move(text));
}

SequenceNumber CowIndex::delete_document(DocumentId id) {
    return record(ChangeKind::remove, id, std::string{});
}

SequenceNumber CowIndex::record(ChangeKind kind, DocumentId id, std::string text) {
    // The number is given out under the SAME lock as the push: the list
    // order is then the number order, and every batch the refresh thread
    // takes is a continuous range V+1 .. W.
    std::lock_guard lock(pending_mutex_);
    const SequenceNumber sequence_number = ++last_sequence_number_;
    pending_changes_.push_back(Change{sequence_number, kind, id, std::move(text)});
    return sequence_number;
}

// ----------------------------------------------------------------- searchers

SearchResult CowIndex::search(std::string_view query, std::size_t k) const {
    const std::shared_ptr<const Snapshot> snapshot = current_snapshot();
    return snapshot->search(query, k);
    // `snapshot` is released here; if it was the last user of an old
    // version, that version is freed now, on this thread.
}

std::shared_ptr<const Snapshot> CowIndex::current_snapshot() const {
    return std::atomic_load(&current_snapshot_);
}

// ------------------------------------------------------------ refresh thread

void CowIndex::refresh_loop() {
    std::vector<Change> batch;
    for (;;) {
        bool stop_after_this_batch = false;
        {
            std::unique_lock lock(pending_mutex_);
            // Sleep until the interval passes, a refresh is requested, or
            // we are stopping. The flags (not only the notify) matter: a
            // request made while we were busy building is not lost.
            refresh_wakeup_.wait_for(lock, options_.refresh_interval,
                                     [this] { return refresh_requested_ || stopping_; });
            refresh_requested_ = false;
            stop_after_this_batch = stopping_;
            batch.swap(pending_changes_);  // O(1): take the whole list, leave an empty one
        }

        if (!batch.empty()) {
            build_and_publish(batch);  // slow part: NO lock held, writers keep going
            batch.clear();             // keeps the capacity for the next swap
        }
        if (stop_after_this_batch) {
            return;
        }
    }
}

void CowIndex::build_and_publish(const std::vector<Change>& batch) {
    // Only this thread ever builds or publishes, so nobody can publish
    // between this load and the store below.
    const std::shared_ptr<const Snapshot> current = current_snapshot();
    std::shared_ptr<const Snapshot> next = current->with_changes(batch);
    const Version next_version = next->version();

    if (options_.before_publish) {
        options_.before_publish(next_version);
    }

    std::atomic_store(&current_snapshot_, std::move(next));

    {
        std::lock_guard lock(visible_mutex_);
        visible_version_ = next_version;
    }
    visible_changed_.notify_all();
}

// ---------------------------------------------------------- waiting for it

void CowIndex::refresh_now() {
    {
        std::lock_guard lock(pending_mutex_);
        refresh_requested_ = true;
    }
    refresh_wakeup_.notify_one();
}

void CowIndex::wait_until_visible(SequenceNumber sequence_number) {
    {
        std::lock_guard lock(pending_mutex_);
        if (sequence_number > last_sequence_number_) {
            throw std::invalid_argument("wait_until_visible: change " +
                                        std::to_string(sequence_number) +
                                        " has not been made yet");
        }
        refresh_requested_ = true;
    }
    refresh_wakeup_.notify_one();

    std::unique_lock lock(visible_mutex_);
    visible_changed_.wait(lock, [&] { return visible_version_ >= sequence_number; });
}

}  // namespace lsi
