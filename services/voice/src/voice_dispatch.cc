#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <asio.hpp>

#include "common/login_token_verifier.h"
#include "common/metrics.h"
#include "common/metrics_http_server.h"
#include "common/crash_handler.h"
#include "logger.h"
#include "network/protobuf_framing.h"
#include "network/session.h"
#include "network/tcp_server.h"
#include "network/websocket_server.h"
#include "proto/auth.pb.h"
#include "proto/common.pb.h"
#include "proto/gateway.pb.h"
#include "proto/voice.pb.h"


#include "voice_dispatch.h"

// Packet handling and room state for the voice service (chirp_voice);
// extracted from main.cc so the entry only wires options/lifecycle.

namespace chirp::voice::direct {


// ---------------------------------------------------------------------------
// TURN REST credential primitives (coturn "use-auth-secret").
//
// coturn's REST API only accepts HMAC-SHA1 (SHA-256 support exists solely as
// an unmerged fork patch), and the repo carries no crypto library providing
// SHA-1 (libsodium has none, abseil has none, OpenSSL is not a target), so
// SHA-1 / HMAC-SHA1 / padded standard base64 live here as pure functions.
// The sole consumer is the TURN credential below; if a second consumer ever
// appears, hoist these into libs/common (mirroring sha256.* there).
// ---------------------------------------------------------------------------

constexpr size_t kSha1BlockSize = 64;  // bytes, per FIPS 180-4

std::array<uint8_t, 20> Sha1(std::string_view msg) {
  uint32_t h[5] = {0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u,
                   0xC3D2E1F0u};

  // Pad: 0x80, zeros to 56 mod 64, then the 64-bit big-endian bit length.
  std::string padded(msg);
  const uint64_t bit_len = static_cast<uint64_t>(msg.size()) * 8;
  padded.push_back('\x80');
  while (padded.size() % kSha1BlockSize != 56) {
    padded.push_back('\0');
  }
  for (int shift = 56; shift >= 0; shift -= 8) {
    padded.push_back(static_cast<char>((bit_len >> shift) & 0xFF));
  }

  for (size_t off = 0; off < padded.size(); off += kSha1BlockSize) {
    uint32_t w[80];
    for (int i = 0; i < 16; i++) {
      w[i] = (static_cast<uint32_t>(static_cast<uint8_t>(padded[off + i * 4])) << 24) |
             (static_cast<uint32_t>(static_cast<uint8_t>(padded[off + i * 4 + 1])) << 16) |
             (static_cast<uint32_t>(static_cast<uint8_t>(padded[off + i * 4 + 2])) << 8) |
             static_cast<uint32_t>(static_cast<uint8_t>(padded[off + i * 4 + 3]));
    }
    for (int i = 16; i < 80; i++) {
      const uint32_t v = w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16];
      w[i] = (v << 1) | (v >> 31);
    }

    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
    for (int i = 0; i < 80; i++) {
      uint32_t f, k;
      if (i < 20) {
        f = (b & c) | ((~b) & d);
        k = 0x5A827999u;
      } else if (i < 40) {
        f = b ^ c ^ d;
        k = 0x6ED9EBA1u;
      } else if (i < 60) {
        f = (b & c) | (b & d) | (c & d);
        k = 0x8F1BBCDCu;
      } else {
        f = b ^ c ^ d;
        k = 0xCA62C1D6u;
      }
      const uint32_t tmp = ((a << 5) | (a >> 27)) + f + e + k + w[i];
      e = d;
      d = c;
      c = (b << 30) | (b >> 2);
      b = a;
      a = tmp;
    }
    h[0] += a;
    h[1] += b;
    h[2] += c;
    h[3] += d;
    h[4] += e;
  }

  std::array<uint8_t, 20> out{};
  for (int i = 0; i < 5; i++) {
    out[i * 4] = static_cast<uint8_t>(h[i] >> 24);
    out[i * 4 + 1] = static_cast<uint8_t>(h[i] >> 16);
    out[i * 4 + 2] = static_cast<uint8_t>(h[i] >> 8);
    out[i * 4 + 3] = static_cast<uint8_t>(h[i]);
  }
  return out;
}

std::array<uint8_t, 20> HmacSha1(std::string_view key, std::string_view msg) {
  std::string block(kSha1BlockSize, '\0');
  if (key.size() > kSha1BlockSize) {
    const auto keyed = Sha1(key);
    std::copy(keyed.begin(), keyed.end(), block.begin());
  } else {
    std::copy(key.begin(), key.end(), block.begin());
  }

  std::string inner(kSha1BlockSize, '\0');
  std::string outer(kSha1BlockSize, '\0');
  for (size_t i = 0; i < kSha1BlockSize; i++) {
    inner[i] = block[i] ^ '\x36';
    outer[i] = block[i] ^ '\x5c';
  }
  inner.append(msg);
  const auto inner_hash = Sha1(inner);
  outer.append(reinterpret_cast<const char*>(inner_hash.data()), inner_hash.size());
  return Sha1(outer);
}

// Standard-alphabet base64 with '=' padding (coturn decodes the credential
// with a standard decoder; the URL-safe unpadded variant in libs/common does
// not match it).
std::string Base64Encode(const uint8_t* data, size_t len) {
  static const char* kAlphabet =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  out.reserve(((len + 2) / 3) * 4);
  for (size_t i = 0; i < len; i += 3) {
    const uint32_t b0 = data[i];
    const uint32_t b1 = i + 1 < len ? data[i + 1] : 0;
    const uint32_t b2 = i + 2 < len ? data[i + 2] : 0;
    const uint32_t triple = (b0 << 16) | (b1 << 8) | b2;
    out.push_back(kAlphabet[(triple >> 18) & 0x3F]);
    out.push_back(kAlphabet[(triple >> 12) & 0x3F]);
    out.push_back(i + 1 < len ? kAlphabet[(triple >> 6) & 0x3F] : '=');
    out.push_back(i + 2 < len ? kAlphabet[triple & 0x3F] : '=');
  }
  return out;
}

// Mints a coturn REST short-term credential: the username leads with the
// unix expiry (coturn parses the leading integer timestamp and tolerates the
// ":user_id" suffix, which then shows up in its logs for auditing), and the
// password is base64(HMAC-SHA1(secret, username)).
std::string MakeTurnUsername(int64_t expiry_unix, const std::string& user_id) {
  return std::to_string(expiry_unix) + ":" + user_id;
}

std::string MakeTurnCredential(const std::string& secret, const std::string& username) {
  const auto mac = HmacSha1(secret, username);
  return Base64Encode(mac.data(), mac.size());
}


int64_t NowMs() {
  using namespace std::chrono;
  return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}
std::string RandomHex(size_t bytes) {
  static thread_local std::mt19937_64 rng{std::random_device{}()};
  std::uniform_int_distribution<uint32_t> dist(0, 255);
  static const char* kHex = "0123456789abcdef";

  std::string out;
  out.resize(bytes * 2);
  for (size_t i = 0; i < bytes; i++) {
    uint8_t b = static_cast<uint8_t>(dist(rng));
    out[i * 2] = kHex[(b >> 4) & 0xF];
    out[i * 2 + 1] = kHex[b & 0xF];
  }
  return out;
}


void SendPacket(const std::shared_ptr<chirp::network::Session>& session,
                chirp::gateway::MsgID msg_id,
                int64_t seq,
                const std::string& body) {
  chirp::gateway::Packet pkt;
  pkt.set_msg_id(msg_id);
  pkt.set_sequence(seq);
  pkt.set_body(body);
  auto framed = chirp::network::ProtobufFraming::Encode(pkt);
  session->Send(std::string(reinterpret_cast<const char*>(framed.data()), framed.size()));
}

void BroadcastToRoom(const std::shared_ptr<VoiceRoom>& room,
                     chirp::gateway::MsgID msg_id,
                     const std::string& body,
                     const std::shared_ptr<VoiceState>& state,
                     const std::string& exclude_user) {
  std::vector<std::shared_ptr<chirp::network::Session>> targets;
  {
    std::lock_guard<std::mutex> lock(room->mu);
    for (const auto& kv : room->participants) {
      if (!exclude_user.empty() && kv.first == exclude_user) {
        continue;
      }
      auto it = state->user_to_session.find(kv.first);
      if (it != state->user_to_session.end()) {
        auto sess = it->second.lock();
        if (sess) {
          targets.push_back(sess);
        }
      }
    }
  }

  for (auto& sess : targets) {
    SendPacket(sess, msg_id, 0, body);
  }
}

