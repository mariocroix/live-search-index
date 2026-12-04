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

// Non-ASCII punctuation and spaces, as UTF-8 byte sequences. They separate
// words like ASCII punctuation does (otherwise "lock—free" with an em dash
// would be ONE word). Every other byte >= 128 is part of a letter.
constexpr std::string_view unicode_separators[] = {
    "\xC2\xA0",      // no-break space
    "\xC2\xAB",      // «
    "\xC2\xBB",      // »
    "\xE2\x80\x93",  // – en dash
    "\xE2\x80\x94",  // — em dash
    "\xE2\x80\x98",  // ‘
    "\xE2\x80\x99",  // ’
    "\xE2\x80\x9C",  // “
    "\xE2\x80\x9D",  // ”
    "\xE2\x80\xA6",  // … ellipsis
    "\xE2\x80\xAF",  // narrow no-break space
    "\xD5\x9C",      // ՜ Armenian exclamation mark
    "\xD5\x9D",      // ՝ Armenian comma
    "\xD5\x9E",      // ՞ Armenian question mark
    "\xD6\x89",      // ։ Armenian full stop
};

// Length of the Unicode separator starting at `position`, or 0 if none.
std::size_t unicode_separator_length(std::string_view text, std::size_t position) {
    if (static_cast<unsigned char>(text[position]) < 128) {
        return 0;
    }
    for (const std::string_view separator : unicode_separators) {
        if (text.substr(position, separator.size()) == separator) {
            return separator.size();
        }
    }
    return 0;
}

// True if a word continues at `position`: a word byte that does not start
// a Unicode separator.
bool word_continues_at(std::string_view text, std::size_t position) {
    return position < text.size() && is_word_byte(static_cast<unsigned char>(text[position])) &&
           unicode_separator_length(text, position) == 0;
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

        if (word_continues_at(text, position)) {
            current_word.push_back(to_ascii_lowercase(byte));
            continue;
        }

        const bool hyphen_inside_word =
            byte == '-' && !current_word.empty() && word_continues_at(text, position + 1);
        if (hyphen_inside_word) {
            current_word.push_back('-');
            continue;
        }

        // A multi-byte separator: skip its other bytes too.
        const std::size_t separator_length = unicode_separator_length(text, position);
        if (separator_length > 1) {
            position += separator_length - 1;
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
