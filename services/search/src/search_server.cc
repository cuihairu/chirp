#include "search_server.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <map>
#include <utility>

#include "common/metrics.h"
#include "chat_validation.h"
#include "index_sync.h"
#include "logger.h"
#include "login_token_verifier.h"
#include "network/protobuf_framing.h"
#include "network/session.h"
#include "proto/auth.pb.h"
#include "proto/chat.pb.h"
#include "proto/common.pb.h"
#include "proto/game_server_gateway.pb.h"
#include "proto/gateway.pb.h"
#include "text_segmenter.h"

namespace chirp {
namespace search {

namespace {

using chirp::common::Logger;

int64_t NowMs() {
  using namespace std::chrono;
  return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

void SendPacket(const std::shared_ptr<network::Session>& session,
                gateway::MsgID msg_id, int64_t seq, const std::string& body) {
  gateway::Packet pkt;
  pkt.set_msg_id(msg_id);
  pkt.set_sequence(seq);
  pkt.set_body(body);
  const auto framed = network::ProtobufFraming::Encode(pkt);
  session->Send(std::string(reinterpret_cast<const char*>(framed.data()), framed.size()));
}

void SendPacketAndClose(const std::shared_ptr<network::Session>& session,
                        gateway::MsgID msg_id, int64_t seq, const std::string& body) {
  gateway::Packet pkt;
  pkt.set_msg_id(msg_id);
  pkt.set_sequence(seq);
  pkt.set_body(body);
  const auto framed = network::ProtobufFraming::Encode(pkt);
  session->SendAndClose(
      std::string(reinterpret_cast<const char*>(framed.data()), framed.size()));
}

// The session id is only echoed in the response (the bridge only looks at
// code; search does not enter SessionRegistry and has no takeover
// semantics), so a process-wide monotonic value is enough.
std::string GenerateSearchSessionId() {
  static std::atomic<uint64_t> counter{1};
  return "search_" + std::to_string(NowMs()) + "_" +
         std::to_string(counter.fetch_add(1, std::memory_order_relaxed));
}

constexpr int32_t kDefaultLimit = 20;
constexpr int32_t kMaxLimit = 50;

// PRIVATE channel gate: the requester must be one of the two ends of
// "userA|userB" (the same predicate as ValidateGetHistoryRequest, reused
// directly from chat_validation).
bool PrivateChannelVisible(const std::string& channel_id,
                           const std::string& authenticated_user_id) {
  return chirp::chat::PrivateChannelContainsUser(channel_id, authenticated_user_id);
}

}  // namespace

SearchServer::SearchServer(MessageSearchIndex& index, MessageIndexSync* sync,
                           Options options)
    : index_(index), sync_(sync), options_(std::move(options)),
      verifier_(options_.token_secret.empty()
                    ? nullptr
                    : std::make_unique<common::LoginTokenVerifier>(
                          options_.token_secret)) {}

SearchServer::~SearchServer() = default;

size_t SearchServer::trusted_count() const { return trusted_.size(); }

size_t SearchServer::authenticated_count() const { return user_of_.size(); }

void SearchServer::HandleFrame(const std::shared_ptr<network::Session>& session,
                               std::string&& payload) {
  gateway::Packet pkt;
  if (!pkt.ParseFromArray(payload.data(), static_cast<int>(payload.size()))) {
    Logger::Instance().Warn("search: failed to parse Packet from connection");
    return;
  }
  CHIRP_COUNTER("chirp_search_packets_total", 1);

  switch (pkt.msg_id()) {
  case gateway::SERVER_AUTH_REQ:
    HandleServerAuth(session, pkt);
    break;
  case gateway::LOGIN_REQ:
    HandleLogin(session, pkt);
    break;
  case gateway::SEARCH_MESSAGE_REQ:
    HandleSearch(session, pkt);
    break;
  default:
    break;  // Ignore unknown/irrelevant messages: the secondary pipe serves
            // only the search surface
  }
}

void SearchServer::HandleClose(const std::shared_ptr<network::Session>& session) {
  trusted_.erase(session.get());
  user_of_.erase(session.get());
}

void SearchServer::HandleServerAuth(const std::shared_ptr<network::Session>& session,
                                    const gateway::Packet& pkt) {
  // Same gate as chat: with no secret configured the frame is ignored
  // (local direct debugging only); with a secret, a verification failure
  // returns AUTH_FAILED and closes (the pipe is untrusted, no fallback).
  if (options_.service_secret.empty()) {
    return;
  }
  game_server_gateway::ServerAuthRequest auth_req;
  game_server_gateway::ServerAuthResponse auth_resp;
  auth_resp.set_server_time_ms(NowMs());
  if (!auth_req.ParseFromArray(pkt.body().data(), static_cast<int>(pkt.body().size())) ||
      auth_req.secret() != options_.service_secret) {
    auth_resp.set_code(chirp::common::AUTH_FAILED);
    SendPacketAndClose(session, gateway::SERVER_AUTH_RESP, pkt.sequence(),
                       auth_resp.SerializeAsString());
    return;
  }
  trusted_.insert(session.get());
  auth_resp.set_code(chirp::common::OK);
  SendPacket(session, gateway::SERVER_AUTH_RESP, pkt.sequence(),
             auth_resp.SerializeAsString());
}

void SearchServer::HandleLogin(const std::shared_ptr<network::Session>& session,
                               const gateway::Packet& pkt) {
  chirp::auth::LoginRequest login_req;
  chirp::auth::LoginResponse resp;
  resp.set_server_time(NowMs());
  if (!login_req.ParseFromArray(pkt.body().data(), static_cast<int>(pkt.body().size()))) {
    resp.set_code(chirp::common::INVALID_PARAM);
    SendPacket(session, gateway::LOGIN_RESP, pkt.sequence(), resp.SerializeAsString());
    return;
  }

  std::string user_id;
  // verifier_ is only constructed when a secret exists (enabled is then
  // always true), so a null check identifies the mode.
  if (verifier_ != nullptr) {
    std::string verify_err;
    if (!verifier_->Verify(login_req.token(), NowMs(), &user_id, &verify_err)) {
      Logger::Instance().Warn("search login rejected: " + verify_err);
      resp.set_code(chirp::common::AUTH_FAILED);
      SendPacket(session, gateway::LOGIN_RESP, pkt.sequence(), resp.SerializeAsString());
      return;
    }
  } else {
    // Scaffolding login: the token is the user_id (local/smoke tests).
    user_id = login_req.token();
  }

  if (user_id.empty()) {
    resp.set_code(chirp::common::INVALID_PARAM);
    SendPacket(session, gateway::LOGIN_RESP, pkt.sequence(), resp.SerializeAsString());
    return;
  }

  // Does not enter SessionRegistry: multiple endpoints of the same user each
  // hold a coexisting pipe (the bridge's secondary-connection semantics), a
  // local map records the identity, and HandleClose cleans up on disconnect.
  user_of_[session.get()] = user_id;
  CHIRP_COUNTER("chirp_search_logins_total", 1);

  resp.set_code(chirp::common::OK);
  resp.set_user_id(user_id);
  resp.set_session_id(GenerateSearchSessionId());
  SendPacket(session, gateway::LOGIN_RESP, pkt.sequence(), resp.SerializeAsString());
}

void SearchServer::HandleSearch(const std::shared_ptr<network::Session>& session,
                                const gateway::Packet& pkt) {
  CHIRP_COUNTER("chirp_search_queries_total", 1);

  const auto user_it = user_of_.find(session.get());
  if (user_it == user_of_.end()) {
    // Reject all searches before login: identity comes only from LOGIN,
    // never from the request body.
    chirp::chat::SearchMessageResponse resp;
    resp.set_code(chirp::common::AUTH_FAILED);
    SendPacket(session, gateway::SEARCH_MESSAGE_RESP, pkt.sequence(),
               resp.SerializeAsString());
    return;
  }
  const std::string& user_id = user_it->second;

  chirp::chat::SearchMessageRequest req;
  chirp::chat::SearchMessageResponse resp;
  if (!req.ParseFromArray(pkt.body().data(), static_cast<int>(pkt.body().size()))) {
    resp.set_code(chirp::common::INVALID_PARAM);
    resp.set_has_more(false);
    SendPacket(session, gateway::SEARCH_MESSAGE_RESP, pkt.sequence(),
               resp.SerializeAsString());
    return;
  }

  MessageSearchIndex::Query query;
  query.keyword = req.keyword();
  query.channel_id = req.channel_id();
  for (const auto t : req.content_types()) {
    query.content_types.push_back(static_cast<int>(t));
  }
  query.before_timestamp = req.before_timestamp();
  query.before_message_id = req.before_message_id();
  query.limit = req.limit() <= 0 ? kDefaultLimit
                                 : std::min(req.limit(), kMaxLimit);

  if (BuildMatchPhrase(query.keyword).empty()) {
    resp.set_code(chirp::common::INVALID_PARAM);
    resp.set_has_more(false);
    SendPacket(session, gateway::SEARCH_MESSAGE_RESP, pkt.sequence(),
               resp.SerializeAsString());
    return;
  }

  // Fail closed when MySQL is unavailable: the index may be stale, so an
  // error is preferable to a wrong result.
  if (sync_ == nullptr) {
    resp.set_code(chirp::common::INTERNAL_ERROR);
    resp.set_has_more(false);
    SendPacket(session, gateway::SEARCH_MESSAGE_RESP, pkt.sequence(),
               resp.SerializeAsString());
    return;
  }

  std::string search_err;
  resp.set_code(chirp::common::OK);

  // Filtering semantics: drop recalled/stale hits (self-heal by deleting
  // the index entry); PRIVATE is visible to only one of the two ends.
  // Key point -- the cursor advances by "returned hits", so if an entire
  // page is filtered the client has no cursor to advance (resending the
  // same query spins in place). The server therefore pages internally
  // until it has collected limit visible hits or exhausted the index.
  // has_more = raw hits not exhausted (the next page still has at least
  // raw candidates; advancing the (ts,id) compound cursor with it is
  // necessarily monotonic, so termination is guaranteed).
  size_t visible = 0;
  bool exhausted = false;
  int64_t cursor_ts = query.before_timestamp;
  std::string cursor_id = query.before_message_id;
  while (visible < static_cast<size_t>(query.limit) && !exhausted) {
    MessageSearchIndex::Query page = query;
    page.limit = query.limit;  // fetch one extra per page to detect
                               // exhaustion (Search adds +1 internally)
    page.before_timestamp = cursor_ts;
    page.before_message_id = cursor_id;
    const MessageSearchIndex::QueryResult result = index_.Search(page, &search_err);
    if (!search_err.empty()) {
      Logger::Instance().Warn("search query failed: " + search_err);
      resp.Clear();
      resp.set_code(chirp::common::INTERNAL_ERROR);
      resp.set_has_more(false);
      SendPacket(session, gateway::SEARCH_MESSAGE_RESP, pkt.sequence(),
                 resp.SerializeAsString());
      return;
    }
    exhausted = !result.has_more;
    if (result.hits.empty()) {
      break;
    }
    cursor_ts = result.hits.back().timestamp;
    cursor_id = result.hits.back().message_id;

    // Batch-fetch the authoritative facts: recall dropping (self-heal by
    // deleting the index entry) + the PRIVATE gate + display fields.
    std::vector<std::string> ids;
    ids.reserve(result.hits.size());
    for (const auto& hit : result.hits) {
      ids.push_back(hit.message_id);
    }
    std::map<std::string, MessageIndexSync::MessageFact> facts;
    std::string facts_err;
    if (!sync_->FetchMessageFacts(ids, &facts, &facts_err)) {
      Logger::Instance().Warn("search facts query failed: " + facts_err);
      resp.Clear();
      resp.set_code(chirp::common::INTERNAL_ERROR);
      resp.set_has_more(false);
      SendPacket(session, gateway::SEARCH_MESSAGE_RESP, pkt.sequence(),
                 resp.SerializeAsString());
      return;
    }

    for (auto& hit : result.hits) {
      const auto fact_it = facts.find(hit.message_id);
      if (fact_it == facts.end()) {
        // In the index but not in MySQL: a stale entry, self-heal it on
        // the spot (same path as a recall).
        std::string del_err;
        if (!index_.DeleteMessage(hit.message_id, &del_err)) {
          Logger::Instance().Warn("search self-heal delete failed: " + del_err);
        }
        continue;
      }
      const MessageIndexSync::MessageFact& fact = fact_it->second;
      if (fact.recalled) {
        std::string del_err;
        if (!index_.DeleteMessage(hit.message_id, &del_err)) {
          Logger::Instance().Warn("search self-heal delete failed: " + del_err);
        }
        continue;
      }
      // PRIVATE visibility (other channels share the GET_HISTORY baseline:
      // visible once logged in).
      if (hit.channel_type == static_cast<int>(chirp::chat::ChannelType::PRIVATE) &&
          !PrivateChannelVisible(hit.channel_id, user_id)) {
        continue;
      }
      if (visible < static_cast<size_t>(query.limit)) {
        chirp::chat::SearchMessageMatch* match = resp.add_matches();
        match->set_message_id(hit.message_id);
        match->set_channel_id(hit.channel_id);
        match->set_channel_type(static_cast<chirp::chat::ChannelType>(hit.channel_type));
        match->set_sender_id(fact.sender_id);
        match->set_sender_kind(static_cast<chirp::chat::SenderKind>(fact.sender_kind));
        match->set_msg_type(hit.msg_type);
        match->set_timestamp(hit.timestamp);
        // Take the body from the authoritative source: the index content is
        // only for matching, and the MySQL row is authoritative for the
        // edited body.
        match->set_content(fact.content);
        ++visible;
      }
    }
  }
  // Raw hits not exhausted means another page exists (even if the remaining
  // candidates may all be filtered -- the next page keeps scanning
  // internally and will eventually yield visible hits or has_more=false,
  // so the client side necessarily converges).
  resp.set_has_more(!exhausted);

  SendPacket(session, gateway::SEARCH_MESSAGE_RESP, pkt.sequence(),
             resp.SerializeAsString());
}

}  // namespace search
}  // namespace chirp