// Delivers a signaling message to one participant only; dropped when the
// target is not in the room or has no bound session (no signaling leaks
// across rooms).
void RelayToUser(const std::shared_ptr<VoiceRoom>& room,
                 const std::string& user_id,
                 chirp::gateway::MsgID msg_id,
                 const std::string& body,
                 const std::shared_ptr<VoiceState>& state) {
  {
    std::lock_guard<std::mutex> lock(room->mu);
    if (room->participants.find(user_id) == room->participants.end()) {
      return;
    }
  }

  std::shared_ptr<chirp::network::Session> target;
  {
    std::lock_guard<std::mutex> lock(state->mu);
    auto it = state->user_to_session.find(user_id);
    if (it != state->user_to_session.end()) {
      target = it->second.lock();
    }
  }
  if (target) {
    SendPacket(target, msg_id, 0, body);
  }
}

// Records which session belongs to which user so broadcasts can reach them
// and disconnect cleanup can find the room to leave.
void BindSession(const std::shared_ptr<VoiceState>& state,
                 const std::shared_ptr<chirp::network::Session>& session,
                 const std::string& user_id) {
  bool newly_bound = false;
  {
    std::lock_guard<std::mutex> lock(state->mu);
    newly_bound = state->session_to_user.count(session.get()) == 0;
    state->session_to_user[session.get()] = user_id;
    state->user_to_session[user_id] = session;
  }
  // Slot accounting: the gauge counts bound sessions (one per connection in
  // the one-conn-per-user design). Re-binding an already-bound session
  // (double LOGIN, join-after-login) leaves the count unchanged; every erase
  // in HandleDisconnect pairs with exactly one inc here.
  if (newly_bound) {
    CHIRP_GAUGE_INC("chirp_voice_sessions");
  }
}

// Auth gate for every business handler. Returns the effective user_id (the
// login-bound identity when the session has LOGINed, else the self-reported
// one in scaffold mode) — possibly empty, for queries that carry no user_id
// and legitimately authorize an anonymous scaffold session; on failure it
// sends the error response and returns nullopt.
//   - no secret configured (scaffold): unauthenticated packets keep the
//     legacy self-reported identity, so existing clients and the scaffold
//     smokes keep working untouched;
//   - secret configured: a business packet before LOGIN is AUTH_FAILED;
//   - either mode: a packet claiming a different user_id than the bound
//     identity is INVALID_PARAM (identity forgery).
template <typename RespT>
std::optional<std::string> AuthorizeActor(const std::shared_ptr<VoiceState>& state,
                           const std::shared_ptr<chirp::network::Session>& session,
                           const chirp::gateway::Packet& pkt,
                           chirp::gateway::MsgID resp_id,
                           const std::string& claimed_user,
                           RespT* resp) {
  const bool requires_login = state->cfg.verifier && state->cfg.verifier->enabled();
  const auto stamp = [&] {
    if constexpr (requires { resp->set_server_time(NowMs()); }) {
      resp->set_server_time(NowMs());
    }
  };

  std::string bound_user;
  bool authenticated = false;
  {
    std::lock_guard<std::mutex> lock(state->mu);
    authenticated = state->authenticated_sessions.count(session.get()) > 0;
    if (authenticated) {
      auto it = state->session_to_user.find(session.get());
      if (it != state->session_to_user.end()) {
        bound_user = it->second;
      }
    }
  }

  if (!authenticated && requires_login) {
    resp->set_code(chirp::common::AUTH_FAILED);
    stamp();
    SendPacket(session, resp_id, pkt.sequence(), resp->SerializeAsString());
    return {};
  }
  if (authenticated) {
    if (!claimed_user.empty() && claimed_user != bound_user) {
      resp->set_code(chirp::common::INVALID_PARAM);
      stamp();
      SendPacket(session, resp_id, pkt.sequence(), resp->SerializeAsString());
      return {};
    }
    return bound_user;
  }
  return claimed_user;  // scaffold, unauthenticated: legacy self-reported id
}

void HandleDisconnect(const std::shared_ptr<VoiceState>& state,
                      const std::shared_ptr<chirp::network::Session>& session);

// LOGIN_REQ: verifies the token (scaffold mode when no secret is configured),
// binds the session (kicking the previous session of the same user) and marks
// it authenticated so the business handlers' gate lets it through.
void HandleLogin(const std::shared_ptr<VoiceState>& state,
                 const std::shared_ptr<chirp::network::Session>& session,
                 const chirp::gateway::Packet& pkt) {
  using chirp::common::Logger;

  chirp::auth::LoginRequest login_req;
  if (!login_req.ParseFromArray(pkt.body().data(), static_cast<int>(pkt.body().size()))) {
    chirp::auth::LoginResponse resp;
    resp.set_code(chirp::common::INVALID_PARAM);
    resp.set_server_time(NowMs());
    SendPacket(session, chirp::gateway::LOGIN_RESP, pkt.sequence(), resp.SerializeAsString());
    return;
  }

  std::string user_id;
  if (state->cfg.verifier && state->cfg.verifier->enabled()) {
    // Real mode: the token must be an HS256 JWT signed with the shared
    // secret, unexpired, with the login user in "sub".
    std::string verify_err;
    if (!state->cfg.verifier->Verify(login_req.token(), NowMs(), &user_id, &verify_err)) {
      Logger::Instance().Warn("voice login rejected: " + verify_err);
      chirp::auth::LoginResponse resp;
      resp.set_code(chirp::common::AUTH_FAILED);
      resp.set_server_time(NowMs());
      SendPacket(session, chirp::gateway::LOGIN_RESP, pkt.sequence(), resp.SerializeAsString());
      return;
    }
  } else {
    // Scaffolding login: treat token as user_id.
    user_id = login_req.token();
  }

  if (user_id.empty()) {
    chirp::auth::LoginResponse resp;
    resp.set_code(chirp::common::INVALID_PARAM);
    resp.set_server_time(NowMs());
    SendPacket(session, chirp::gateway::LOGIN_RESP, pkt.sequence(), resp.SerializeAsString());
    return;
  }

  // Kick the previous session before rebinding: voice is one connection per
  // user, so the old session must leave its room (with the LEFT broadcast)
  // right away instead of waiting for the kernel to notice the dead socket.
  std::shared_ptr<chirp::network::Session> old;
  {
    std::lock_guard<std::mutex> lock(state->mu);
    auto it = state->user_to_session.find(user_id);
    if (it != state->user_to_session.end()) {
      old = it->second.lock();
    }
  }
  if (old && old.get() != session.get()) {
    chirp::auth::KickNotify kick;
    kick.set_reason("login from another device");
    SendPacket(old, chirp::gateway::KICK_NOTIFY, 0, kick.SerializeAsString());
    HandleDisconnect(state, old);  // idempotent: session_to_user is erased first
    old->Close();
  }

  BindSession(state, session, user_id);
  {
    std::lock_guard<std::mutex> lock(state->mu);
    state->authenticated_sessions.insert(session.get());
  }
  CHIRP_COUNTER("chirp_voice_logins_total", 1);

  chirp::auth::LoginResponse resp;
  resp.set_code(chirp::common::OK);
  resp.set_user_id(user_id);
  resp.set_session_id("voice_session_" + RandomHex(8));
  resp.set_kick_previous(static_cast<bool>(old));
  resp.mutable_kick()->set_reason("login from another device");
  resp.set_server_time(NowMs());
  SendPacket(session, chirp::gateway::LOGIN_RESP, pkt.sequence(), resp.SerializeAsString());
}

// Fills a join response with the configured TURN/STUN access: one IceServer
// carrying the comma-separated urls, plus coturn REST short-term credentials
// when a static secret is set (STUN-only otherwise, empty username/
// credential).
void AppendIceServers(const std::shared_ptr<VoiceState>& state,
                      const std::string& user_id,
                      chirp::voice::JoinRoomResponse* resp) {
  if (state->cfg.turn_uri.empty()) {
    return;
  }
  chirp::voice::IceServer* ice = resp->add_ice_servers();
  for (size_t pos = 0; pos < state->cfg.turn_uri.size();) {
    const size_t comma = state->cfg.turn_uri.find(',', pos);
    const size_t end = comma == std::string::npos ? state->cfg.turn_uri.size() : comma;
    std::string url = state->cfg.turn_uri.substr(pos, end - pos);
    while (!url.empty() && url.front() == ' ') {
      url.erase(url.begin());
    }
    while (!url.empty() && url.back() == ' ') {
      url.pop_back();
    }
    if (!url.empty()) {
      ice->add_urls(url);
    }
    if (comma == std::string::npos) {
      break;
    }
    pos = end + 1;
  }
  if (!state->cfg.turn_secret.empty()) {
    const int64_t expiry_unix = NowMs() / 1000 + state->cfg.turn_credential_ttl_seconds;
    const std::string username = MakeTurnUsername(expiry_unix, user_id);
    ice->set_username(username);
    ice->set_credential(MakeTurnCredential(state->cfg.turn_secret, username));
  }
}

