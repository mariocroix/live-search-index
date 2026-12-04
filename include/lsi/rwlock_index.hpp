#pragma once
// The readers-writer lock version: one MutableIndex behind a
// std::shared_mutex. Many searches can run together (shared lock), but a
// write takes the lock alone (exclusive lock), so searches wait while a
// write is being applied, and a write waits for the searches in progress.
// Every change is visible as soon as its call returns.
//
// On Linux (glibc), std::shared_mutex lets new readers in while a writer
// waits, so with many searchers a writer can wait almost forever (we saw a
// test take over 60 s). The turnstile fixes that: a writer holds it while
// it waits and writes, and every search must pass through it first, so new
// searches line up behind a waiting writer.
//
// macOS (libc++) is designed to make new readers wait behind a waiting
// writer, so writers are not completely starved there, but they can still
// be slowed down a lot (measured: 114 of 1,000 changes/s with 8 searchers).
// The turnstile costs one exclusive lock/unlock per search. It can be
// switched off (use_turnstile = false) so the benchmark can measure both;
// it is on by default so the behaviour is the same on both systems.

#include "lsi/change.hpp"
#include "lsi/mutable_index.hpp"
#include "lsi/search_index.hpp"

#include <mutex>
#include <shared_mutex>

namespace lsi {

class RwLockIndex final : public SearchIndex {
public:
    explicit RwLockIndex(bool use_turnstile = true) : use_turnstile_(use_turnstile) {}

    SequenceNumber add_document(DocumentId id, std::string text) override;
    SequenceNumber update_document(DocumentId id, std::string text) override;
    SequenceNumber delete_document(DocumentId id) override;
    SearchResult search(std::string_view query, std::size_t k) const override;
    void wait_until_visible(SequenceNumber sequence_number) override;

private:
    SequenceNumber apply(ChangeKind kind, DocumentId id, const std::string& text);

    const bool use_turnstile_;
    mutable std::mutex turnstile_;     // held by a writer from before it waits until it is done
    mutable std::shared_mutex mutex_;  // guards index_ and last_sequence_number_
    MutableIndex index_;
    SequenceNumber last_sequence_number_ = 0;
};

}  // namespace lsi
