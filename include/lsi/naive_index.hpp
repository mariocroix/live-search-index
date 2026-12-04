#pragma once
// The naive version, wrong on purpose. Every single step (add one posting,
// remove one posting, read one word's postings) is done under a lock, so
// there is no data race and nothing crashes. But an update is made of MANY
// steps, and searches run between them:
//
//   update doc 1 "alpha-5 beta-5" -> "alpha-6 beta-6"
//     step 1: add alpha-6        <- a search here sees alpha-6 AND beta-5
//     step 2: add beta-6
//     step 3: remove alpha-5
//     step 4: remove beta-5
//
// A search also reads its words one at a time, so it can mix states.
// This shows why each piece being thread-safe does not make the whole
// update atomic (a race condition, even though there is no data race).
//
// Two kinds of wrong results come out of it:
//   - torn reads (above): a search sees half of an update;
//   - lost updates: two writers updating the SAME id both read its old
//     words at the start, so a posting can be left behind for good, and
//     the index stays wrong even after the writers stop.
// Also, a change's number is given out before the change is applied, so
// "version V" does not even mean "changes 1..V are applied".
// Used to demonstrate these failures in tests and benchmarks.

#include "lsi/mutable_index.hpp"
#include "lsi/search_index.hpp"

#include <mutex>

namespace lsi {

class NaiveIndex final : public SearchIndex {
public:
    NaiveIndex() = default;

    SequenceNumber add_document(DocumentId id, std::string text) override;
    SequenceNumber update_document(DocumentId id, std::string text) override;
    SequenceNumber delete_document(DocumentId id) override;
    SearchResult search(std::string_view query, std::size_t k) const override;
    void wait_until_visible(SequenceNumber sequence_number) override;

private:
    SequenceNumber replace_words(DocumentId id, const WordCounts& new_words, bool exists_after);

    mutable std::mutex step_mutex_;  // held for one small step at a time, never for a whole update
    MutableIndex index_;
    SequenceNumber last_sequence_number_ = 0;
};

}  // namespace lsi