chirp::voice::MediaTier MediaTierForRoom(int32_t participant_count) {
  return participant_count <= kFullMixMaxParticipants ? chirp::voice::FULL_MIX
                                                      : chirp::voice::FORWARD_BYPASS;
}

int32_t RtcpFeedbackMsForTier(chirp::voice::MediaTier tier) {
  return tier == chirp::voice::FULL_MIX ? kFullMixRtcpFeedbackMs
                                        : kForwardBypassRtcpFeedbackMs;
}

void HandleCreateRoom(const std::shared_ptr<VoiceState>& state,
                      const std::shared_ptr<chirp::network::Session>& session,
                      const chirp::gateway::Packet& pkt) {
  chirp::voice::CreateRoomRequest req;
  if (!req.ParseFromArray(pkt.body().data(), static_cast<int>(pkt.body().size()))) {
    chirp::voice::CreateRoomResponse resp;
    resp.set_code(chirp::common::INVALID_PARAM);
    resp.set_server_time(NowMs());
    SendPacket(session, chirp::gateway::CREATE_ROOM_RESP, pkt.sequence(), resp.SerializeAsString());
    return;
  }

  // Audit 2026-11-11: CREATE_ROOM was reachable unauthenticated in JWT mode.
  // The gate pins the moderating host identity to the session's bound user.
  chirp::voice::CreateRoomResponse auth_resp;
  const std::optional<std::string> authorized = AuthorizeActor(state, session, pkt,
                                                               chirp::gateway::CREATE_ROOM_RESP,
                                                               req.user_id(), &auth_resp);
  if (!authorized.has_value()) {
    return;
  }
  const std::string actor = *authorized;

  std::string room_id = "room_" + RandomHex(8);
  auto room = std::make_shared<VoiceRoom>();
  room->room_id = room_id;
  room->room_type = req.room_type();
  room->room_name = req.room_name();
  room->max_participants = req.max_participants();
  room->created_at = NowMs();
  room->host_user_id = actor;  // creator moderates the speaking queue

  {
    std::lock_guard<std::mutex> lock(state->mu);
    state->rooms[room_id] = room;
  }

  chirp::voice::CreateRoomResponse resp;
  resp.set_code(chirp::common::OK);
  resp.set_room_id(room_id);
  resp.set_server_time(NowMs());
  SendPacket(session, chirp::gateway::CREATE_ROOM_RESP, pkt.sequence(), resp.SerializeAsString());
}

void HandleJoinRoom(const std::shared_ptr<VoiceState>& state,
                    const std::shared_ptr<chirp::network::Session>& session,
                    const chirp::gateway::Packet& pkt) {
  chirp::voice::JoinRoomRequest req;
  if (!req.ParseFromArray(pkt.body().data(), static_cast<int>(pkt.body().size()))) {
    chirp::voice::JoinRoomResponse resp;
    resp.set_code(chirp::common::INVALID_PARAM);
    resp.set_server_time(NowMs());
    SendPacket(session, chirp::gateway::JOIN_ROOM_RESP, pkt.sequence(), resp.SerializeAsString());
    return;
  }

  chirp::voice::JoinRoomResponse auth_resp;
  const std::optional<std::string> authorized = AuthorizeActor(state, session, pkt,
                                                               chirp::gateway::JOIN_ROOM_RESP,
                                                               req.user_id(), &auth_resp);
  if (!authorized.has_value()) {
    return;
  }
  const std::string actor = *authorized;

  std::shared_ptr<VoiceRoom> room;
  {
    std::lock_guard<std::mutex> lock(state->mu);
    auto it = state->rooms.find(req.room_id());
    if (it == state->rooms.end()) {
      chirp::voice::JoinRoomResponse resp;
      resp.set_code(chirp::common::USER_NOT_FOUND);  // Room not found
      resp.set_server_time(NowMs());
      SendPacket(session, chirp::gateway::JOIN_ROOM_RESP, pkt.sequence(), resp.SerializeAsString());
      return;
    }
    room = it->second;
  }

  // Capacity check before any state mutation: a rejected join must leave the
  // user's previous room membership untouched.
  {
    std::lock_guard<std::mutex> lock(room->mu);
    if (room->max_participants > 0 && static_cast<int32_t>(room->participants.size()) >= room->max_participants) {
      chirp::voice::JoinRoomResponse resp;
      resp.set_code(chirp::common::INTERNAL_ERROR);  // Room full
      resp.set_server_time(NowMs());
      SendPacket(session, chirp::gateway::JOIN_ROOM_RESP, pkt.sequence(), resp.SerializeAsString());
      return;
    }
  }

  // Remove from the previous room if any. The teardown reuses the same steps
  // as leave/disconnect (audit 2026-11-11): a bare participant erase left the
  // switcher holding the mic/queue spot and the previous room never heard a
  // LEFT notify. Broadcasts run outside state->mu (BroadcastToRoom locks it).
  std::shared_ptr<VoiceRoom> prev_room;
  {
    std::lock_guard<std::mutex> lock(state->mu);
    auto prev_room_it = state->user_to_room.find(actor);
    if (prev_room_it != state->user_to_room.end()) {
      auto prev_room_it2 = state->rooms.find(prev_room_it->second);
      if (prev_room_it2 != state->rooms.end()) {
        prev_room = prev_room_it2->second;
        std::lock_guard<std::mutex> room_lock(prev_room->mu);
        prev_room->participants.erase(actor);
      }
    }
    state->user_to_room[actor] = req.room_id();
  }
  if (prev_room && prev_room->room_id != req.room_id()) {
    if (DetachFromMicQueue(prev_room.get(), actor)) {
      BroadcastMicQueueState(state, prev_room, actor);
    }
    chirp::voice::ParticipantLeftNotify left_notify;
    left_notify.set_room_id(prev_room->room_id);
    left_notify.set_user_id(actor);
    left_notify.set_timestamp(NowMs());
    BroadcastToRoom(prev_room, chirp::gateway::PARTICIPANT_LEFT_NOTIFY,
                    left_notify.SerializeAsString(), state, actor);
    MaybeReclaimRoom(state, prev_room, prev_room->room_id);
  }

  // Add participant to room
  std::vector<std::string> existing_participants;
  {
    std::lock_guard<std::mutex> lock(room->mu);
    chirp::voice::ParticipantInfo participant;
    participant.set_user_id(actor);
    participant.set_state(chirp::voice::CONNECTED);
    participant.set_joined_at(NowMs());
    room->participants[actor] = participant;

    for (const auto& kv : room->participants) {
      existing_participants.push_back(kv.first);
    }
  }

  BindSession(state, session, actor);

  // Notify existing participants
  chirp::voice::ParticipantJoinedNotify joined_notify;
  joined_notify.set_room_id(req.room_id());
  joined_notify.mutable_participant()->set_user_id(actor);
  joined_notify.mutable_participant()->set_state(chirp::voice::CONNECTED);
  joined_notify.mutable_participant()->set_joined_at(NowMs());
  joined_notify.set_timestamp(NowMs());
  BroadcastToRoom(room, chirp::gateway::PARTICIPANT_JOINED_NOTIFY, joined_notify.SerializeAsString(), state, actor);

  chirp::voice::JoinRoomResponse resp;
  resp.set_code(chirp::common::OK);
  resp.set_room_id(req.room_id());
  resp.set_sdp_answer(req.sdp_offer());  // In production, this would be actual SDP answer
  for (const auto& pid : existing_participants) {
    resp.add_participant_ids(pid);
  }
  // Room-size tier (VOICE-RT bypass tiers): the count includes the joiner.
  const chirp::voice::MediaTier tier =
      MediaTierForRoom(static_cast<int32_t>(existing_participants.size()));
  resp.set_media_tier(tier);
  resp.set_rtcp_feedback_ms(RtcpFeedbackMsForTier(tier));
  resp.set_server_time(NowMs());
  AppendIceServers(state, actor, &resp);
  SendPacket(session, chirp::gateway::JOIN_ROOM_RESP, pkt.sequence(), resp.SerializeAsString());
}

void MaybeReclaimRoom(const std::shared_ptr<VoiceState>& state,
                      const std::shared_ptr<VoiceRoom>& room,
                      const std::string& room_id) {
  // Nesting follows the established state->mu -> room->mu order, so a joiner
  // racing this leave either lands before the erase (the room survives with
  // them in it) or after (they find no room and join fails).
  std::lock_guard<std::mutex> lock(state->mu);
  std::lock_guard<std::mutex> room_lock(room->mu);
  auto it = state->rooms.find(room_id);
  if (it != state->rooms.end() && it->second == room && room->participants.empty()) {
    state->rooms.erase(it);
  }
}

