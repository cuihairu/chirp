// Lexicon delivery sync -- the C++ core side of the lexicon delivery protocol
// (docs/design-notes/word_filter.md, "Lexicon Delivery Protocol", MsgID
// 2245-2247). Same contract as the TS-side word_filter_sync.ts: wraps a
// hot-swappable WordFilterInterceptor, rebuilding it in place from FETCH_RESP
// / UPDATE_NOTIFY payloads, so send-side pre-checks follow the server lexicon
// instead of a manually deployed lexicon file.
//
//   * Version gate: a lexicon with version <= the applied version is a
//     duplicate or out-of-order delivery; ignore it;
//   * When enabled=false (server does not filter) or policy RECORD
//     (server-side audit only), clear the local lexicon and pass through --
//     the client side is never stricter than the server;
//   * Fetch failures silently return false (timeout/disconnect/non-OK all
//     count); per the proposal, failed sync must not bubble up to the UI, the
//     backstop lexicon stays in effect, and the next connection retries;
//   * LoadLocal preserves the old WordFilterLoader local backstop surface,
//     leaving version untouched (0); the first server lexicon (version >= 1)
//     replaces it on arrival.
//
// Threading model: Request/OnNotify callbacks all fire on the SDK io thread;
// LoadLocal may come from a caller thread, so inner/version are guarded by a
// mutex. Fetch blocks waiting for the callback (reusing Request's single
// request timeout); do not call Fetch on the SDK callback thread.
#pragma once

#include <cstdint>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "chirp/message_interceptor.h"
#include "chirp/sdk_client.h"
#include "chirp/word_filter.h"
#include "proto/chat.pb.h"
#include "proto/gateway.pb.h"

namespace chirp {
namespace sdk {

class WordFilterSync : public MessageInterceptor {
 public:
  explicit WordFilterSync(ChatClient& client) : client_(client) {}

  ~WordFilterSync() override { Stop(); }

  WordFilterSync(const WordFilterSync&) = delete;
  WordFilterSync& operator=(const WordFilterSync&) = delete;

  // Currently active lexicon version; 0 = no server lexicon received yet.
  int64_t version() const {
    std::lock_guard<std::mutex> lock(mu_);
    return version_;
  }

  // Number of terms currently loaded by the pre-check (server lexicon or
  // local backstop).
  size_t word_count() const {
    std::lock_guard<std::mutex> lock(mu_);
    return inner_ ? inner_->word_count() : 0;
  }

  // Subscribe to UPDATE_NOTIFY. Call once after login -- both notify and
  // fetch ride on the authenticated session. Repeated Start is idempotent.
  void Start() {
    std::lock_guard<std::mutex> lock(mu_);
    if (notify_handle_ != 0) {
      return;
    }
    notify_handle_ = client_.OnNotify(
        chirp::gateway::WORD_FILTER_UPDATE_NOTIFY, [this](const std::string& body) {
          chirp::chat::WordFilterUpdateNotify notify;
          if (!notify.ParseFromString(body)) {
            return;  // Malformed notify: ignore; the next fetch resyncs.
          }
          Apply(notify.lexicon());
        });
  }

  void Stop() {
    // OffNotify without holding the lock: hand the handle out after clearing
    // it, avoiding a mutual wait with an in-flight callback.
    NotifyHandle handle = 0;
    {
      std::lock_guard<std::mutex> lock(mu_);
      std::swap(handle, notify_handle_);
    }
    if (handle != 0) {
      client_.OffNotify(handle);
    }
  }

