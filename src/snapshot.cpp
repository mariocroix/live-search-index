#include "lsi/snapshot.hpp"

#include "lsi/tokenizer.hpp"

#include <algorithm>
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

// All documents with the word, minus the deleted ones with the word (kept
// up to date in deleted_word_counts). Constant time: no walk over the list.
std::size_t SegmentView::live_document_frequency(const std::string& word) const {
    const std::vector<Posting>* postings_list = segment->postings(word);
    if (postings_list == nullptr) {
        return 0;
    }
    if (deleted->empty()) {
        return postings_list->size();
    }
    const auto found = deleted_word_counts->find(segment->stored_word(word));
    const std::size_t deleted_with_word = found == deleted_word_counts->end() ? 0 : found->second;
    return postings_list->size() - deleted_with_word;
}

namespace {

// Shared empty tables for segments with no deletions (saves an allocation each).
const std::shared_ptr<const DeletedSet>& no_deletions() {
    static const auto empty = std::make_shared<const DeletedSet>();
    return empty;
}
const std::shared_ptr<const DeletedWordCounts>& no_deleted_words() {
    static const auto empty = std::make_shared<const DeletedWordCounts>();
    return empty;
}

// Adds 1 for each word of each newly deleted document.
void count_deleted_words(const Segment& segment, const std::vector<DocumentId>& newly_deleted,
                         DeletedWordCounts& counts) {
    for (const DocumentId id : newly_deleted) {
        for (const std::string* word : segment.words_of(id)) {
            ++counts[word];
        }
    }
}

}  // namespace

// ---------------------------------------------------------------- Snapshot

Snapshot::Snapshot(std::vector<SegmentView> segments, Version version)
    : segments_(std::move(segments)), version_(version) {
    for (const SegmentView& view : segments_) {
        live_document_count_ += view.live_document_count();
    }
    // Raise the maximum with compare-and-swap: if another thread raised it
    // in between, `seen` is reloaded and we try again only if still higher.
    const std::size_t now_alive = alive_count_.fetch_add(1) + 1;
    std::size_t seen = max_alive_count_.load();
    while (now_alive > seen && !max_alive_count_.compare_exchange_weak(seen, now_alive)) {
    }
}

Snapshot::~Snapshot() { alive_count_.fetch_sub(1); }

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
    //       A text = the document exists after this batch; nullptr = it does
    //       not. Pointers into `changes`: no text is copied here.
    std::unordered_map<DocumentId, const std::string*> final_text_by_id;
    for (const Change& change : changes) {
        final_text_by_id[change.document_id] =
            change.kind == ChangeKind::remove ? nullptr : &change.text;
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

            auto counts_copy = std::make_shared<DeletedWordCounts>(*view.deleted_word_counts);
            count_deleted_words(*view.segment, newly_deleted[index], *counts_copy);
            view.deleted_word_counts = std::move(counts_copy);
        }
        if (view.live_document_count() > 0) {  // drop fully deleted segments
            new_segments.push_back(std::move(view));
        }
    }

    // -- 3. One new segment with the texts that exist after this batch.
    std::vector<Document> new_documents;
    new_documents.reserve(final_text_by_id.size());
    for (const auto& [document_id, final_text] : final_text_by_id) {
        if (final_text != nullptr) {
            new_documents.push_back(Document{document_id, *final_text});  // the one copy
        }
    }
    if (!new_documents.empty()) {
        new_segments.push_back(SegmentView{std::make_shared<const Segment>(Segment::build(new_documents)),
                                           no_deletions(), no_deleted_words()});
    }

    return std::shared_ptr<const Snapshot>(
        new Snapshot(std::move(new_segments), changes.back().sequence_number));
}

// For each input: finds its view in `base` and in this snapshot. An id that
// was live in `base` but is deleted now (or whose whole segment is gone
// now) was changed during the merge, so it is deleted in `merged` as well.
// Then copies every other segment and puts the merged one where the first
// input was.
std::shared_ptr<const Snapshot> Snapshot::with_merged_segment(
    const Snapshot& base, const std::vector<std::shared_ptr<const Segment>>& inputs,
    std::shared_ptr<const Segment> merged) const {
    auto find_view = [](const Snapshot& snapshot,
                        const std::shared_ptr<const Segment>& segment) -> const SegmentView* {
        for (const SegmentView& view : snapshot.segments_) {
            if (view.segment == segment) return &view;
        }
        return nullptr;
    };

    auto merged_deleted = std::make_shared<DeletedSet>();
    for (const std::shared_ptr<const Segment>& input : inputs) {
        const SegmentView* base_view = find_view(base, input);
        if (base_view == nullptr) {
            throw std::invalid_argument("with_merged_segment: input segment not in base");
        }
        const SegmentView* current_view = find_view(*this, input);
        for (const DocumentId id : input->document_ids()) {
            const bool live_in_base = base_view->deleted->count(id) == 0;
            const bool live_now = current_view != nullptr && current_view->deleted->count(id) == 0;
            if (live_in_base && !live_now) {
                merged_deleted->insert(id);
            }
        }
    }

    auto merged_word_counts = std::make_shared<DeletedWordCounts>();
    count_deleted_words(*merged,
                        std::vector<DocumentId>(merged_deleted->begin(), merged_deleted->end()),
                        *merged_word_counts);

    std::vector<SegmentView> new_segments;
    bool merged_placed = false;
    const SegmentView merged_view{std::move(merged), std::move(merged_deleted),
                                  std::move(merged_word_counts)};
    for (const SegmentView& view : segments_) {
        const bool is_input = std::find(inputs.begin(), inputs.end(), view.segment) != inputs.end();
        if (!is_input) {
            new_segments.push_back(view);
        } else if (!merged_placed) {
            if (merged_view.live_document_count() > 0) new_segments.push_back(merged_view);
            merged_placed = true;
        }
    }
    if (!merged_placed && merged_view.live_document_count() > 0) {
        new_segments.push_back(merged_view);  // every input was already gone
    }
    return std::shared_ptr<const Snapshot>(new Snapshot(std::move(new_segments), version_));
}

std::vector<std::shared_ptr<const Segment>> choose_segments_to_merge(const Snapshot& snapshot,
                                                                     std::size_t max_segments) {
    std::vector<const SegmentView*> views;
    for (const SegmentView& view : snapshot.segments()) {
        views.push_back(&view);
    }

    std::vector<std::shared_ptr<const Segment>> chosen;
    // Smallest (by live documents) first.
    std::sort(views.begin(), views.end(), [](const SegmentView* left, const SegmentView* right) {
        return left->live_document_count() < right->live_document_count();
    });
    if (views.size() > max_segments) {
        const std::size_t to_merge = views.size() - max_segments / 2 + 1;
        for (std::size_t index = 0; index < to_merge && index < views.size(); ++index) {
            chosen.push_back(views[index]->segment);
        }
    }
    // Mostly deleted segments are rewritten even if there are few segments.
    for (const SegmentView* view : views) {
        const bool mostly_deleted = view->deleted->size() > view->live_document_count();
        const bool already_chosen = std::find(chosen.begin(), chosen.end(), view->segment) != chosen.end();
        if (mostly_deleted && !already_chosen) {
            chosen.push_back(view->segment);
        }
    }
    return chosen;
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
        const DeletedSet* skip = view.deleted->empty() ? nullptr : view.deleted.get();
        const std::vector<Match> matches = view.segment->find_all(words, skip);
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
