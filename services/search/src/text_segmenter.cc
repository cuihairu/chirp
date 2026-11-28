#include "text_segmenter.h"

#include <cstdint>

namespace chirp {
namespace search {

namespace {

// Decodes the code point length given by the UTF-8 lead byte; an invalid
// lead byte is treated as length 1 (passed through verbatim for unicode61
// to handle as an ordinary byte). The input is assumed to be valid UTF-8
// (the message ingestion side already handles text as UTF-8); this only
// decides lengths, it does not fully validate.
size_t Utf8SequenceLength(unsigned char lead) {
  if (lead < 0x80) return 1;
  if ((lead & 0xE0) == 0xC0) return 2;
  if ((lead & 0xF0) == 0xE0) return 3;
  if ((lead & 0xF8) == 0xF0) return 4;
  return 1;
}

// Three-byte UTF-8 code point (simplified: this function is only called
// for sequences with len == 3).
uint32_t Decode3(const unsigned char* p) {
  return (static_cast<uint32_t>(p[0] & 0x0F) << 12) |
         (static_cast<uint32_t>(p[1] & 0x3F) << 6) |
         static_cast<uint32_t>(p[2] & 0x3F);
}

// Four-byte UTF-8 code point.
uint32_t Decode4(const unsigned char* p) {
  return (static_cast<uint32_t>(p[0] & 0x07) << 18) |
         (static_cast<uint32_t>(p[1] & 0x3F) << 12) |
         (static_cast<uint32_t>(p[2] & 0x3F) << 6) |
         static_cast<uint32_t>(p[3] & 0x3F);
}

bool IsCjkCodePoint(uint32_t cp) {
  return (cp >= 0x3040 && cp <= 0x30FF) || (cp >= 0x3400 && cp <= 0x4DBF) ||
         (cp >= 0x4E00 && cp <= 0x9FFF) || (cp >= 0xF900 && cp <= 0xFAFF) ||
         (cp >= 0x20000 && cp <= 0x2A6DF);
}

}  // namespace

std::string SegmentForIndex(const std::string& utf8) {
  std::string out;
  out.reserve(utf8.size() + utf8.size() / 4);
  const unsigned char* p = reinterpret_cast<const unsigned char*>(utf8.data());
  const size_t n = utf8.size();
  size_t i = 0;
  while (i < n) {
    const size_t len = Utf8SequenceLength(p[i]);
    const size_t take = (i + len <= n) ? len : (n - i);
    out.append(reinterpret_cast<const char*>(p + i), take);
    bool split = false;
    if (take == 3) {
      split = IsCjkCodePoint(Decode3(p + i));
    } else if (take == 4) {
      split = IsCjkCodePoint(Decode4(p + i));
    }
    if (split) {
      out.push_back(' ');
    }
    i += take;
  }
  return out;
}

std::string BuildMatchPhrase(const std::string& keyword) {
  const std::string segmented = SegmentForIndex(keyword);
  // "Keyword is searchable" predicate: the segmented result contains at
  // least one character that unicode61 considers a token character. This
  // matches this file's segmentation coverage -- ASCII letters/digits, or
  // CJK code points split by SegmentForIndex (latin letters always become
  // tokens after unicode61's case folding; full-width/CJK punctuation and
  // whitespace are not token characters). Decide per code point; do not
  // cut corners with "byte >= 0x80": full-width punctuation (lead bytes
  // such as EF.. in UTF-8) is also a high byte.
  const unsigned char* p = reinterpret_cast<const unsigned char*>(segmented.data());
  const size_t n = segmented.size();
  bool has_token = false;
  size_t i = 0;
  while (i < n) {
    const unsigned char lead = p[i];
    if (lead < 0x80) {
      if ((lead >= 'a' && lead <= 'z') || (lead >= 'A' && lead <= 'Z') ||
          (lead >= '0' && lead <= '9')) {
        has_token = true;
        break;
      }
      ++i;
      continue;
    }
    size_t len = 1;
    uint32_t cp = lead;
    if ((lead & 0xE0) == 0xC0 && i + 1 < n) {
      len = 2;
      cp = lead & 0x1F;
      for (size_t k = 1; k < len; ++k) {
        cp = (cp << 6) | (p[i + k] & 0x3F);
      }
    } else if ((lead & 0xF0) == 0xE0 && i + 2 < n) {
      len = 3;
      cp = lead & 0x0F;
      for (size_t k = 1; k < len; ++k) {
        cp = (cp << 6) | (p[i + k] & 0x3F);
      }
    } else if ((lead & 0xF8) == 0xF0 && i + 3 < n) {
      len = 4;
      cp = lead & 0x07;
      for (size_t k = 1; k < len; ++k) {
        cp = (cp << 6) | (p[i + k] & 0x3F);
      }
    }
    if (IsCjkCodePoint(cp)) {
      has_token = true;
      break;
    }
    i += len;
  }
  if (!has_token) {
    return {};
  }
  std::string out;
  out.reserve(segmented.size() + 2);
  out.push_back('"');
  for (char c : segmented) {
    if (c == '"') {
      out.push_back('"');
    }
    out.push_back(c);
  }
  out.push_back('"');
  return out;
}

size_t CountCodePoints(const std::string& utf8) {
  size_t count = 0;
  for (char c : utf8) {
    if ((static_cast<unsigned char>(c) & 0xC0) != 0x80) {
      ++count;
    }
  }
  return count;
}

}  // namespace search
}  // namespace chirp
