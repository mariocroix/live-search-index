#include "lsi/tokenizer.hpp"

#include <gtest/gtest.h>

#include <string>
#include <vector>

using lsi::parse_query;
using lsi::tokenize;
using Words = std::vector<std::string>;

// ---------------------------------------------------------------- tokenize

TEST(Tokenize, LowercasesAndSplitsOnPunctuation) {
    EXPECT_EQ(tokenize("Lock-free Queue, C++17! alpha-5"),
              (Words{"lock-free", "queue", "c", "17", "alpha-5"}));
}

TEST(Tokenize, KeepsHyphenOnlyBetweenLettersOrDigits) {
    EXPECT_EQ(tokenize("-start end- a--b x-y-z"), (Words{"start", "end", "a", "b", "x-y-z"}));
    EXPECT_EQ(tokenize("beta-4"), (Words{"beta-4"}));
    EXPECT_EQ(tokenize("-"), Words{});
}

TEST(Tokenize, EmptyOrOnlySeparatorsGivesNoWords) {
    EXPECT_EQ(tokenize(""), Words{});
    EXPECT_EQ(tokenize("  ,.;!?+_ \t\n"), Words{});
}

TEST(Tokenize, LettersAndDigitsStayTogether) {
    EXPECT_EQ(tokenize("v2 2026 x86_64"), (Words{"v2", "2026", "x86", "64"}));
}

TEST(Tokenize, KeepsNonAsciiCharactersInsideWords) {
    // 'é' is two UTF-8 bytes (>= 128): it stays inside the word.
    EXPECT_EQ(tokenize("Café, crème"), (Words{"café", "crème"}));
}

TEST(Tokenize, KeepsRepeatedWords) {
    EXPECT_EQ(tokenize("queue Queue QUEUE"), (Words{"queue", "queue", "queue"}));
}

// ------------------------------------------------------------- parse_query

TEST(ParseQuery, DropsUppercaseAndKeyword) {
    EXPECT_EQ(parse_query("concurrent AND queue"), (Words{"concurrent", "queue"}));
}

TEST(ParseQuery, WordsWithoutAndAreAlsoAllRequired) {
    EXPECT_EQ(parse_query("concurrent queue"), (Words{"concurrent", "queue"}));
}

TEST(ParseQuery, LowercaseAndIsAnOrdinaryWord) {
    EXPECT_EQ(parse_query("map and queue"), (Words{"map", "and", "queue"}));
}

TEST(ParseQuery, RemovesDuplicatesKeepingFirstOrder) {
    EXPECT_EQ(parse_query("Queue AND queue AND map"), (Words{"queue", "map"}));
}

TEST(ParseQuery, EmptyQueries) {
    EXPECT_EQ(parse_query(""), Words{});
    EXPECT_EQ(parse_query("   "), Words{});
    EXPECT_EQ(parse_query("AND"), Words{});
    EXPECT_EQ(parse_query("AND AND"), Words{});
}

TEST(ParseQuery, PiecesGoThroughTheTokenizer) {
    EXPECT_EQ(parse_query("C++17 AND alpha-5"), (Words{"c", "17", "alpha-5"}));
}

TEST(Tokenize, UnicodePunctuationAndSpacesSeparateWords) {
    EXPECT_EQ(tokenize("lock\xE2\x80\x94" "free"), (std::vector<std::string>{"lock", "free"}));  // em dash
    EXPECT_EQ(tokenize("\xC2\xAB" "queue" "\xC2\xBB"), (std::vector<std::string>{"queue"}));     // « »
    EXPECT_EQ(tokenize("map\xC2\xA0tree"), (std::vector<std::string>{"map", "tree"}));            // no-break space
    // Armenian: "բարև, աշխարհ։" with the Armenian comma and full stop.
    EXPECT_EQ(tokenize("\xD5\xA2\xD5\xA1\xD6\x80\xD6\x87\xD5\x9D \xD5\xA1\xD5\xB7\xD5\xAD\xD5\xA1\xD6\x80\xD5\xB0\xD6\x89"),
              (std::vector<std::string>{"\xD5\xA2\xD5\xA1\xD6\x80\xD6\x87", "\xD5\xA1\xD5\xB7\xD5\xAD\xD5\xA1\xD6\x80\xD5\xB0"}));
    // A hyphen before a Unicode separator does not join anything.
    EXPECT_EQ(tokenize("x-\xE2\x80\x94y"), (std::vector<std::string>{"x", "y"}));
    // Other non-ASCII letters stay inside words.
    EXPECT_EQ(tokenize("caf\xC3\xA9"), (std::vector<std::string>{"caf\xC3\xA9"}));
}
