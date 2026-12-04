#pragma once
// Turning text into words. The index and the search MUST use the same
// rules, otherwise a search never finds what was indexed -- so both go
// through tokenize().
//
// Rules:
//   - A word is a run of letters and digits. ASCII A-Z is lowercased.
//   - Bytes >= 128 (the parts of UTF-8 characters such as 'é' or Armenian
//     letters) count as letters and are kept as they are; they are NOT
//     lowercased (only ASCII is). Exception: a short list of Unicode
//     punctuation and spaces (no-break space, « », – —, curly quotes, …,
//     and the Armenian ։ ՝ ՞ ՜) separates words, like ASCII punctuation.
//   - A hyphen is kept only BETWEEN two letters/digits: "lock-free" and
//     "alpha-5" are one word each; "-x", "x-" and "a--b" are not joined.
//   - Everything else (spaces, punctuation, '+', '_', ...) separates words.
//
//   tokenize("Lock-free Queue, C++17! alpha-5")
//     -> {"lock-free", "queue", "c", "17", "alpha-5"}

#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace lsi {

std::vector<std::string> tokenize(std::string_view text);

// word -> how many times it appears in one text
using WordCounts = std::unordered_map<std::string, std::uint32_t>;

// Tokenizes the text and counts each word.
WordCounts count_words(std::string_view text);

// The words of a search query, in the order they first appear, without
// duplicates. Words are separated by whitespace; a piece that is exactly
// "AND" (uppercase) is the keyword and is dropped -- every remaining word
// must appear in a document for it to match. Each other piece goes
// through tokenize(), so "C++17" becomes the two required words "c", "17".
//
//   parse_query("concurrent AND queue")  -> {"concurrent", "queue"}
//   parse_query("Queue and queue")       -> {"queue", "and"}
std::vector<std::string> parse_query(std::string_view query);

}  // namespace lsi
