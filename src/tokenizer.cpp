#include "lsi/tokenizer.hpp"

#include <algorithm>
#include <cstddef>

namespace lsi {
namespace {

bool is_ascii_letter_or_digit(unsigned char byte) {
    return (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') ||
           (byte >= '0' && byte <= '9');
}

// Letters, digits, and every byte of a non-ASCII UTF-8 character.
bool is_word_byte(unsigned char byte) {
    return is_ascii_letter_or_digit(byte) || byte >= 128;
}

char to_ascii_lowercase(unsigned char byte) {
    if (byte >= 'A' && byte <= 'Z') {
        return static_cast<char>(byte - 'A' + 'a');
    }
    return static_cast<char>(byte);
}

bool is_whitespace(char character) {
    return character == ' ' || character == '\t' || character == '\n' ||
           character == '\r' || character == '\f' || character == '\v';
}

}  // namespace

std::vector<std::string> tokenize(std::string_view text) {
    std::vector<std::string> words;
    std::string current_word;

    for (std::size_t position = 0; position < text.size(); ++position) {
        const auto byte = static_cast<unsigned char>(text[position]);

        if (is_word_byte(byte)) {
            current_word.push_back(to_ascii_lowercase(byte));
            continue;
        }

        const bool hyphen_inside_word =
            byte == '-' && !current_word.empty() && position + 1 < text.size() &&
            is_word_byte(static_cast<unsigned char>(text[position + 1]));
        if (hyphen_inside_word) {
            current_word.push_back('-');
            continue;
        }

        if (!current_word.empty()) {
            words.push_back(std::move(current_word));
            current_word.clear();
        }
    }

    if (!current_word.empty()) {
        words.push_back(std::move(current_word));
    }
    return words;
}

WordCounts count_words(std::string_view text) {
    WordCounts counts;
    for (std::string& word : tokenize(text)) {
        ++counts[std::move(word)];
    }
    return counts;
}

std::vector<std::string> parse_query(std::string_view query) {
    std::vector<std::string> query_words;

    std::size_t position = 0;
    while (position < query.size()) {
        while (position < query.size() && is_whitespace(query[position])) {
            ++position;
        }
        const std::size_t piece_start = position;
        while (position < query.size() && !is_whitespace(query[position])) {
            ++position;
        }
        const std::string_view piece = query.substr(piece_start, position - piece_start);

        if (piece.empty() || piece == "AND") {
            continue;
        }
        for (std::string& word : tokenize(piece)) {
            const bool already_present =
                std::find(query_words.begin(), query_words.end(), word) != query_words.end();
            if (!already_present) {
                query_words.push_back(std::move(word));
            }
        }
    }
    return query_words;
}

}  // namespace lsi
