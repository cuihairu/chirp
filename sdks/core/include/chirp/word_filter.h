#pragma once

// Header-only: tests and game projects can include it directly, with no build
// manifest changes. Behavior matches the server-side chirp::chat::WordFilter
// (lexicon format, ASCII case-insensitive substring matching, mask-and-rebuild
// replacement semantics), wrapped around MessageInterceptor's send hook for
// client-side pre-checks.

#include <algorithm>
#include <cctype>
#include <set>
#include <string>
#include <vector>

#include "message_interceptor.h"
#include "proto/chat.pb.h"

namespace chirp {
namespace sdk {

// Two client-side responses to a sensitive-term hit. There is no kRecord:
// recording for review is the server's responsibility (the server-side
// WordFilter already implements a three-tier policy); the client pre-check's
// only job is keeping dirty words from going out -- either rewrite or reject.
enum class WordFilterPolicy {
  kReplace,  // rewrite hit spans to replacement (consecutive hits collapse into one replacement)
  kReject,   // reject on any hit: OnBeforeSend returns false, SDK reports blocked
};

struct WordFilterOptions {
  // Term set, case-insensitive; lower-cased and deduplicated at construction.
  std::vector<std::string> terms;
  WordFilterPolicy policy = WordFilterPolicy::kReplace;
  std::string replacement = "**";
};

namespace detail {

// Folds ASCII case only, byte-for-byte consistent with server-side ToLower
// (default C locale); UTF-8 multibyte sequences are unaffected, so byte-wise
// substring matching still holds.
inline std::string AsciiLower(const std::string& text) {
  std::string out;
  out.reserve(text.size());
  for (char c : text) {
    out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  }
  return out;
}

}  // namespace detail

// Parses lines in the server lexicon file format (one term per line, lines
// beginning with # are comments, blank lines ignored). The game can feed the
// bundled lexicon asset line by line so client and server share one lexicon.
inline std::vector<std::string> ParseWordLexicon(
    const std::vector<std::string>& lines) {
  std::set<std::string> unique;
  for (const auto& raw : lines) {
    std::string term = raw;
    while (!term.empty() &&
           (term.back() == '\n' || term.back() == '\r' || term.back() == ' ')) {
      term.pop_back();
    }
    size_t start = 0;
    while (start < term.size() && term[start] == ' ') {
      ++start;
    }
    term = term.substr(start);
    if (term.empty() || term[0] == '#') {
      continue;
    }
    unique.insert(detail::AsciiLower(term));
  }
  return std::vector<std::string>(unique.begin(), unique.end());
}

// Sensitive-term pre-check interceptor. Filters only the send side: received
// content is trusted to have been handled by the server per its policy. terms
// are immutable after construction, so OnBeforeSend may be called
// concurrently as a read-only operation.
class WordFilterInterceptor : public MessageInterceptor {
 public:
  explicit WordFilterInterceptor(WordFilterOptions options)
      : terms_(ParseWordLexicon(options.terms)), options_(std::move(options)) {}

  // kReplace: on a hit, write the rewritten content back into msg and pass it
  // through; with no hit, pass it through unchanged.
  // kReject: return false on a hit (the message never reaches the server; the
  // SDK reports blocked).
  bool OnBeforeSend(chirp::chat::SendMessageRequest& msg) override {
    std::string rewritten;
    const auto result = Filter(msg.content(), &rewritten);
    if (result == FilterResult::kReplaced) {
      msg.set_content(rewritten);
    }
    return result != FilterResult::kBlocked;
  }

  size_t word_count() const { return terms_.size(); }

 private:
  enum class FilterResult { kPass, kReplaced, kBlocked };

  // For kReplaced, *rewritten holds the rewritten result.
  FilterResult Filter(const std::string& content, std::string* rewritten) const {
    if (terms_.empty()) {
      return FilterResult::kPass;
    }
    const std::string lowered = detail::AsciiLower(content);
    std::vector<size_t> hit_starts;
    for (const auto& term : terms_) {
      // Terms are never empty: ParseWordLexicon discards blank lines.
      size_t pos = lowered.find(term);
      while (pos != std::string::npos) {
        hit_starts.push_back(pos);
        pos = lowered.find(term, pos + term.size());
      }
    }
    if (hit_starts.empty()) {
      return FilterResult::kPass;
    }
    if (options_.policy == WordFilterPolicy::kReject) {
      return FilterResult::kBlocked;
    }

    // kReplace: mask each hit span and rebuild -- consecutive hits collapse
    // into a single replacement, while unmatched bytes keep their original
    // case (same as the server-side WordFilter).
    std::vector<bool> masked(lowered.size(), false);
    for (const auto& term : terms_) {
      size_t pos = lowered.find(term);
      while (pos != std::string::npos) {
        std::fill(masked.begin() + static_cast<long>(pos),
                  masked.begin() + static_cast<long>(pos + term.size()), true);
        pos = lowered.find(term, pos + term.size());
      }
    }
    std::string filtered;
    filtered.reserve(content.size());
    for (size_t i = 0; i < lowered.size();) {
      if (masked[i]) {
        filtered += options_.replacement;
        while (i < lowered.size() && masked[i]) {
          ++i;
        }
      } else {
        filtered.push_back(content[i]);
        ++i;
      }
    }
    *rewritten = std::move(filtered);
    return FilterResult::kReplaced;
  }

  std::vector<std::string> terms_;  // lower-cased, deduplicated, sorted
  WordFilterOptions options_;
};

}  // namespace sdk
}  // namespace chirp
