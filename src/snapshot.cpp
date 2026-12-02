#include "lsi/snapshot.hpp"

#include "lsi/tokenizer.hpp"

#include <algorithm>
#include <optional>
#include <stdexcept>
#include <unordered_map>

namespace lsi {

// ------------------------------------------------------------- SegmentView

bool SegmentView::is_live(DocumentId document_id) const {
    return segment->contains(document_id) && deleted->count(document_id) == 0;
}

std::size_t SegmentView::live_document_count() const {
    return segment->document_count() - deleted->size();
}

std::size_t SegmentView::live_document_frequency(const std::string& word) const {
    const std::vector<Posting>* postings_list = segment->postings(word);
    if (postings_list == nullptr) {
        return 0;
    }
    if (deleted->empty()) {
        return postings_list->size();  // fast path: nothing to subtract
    }
    std::size_t live_count = 0;
    for (const Posting& posting : *postings_list) {
        live_count += deleted->count(posting.document_id) == 0 ? 1 : 0;
    }
    return live_count;
}

// ---------------------------------------------------------------- Snapshot

Snapshot::Snapshot(std::vector<SegmentView> segments, Version version)
    : segments_(std::move(segments)), version_(version) {
    for (const SegmentView& view : segments_) {
        live_document_count_ += view.live_document_count();
    }
}

std::shared_ptr<const Snapshot> Snapshot::empty() {
    // make_shared cannot call a private constructor; `new` inside a member
    // function can.
    return std::shared_ptr<const Snapshot>(new Snapshot({}, 0));
}

std::shared_ptr<const Snapshot> Snapshot::with_changes(const std::vector<Change>& changes) const {
    // -- 0. Check the contract before doing anything.
    if (changes.empty()) {
        throw std::invalid_argument("Snapshot::with_changes: no changes");
    }
    SequenceNumber previous = version_;
    for (const Change& change : changes) {
        if (change.sequence_number <= previous) {
            throw std::invalid_argument(
                "Snapshot::with_changes: sequence number " +
                std::to_string(change.sequence_number) + " does not follow " +
                std::to_string(previous));
        }
        previous = change.sequence_number;
    }

    // -- 1. The final state of every touched id: the last change wins.
    //       A text = the document exists after this batch; nullopt = it does not.
    std::unordered_map<DocumentId, std::optional<std::string>> final_text_by_id;
    for (const Change& change : changes) {
        if (change.kind == ChangeKind::remove) {
            final_text_by_id[change.document_id] = std::nullopt;
        } else {
            final_text_by_id[change.document_id] = change.text;
        }
    }

    // -- 2. Every touched id that is live now must be deleted where it lives:
    //       its old text is replaced or removed. Newest segment first.
    std::vector<std::vector<DocumentId>> newly_deleted(segments_.size());
    for (const auto& [document_id, final_text] : final_text_by_id) {
        for (std::size_t index = segments_.size(); index-- > 0;) {
            if (segments_[index].is_live(document_id)) {
                newly_deleted[index].push_back(document_id);
                break;  // invariant: live in at most one segment
            }
        }
    }

    // Copy-on-write: a segment that gets deletions gets a NEW deleted set;
    // the old set stays untouched for the old snapshot.
    std::vector<SegmentView> new_segments;
    new_segments.reserve(segments_.size() + 1);
    for (std::size_t index = 0; index < segments_.size(); ++index) {
        SegmentView view = segments_[index];  // copies two shared_ptr, not data
        if (!newly_deleted[index].empty()) {
            auto deleted_copy = std::make_shared<DeletedSet>(*view.deleted);
            deleted_copy->insert(newly_deleted[index].begin(), newly_deleted[index].end());
            view.deleted = std::move(deleted_copy);
        }
        if (view.live_document_count() > 0) {  // drop fully deleted segments
            new_segments.push_back(std::move(view));
        }
    }

    // -- 3. One new segment with the texts that exist after this batch.
    std::vector<Document> new_documents;
    for (auto& [document_id, final_text] : final_text_by_id) {
        if (final_text.has_value()) {
            new_documents.push_back(Document{document_id, *final_text});
        }
    }
    if (!new_documents.empty()) {
        static const auto no_deletions = std::make_shared<const DeletedSet>();
        new_segments.push_back(SegmentView{
            std::make_shared<const Segment>(Segment::build(new_documents)), no_deletions});
    }

    return std::shared_ptr<const Snapshot>(
        new Snapshot(std::move(new_segments), changes.back().sequence_number));
}

SearchResult Snapshot::search(std::string_view query, std::size_t k) const {
    SearchResult result;
    result.version = version_;

    const std::vector<std::string> words = parse_query(query);
    if (words.empty() || k == 0) {
        return result;
    }

    // N and df over the LIVE documents of this snapshot, all segments
    // together: the same numbers a brute-force search would count.
    std::vector<double> word_weights;
    word_weights.reserve(words.size());
    for (const std::string& word : words) {
        std::size_t documents_with_word = 0;
        for (const SegmentView& view : segments_) {
            documents_with_word += view.live_document_frequency(word);
        }
        if (documents_with_word == 0) {
            return result;  // a word nobody has: AND cannot match
        }
        word_weights.push_back(inverse_document_frequency(live_document_count_, documents_with_word));
    }

    // Best k of each segment, then best k of those: the overall top k is
    // always among the per-segment top k.
    std::vector<SearchHit> candidates;
    for (const SegmentView& view : segments_) {
        std::vector<Match> matches = view.segment->find_all(words);
        matches.erase(std::remove_if(matches.begin(), matches.end(),
                                     [&view](const Match& match) {
                                         return view.deleted->count(match.document_id) != 0;
                                     }),
                      matches.end());
        std::vector<SearchHit> segment_hits = rank_top_k(matches, word_weights, k);
        candidates.insert(candidates.end(), segment_hits.begin(), segment_hits.end());
    }

    const std::size_t result_count = std::min(k, candidates.size());
    std::partial_sort(candidates.begin(),
                      candidates.begin() + static_cast<std::ptrdiff_t>(result_count),
                      candidates.end(), ranks_before);
    candidates.resize(result_count);
    result.hits = std::move(candidates);
    return result;
}

}  // namespace lsi
