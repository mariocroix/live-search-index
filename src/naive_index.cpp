#include "lsi/naive_index.hpp"

#include <stdexcept>
#include <thread>

namespace lsi {

SequenceNumber NaiveIndex::add_document(DocumentId id, std::string text) {
    return replace_words(id, count_words(text), true);
}

SequenceNumber NaiveIndex::update_document(DocumentId id, std::string text) {
    return replace_words(id, count_words(text), true);
}

SequenceNumber NaiveIndex::delete_document(DocumentId id) {
    return replace_words(id, WordCounts{}, false);
}

// Changes the document word by word: first adds the new words, then removes
// the old ones, then saves the new word list. The lock is taken and released
// for every step, and yield() gives other threads a chance to run in between.
SequenceNumber NaiveIndex::replace_words(DocumentId id, const WordCounts& new_words,
                                         bool exists_after) {
    SequenceNumber number = 0;
    WordCounts old_words;
    {
        std::lock_guard lock(step_mutex_);
        number = ++last_sequence_number_;
        old_words = index_.words_of(id);
    }

    for (const auto& [word, count] : new_words) {
        {
            std::lock_guard lock(step_mutex_);
            index_.add_posting(word, id, count);
        }
        std::this_thread::yield();
    }
    for (const auto& [word, count] : old_words) {
        if (new_words.count(word) != 0) {
            continue;  // still in the new text
        }
        {
            std::lock_guard lock(step_mutex_);
            index_.remove_posting(word, id);
        }
        std::this_thread::yield();
    }

    std::lock_guard lock(step_mutex_);
    index_.set_words_of(id, new_words, exists_after);
    return number;
}

// Reads the first word's postings, then checks the other words one at a
// time, with the lock released in between. The version is the number seen
// at the start, but the hits can come from a mix of states.
SearchResult NaiveIndex::search(std::string_view query, std::size_t k) const {
    SearchResult result;
    const std::vector<std::string> words = parse_query(query);
    if (words.empty() || k == 0) {
        std::lock_guard lock(step_mutex_);
        result.version = last_sequence_number_;
        return result;
    }

    std::vector<Match> candidates;
    std::vector<std::size_t> document_frequencies;
    std::size_t document_count = 0;
    {
        std::lock_guard lock(step_mutex_);
        result.version = last_sequence_number_;
        document_count = index_.document_count();
        const PostingsMap first_postings = index_.postings_copy(words[0]);
        document_frequencies.push_back(first_postings.size());
        for (const auto& [id, count] : first_postings) {
            Match match{id, std::vector<std::uint32_t>(words.size(), 0)};
            match.term_frequencies[0] = count;
            candidates.push_back(std::move(match));
        }
    }
    std::this_thread::yield();

    for (std::size_t word_index = 1; word_index < words.size(); ++word_index) {
        {
            std::lock_guard lock(step_mutex_);
            document_frequencies.push_back(index_.document_frequency(words[word_index]));
            std::vector<Match> still_matching;
            for (Match& candidate : candidates) {
                const std::uint32_t count = index_.count_in(words[word_index], candidate.document_id);
                if (count != 0) {
                    candidate.term_frequencies[word_index] = count;
                    still_matching.push_back(std::move(candidate));
                }
            }
            candidates = std::move(still_matching);
        }
        std::this_thread::yield();
    }

    if (candidates.empty()) {
        return result;
    }
    std::vector<double> word_weights;
    for (const std::size_t documents_with_word : document_frequencies) {
        if (documents_with_word == 0 || document_count == 0) {
            return result;
        }
        word_weights.push_back(inverse_document_frequency(document_count, documents_with_word));
    }
    result.hits = rank_top_k(candidates, word_weights, k);
    return result;
}

// Changes are applied directly: only checks the number.
void NaiveIndex::wait_until_visible(SequenceNumber sequence_number) {
    std::lock_guard lock(step_mutex_);
    if (sequence_number > last_sequence_number_) {
        throw std::invalid_argument("wait_until_visible: change " +
                                    std::to_string(sequence_number) + " has not been made yet");
    }
}

}  // namespace lsi