void HandleLeaveRoom(const std::shared_ptr<VoiceState>& state,
                     const std::shared_ptr<chirp::network::Session>& session,
                     const chirp::gateway::Packet& pkt) {
  chirp::voice::LeaveRoomRequest req;
  if (!req.ParseFromArray(pkt.body().data(), static_cast<int>(pkt.body().size()))) {
    chirp::voice::LeaveRoomResponse resp;
    resp.set_code(chirp::common::INVALID_PARAM);
    resp.set_server_time(NowMs());
    SendPacket(session, chirp::gateway::LEAVE_ROOM_RESP, pkt.sequence(), resp.SerializeAsString());
    return;
  }

  // Audit 2026-11-11: LEAVE_ROOM ran without any identity check, so an
  // unauthenticated JWT-mode frame could drive a bound user out of their
  // room. The gate also rejects a bound session claiming someone else's id.
  // Follow-up 2026-11-14: every cleanup step below runs on the gate's bound
  // identity, and an empty claim is rejected outright - a leave carrying no
  // usable identity names no membership to tear down.
  chirp::voice::LeaveRoomResponse auth_resp;
  const std::optional<std::string> authorized = AuthorizeActor(state, session, pkt,
                                                               chirp::gateway::LEAVE_ROOM_RESP,
                                                               req.user_id(), &auth_resp);
  if (!authorized.has_value()) {
    return;
  }
  const std::string actor = *authorized;
  if (actor.empty()) {
    chirp::voice::LeaveRoomResponse resp;
    resp.set_code(chirp::common::INVALID_PARAM);
    resp.set_server_time(NowMs());
    SendPacket(session, chirp::gateway::LEAVE_ROOM_RESP, pkt.sequence(), resp.SerializeAsString());
    return;
  }

  // The member index decides whether this leave names a real seat (audit
  // follow-up 2026-11-14): a user sitting in another room - or in none -
  // must not have their index entry erased for this room, and a live room
  // must not run its teardown for a non-member. Only a leave naming a room
  // that is already gone stays idempotent-OK (client retries after a
  // reclaim or disconnect).
  std::shared_ptr<VoiceRoom> room;
  bool member = false;
  {
    std::lock_guard<std::mutex> lock(state->mu);
    auto idx = state->user_to_room.find(actor);
    if (idx != state->user_to_room.end() && idx->second == req.room_id()) {
      state->user_to_room.erase(idx);  // stale entry if the room vanished below
      member = true;
    }
    auto it = state->rooms.find(req.room_id());
    if (it != state->rooms.end()) {
      room = it->second;
    }
  }
  if (!member) {
    chirp::voice::LeaveRoomResponse resp;
    // Idempotent only when the target room itself is gone; a live room
    // refuses a non-member's leave.
    resp.set_code(room ? chirp::common::INVALID_PARAM : chirp::common::OK);
    resp.set_server_time(NowMs());
    SendPacket(session, chirp::gateway::LEAVE_ROOM_RESP, pkt.sequence(), resp.SerializeAsString());
    return;
  }
  if (!room) {
    // The indexed room was reclaimed under us: nothing left to tear down.
    chirp::voice::LeaveRoomResponse resp;
    resp.set_code(chirp::common::OK);
    resp.set_server_time(NowMs());
    SendPacket(session, chirp::gateway::LEAVE_ROOM_RESP, pkt.sequence(), resp.SerializeAsString());
    return;
  }

  {
    std::lock_guard<std::mutex> lock(room->mu);
    room->participants.erase(actor);
  }

  // Pull the leaver off the speaking queue / clear the floor if they held it
  // (VOICE-RT mic-queue mode); the room state change fans out separately.
  if (DetachFromMicQueue(room.get(), actor)) {
    BroadcastMicQueueState(state, room, actor);
  }

  // An emptied room is reclaimed: state->rooms must not grow forever.
  MaybeReclaimRoom(state, room, req.room_id());

  // Notify other participants
  chirp::voice::ParticipantLeftNotify left_notify;
  left_notify.set_room_id(req.room_id());
  left_notify.set_user_id(actor);
  left_notify.set_timestamp(NowMs());
  BroadcastToRoom(room, chirp::gateway::PARTICIPANT_LEFT_NOTIFY, left_notify.SerializeAsString(), state, actor);

  chirp::voice::LeaveRoomResponse resp;
  resp.set_code(chirp::common::OK);
  resp.set_server_time(NowMs());
  SendPacket(session, chirp::gateway::LEAVE_ROOM_RESP, pkt.sequence(), resp.SerializeAsString());
}

// Shared lookup for the signaling relays (duplicates the same block that used
// to sit inside each ICE/SDP handler).
std::shared_ptr<VoiceRoom> FindRoom(const std::shared_ptr<VoiceState>& state,
                                    const std::string& room_id) {
  std::lock_guard<std::mutex> lock(state->mu);
  auto it = state->rooms.find(room_id);
  return it == state->rooms.end() ? nullptr : it->second;
}

// Triple gate for the ICE/SDP signaling relays (audit 2026-11-11): the sender
// must be logged in (JWT mode), claim its own bound identity and hold a seat
// in the room - previously any frame with a guessed room id relayed through.
// Scaffold mode keeps the legacy self-reported pass-through, so only the
// participant check bites there. Relays carry no response frame, failures
// drop silently.
bool RelaySenderAllowed(const std::shared_ptr<VoiceState>& state,
                        const std::shared_ptr<chirp::network::Session>& session,
                        VoiceRoom* room, const std::string& claimed_user) {
  const bool requires_login = state->cfg.verifier && state->cfg.verifier->enabled();
  std::string bound_user;
  bool authenticated = false;
  {
    std::lock_guard<std::mutex> lock(state->mu);
    authenticated = state->authenticated_sessions.count(session.get()) > 0;
    if (authenticated) {
      auto it = state->session_to_user.find(session.get());
      if (it != state->session_to_user.end()) {
        bound_user = it->second;
      }
    }
  }
  if (requires_login && !authenticated) {
    return false;
  }
  if (authenticated && claimed_user != bound_user) {
    return false;
  }
  std::lock_guard<std::mutex> room_lock(room->mu);
  return room->participants.count(claimed_user) > 0;
}

// Derived presence state: deafened wins over muted wins over plain connected,
// so unmuting the mic while deafened keeps the participant DEAFENED.
chirp::voice::ParticipantState DeriveParticipantState(bool muted, bool deafened) {
  if (deafened) {
    return chirp::voice::DEAFENED;
  }
  if (muted) {
    return chirp::voice::MUTED;
  }
  return chirp::voice::CONNECTED;
}

// Shared kernel for SET_MUTE/SET_DEAFEN: validates, flips the flag on the
// participant, derives the state enum and notifies the other participants.
// The requester's own confirmation is the RESP, not the broadcast.
template <typename ReqT, typename RespT>
void SetParticipantFlag(const std::shared_ptr<VoiceState>& state,
                        const std::shared_ptr<chirp::network::Session>& session,
                        const chirp::gateway::Packet& pkt,
                        chirp::gateway::MsgID resp_id,
                        bool is_deafen) {
  RespT resp;
  ReqT req;
  if (!req.ParseFromArray(pkt.body().data(), static_cast<int>(pkt.body().size()))) {
    resp.set_code(chirp::common::INVALID_PARAM);
    resp.set_server_time(NowMs());
    SendPacket(session, resp_id, pkt.sequence(), resp.SerializeAsString());
    return;
  }

  if (!AuthorizeActor(state, session, pkt, resp_id, req.user_id(), &resp).has_value()) {
    return;
  }

  // SetMuteRequest carries `muted`, SetDeafenRequest carries `deafened`;
  // pick the field the concrete request type actually has.
  const bool requested = [&] {
    if constexpr (requires { req.muted(); }) {
      return req.muted();
    } else {
      return req.deafened();
    }
  }();

  const auto room = FindRoom(state, req.room_id());
  if (!room) {
    resp.set_code(chirp::common::USER_NOT_FOUND);  // room not found
    resp.set_server_time(NowMs());
    SendPacket(session, resp_id, pkt.sequence(), resp.SerializeAsString());
    return;
  }

  bool broadcast_needed = false;
  {
    std::lock_guard<std::mutex> lock(room->mu);
    auto it = room->participants.find(req.user_id());
    if (it == room->participants.end()) {
      broadcast_needed = false;
    } else {
      if (is_deafen) {
        it->second.set_deafened(requested);
      } else {
        it->second.set_muted(requested);
      }
      it->second.set_state(DeriveParticipantState(it->second.muted(), it->second.deafened()));
      broadcast_needed = true;
    }
  }
  if (!broadcast_needed) {
    resp.set_code(chirp::common::USER_NOT_FOUND);  // not a participant
    resp.set_server_time(NowMs());
    SendPacket(session, resp_id, pkt.sequence(), resp.SerializeAsString());
    return;
  }

  resp.set_code(chirp::common::OK);
  resp.set_server_time(NowMs());
  SendPacket(session, resp_id, pkt.sequence(), resp.SerializeAsString());

  chirp::voice::ParticipantStateChangedNotify notify;
  notify.set_room_id(req.room_id());
  notify.set_user_id(req.user_id());
  {
    std::lock_guard<std::mutex> lock(room->mu);
    auto it = room->participants.find(req.user_id());
    if (it != room->participants.end()) {
      notify.set_state(it->second.state());
    }
  }
  notify.set_timestamp(NowMs());
  BroadcastToRoom(room, chirp::gateway::PARTICIPANT_STATE_CHANGED_NOTIFY,
                  notify.SerializeAsString(), state, req.user_id());
}

