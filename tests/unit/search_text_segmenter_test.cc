// Search text segmenter unit tests (message_search batch): SegmentForIndex
// shared by the index and query sides, the FTS5 phrase wrapper BuildMatchPhrase,
// and code point counting CountCodePoints.
#include <gtest/gtest.h>

#include <string>

#include "text_segmenter.h"

namespace {

using chirp::search::BuildMatchPhrase;
using chirp::search::CountCodePoints;
using chirp::search::SegmentForIndex;

TEST(SearchTextSegmenter, LatinPassesThroughUnspaced) {
  // Latin letters are not CJK: no spaces inserted; unicode61 splits by word.
  EXPECT_EQ(SegmentForIndex("hello world"), "hello world");
  EXPECT_EQ(SegmentForIndex(""), "");
}

TEST(SearchTextSegmenter, CjkGetsOneTokenPerChar) {
  // A space is inserted after each han character — under unicode61 that is
  // "one token per character", making Chinese phrase search equivalent to
  // substring matching.
  EXPECT_EQ(SegmentForIndex("你好"), "\xE4\xBD\xA0 \xE5\xA5\xBD ");
}

TEST(SearchTextSegmenter, MixedTextOnlySplitsCjk) {
  // Latin stays whole words, CJK is split per character: mixed text carries both semantics.
  EXPECT_EQ(SegmentForIndex("abc你d"), "abc\xE4\xBD\xA0 d");
}

TEST(SearchTextSegmenter, KanaAndExtensionBAlsoSplit) {
  // Hiragana (3 bytes) and CJK Extension B (4 bytes) are both inside the covered range.
  EXPECT_EQ(SegmentForIndex("\xE3\x81\x82"), "\xE3\x81\x82 ");           // kana a
  EXPECT_EQ(SegmentForIndex("\xF0\xA0\x80\x8B"), "\xF0\xA0\x80\x8B ");   // U+2000B
}

TEST(SearchTextSegmenter, TruncatedTailPassesThrough) {
  // A truncated tail byte sequence passes through as the remaining bytes (no
  // space inserted, no infinite loop).
  EXPECT_EQ(SegmentForIndex("a\xE4\xBD"), "a\xE4\xBD");
}

TEST(SearchTextSegmenter, MatchPhraseWrapsAndEscapes) {
  // The query keyword is segmented the same way then wrapped in quotes; inner
  // double quotes are doubled for escaping (FTS5 phrase syntax).
  EXPECT_EQ(BuildMatchPhrase("你好"),
            "\"\xE4\xBD\xA0 \xE5\xA5\xBD \"");
  EXPECT_EQ(BuildMatchPhrase("a\"b"), "\"a\"\"b\"");
}

TEST(SearchTextSegmenter, MatchPhraseEmptyWithoutTokenChars) {
  // Empty string / pure punctuation / pure whitespace: no token characters,
  // returns the empty string (the server answers INVALID_PARAM on that).
  EXPECT_EQ(BuildMatchPhrase(""), "");
  EXPECT_EQ(BuildMatchPhrase("  \t"), "");
  EXPECT_EQ(BuildMatchPhrase("！？。，"), "");
  // Pure CJK punctuation (3000-303F) is not a token character either.
  EXPECT_EQ(BuildMatchPhrase("\xE3\x80\x82"), "");  // CJK full stop
}

TEST(SearchTextSegmenter, CountCodePointsMatchesUtf8Semantics) {
  EXPECT_EQ(CountCodePoints(""), 0u);
  EXPECT_EQ(CountCodePoints("abc"), 3u);
  EXPECT_EQ(CountCodePoints("你好"), 2u);
  EXPECT_EQ(CountCodePoints("a你b"), 3u);
}

TEST(SearchTextSegmenter, InvalidLeadBytePassesThroughAsOne) {
  // 0xF8-0xFF matches no UTF-8 lead-byte prefix: passed through as 1 byte (the
  // backstop arm), with no space inserted and no following bytes swallowed.
  const std::string in = "a\xFD" "b";
  EXPECT_EQ(SegmentForIndex(in), in);
  EXPECT_EQ(SegmentForIndex("\xF8\xF8"), "\xF8\xF8");
}

TEST(SearchTextSegmenter, MatchPhraseDigitCountsAsToken) {
  // Digits are token characters: the lexer scan's digit arm.
  EXPECT_EQ(BuildMatchPhrase("v2"), "\"v2\"");
  // Leading digit: the ASCII decision chain must first exhaust the letter
  // short-circuit before reaching the digit operand (the digit true arm).
  // "v2" short-circuits at 'v' and never reaches that arm — it only hits when
  // the first scanned character is itself a digit; added here (its earlier
  // absence left BuildMatchPhrase's digit branch uncovered).
  EXPECT_EQ(BuildMatchPhrase("2day"), "\"2day\"");
}

TEST(SearchTextSegmenter, MatchPhraseTwoByteLeadDecodedBeforeToken) {
  // é (a 2-byte sequence) sits at the scan head: after per-code-point decoding
  // it is not CJK, and the scan advances until 'c' to close the token — the
  // 2-byte decode arm; a "byte >= 0x80" shortcut would misjudge it.
  EXPECT_EQ(BuildMatchPhrase("éclair"), "\"éclair\"");
}

TEST(SearchTextSegmenter, MatchPhraseFourByteCjkExtBToken) {
  // U+20000 (4 bytes) is a token character: 4-byte decode arm + CJK check.
  EXPECT_EQ(BuildMatchPhrase("\xF0\xA0\x80\x80"), "\"\xF0\xA0\x80\x80 \"");
}

TEST(SearchTextSegmenter, MatchPhraseFourByteNonCjkNotToken) {
  // U+1F600 (4 bytes, non-CJK): not marked a token after decoding; the scan
  // advances to the ASCII 'x'.
  EXPECT_EQ(BuildMatchPhrase("\xF0\x9F\x98\x80" "x"), "\"\xF0\x9F\x98\x80" "x\"");
}

}  // namespace