  // Conditional GET: fetches the full lexicon carrying the locally known
  // version (when known_version == the server version, the response frame's
  // lexicon text is empty and the version gate naturally ignores it). Never
  // throws -- ec / non-OK always yields false; blocks until the Request
  // callback (the single request timeout is backstopped by ChatConfig).
  bool Fetch() {
    chirp::chat::WordFilterFetchRequest req;
    req.set_known_version(version());
    std::string body;
    if (!req.SerializeToString(&body)) {
      return false;
    }
    // shared_ptr holds the promise: if the caller gives up on timeout, the
    // late callback writes shared state and nothing dangles.
    auto done = std::make_shared<std::promise<bool>>();
    auto result = done->get_future();
    client_.Request(
        chirp::gateway::WORD_FILTER_FETCH_REQ, chirp::gateway::WORD_FILTER_FETCH_RESP, body,
        [this, done](const std::error_code& ec, const std::string& resp_body) {
          bool applied = false;
          chirp::chat::WordFilterFetchResponse resp;
          if (!ec && resp.ParseFromString(resp_body) &&
              resp.code() == chirp::common::ErrorCode::OK) {
            Apply(resp.lexicon());
            applied = true;
          }
          done->set_value(applied);
        });
    return result.get();
  }

  // Local backstop lexicon: supply term lines in the server file format (the
  // old WordFilterLoader surface). version stays untouched; the first server
  // lexicon replaces it on arrival.
  void LoadLocal(const std::vector<std::string>& lines,
                 WordFilterPolicy policy = WordFilterPolicy::kReplace,
                 const std::string& replacement = "**") {
    WordFilterOptions options;
    options.terms = lines;
    options.policy = policy;
    options.replacement = replacement;
    auto inner = std::make_shared<WordFilterInterceptor>(std::move(options));
    std::lock_guard<std::mutex> lock(mu_);
    inner_ = std::move(inner);
  }

  // Pass through when no lexicon is active (server not enabled / audit only).
  bool OnBeforeSend(chirp::chat::SendMessageRequest& msg) override {
    std::shared_ptr<WordFilterInterceptor> inner;
    {
      std::lock_guard<std::mutex> lock(mu_);
      inner = inner_;
    }
    return inner ? inner->OnBeforeSend(msg) : true;
  }

 private:
  // Version-gated rebuild: a lexicon with version <= the applied version is a
  // duplicate/out-of-order delivery; ignore it.
  // Apply runs only on the SDK io thread (fetch callback and notify callback);
  // mu_ guards against races with the caller-thread LoadLocal and readers.
  void Apply(const chirp::chat::WordFilterLexicon& lexicon) {
    if (lexicon.version() <= version()) {
      return;
    }
    std::shared_ptr<WordFilterInterceptor> inner;
    if (lexicon.enabled() &&
        lexicon.policy() != chirp::chat::WORD_FILTER_POLICY_RECORD) {
      WordFilterOptions options;
      options.terms = SplitLines(lexicon.lexicon());
      options.policy = lexicon.policy() == chirp::chat::WORD_FILTER_POLICY_REJECT
                           ? WordFilterPolicy::kReject
                           : WordFilterPolicy::kReplace;
      options.replacement =
          lexicon.replacement().empty() ? std::string("**") : lexicon.replacement();
      inner = std::make_shared<WordFilterInterceptor>(std::move(options));
    }
    std::lock_guard<std::mutex> lock(mu_);
    version_ = lexicon.version();
    inner_ = std::move(inner);  // enabled=false / RECORD → clear and pass through
  }

  static std::vector<std::string> SplitLines(const std::string& text) {
    std::vector<std::string> lines;
    std::string::size_type start = 0;
    while (true) {
      const std::string::size_type pos = text.find('\n', start);
      if (pos == std::string::npos) {
        if (start < text.size()) {
          lines.emplace_back(text.substr(start));
        }
        break;
      }
      lines.emplace_back(text.substr(start, pos - start));
      start = pos + 1;
    }
    return lines;
  }

  ChatClient& client_;
  mutable std::mutex mu_;
  int64_t version_ = 0;
  std::shared_ptr<WordFilterInterceptor> inner_;
  NotifyHandle notify_handle_ = 0;
};

}  // namespace sdk
}  // namespace chirp