void HandleSetMute(const std::shared_ptr<VoiceState>& state,
                   const std::shared_ptr<chirp::network::Session>& session,
                   const chirp::gateway::Packet& pkt) {
  SetParticipantFlag<chirp::voice::SetMuteRequest, chirp::voice::SetMuteResponse>(
      state, session, pkt, chirp::gateway::SET_MUTE_RESP, false);
}

void HandleSetDeafen(const std::shared_ptr<VoiceState>& state,
                     const std::shared_ptr<chirp::network::Session>& session,
                     const chirp::gateway::Packet& pkt) {
  SetParticipantFlag<chirp::voice::SetDeafenRequest, chirp::voice::SetDeafenResponse>(
      state, session, pkt, chirp::gateway::SET_DEAFEN_RESP, true);
}

// ---------------------------------------------------------------------------
// Speaking queue (VOICE-RT mic-queue mode). Rooms run MIC_FREE by default; the host
// can switch to MIC_MANAGED where only the mic holder speaks and applicants
// wait in a FIFO. Every mutation fans a MicQueueStateNotify to the room (the
// acting user reads the outcome from their RESP, which carries the same
// snapshot minus the queue list).
// ---------------------------------------------------------------------------

void BroadcastMicQueueState(const std::shared_ptr<VoiceState>& state,
                            const std::shared_ptr<VoiceRoom>& room,
                            const std::string& exclude_user) {
  chirp::voice::MicQueueStateNotify notify;
  notify.set_room_id(room->room_id);
  {
    std::lock_guard<std::mutex> lock(room->mu);
    notify.set_mode(room->mic_mode);
    notify.set_holder_user_id(room->mic_holder_user_id);
    for (const auto& uid : room->mic_queue) {
      notify.add_queue_user_ids(uid);
    }
  }
  notify.set_timestamp(NowMs());
  BroadcastToRoom(room, chirp::gateway::MIC_QUEUE_STATE_NOTIFY,
                  notify.SerializeAsString(), state, exclude_user);
}

// Fills the shared ack fields (holder + queue depth) from the current state.
// Caller holds no lock; the room lock is taken here.
void FillMicQueueSnapshot(const std::shared_ptr<VoiceRoom>& room,
                          chirp::voice::MicQueueResponse* resp) {
  std::lock_guard<std::mutex> lock(room->mu);
  resp->set_holder_user_id(room->mic_holder_user_id);
  resp->set_queue_depth(static_cast<int32_t>(room->mic_queue.size()));
}

bool DetachFromMicQueue(VoiceRoom* room, const std::string& user_id) {
  bool changed = false;
  {
    std::lock_guard<std::mutex> lock(room->mu);
    for (auto it = room->mic_queue.begin(); it != room->mic_queue.end(); ++it) {
      if (*it == user_id) {
        room->mic_queue.erase(it);
        changed = true;
        break;
      }
    }
    if (room->mic_holder_user_id == user_id) {
      room->mic_holder_user_id.clear();
      changed = true;
    }
    // The moderation setup belongs to the host: when they walk, the room
    // falls back to free speech rather than stranding a managed room that
    // nobody can approve in.
    if (room->host_user_id == user_id &&
        (room->mic_mode != chirp::voice::MIC_FREE || !room->mic_queue.empty())) {
      room->mic_mode = chirp::voice::MIC_FREE;
      room->mic_queue.clear();
      room->mic_holder_user_id.clear();
      changed = true;
    }
  }
  return changed;
}

// Host check shared by the three host-only ops (mode switch, approve, grant).
// There is no PERMISSION_DENIED code in common.proto; the established
// permission failure here is AUTH_FAILED.
bool RequireHost(const std::shared_ptr<VoiceRoom>& room,
                 const std::string& actor,
                 chirp::voice::MicQueueResponse* resp) {
  std::lock_guard<std::mutex> lock(room->mu);
  if (room->host_user_id == actor) {
    return true;
  }
  resp->set_code(chirp::common::AUTH_FAILED);
  resp->set_server_time(NowMs());
  return false;
}

void HandleSetMicMode(const std::shared_ptr<VoiceState>& state,
                      const std::shared_ptr<chirp::network::Session>& session,
                      const chirp::gateway::Packet& pkt) {
  chirp::voice::SetMicModeRequest req;
  chirp::voice::MicQueueResponse resp;
  if (!req.ParseFromArray(pkt.body().data(), static_cast<int>(pkt.body().size())) ||
      (req.mode() != chirp::voice::MIC_FREE && req.mode() != chirp::voice::MIC_MANAGED)) {
    resp.set_code(chirp::common::INVALID_PARAM);
    resp.set_server_time(NowMs());
    SendPacket(session, chirp::gateway::SET_MIC_MODE_RESP, pkt.sequence(), resp.SerializeAsString());
    return;
  }
  if (!AuthorizeActor(state, session, pkt, chirp::gateway::SET_MIC_MODE_RESP,
                      req.user_id(), &resp).has_value()) {
    return;
  }

  const auto room = FindRoom(state, req.room_id());
  if (!room) {
    resp.set_code(chirp::common::USER_NOT_FOUND);  // room not found
    resp.set_server_time(NowMs());
    SendPacket(session, chirp::gateway::SET_MIC_MODE_RESP, pkt.sequence(), resp.SerializeAsString());
    return;
  }
  if (!RequireHost(room, req.user_id(), &resp)) {
    SendPacket(session, chirp::gateway::SET_MIC_MODE_RESP, pkt.sequence(), resp.SerializeAsString());
    return;
  }

  bool changed = false;
  {
    std::lock_guard<std::mutex> lock(room->mu);
    if (room->mic_mode != req.mode()) {
      room->mic_mode = req.mode();
      // Leaving managed mode retires the whole queue; the floor clears too.
      room->mic_queue.clear();
      room->mic_holder_user_id.clear();
      changed = true;
    }
  }

  FillMicQueueSnapshot(room, &resp);
  resp.set_code(chirp::common::OK);
  resp.set_server_time(NowMs());
  SendPacket(session, chirp::gateway::SET_MIC_MODE_RESP, pkt.sequence(), resp.SerializeAsString());
  if (changed) {
    BroadcastMicQueueState(state, room, req.user_id());
  }
}

void HandleMicQueueApply(const std::shared_ptr<VoiceState>& state,
                         const std::shared_ptr<chirp::network::Session>& session,
                         const chirp::gateway::Packet& pkt) {
  chirp::voice::MicQueueApplyRequest req;
  chirp::voice::MicQueueResponse resp;
  if (!req.ParseFromArray(pkt.body().data(), static_cast<int>(pkt.body().size()))) {
    resp.set_code(chirp::common::INVALID_PARAM);
    resp.set_server_time(NowMs());
    SendPacket(session, chirp::gateway::MIC_QUEUE_APPLY_RESP, pkt.sequence(), resp.SerializeAsString());
    return;
  }
  if (!AuthorizeActor(state, session, pkt, chirp::gateway::MIC_QUEUE_APPLY_RESP,
                      req.user_id(), &resp).has_value()) {
    return;
  }

  const auto room = FindRoom(state, req.room_id());
  if (!room) {
    resp.set_code(chirp::common::USER_NOT_FOUND);  // room not found
    resp.set_server_time(NowMs());
    SendPacket(session, chirp::gateway::MIC_QUEUE_APPLY_RESP, pkt.sequence(), resp.SerializeAsString());
    return;
  }

  bool joined = false;
  {
    std::lock_guard<std::mutex> lock(room->mu);
    if (room->participants.find(req.user_id()) == room->participants.end()) {
      resp.set_code(chirp::common::USER_NOT_FOUND);  // not a participant
      resp.set_server_time(NowMs());
      SendPacket(session, chirp::gateway::MIC_QUEUE_APPLY_RESP, pkt.sequence(), resp.SerializeAsString());
      return;
    }
    // A free-for-all room has no queue; applying is a client bug.
    if (room->mic_mode != chirp::voice::MIC_MANAGED) {
      resp.set_code(chirp::common::INVALID_PARAM);
      resp.set_server_time(NowMs());
      SendPacket(session, chirp::gateway::MIC_QUEUE_APPLY_RESP, pkt.sequence(), resp.SerializeAsString());
      return;
    }
    // Idempotent: holding the floor or already waiting just re-acks.
    if (room->mic_holder_user_id != req.user_id() &&
        std::find(room->mic_queue.begin(), room->mic_queue.end(), req.user_id()) ==
            room->mic_queue.end()) {
      room->mic_queue.push_back(req.user_id());
      joined = true;
    }
  }

  FillMicQueueSnapshot(room, &resp);
  resp.set_code(chirp::common::OK);
  resp.set_server_time(NowMs());
  SendPacket(session, chirp::gateway::MIC_QUEUE_APPLY_RESP, pkt.sequence(), resp.SerializeAsString());
  if (joined) {
    BroadcastMicQueueState(state, room, req.user_id());
  }
}

