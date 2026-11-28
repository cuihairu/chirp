#include "word_filter_push.h"

#include "runtime_utils.h"

namespace chirp::chat {

namespace {

WordFilterDeliveryPolicy PolicyToProto(WordFilterPolicy policy) {
  switch (policy) {
    case WordFilterPolicy::kReject:
      return WORD_FILTER_POLICY_REJECT;
    case WordFilterPolicy::kRecord:
      return WORD_FILTER_POLICY_RECORD;
    case WordFilterPolicy::kReplace:
      return WORD_FILTER_POLICY_REPLACE;
  }
  return WORD_FILTER_POLICY_REPLACE;
}

}  // namespace

void FillWordFilterLexicon(const WordFilter* filter, int64_t known_version,
                           WordFilterLexicon* lexicon) {
  if (filter == nullptr) {
    // No lexicon wired up: the proto defaults carry the meaning (version 0 /
    // enabled false / empty text).
    return;
  }
  lexicon->set_version(filter->version());
  lexicon->set_enabled(filter->enabled());
  lexicon->set_policy(PolicyToProto(filter->options().policy));
  lexicon->set_replacement(filter->options().replacement);
  // Conditional GET: omit the text when the client already knows the current
  // version, saving one full-lexicon transfer.
  if (filter->version() != known_version) {
    lexicon->set_lexicon(filter->SerializeLexicon());
  }
}

void HandleWordFilterFetch(const gateway::Packet& pkt,
                           const std::shared_ptr<network::Session>& session,
                           const WordFilter* filter,
                           const std::string& authenticated_user_id) {
  WordFilterFetchRequest req;
  WordFilterFetchResponse resp;
  if (!req.ParseFromArray(pkt.body().data(), static_cast<int>(pkt.body().size()))) {
    resp.set_code(chirp::common::INVALID_PARAM);
  } else if (authenticated_user_id.empty()) {
    // The lexicon is not a secret, but it is not served to unauthenticated
    // connections.
    resp.set_code(chirp::common::AUTH_FAILED);
  } else {
    resp.set_code(chirp::common::OK);
    FillWordFilterLexicon(filter, req.known_version(), resp.mutable_lexicon());
  }
  runtime::SendPacket(session, gateway::WORD_FILTER_FETCH_RESP, pkt.sequence(),
                      resp.SerializeAsString());
}

void BroadcastWordFilterUpdate(const std::shared_ptr<network::SessionRegistry>& state,
                               const WordFilter& filter) {
  // Only collect live shared_ptrs under the lock; deliver outside it
  // (registry snapshot semantics, mirroring the device-list broadcast):
  // SendPacket posts to each session's strand, so delivering while holding
  // the lock is a self-inflicted deadlock.
  std::vector<std::shared_ptr<network::Session>> live;
  {
    std::lock_guard<std::mutex> lock(state->mu);
    live.reserve(state->user_to_sessions.size());
    for (const auto& [user_id, platforms] : state->user_to_sessions) {
      for (const auto& [platform, session] : platforms) {
        if (auto owned = session.lock()) {
          live.push_back(std::move(owned));
        }
      }
    }
  }
  if (live.empty()) {
    return;
  }
  WordFilterUpdateNotify notify;
  FillWordFilterLexicon(&filter, /*known_version=*/-1, notify.mutable_lexicon());
  const std::string body = notify.SerializeAsString();
  for (const auto& session : live) {
    runtime::SendPacket(session, gateway::WORD_FILTER_UPDATE_NOTIFY, /*seq=*/0, body);
  }
}

}  // namespace chirp::chat
