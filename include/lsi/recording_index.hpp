#pragma once
// Wraps any SearchIndex (decorator pattern) and saves every change, with
// the number the index gave it, into a ChangeHistory for the checker.
// The wrapped index itself is not changed.

#include "lsi/change_history.hpp"
#include "lsi/search_index.hpp"

namespace lsi {

class RecordingIndex final : public SearchIndex {
public:
    RecordingIndex(SearchIndex& inner, ChangeHistory& history) : inner_(inner), history_(history) {}

    SequenceNumber add_document(DocumentId id, std::string text) override;
    SequenceNumber update_document(DocumentId id, std::string text) override;
    SequenceNumber delete_document(DocumentId id) override;
    SearchResult search(std::string_view query, std::size_t k) const override;
    void wait_until_visible(SequenceNumber sequence_number) override;

private:
    SearchIndex& inner_;
    ChangeHistory& history_;
};

}  // namespace lsi