// Approve pops the queue into the floor. Approving while someone still holds
// the mic displaces them (host judgement call, same as a grant).
void HandleMicQueueApprove(const std::shared_ptr<VoiceState>& state,
                           const std::shared_ptr<chirp::network::Session>& session,
                           const chirp::gateway::Packet& pkt) {
  chirp::voice::MicQueueApproveRequest req;
  chirp::voice::MicQueueResponse resp;
  if (!req.ParseFromArray(pkt.body().data(), static_cast<int>(pkt.body().size()))) {
    resp.set_code(chirp::common::INVALID_PARAM);
    resp.set_server_time(NowMs());
    SendPacket(session, chirp::gateway::MIC_QUEUE_APPROVE_RESP, pkt.sequence(), resp.SerializeAsString());
    return;
  }
  if (!AuthorizeActor(state, session, pkt, chirp::gateway::MIC_QUEUE_APPROVE_RESP,
                      req.user_id(), &resp).has_value()) {
    return;
  }

  const auto room = FindRoom(state, req.room_id());
  if (!room) {
    resp.set_code(chirp::common::USER_NOT_FOUND);  // room not found
    resp.set_server_time(NowMs());
    SendPacket(session, chirp::gateway::MIC_QUEUE_APPROVE_RESP, pkt.sequence(), resp.SerializeAsString());
    return;
  }
  if (!RequireHost(room, req.user_id(), &resp)) {
    SendPacket(session, chirp::gateway::MIC_QUEUE_APPROVE_RESP, pkt.sequence(), resp.SerializeAsString());
    return;
  }

  {
    std::lock_guard<std::mutex> lock(room->mu);
    std::string target = req.target_user_id();
    if (target.empty()) {
      if (room->mic_queue.empty()) {
        resp.set_code(chirp::common::INVALID_PARAM);  // nothing to approve
        resp.set_server_time(NowMs());
        SendPacket(session, chirp::gateway::MIC_QUEUE_APPROVE_RESP, pkt.sequence(), resp.SerializeAsString());
        return;
      }
      target = room->mic_queue.front();
      room->mic_queue.erase(room->mic_queue.begin());
    } else {
      auto it = std::find(room->mic_queue.begin(), room->mic_queue.end(), target);
      if (it == room->mic_queue.end()) {
        resp.set_code(chirp::common::USER_NOT_FOUND);  // not an applicant
        resp.set_server_time(NowMs());
        SendPacket(session, chirp::gateway::MIC_QUEUE_APPROVE_RESP, pkt.sequence(), resp.SerializeAsString());
        return;
      }
      room->mic_queue.erase(it);
    }
    room->mic_holder_user_id = target;
  }

  FillMicQueueSnapshot(room, &resp);
  resp.set_code(chirp::common::OK);
  resp.set_server_time(NowMs());
  SendPacket(session, chirp::gateway::MIC_QUEUE_APPROVE_RESP, pkt.sequence(), resp.SerializeAsString());
  BroadcastMicQueueState(state, room, req.user_id());
}

// Stepping off the mic: the holder steps down, or the host pulls them off.
// Nobody else.
void HandleMicQueueRelease(const std::shared_ptr<VoiceState>& state,
                           const std::shared_ptr<chirp::network::Session>& session,
                           const chirp::gateway::Packet& pkt) {
  chirp::voice::MicQueueReleaseRequest req;
  chirp::voice::MicQueueResponse resp;
  if (!req.ParseFromArray(pkt.body().data(), static_cast<int>(pkt.body().size()))) {
    resp.set_code(chirp::common::INVALID_PARAM);
    resp.set_server_time(NowMs());
    SendPacket(session, chirp::gateway::MIC_QUEUE_RELEASE_RESP, pkt.sequence(), resp.SerializeAsString());
    return;
  }
  if (!AuthorizeActor(state, session, pkt, chirp::gateway::MIC_QUEUE_RELEASE_RESP,
                      req.user_id(), &resp).has_value()) {
    return;
  }

  const auto room = FindRoom(state, req.room_id());
  if (!room) {
    resp.set_code(chirp::common::USER_NOT_FOUND);  // room not found
    resp.set_server_time(NowMs());
    SendPacket(session, chirp::gateway::MIC_QUEUE_RELEASE_RESP, pkt.sequence(), resp.SerializeAsString());
    return;
  }

  bool released = false;
  {
    std::lock_guard<std::mutex> lock(room->mu);
    if (room->participants.find(req.user_id()) == room->participants.end()) {
      resp.set_code(chirp::common::USER_NOT_FOUND);  // not a participant
      resp.set_server_time(NowMs());
      SendPacket(session, chirp::gateway::MIC_QUEUE_RELEASE_RESP, pkt.sequence(), resp.SerializeAsString());
      return;
    }
    const bool is_host = room->host_user_id == req.user_id();
    if (!room->mic_holder_user_id.empty() && room->mic_holder_user_id != req.user_id() && !is_host) {
      resp.set_code(chirp::common::AUTH_FAILED);  // only the holder or the host
      resp.set_server_time(NowMs());
      SendPacket(session, chirp::gateway::MIC_QUEUE_RELEASE_RESP, pkt.sequence(), resp.SerializeAsString());
      return;
    }
    if (!room->mic_holder_user_id.empty()) {
      room->mic_holder_user_id.clear();
      released = true;
    }
  }

  FillMicQueueSnapshot(room, &resp);
  resp.set_code(chirp::common::OK);  // no holder: idempotent no-op ack
  resp.set_server_time(NowMs());
  SendPacket(session, chirp::gateway::MIC_QUEUE_RELEASE_RESP, pkt.sequence(), resp.SerializeAsString());
  if (released) {
    BroadcastMicQueueState(state, room, req.user_id());
  }
}

// Handing over the mic: the host hands the floor straight to a member,
// bypassing the queue.
void HandleMicQueueGrant(const std::shared_ptr<VoiceState>& state,
                         const std::shared_ptr<chirp::network::Session>& session,
                         const chirp::gateway::Packet& pkt) {
  chirp::voice::MicQueueGrantRequest req;
  chirp::voice::MicQueueResponse resp;
  if (!req.ParseFromArray(pkt.body().data(), static_cast<int>(pkt.body().size())) ||
      req.target_user_id().empty()) {
    resp.set_code(chirp::common::INVALID_PARAM);
    resp.set_server_time(NowMs());
    SendPacket(session, chirp::gateway::MIC_QUEUE_GRANT_RESP, pkt.sequence(), resp.SerializeAsString());
    return;
  }
  if (!AuthorizeActor(state, session, pkt, chirp::gateway::MIC_QUEUE_GRANT_RESP,
                      req.user_id(), &resp).has_value()) {
    return;
  }

  const auto room = FindRoom(state, req.room_id());
  if (!room) {
    resp.set_code(chirp::common::USER_NOT_FOUND);  // room not found
    resp.set_server_time(NowMs());
    SendPacket(session, chirp::gateway::MIC_QUEUE_GRANT_RESP, pkt.sequence(), resp.SerializeAsString());
    return;
  }
  if (!RequireHost(room, req.user_id(), &resp)) {
    SendPacket(session, chirp::gateway::MIC_QUEUE_GRANT_RESP, pkt.sequence(), resp.SerializeAsString());
    return;
  }

  {
    std::lock_guard<std::mutex> lock(room->mu);
    if (room->participants.find(req.target_user_id()) == room->participants.end()) {
      resp.set_code(chirp::common::USER_NOT_FOUND);  // grant target not in room
      resp.set_server_time(NowMs());
      SendPacket(session, chirp::gateway::MIC_QUEUE_GRANT_RESP, pkt.sequence(), resp.SerializeAsString());
      return;
    }
    // Granting someone already waiting pulls them off the queue.
    auto it = std::find(room->mic_queue.begin(), room->mic_queue.end(), req.target_user_id());
    if (it != room->mic_queue.end()) {
      room->mic_queue.erase(it);
    }
    room->mic_holder_user_id = req.target_user_id();
  }

  FillMicQueueSnapshot(room, &resp);
  resp.set_code(chirp::common::OK);
  resp.set_server_time(NowMs());
  SendPacket(session, chirp::gateway::MIC_QUEUE_GRANT_RESP, pkt.sequence(), resp.SerializeAsString());
  BroadcastMicQueueState(state, room, req.user_id());
}

