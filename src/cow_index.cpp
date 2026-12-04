#include "lsi/cow_index.hpp"

#include <algorithm>
#include <iterator>
#include <stdexcept>
#include <string>
#include <utility>

namespace lsi {

namespace {

// Rejects options that would make the index misbehave, before any thread starts.
CowIndexOptions checked(CowIndexOptions options) {
    if (options.refresh_interval <= std::chrono::milliseconds::zero()) {
        throw std::invalid_argument("CowIndexOptions: refresh_interval must be > 0");
    }
    if (options.max_pending_changes == 0) {
        throw std::invalid_argument("CowIndexOptions: max_pending_changes must be >= 1");
    }
    if (options.max_segments < 2) {
        throw std::invalid_argument("CowIndexOptions: max_segments must be >= 2");
    }
    return options;
}

}  // namespace

// Checks the options, then starts the refresh thread and the merger thread.
// If the second thread cannot be started, the first is stopped again, so a
// failed constructor leaves no thread behind.
CowIndex::CowIndex(CowIndexOptions options)
    : options_(checked(std::move(options))), current_snapshot_(Snapshot::empty()) {
    refresh_thread_ = std::thread([this] { refresh_loop(); });
    try {
        merger_thread_ = std::thread([this] { merge_loop(); });
    } catch (...) {
        stop_refresh_thread();
        throw;
    }
}

// Stops the refresh thread first (it publishes what is still pending),
// then closes the merger's queue so the merger thread ends too.
CowIndex::~CowIndex() {
    stop_refresh_thread();
    merge_requests_.close();
    merger_thread_.join();
}

// Sets the stop flag, wakes the refresh thread and waits for it to end.
void CowIndex::stop_refresh_thread() {
    {
        std::lock_guard lock(pending_mutex_);
        stopping_ = true;
    }
    refresh_wakeup_.notify_one();
    pending_has_room_.notify_all();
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

// The number is given out under the SAME lock as the push: the list order
// is then the number order, and every batch the refresh thread takes is a
// continuous range V+1 .. W.
// Strong guarantee: the number is taken only after the push succeeded, so
// if push_back throws, no number is used up and nothing changed.
// Backpressure: if the list is full, ask for a refresh and wait for room.
SequenceNumber CowIndex::record(ChangeKind kind, DocumentId id, std::string text) {
    std::unique_lock lock(pending_mutex_);
    if (pending_changes_.size() >= options_.max_pending_changes) {
        refresh_requested_ = true;
        refresh_wakeup_.notify_one();
        pending_has_room_.wait(lock, [this] {
            return pending_changes_.size() < options_.max_pending_changes || stopping_;
        });
    }
    const SequenceNumber sequence_number = last_sequence_number_ + 1;
    pending_changes_.push_back(Change{sequence_number, kind, id, std::move(text)});
    last_sequence_number_ = sequence_number;
    return sequence_number;
}

// ----------------------------------------------------------------- searchers

// Copies the pointer to the current snapshot and searches it.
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

// Sleeps until the interval passes, a refresh is requested, or we are
// stopping; takes the whole pending list; builds and publishes it. If the
// build fails, the batch goes back in front of the pending list (nothing
// is lost) and waiters are told; it is retried at the next refresh.
void CowIndex::refresh_loop() {
    std::vector<Change> batch;
    for (;;) {
        bool stop_after_this_batch = false;
        {
            std::unique_lock lock(pending_mutex_);
            // The flags (not only the notify) matter: a request made while
            // we were busy building is not lost.
            refresh_wakeup_.wait_for(lock, options_.refresh_interval,
                                     [this] { return refresh_requested_ || stopping_; });
            refresh_requested_ = false;
            stop_after_this_batch = stopping_;
            batch.swap(pending_changes_);  // O(1): take the whole list, leave an empty one
        }
        pending_has_room_.notify_all();  // writers blocked by backpressure can go on

        if (!batch.empty()) {
            try {
                build_and_publish(batch);  // slow part: writers and searchers keep going
                batch.clear();             // keeps the capacity for the next swap
            } catch (...) {
                put_back(batch);
                report_refresh_failure(std::current_exception());
            }
        }
        if (stop_after_this_batch) {
            return;  // a batch that failed here is dropped: nobody can wait for it any more
        }
    }
}

// Puts a failed batch back IN FRONT of the changes that arrived meanwhile,
// so the pending list stays in sequence-number order.
void CowIndex::put_back(std::vector<Change>& batch) {
    std::lock_guard lock(pending_mutex_);
    batch.insert(batch.end(), std::make_move_iterator(pending_changes_.begin()),
                 std::make_move_iterator(pending_changes_.end()));
    pending_changes_.swap(batch);
    batch.clear();
}

// Remembers the error and wakes every wait_until_visible() so it can rethrow it.
void CowIndex::report_refresh_failure(std::exception_ptr error) {
    refresh_failures_.fetch_add(1);
    {
        std::lock_guard lock(visible_mutex_);
        last_refresh_error_ = std::move(error);
        ++failure_generation_;
    }
    visible_changed_.notify_all();
}

// Builds the next snapshot from the current one plus the batch, and
// publishes it. publish_mutex_ is held the whole time so the merger cannot
// publish in between (its work would be lost). Then wakes the merger and
// the waiters. If anything throws, nothing was published.
void CowIndex::build_and_publish(const std::vector<Change>& batch) {
    Version next_version = 0;
    {
        std::lock_guard publish_lock(publish_mutex_);
        const std::shared_ptr<const Snapshot> current = current_snapshot();
        std::shared_ptr<const Snapshot> next = current->with_changes(batch);
        next_version = next->version();

        if (options_.before_publish) {
            options_.before_publish(next_version);
        }
        std::atomic_store(&current_snapshot_, std::move(next));
    }
    if (options_.enable_merging) {
        merge_requests_.try_push(0);  // never waits: if a request is already queued, that's enough
    }

    {
        std::lock_guard lock(visible_mutex_);
        visible_version_ = next_version;
    }
    visible_changed_.notify_all();
}

// ------------------------------------------------------------ merger thread

// Sleeps until the refresh thread signals a new snapshot, then merges as
// long as there is something to merge. Ends when the queue is closed.
// A failed merge (e.g. std::bad_alloc) published nothing: it is counted
// and simply tried again at the next signal.
void CowIndex::merge_loop() {
    while (merge_requests_.pop()) {
        try {
            while (merge_once()) {
            }
        } catch (...) {
            merge_in_progress_ = false;
            merge_failures_.fetch_add(1);
        }
    }
}

// One merge: picks segments from the current snapshot (the "base"), builds
// the merged segment WITHOUT any lock (the slow part: searches and the
// refresh thread keep going), then under publish_mutex_ installs it into
// the snapshot that is current NOW, carrying over deletions made meanwhile.
// Returns false if there was nothing to merge.
bool CowIndex::merge_once() {
    const std::shared_ptr<const Snapshot> base = current_snapshot();
    const std::vector<std::shared_ptr<const Segment>> inputs =
        choose_segments_to_merge(*base, options_.max_segments);
    if (inputs.empty()) {
        return false;
    }

    merge_in_progress_ = true;
    std::vector<SegmentPart> parts;
    for (const SegmentView& view : base->segments()) {
        if (std::find(inputs.begin(), inputs.end(), view.segment) != inputs.end()) {
            parts.push_back(SegmentPart{view.segment.get(), view.deleted.get()});
        }
    }
    auto merged = std::make_shared<const Segment>(Segment::merge(parts));

    if (options_.before_merge_install) {
        options_.before_merge_install();
    }

    {
        std::lock_guard publish_lock(publish_mutex_);
        const std::shared_ptr<const Snapshot> current = current_snapshot();
        std::atomic_store(&current_snapshot_,
                          current->with_merged_segment(*base, inputs, std::move(merged)));
    }
    merges_completed_.fetch_add(1);
    merge_in_progress_ = false;
    return true;
}

// ---------------------------------------------------------- waiting for it

// Sets the request flag under the lock (so the refresh thread cannot miss
// it), then wakes the refresh thread.
void CowIndex::refresh_now() {
    {
        std::lock_guard lock(pending_mutex_);
        refresh_requested_ = true;
    }
    refresh_wakeup_.notify_one();
}

// Checks the number was given out, notes the failure count, asks for a
// refresh, then sleeps until the version is published or a refresh fails.
void CowIndex::wait_until_visible(SequenceNumber sequence_number) {
    std::uint64_t failures_seen = 0;
    {
        std::lock_guard lock(visible_mutex_);
        if (visible_version_ >= sequence_number) {
            return;
        }
        failures_seen = failure_generation_;
    }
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
    visible_changed_.wait(lock, [&] {
        return visible_version_ >= sequence_number || failure_generation_ != failures_seen;
    });
    if (visible_version_ < sequence_number) {
        std::rethrow_exception(last_refresh_error_);
    }
}

}  // namespace lsi
