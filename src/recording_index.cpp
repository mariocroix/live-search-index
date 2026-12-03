#include "lsi/recording_index.hpp"

#include <utility>

namespace lsi {

// Each change goes to the real index first (that's where it gets its
// number), then into the history with that number.

SequenceNumber RecordingIndex::add_document(DocumentId id, std::string text) {
    const SequenceNumber number = inner_.add_document(id, text);
    history_.record(Change{number, ChangeKind::add, id, std::move(text)});
    return number;
}

SequenceNumber RecordingIndex::update_document(DocumentId id, std::string text) {
    const SequenceNumber number = inner_.update_document(id, text);
    history_.record(Change{number, ChangeKind::update, id, std::move(text)});
    return number;
}

SequenceNumber RecordingIndex::delete_document(DocumentId id) {
    const SequenceNumber number = inner_.delete_document(id);
    history_.record(Change{number, ChangeKind::remove, id, std::string{}});
    return number;
}

// Searching and waiting are passed straight to the real index.

SearchResult RecordingIndex::search(std::string_view query, std::size_t k) const {
    return inner_.search(query, k);
}

void RecordingIndex::wait_until_visible(SequenceNumber sequence_number) {
    inner_.wait_until_visible(sequence_number);
}

}  // namespace lsi