void HandleGetRoomInfo(const std::shared_ptr<VoiceState>& state,
                       const std::shared_ptr<chirp::network::Session>& session,
                       const chirp::gateway::Packet& pkt) {
  chirp::voice::GetRoomInfoRequest req;
  chirp::voice::GetRoomInfoResponse resp;
  // GetRoomInfoRequest carries no user_id: the gate only checks that a
  // secret-configured session has LOGINed.
  if (!req.ParseFromArray(pkt.body().data(), static_cast<int>(pkt.body().size()))) {
    resp.set_code(chirp::common::INVALID_PARAM);
    SendPacket(session, chirp::gateway::GET_ROOM_INFO_RESP, pkt.sequence(), resp.SerializeAsString());
    return;
  }
  if (!AuthorizeActor(state, session, pkt, chirp::gateway::GET_ROOM_INFO_RESP, "", &resp).has_value()) {
    return;
  }

  const auto room = FindRoom(state, req.room_id());
  if (!room) {
    resp.set_code(chirp::common::USER_NOT_FOUND);  // room not found
    SendPacket(session, chirp::gateway::GET_ROOM_INFO_RESP, pkt.sequence(), resp.SerializeAsString());
    return;
  }

  resp.set_code(chirp::common::OK);
  resp.set_room_id(room->room_id);
  resp.set_max_participants(room->max_participants);
  {
    std::lock_guard<std::mutex> lock(room->mu);
    resp.set_room_name(room->room_name);
    resp.set_room_type(room->room_type);
    for (const auto& kv : room->participants) {
      *resp.add_participants() = kv.second;
    }
    // Speaking-queue snapshot (VOICE-RT mic-queue mode) for late joiners.
    resp.set_mic_mode(room->mic_mode);
    resp.set_mic_holder_user_id(room->mic_holder_user_id);
    for (const auto& uid : room->mic_queue) {
      resp.add_mic_queue_user_ids(uid);
    }
  }
  SendPacket(session, chirp::gateway::GET_ROOM_INFO_RESP, pkt.sequence(), resp.SerializeAsString());
}

void HandleGetUserRoom(const std::shared_ptr<VoiceState>& state,
                       const std::shared_ptr<chirp::network::Session>& session,
                       const chirp::gateway::Packet& pkt) {
  chirp::voice::GetUserRoomRequest req;
  chirp::voice::GetUserRoomResponse resp;
  if (!req.ParseFromArray(pkt.body().data(), static_cast<int>(pkt.body().size()))) {
    resp.set_code(chirp::common::INVALID_PARAM);
    SendPacket(session, chirp::gateway::GET_USER_ROOM_RESP, pkt.sequence(), resp.SerializeAsString());
    return;
  }
  if (!AuthorizeActor(state, session, pkt, chirp::gateway::GET_USER_ROOM_RESP, req.user_id(), &resp).has_value()) {
    return;
  }

  std::string room_id;
  {
    std::lock_guard<std::mutex> lock(state->mu);
    auto it = state->user_to_room.find(req.user_id());
    if (it != state->user_to_room.end()) {
      room_id = it->second;
    }
  }
  if (room_id.empty()) {
    resp.set_code(chirp::common::USER_NOT_FOUND);  // user not in any room
    SendPacket(session, chirp::gateway::GET_USER_ROOM_RESP, pkt.sequence(), resp.SerializeAsString());
    return;
  }

  const auto room = FindRoom(state, room_id);
  if (!room) {
    resp.set_code(chirp::common::USER_NOT_FOUND);
    SendPacket(session, chirp::gateway::GET_USER_ROOM_RESP, pkt.sequence(), resp.SerializeAsString());
    return;
  }

  resp.set_code(chirp::common::OK);
  resp.set_room_id(room_id);
  {
    std::lock_guard<std::mutex> lock(room->mu);
    auto it = room->participants.find(req.user_id());
    if (it != room->participants.end()) {
      *resp.mutable_participant() = it->second;
    }
  }
  SendPacket(session, chirp::gateway::GET_USER_ROOM_RESP, pkt.sequence(), resp.SerializeAsString());
}

void HandleIceCandidate(const std::shared_ptr<VoiceState>& state,
                        [[maybe_unused]] const std::shared_ptr<chirp::network::Session>& session,
                        const chirp::gateway::Packet& pkt) {
  chirp::voice::IceCandidateMessage msg;
  if (!msg.ParseFromArray(pkt.body().data(), static_cast<int>(pkt.body().size()))) {
    return;
  }

  const auto room = FindRoom(state, msg.room_id());
  if (!room || !RelaySenderAllowed(state, session, room.get(), msg.from_user_id())) {
    return;
  }

  // Relay the ICE candidate to the targeted participant, or broadcast to all
  // when no target is set (proto: "Empty for broadcast to all").
  if (msg.to_user_id().empty()) {
    BroadcastToRoom(room, chirp::gateway::ICE_CANDIDATE_MSG, pkt.body(), state);
  } else {
    RelayToUser(room, msg.to_user_id(), chirp::gateway::ICE_CANDIDATE_MSG, pkt.body(), state);
  }
}

void HandleSdpOffer(const std::shared_ptr<VoiceState>& state,
                    [[maybe_unused]] const std::shared_ptr<chirp::network::Session>& session,
                    const chirp::gateway::Packet& pkt) {
  chirp::voice::SdpOfferMessage msg;
  if (!msg.ParseFromArray(pkt.body().data(), static_cast<int>(pkt.body().size()))) {
    return;
  }

  const auto room = FindRoom(state, msg.room_id());
  if (!room || !RelaySenderAllowed(state, session, room.get(), msg.from_user_id())) {
    return;
  }

  // Relay the SDP offer to the targeted participant, or broadcast to all when
  // no target is set (proto: "Empty for broadcast to all").
  if (msg.to_user_id().empty()) {
    BroadcastToRoom(room, chirp::gateway::SDP_OFFER_MSG, pkt.body(), state);
  } else {
    RelayToUser(room, msg.to_user_id(), chirp::gateway::SDP_OFFER_MSG, pkt.body(), state);
  }
}

// SDP answers relay exactly like offers (targeted via to_user_id, broadcast
// when it is empty); without this the answer side of the mesh handshake had
// no server path at all.
void HandleSdpAnswer(const std::shared_ptr<VoiceState>& state,
                     [[maybe_unused]] const std::shared_ptr<chirp::network::Session>& session,
                     const chirp::gateway::Packet& pkt) {
  chirp::voice::SdpAnswerMessage msg;
  if (!msg.ParseFromArray(pkt.body().data(), static_cast<int>(pkt.body().size()))) {
    return;
  }

  const auto room = FindRoom(state, msg.room_id());
  if (!room || !RelaySenderAllowed(state, session, room.get(), msg.from_user_id())) {
    return;
  }

  if (msg.to_user_id().empty()) {
    BroadcastToRoom(room, chirp::gateway::SDP_ANSWER_MSG, pkt.body(), state);
  } else {
    RelayToUser(room, msg.to_user_id(), chirp::gateway::SDP_ANSWER_MSG, pkt.body(), state);
  }
}

