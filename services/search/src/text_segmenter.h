#ifndef CHIRP_SERVICES_SEARCH_TEXT_SEGMENTER_H_
#define CHIRP_SERVICES_SEARCH_TEXT_SEGMENTER_H_

#include <cstddef>
#include <string>

namespace chirp {
namespace search {

// Search segmentation (message_search batch): the index side and query side
// must transform byte-for-byte identically; both go through
// SegmentForIndex, with the query adding a BuildMatchPhrase quoting layer.
//
// Background: FTS5 uses the built-in unicode61 tokenizer -- latin/digits
// are split into tokens with case folding, but CJK characters are treated
// as token characters with no separators, making an entire Chinese phrase
// one token so substring keywords never match. This segmenter
// inserts a space after each CJK code point so FTS5 indexes one token per
// character; query terms are transformed the same way and wrapped in an
// FTS5 phrase, making Chinese search equivalent to substring matching
// while latin keeps word-level hits (order-sensitive phrase semantics).
//
// Covered CJK code point ranges (all other characters pass through
// verbatim for unicode61 to tokenize):
//   3040-30FF   Hiragana/Katakana
//   3400-4DBF   CJK Extension A
//   4E00-9FFF   CJK Unified Ideographs
//   F900-FAFF   CJK Compatibility Ideographs
//   20000-2A6DF CJK Extension B (four-byte UTF-8)
// Full-width/CJK punctuation (3000-303F, etc.) is not a token character;
// unicode61 splits it on its own, so no handling is needed here.

// Index-side transform: insert a space after each CJK code point.
std::string SegmentForIndex(const std::string& utf8);

// Query-side transform: after SegmentForIndex, wrap in a quoted phrase for
// FTS5 MATCH (inner double quotes escaped by doubling). Returns an empty
// string when the keyword contains no token character at all (empty,
// punctuation-only or whitespace-only), which the caller turns into
// INVALID_PARAM.
std::string BuildMatchPhrase(const std::string& keyword);

// UTF-8 code point count (same contract as chat_validation's content length
// check: any byte that is not 0b10xxxxxx starts a new code point).
size_t CountCodePoints(const std::string& utf8);

}  // namespace search
}  // namespace chirp

#endif  // CHIRP_SERVICES_SEARCH_TEXT_SEGMENTER_H_