void HandleDisconnect(const std::shared_ptr<VoiceState>& state,
                     const std::shared_ptr<chirp::network::Session>& session) {
  bool released = false;
  std::string user_id;
  std::string room_id;
  {
    std::lock_guard<std::mutex> lock(state->mu);
    auto it = state->session_to_user.find(session.get());
    if (it == state->session_to_user.end()) {
      return;  // never bound (or already released): idempotent re-entry
    }
    user_id = it->second;
    state->session_to_user.erase(it);
    state->authenticated_sessions.erase(session.get());
    state->session_to_last_seen_ms.erase(session.get());
    released = true;

    auto it2 = state->user_to_session.find(user_id);
    if (it2 != state->user_to_session.end()) {
      auto cur = it2->second.lock();
      if (!cur || cur.get() == session.get()) {
        state->user_to_session.erase(it2);
      }
    }

    auto it3 = state->user_to_room.find(user_id);
    if (it3 != state->user_to_room.end()) {
      room_id = it3->second;
      state->user_to_room.erase(it3);
    }
  }
  if (released) {
    CHIRP_GAUGE_DEC("chirp_voice_sessions");
  }

  if (!room_id.empty()) {
    std::shared_ptr<VoiceRoom> room;
    {
      std::lock_guard<std::mutex> lock(state->mu);
      auto it = state->rooms.find(room_id);
      if (it != state->rooms.end()) {
        room = it->second;
      }
    }

    if (room) {
      {
        std::lock_guard<std::mutex> lock(room->mu);
        room->participants.erase(user_id);
      }

      if (DetachFromMicQueue(room.get(), user_id)) {
        BroadcastMicQueueState(state, room, user_id);
      }

      // An emptied room is reclaimed: state->rooms must not grow forever.
      MaybeReclaimRoom(state, room, room_id);

      chirp::voice::ParticipantLeftNotify left_notify;
      left_notify.set_room_id(room_id);
      left_notify.set_user_id(user_id);
      left_notify.set_timestamp(NowMs());
      BroadcastToRoom(room, chirp::gateway::PARTICIPANT_LEFT_NOTIFY, left_notify.SerializeAsString(), state, user_id);
    }
  }

  // A CREATE that never saw a JOIN leaves a zero-participant room that no
  // leave/disconnect path can ever touch: it has no members, so the member
  // index holds nothing and MaybeReclaimRoom has no trigger (audit
  // follow-up 2026-11-14). Empty rooms still hosted by the departing user
  // die with their session; occupied ones keep their members and end at the
  // last leave, but lose the host's moderation setup right here (same
  // walk-out rule as a member leave, so a managed room is never stranded
  // without an approver).
  std::vector<std::shared_ptr<VoiceRoom>> hosted_occupied;
  {
    std::lock_guard<std::mutex> lock(state->mu);
    for (auto it = state->rooms.begin(); it != state->rooms.end();) {
      const std::shared_ptr<VoiceRoom>& orphan = it->second;
      std::lock_guard<std::mutex> room_lock(orphan->mu);
      if (orphan->host_user_id == user_id) {
        if (orphan->participants.empty()) {
          it = state->rooms.erase(it);
          continue;
        }
        hosted_occupied.push_back(orphan);
      }
      ++it;
    }
  }
  // Broadcasts run outside state->mu (BroadcastToRoom locks it).
  for (const auto& room : hosted_occupied) {
    if (DetachFromMicQueue(room.get(), user_id)) {
      BroadcastMicQueueState(state, room, user_id);
    }
  }
}

// Snapshots the idle sessions in one critical section: expired last_seen
// entries (plus any whose weak session already died) are collected/cleaned
// under state->mu, while HandleDisconnect/Close run strictly outside the
// lock. VoiceState is driven from a single io_context today, so the mutexes
// guard against future threading more than current races - keep it that way.
std::vector<std::pair<std::shared_ptr<chirp::network::Session>, std::string>>
CollectTimedOutSessions(const std::shared_ptr<VoiceState>& state, int64_t now_ms) {
  std::vector<std::pair<std::shared_ptr<chirp::network::Session>, std::string>> expired;
  std::lock_guard<std::mutex> lock(state->mu);
  for (auto it = state->session_to_last_seen_ms.begin();
       it != state->session_to_last_seen_ms.end();) {
    const bool timed_out = now_ms - it->second > state->cfg.heartbeat_timeout_ms;
    auto sess_it = state->user_to_session.end();
    // Resolve the session through the bound user (session pointer keys the
    // last_seen map; the strong ref lives in user_to_session).
    const auto user_it = state->session_to_user.find(it->first);
    if (user_it != state->session_to_user.end()) {
      sess_it = state->user_to_session.find(user_it->second);
    }
    std::shared_ptr<chirp::network::Session> sess =
        sess_it != state->user_to_session.end() ? sess_it->second.lock() : nullptr;
    if (!sess) {
      it = state->session_to_last_seen_ms.erase(it);  // session already gone
      continue;
    }
    if (timed_out) {
      expired.emplace_back(std::move(sess), user_it->second);
      it = state->session_to_last_seen_ms.erase(it);
    } else {
      ++it;
    }
  }
  return expired;
}

// Kicks connections that stopped sending anything (heartbeat included) for
// heartbeat_timeout_ms: same path as a socket disconnect (room removal +
// LEFT broadcast), then the session is closed.
void SweepHeartbeatTimeout(const std::shared_ptr<VoiceState>& state, int64_t now_ms) {
  if (state->cfg.heartbeat_timeout_ms <= 0) {
    return;
  }
  using chirp::common::Logger;
  for (auto& expired : CollectTimedOutSessions(state, now_ms)) {
    Logger::Instance().Info("voice session idle timeout: " + expired.second);
    HandleDisconnect(state, expired.first);
    expired.first->Close();
  }
}

void ScheduleHeartbeatSweep(const std::shared_ptr<asio::steady_timer>& timer,
                            const std::shared_ptr<VoiceState>& state) {
  timer->expires_after(std::chrono::seconds(5));
  timer->async_wait([timer, state](const std::error_code& ec) {
    if (ec) {
      return;  // timer cancelled (shutdown) - do not reschedule
    }
    SweepHeartbeatTimeout(state, NowMs());
    ScheduleHeartbeatSweep(timer, state);
  });
}

void HandlePacket(const std::shared_ptr<VoiceState>& state,
                  const std::shared_ptr<chirp::network::Session>& session,
                  std::string&& payload) {
  using chirp::common::Logger;

  chirp::gateway::Packet pkt;
  if (!pkt.ParseFromArray(payload.data(), static_cast<int>(payload.size()))) {
    Logger::Instance().Warn("failed to parse Packet from client");
    return;
  }
  CHIRP_COUNTER("chirp_voice_packets_total", 1);

  // Any traffic counts as liveness for the idle sweep (heartbeats are the
  // expected cadence, but a client busy with signaling should never be
  // reaped either).
  {
    std::lock_guard<std::mutex> lock(state->mu);
    state->session_to_last_seen_ms[session.get()] = NowMs();
  }

  switch (pkt.msg_id()) {
  case chirp::gateway::LOGIN_REQ:
    HandleLogin(state, session, pkt);
    break;
  case chirp::gateway::CREATE_ROOM_REQ:
    HandleCreateRoom(state, session, pkt);
    break;
  case chirp::gateway::JOIN_ROOM_REQ:
    HandleJoinRoom(state, session, pkt);
    break;
  case chirp::gateway::LEAVE_ROOM_REQ:
    HandleLeaveRoom(state, session, pkt);
    break;
  case chirp::gateway::ICE_CANDIDATE_MSG:
    HandleIceCandidate(state, session, pkt);
    break;
  case chirp::gateway::SDP_OFFER_MSG:
    HandleSdpOffer(state, session, pkt);
    break;
  case chirp::gateway::SDP_ANSWER_MSG:
    HandleSdpAnswer(state, session, pkt);
    break;
  case chirp::gateway::GET_ROOM_INFO_REQ:
    HandleGetRoomInfo(state, session, pkt);
    break;
  case chirp::gateway::GET_USER_ROOM_REQ:
    HandleGetUserRoom(state, session, pkt);
    break;
  case chirp::gateway::SET_MUTE_REQ:
    HandleSetMute(state, session, pkt);
    break;
  case chirp::gateway::SET_DEAFEN_REQ:
    HandleSetDeafen(state, session, pkt);
    break;
  case chirp::gateway::SET_MIC_MODE_REQ:
    HandleSetMicMode(state, session, pkt);
    break;
  case chirp::gateway::MIC_QUEUE_APPLY_REQ:
    HandleMicQueueApply(state, session, pkt);
    break;
  case chirp::gateway::MIC_QUEUE_APPROVE_REQ:
    HandleMicQueueApprove(state, session, pkt);
    break;
  case chirp::gateway::MIC_QUEUE_RELEASE_REQ:
    HandleMicQueueRelease(state, session, pkt);
    break;
  case chirp::gateway::MIC_QUEUE_GRANT_REQ:
    HandleMicQueueGrant(state, session, pkt);
    break;
  case chirp::gateway::HEARTBEAT_PING: {
    chirp::gateway::HeartbeatPing ping;
    if (!ping.ParseFromArray(pkt.body().data(), static_cast<int>(pkt.body().size()))) {
      Logger::Instance().Warn("failed to parse HeartbeatPing body");
      return;
    }

    chirp::gateway::HeartbeatPong pong;
    pong.set_timestamp(ping.timestamp());
    pong.set_server_time(NowMs());
    SendPacket(session, chirp::gateway::HEARTBEAT_PONG, pkt.sequence(), pong.SerializeAsString());
    break;
  }
  default:
    break;
  }
}
}  // namespace chirp::voice::direct
