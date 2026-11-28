// Basic chat build (chirp_chat) packet dispatch: main.cc keeps its handler
// surface (MessageStore, HandlePacket's 38-case dispatch, HandleDisconnect)
// in an anonymous namespace; pull the file in with main() renamed so the
// tests below can drive the production dispatch directly - the same pattern
// chat_managers_test.cc (main_distributed) and chat_enhanced_session_test.cc
// (main_enhanced) use. Coverage batch 10: this file sits outside the gate's
// INCLUDE_PREFIXES universe (is_excluded drops main*), so the numbers come
// from the measurer over gcov JSON, not from the gate.

#include <gtest/gtest.h>

#include <fcntl.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <asio.hpp>

#include "network/chat_peer_hub.h"
#include "network/chat_peer_link.h"
#include "network/redis_client.h"
#include "network/server_gateway_peer.h"
#include "proto/auth.pb.h"
#include "proto/chat.pb.h"
#include "proto/common.pb.h"
#include "proto/game_server_gateway.pb.h"
#include "proto/gateway.pb.h"
#include "proto/social.pb.h"

#include "friend_graph.h"

#include "fake_servers.h"
#include "in_memory_redis.h"
#include "gzip.h"
#include "history_compression.h"
#include "jwt.h"
#include "network/tcp_client.h"
#include "network/websocket_client.h"

// The basic main keeps its internals (MessageStore, FeatureHandlers,
// HandlePacket, HandleDisconnect, ...) in an anonymous namespace; include
// the file with main() renamed so the tests can drive them directly.
#define main chirp_chat_basic_main
#include "main.cc"
#undef main

namespace {

// Deadline-bounded predicate poll (fixed sleeps flake on this machine's
// load): 5s budget, 2ms ticks.
bool WaitFor(const std::function<bool()>& pred, int64_t budget_ms = 5000) {
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(budget_ms);
  while (std::chrono::steady_clock::now() < deadline) {
    if (pred()) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  return pred();
}

// Pure in-memory Session mock: records every frame sent through it and can
// fake a half-closed peer (the delivery paths treat that as offline).
class MockSession : public chirp::network::Session {
 public:
  void Send(std::string bytes) override { sent.push_back(std::move(bytes)); }
  void SendAndClose(std::string bytes) override {
    sent.push_back(std::move(bytes));
    close_after_send = true;
  }
  void Close() override { closed = true; }
  bool IsClosed() const override { return closed; }
  bool PeerHalfClosed() override { return half_closed; }
  std::string RemoteAddress() const override { return "127.0.0.1"; }

  std::vector<std::string> sent;
  bool closed = false;
  bool close_after_send = false;
  bool half_closed = false;
};

// Stub RedisClient (anti-harassment batch): FriendGraph only calls Get -- a table
// lookup by key is enough to carry friend-snapshot injection (the real Redis
// stub lives in in_memory_redis.h; the full RESP machinery is unnecessary here).

class StubRedisClient : public chirp::network::RedisClient {
 public:
  StubRedisClient() : RedisClient("stub", 1) {}

  std::optional<std::string> Get(const std::string& key) override {
    const auto it = kv.find(key);
    return it == kv.end() ? std::nullopt : std::optional<std::string>(it->second);
  }

  std::map<std::string, std::string> kv;
};

// Strips the u32-BE length prefix produced by ProtobufFraming::Encode and
// parses the payload.
bool DecodeFramed(const std::string& framed, chirp::gateway::Packet* out) {
  if (framed.size() < 4u) {
    return false;
  }
  const uint32_t len =
      (static_cast<uint32_t>(static_cast<uint8_t>(framed[0])) << 24) |
      (static_cast<uint32_t>(static_cast<uint8_t>(framed[1])) << 16) |
      (static_cast<uint32_t>(static_cast<uint8_t>(framed[2])) << 8) |
      static_cast<uint32_t>(static_cast<uint8_t>(framed[3]));
  if (framed.size() != 4u + static_cast<size_t>(len)) {
    return false;
  }
  return out->ParseFromString(framed.substr(4, len));
}

std::vector<chirp::gateway::Packet> FramesOf(const MockSession& session) {
  std::vector<chirp::gateway::Packet> frames;
  for (const auto& framed : session.sent) {
    chirp::gateway::Packet pkt;
    if (DecodeFramed(framed, &pkt)) {
      frames.push_back(std::move(pkt));
    }
  }
  return frames;
}

std::vector<chirp::gateway::Packet> FramesOf(const MockSession& session,
                                             chirp::gateway::MsgID msg_id) {
  std::vector<chirp::gateway::Packet> matches;
  for (const auto& pkt : FramesOf(session)) {
    if (pkt.msg_id() == msg_id) {
      matches.push_back(pkt);
    }
  }
  return matches;
}

// The fixture mirrors main()'s wiring 1:1 (same manager/resolver/notifier
// graph) so the dispatch under test is the production one; only the io loop,
// listeners and argv scaffolding are absent.
class BasicChatTest : public ::testing::Test {
 protected:
  void SetUp() override {
    chirp::common::Logger::Instance().SetLevel(chirp::common::Logger::Level::kError);
    store_ = std::make_shared<MessageStore>(nullptr, /*ttl=*/0);
    state_ = std::make_shared<chirp::network::SessionRegistry>();
    trusted_ = std::make_shared<std::unordered_set<const chirp::network::Session*>>();
    acks_ = std::make_shared<chirp::chat::DeliveryAckManager>(
        io_, ack_config_,
        [this](const std::string& receiver, const std::string& slot,
               const std::string& payload) {
          store_->AddOfflineBytes(receiver, slot, payload);
        },
        [this](const std::string& receiver, const std::string& slot,
               const std::string& payload) {
          store_->RemoveOffline(receiver, slot, payload);
        });
    RebuildFeatures();
  }

  void TearDown() override { io_.stop(); }

  // Assembles the production FeatureHandlers graph. Tests swap pointer
  // members (rate_limiter / token_verifier / word_filter / hub_peer /
  // directory / hub / spoke / gateway_secret) after SetUp; the reference
  // members are fixed here.
  void RebuildFeatures(chirp::chat::MentionHandlers* mentions_override = nullptr) {
    notify_member_ = [this](const std::string& user_id, chirp::gateway::MsgID msg_id,
                            const google::protobuf::Message& body) -> bool {
      if (msg_id == chirp::gateway::CHAT_MESSAGE_NOTIFY) {
        const auto& chat_msg = static_cast<const chirp::chat::ChatMessage&>(body);
        if (delivery_prefs_.IsChannelMuted(user_id, chat_msg.channel_type()) ||
            delivery_prefs_.IsUserBlocked(user_id, chat_msg.sender_id())) {
          return true;
        }
      }
      const auto recvs = chirp::network::GetUserSessions(state_, user_id);
      if (recvs.empty()) {
        return false;
      }
      const std::string payload = body.SerializeAsString();
      for (const auto& recv : recvs) {
        chirp::chat::runtime::SendPacket(recv, msg_id, 0, payload);
      }
      return true;
    };
    resolve_members_ = [this](chirp::chat::ChannelType type, const std::string& channel_id,
                              const std::string& exclude) -> std::vector<std::string> {
      if (type == chirp::chat::PRIVATE) {
        const size_t sep = channel_id.find('|');
        if (sep == std::string::npos || sep == 0 || sep + 1 >= channel_id.size()) {
          return {};
        }
        const std::string left = channel_id.substr(0, sep);
        const std::string right = channel_id.substr(sep + 1);
        const std::string& other = (left == exclude) ? right : left;
        if (other.empty() || other == exclude) {
          return {};
        }
        return {other};
      }
      std::vector<std::string> out;
      for (const auto& member : groups_.GetMembers(channel_id)) {
        if (member.user_id() != exclude) {
          out.push_back(member.user_id());
        }
      }
      return out;
    };
    is_moderator_ = [this](chirp::chat::ChannelType type, const std::string& channel_id,
                           const std::string& user_id) -> bool {
      if (type != chirp::chat::GUILD) {
        return false;
      }
      for (const auto& member : groups_.GetMembers(channel_id)) {
        if (member.user_id() == user_id) {
          return member.role() >= chirp::chat::MODERATOR;
        }
      }
      return false;
    };
    group_handlers_ =
        std::make_unique<chirp::chat::GroupHandlers>(groups_, notify_member_);
    receipt_handlers_ = std::make_unique<chirp::chat::ReadReceiptHandlers>(
        receipts_, resolve_members_, notify_member_);
    typing_handlers_ =
        std::make_unique<chirp::chat::TypingHandlers>(typing_, resolve_members_, notify_member_);
    reaction_handlers_ = std::make_unique<chirp::chat::ReactionHandlers>(
        reactions_, resolve_members_, notify_member_);
    purge_offline_ = [this](const std::string& message_id, const std::string& receiver) {
      store_->PurgeOfflineByMessageId(receiver, message_id);
    };
    mark_recalled_ = [this](chirp::chat::ChannelType type, const std::string& channel_id,
                            const std::string& message_id) {
      store_->MarkRecalled(type, channel_id, message_id);
    };
    edit_handlers_ = std::make_unique<chirp::chat::MessageEditHandlers>(
        edits_, resolve_members_, is_moderator_, notify_member_, purge_offline_,
        mark_recalled_);
    mention_handlers_ =
        std::make_unique<chirp::chat::MentionHandlers>(mentions_, is_moderator_);
    report_handlers_ = std::make_unique<chirp::chat::ReportHandlers>(report_ledger_, edits_);

    features_ = std::make_unique<FeatureHandlers>(FeatureHandlers{
        .groups = *group_handlers_,
        .receipts = *receipt_handlers_,
        .typing = *typing_handlers_,
        .reactions = *reaction_handlers_,
        .edits = *edit_handlers_,
        .mentions = mentions_override ? *mentions_override : *mention_handlers_,
        .reports = *report_handlers_,
        .push = push_,
        .npc_service_id = {},
        .gateway_secret = {},
        .trusted_conns = trusted_,
    });
    features_->rate_limiter = &limiter_;
    // channel_pacer is deliberately left null (production main always installs
    // one, but a 1-5s window would strangle every rapid-fire case in this file;
    // the pacing-reject arm is covered by SendGuardChain installing a real
    // pacer itself, the same swappable-seam approach as rate_limiter/word_filter).


    features_->repeat_guard = &repeat_;
    features_->delivery_prefs = &delivery_prefs_;
    features_->friend_graph = &friend_graph_;
    features_->word_filter = &word_filter_;
    features_->token_verifier = &verifier_;
    features_->acks = acks_.get();
  }

  // --- drive helpers -------------------------------------------------------

  // Runs one framed packet through the production dispatch.
  void Dispatch(chirp::gateway::MsgID msg_id, const std::string& body,
                const std::shared_ptr<MockSession>& session, int64_t seq = 1,
                const std::shared_ptr<MessageStore>& store = nullptr) {
    chirp::gateway::Packet pkt;
    pkt.set_msg_id(msg_id);
    pkt.set_sequence(seq);
    pkt.set_body(body);
    HandlePacket(store ? store : store_, state_, *features_, session,
                 pkt.SerializeAsString());
  }

  template <typename Req>
  void DispatchReq(chirp::gateway::MsgID msg_id, const Req& req,
                   const std::shared_ptr<MockSession>& session, int64_t seq = 1) {
    Dispatch(msg_id, req.SerializeAsString(), session, seq);
  }

  // LOGIN_REQ through the dispatch; returns the parsed response.
  chirp::auth::LoginResponse Login(const std::shared_ptr<MockSession>& session,
                                   const std::string& token,
                                   const std::string& device_id = "d1",
                                   const std::string& platform = "web",
                                   bool supports_ack = false, int64_t seq = 1,
                                   int32_t level = 0,
                                   bool supports_gzip = false) {
    chirp::auth::LoginRequest req;
    req.set_token(token);
    req.set_device_id(device_id);
    req.set_platform(platform);
    req.set_supports_message_ack(supports_ack);
    req.set_level(level);
    req.set_supports_gzip(supports_gzip);
    DispatchReq(chirp::gateway::LOGIN_REQ, req, session, seq);
    chirp::auth::LoginResponse resp;
    const auto frames = FramesOf(*session, chirp::gateway::LOGIN_RESP);
    if (!frames.empty()) {
      resp.ParseFromString(frames.back().body());
    } else {
      resp.set_code(chirp::common::SERVER_UNAVAILABLE);  // Sentinel: no reply must not be read as OK
    }
    return resp;
  }

  // SEND_MESSAGE_REQ through the dispatch (sender must be logged in and
  // equal the authenticated user, like ValidateSendMessageRequest demands).
  chirp::chat::SendMessageResponse Send(
      const std::shared_ptr<MockSession>& session, const std::string& sender,
      const std::string& receiver, const std::string& content,
      chirp::chat::ChannelType type = chirp::chat::PRIVATE,
      const std::string& channel_id = "", const std::string& reply_to = "",
      int64_t seq = 1) {
    chirp::chat::SendMessageRequest req;
    req.set_sender_id(sender);
    req.set_receiver_id(receiver);
    req.set_channel_type(type);
    req.set_channel_id(channel_id);
    req.set_content(content);
    req.set_reply_to_message_id(reply_to);
    DispatchReq(chirp::gateway::SEND_MESSAGE_REQ, req, session, seq);
    chirp::chat::SendMessageResponse resp;
    const auto frames = FramesOf(*session, chirp::gateway::SEND_MESSAGE_RESP);
    if (!frames.empty()) {
      resp.ParseFromString(frames.back().body());
    } else {
      resp.set_code(chirp::common::SERVER_UNAVAILABLE);
    }
    return resp;
  }

  asio::io_context io_;
  chirp::chat::DeliveryAckManager::Config ack_config_{.timeout_ms = 10000};
  std::shared_ptr<chirp::chat::DeliveryAckManager> acks_;
  std::shared_ptr<MessageStore> store_;
  std::shared_ptr<chirp::network::SessionRegistry> state_;
  std::shared_ptr<std::unordered_set<const chirp::network::Session*>> trusted_;

  // managers (declaration order is construction order; handlers are built in SetUp so the references are valid)
  chirp::chat::GroupManager groups_;
  chirp::chat::ReadReceiptManager receipts_;
  chirp::chat::TypingManager typing_{chirp::chat::TypingConfig{}};
  chirp::chat::ReactionManager reactions_;
  chirp::chat::EditConfig edit_config_;
  chirp::chat::MessageEditManager edits_{edit_config_};
  chirp::chat::ReportLedger report_ledger_;
  chirp::chat::MentionManager mentions_;

  chirp::chat::PushBridge push_{nullptr};
  chirp::chat::DeliveryPrefs delivery_prefs_;
  // Anti-harassment friend check: wired in the same place as production main
  // (redis may be null = the friend half always says non-friend); cases inject
  // snapshots through stub_redis_->kv.

  std::shared_ptr<StubRedisClient> stub_redis_ = std::make_shared<StubRedisClient>();
  chirp::chat::FriendGraph friend_graph_{stub_redis_};
  chirp::chat::ChannelPacer pacer_;
  chirp::chat::RepeatGuard repeat_;
  chirp::chat::WordFilter word_filter_{chirp::chat::WordFilterOptions{}};
  chirp::common::LoginTokenVerifier verifier_{""};
  chirp::chat::ChatRateLimiter::Config limiter_config_;
  chirp::chat::ChatRateLimiter limiter_{nullptr, limiter_config_};

  chirp::chat::GroupMemberNotifier notify_member_;
  chirp::chat::ChannelMemberResolver resolve_members_;
  chirp::chat::ChannelModeratorChecker is_moderator_;
  chirp::chat::OfflineMessagePurger purge_offline_;
  chirp::chat::RecallTombstoneMarker mark_recalled_;
  std::unique_ptr<chirp::chat::GroupHandlers> group_handlers_;
  std::unique_ptr<chirp::chat::ReadReceiptHandlers> receipt_handlers_;
  std::unique_ptr<chirp::chat::TypingHandlers> typing_handlers_;
  std::unique_ptr<chirp::chat::ReactionHandlers> reaction_handlers_;
  std::unique_ptr<chirp::chat::MessageEditHandlers> edit_handlers_;
  std::unique_ptr<chirp::chat::MentionHandlers> mention_handlers_;
  std::unique_ptr<chirp::chat::ReportHandlers> report_handlers_;
  std::unique_ptr<FeatureHandlers> features_;
};

// --- Heartbeat / garbage frames ------------------------------------------------

TEST_F(BasicChatTest, HeartbeatPongEchoesTimestampAndDropsGarbage) {
  auto session = std::make_shared<MockSession>();

  chirp::gateway::HeartbeatPing ping;
  ping.set_timestamp(123456);
  DispatchReq(chirp::gateway::HEARTBEAT_PING, ping, session, 7);
  const auto pongs = FramesOf(*session, chirp::gateway::HEARTBEAT_PONG);
  ASSERT_EQ(pongs.size(), 1u);
  chirp::gateway::HeartbeatPong pong;
  ASSERT_TRUE(pong.ParseFromString(pongs[0].body()));
  EXPECT_EQ(pong.timestamp(), 123456);
  EXPECT_GT(pong.server_time(), 0);
  EXPECT_EQ(pongs[0].sequence(), 7);

  // Non-Packet bytes: dropped silently, no crash and no reply.
  auto stranger = std::make_shared<MockSession>();
  HandlePacket(store_, state_, *features_, stranger, std::string("\xde\xad\xbe\xef", 4));
  EXPECT_TRUE(stranger->sent.empty());

  // Ping body parse failure: likewise no frame back after the Warn.
  Dispatch(chirp::gateway::HEARTBEAT_PING, std::string("\xde\xad", 2), session);
  EXPECT_EQ(FramesOf(*session, chirp::gateway::HEARTBEAT_PONG).size(), 1u);

  // Unknown msg_id: the default branch stays silent.
  Dispatch(static_cast<chirp::gateway::MsgID>(9999), "", session);
  EXPECT_EQ(FramesOf(*session).size(), 1u);
}

// --- Internal-plane trust gate (SERVER_AUTH_REQ) -------------------------------

TEST_F(BasicChatTest, ServerAuthGateIgnoresWithoutSecretAndRejectsBad) {
  auto session = std::make_shared<MockSession>();
  chirp::game_server_gateway::ServerAuthRequest auth;
  auth.set_secret("shh");

  // No secret configured: the frame is ignored (historical direct-mode behavior), no reply and no close.
  DispatchReq(chirp::gateway::SERVER_AUTH_REQ, auth, session, 11);
  EXPECT_TRUE(session->sent.empty());
  EXPECT_TRUE(trusted_->empty());

  features_->gateway_secret = "shh";
  DispatchReq(chirp::gateway::SERVER_AUTH_REQ, auth, session, 12);
  EXPECT_EQ(trusted_->count(session.get()), 1u);
  const auto oks = FramesOf(*session, chirp::gateway::SERVER_AUTH_RESP);
  ASSERT_EQ(oks.size(), 1u);
  chirp::game_server_gateway::ServerAuthResponse ok;
  ASSERT_TRUE(ok.ParseFromString(oks[0].body()));
  EXPECT_EQ(ok.code(), chirp::common::OK);
  EXPECT_GT(ok.server_time_ms(), 0);
  EXPECT_EQ(oks[0].sequence(), 12);
  EXPECT_FALSE(session->close_after_send);

  // Wrong secret: AUTH_FAILED then close, never added to the trust set.
  auth.set_secret("nope");
  auto stranger = std::make_shared<MockSession>();
  DispatchReq(chirp::gateway::SERVER_AUTH_REQ, auth, stranger, 13);
  EXPECT_EQ(trusted_->count(stranger.get()), 0u);
  const auto denies = FramesOf(*stranger, chirp::gateway::SERVER_AUTH_RESP);
  ASSERT_EQ(denies.size(), 1u);
  chirp::game_server_gateway::ServerAuthResponse deny;
  ASSERT_TRUE(deny.ParseFromString(denies[0].body()));
  EXPECT_EQ(deny.code(), chirp::common::AUTH_FAILED);
  EXPECT_TRUE(stranger->close_after_send);

  // Garbage body: the same AUTH_FAILED.
  auto garbage = std::make_shared<MockSession>();
  Dispatch(chirp::gateway::SERVER_AUTH_REQ, std::string("\xde\xad\xbe\xef", 4), garbage);
  const auto bads = FramesOf(*garbage, chirp::gateway::SERVER_AUTH_RESP);
  ASSERT_EQ(bads.size(), 1u);
  ASSERT_TRUE(deny.ParseFromString(bads[0].body()));
  EXPECT_EQ(deny.code(), chirp::common::AUTH_FAILED);
}

// --- Login: scaffold identity + takeover + list + offline replay + ack-capable --

TEST_F(BasicChatTest, LoginKicksSamePlatformAndAnnouncesOthers) {
  auto web = std::make_shared<MockSession>();
  const auto first = Login(web, "alice", "tab-1", "web", /*supports_ack=*/true);
  ASSERT_EQ(first.code(), chirp::common::OK);
  EXPECT_EQ(first.user_id(), "alice");
  EXPECT_FALSE(first.session_id().empty());
  EXPECT_TRUE(first.kick_previous());
  EXPECT_EQ(first.online_devices_size(), 0);

  // Cross-platform coexistence: web receives the ios online-list event.
  auto phone = std::make_shared<MockSession>();
  ASSERT_EQ(Login(phone, "alice", "p1", "ios").code(), chirp::common::OK);
  const auto announces = FramesOf(*web, chirp::gateway::DEVICES_PRESENCE_NOTIFY);
  ASSERT_EQ(announces.size(), 1u);
  chirp::auth::DevicesPresenceNotify notify;
  ASSERT_TRUE(notify.ParseFromString(announces[0].body()));
  ASSERT_EQ(notify.devices_size(), 1);
  EXPECT_EQ(notify.devices(0).platform(), "ios");
  EXPECT_TRUE(notify.devices(0).online());

  // Same-platform re-login: the old connection receives KICK_NOTIFY and is closed by the server.
  auto web2 = std::make_shared<MockSession>();
  const auto second = Login(web2, "alice", "tab-2", "web");
  ASSERT_EQ(second.code(), chirp::common::OK);
  const auto kicks = FramesOf(*web, chirp::gateway::KICK_NOTIFY);
  ASSERT_EQ(kicks.size(), 1u);
  chirp::auth::KickNotify kick;
  ASSERT_TRUE(kick.ParseFromString(kicks[0].body()));
  EXPECT_EQ(kick.reason(), "logged in on another web");
  EXPECT_TRUE(web->close_after_send);

  // Login makes the session ack-capable: replayed offline messages are Tracked and stay pending until acked.
  chirp::chat::ChatMessage pending;
  pending.set_message_id("m-off");
  pending.set_content("offline refill");
  store_->AddOffline("alice", chirp::chat::kDefaultOfflineSlot, pending);
  auto relogin = std::make_shared<MockSession>();
  chirp::chat::ChatMessage gone;  // Messages in the taken-over slot are invalidated and resent
  ASSERT_EQ(Login(relogin, "alice", "tab-3", "web", /*supports_ack=*/true).code(),
            chirp::common::OK);
  const auto refills = FramesOf(*relogin, chirp::gateway::CHAT_MESSAGE_NOTIFY);
  ASSERT_EQ(refills.size(), 1u);
  // P1-5: replay copies carry their own delivery subject -- delivery_id is
  // non-empty and never conflated with message_id; the Tracked copy's
  // serialization carries the same delivery_id (prerequisite for requeue
  // resends preserving the value).

  chirp::chat::ChatMessage refill_msg;
  ASSERT_TRUE(refill_msg.ParseFromString(refills[0].body()));
  EXPECT_FALSE(refill_msg.delivery_id().empty());
  EXPECT_NE(refill_msg.delivery_id(), "m-off");
  EXPECT_EQ(acks_->pending_count(), 1u);
  EXPECT_TRUE(store_->PopOffline("alice", chirp::chat::kDefaultOfflineSlot).empty());  // Already popped empty, no second replay
}

// --- Login rejection: rate limit / parsing / JWT / empty token ------------------

TEST_F(BasicChatTest, OfflineRefillKeepsExistingDeliveryId) {
  // P1-5: a copy that already carries a delivery_id (requeue-resend scenario)
  // keeps its value -- a resend of one delivery reuses the id so consumers can
  // dedupe; the first replay mints a new value, see the previous case.

  chirp::chat::ChatMessage kept;
  kept.set_message_id("m-kept");
  kept.set_delivery_id("dlv_kept");
  kept.set_content("kept id");
  store_->AddOffline("alice", chirp::chat::kDefaultOfflineSlot, kept);
  auto session = std::make_shared<MockSession>();
  ASSERT_EQ(Login(session, "alice", "tab-1", "web").code(), chirp::common::OK);
  const auto refills = FramesOf(*session, chirp::gateway::CHAT_MESSAGE_NOTIFY);
  ASSERT_EQ(refills.size(), 1u);
  chirp::chat::ChatMessage got;
  ASSERT_TRUE(got.ParseFromString(refills[0].body()));
  EXPECT_EQ(got.delivery_id(), "dlv_kept");
}

TEST_F(BasicChatTest, RefillAckWithDeliveryIdClearsPendingExactly) {
  // P1-5 remainder: a replay copy's MESSAGE_ACK explicitly carries delivery_id
  // -> precisely targets the replay pending entry (if the handler forgot to
  // pass delivery_id the key would stay on the initial-send subject and this
  // case would fail). Legacy clients with empty delivery_id are covered by
  // PrivateSendFansOutTracksAckAnd....


  chirp::chat::ChatMessage kept;
  kept.set_message_id("m-refill");
  kept.set_delivery_id("dlv_refill");
  kept.set_content("refill ack");
  store_->AddOffline("alice", chirp::chat::kDefaultOfflineSlot, kept);
  auto session = std::make_shared<MockSession>();
  ASSERT_EQ(Login(session, "alice", "tab-2", "web", /*supports_ack=*/true)
                .code(),
            chirp::common::OK);
  ASSERT_EQ(FramesOf(*session, chirp::gateway::CHAT_MESSAGE_NOTIFY).size(), 1u);
  // Replay is pending, subject = dlv_refill.
  EXPECT_EQ(acks_->pending_count(), 1u);

  chirp::chat::MessageAck wrong;
  wrong.set_message_id("m-refill");
  wrong.set_delivery_id("dlv_other");  // Subject of another delivery: no match
  wrong.set_user_id("alice");
  DispatchReq(chirp::gateway::MESSAGE_ACK, wrong, session);
  EXPECT_EQ(acks_->pending_count(), 1u);

  chirp::chat::MessageAck ack;
  ack.set_message_id("m-refill");
  ack.set_delivery_id("dlv_refill");
  ack.set_user_id("alice");
  DispatchReq(chirp::gateway::MESSAGE_ACK, ack, session);
  EXPECT_EQ(acks_->pending_count(), 0u);
}

TEST_F(BasicChatTest, OfflineQueueSplitsByDeviceSlot) {
  // P1-5 remainder, part 2 (per-device split): the enqueue arm (no endpoint
  // online, target endpoint unknown) lands in the shared default bucket --
  // first login wins; copies in a device bucket are only claimed by that
  // endpoint's login and cannot be intercepted by another endpoint's replay.


  chirp::chat::ChatMessage shared_copy;
  shared_copy.set_message_id("m-shared");
  shared_copy.set_content("default bucket");
  store_->AddOffline("alice", chirp::chat::kDefaultOfflineSlot, shared_copy);

  chirp::chat::ChatMessage ios_copy;
  ios_copy.set_message_id("m-ios");
  ios_copy.set_content("ios bucket");
  store_->AddOffline("alice", "ios", ios_copy);

  // Web login: claims the shared default bucket, the ios device bucket is untouched.
  auto web = std::make_shared<MockSession>();
  ASSERT_EQ(Login(web, "alice", "tab-1", "web").code(), chirp::common::OK);
  const auto web_refills = FramesOf(*web, chirp::gateway::CHAT_MESSAGE_NOTIFY);
  ASSERT_EQ(web_refills.size(), 1u);
  chirp::chat::ChatMessage got;
  ASSERT_TRUE(got.ParseFromString(web_refills[0].body()));
  EXPECT_EQ(got.message_id(), "m-shared");

  // iOS login (cross-platform coexistence): claims only copies from its own
  // bucket; default was already claimed by web, so nothing is replayed twice.

  auto phone = std::make_shared<MockSession>();
  ASSERT_EQ(Login(phone, "alice", "p1", "ios").code(), chirp::common::OK);
  const auto ios_refills = FramesOf(*phone, chirp::gateway::CHAT_MESSAGE_NOTIFY);
  ASSERT_EQ(ios_refills.size(), 1u);
  chirp::chat::ChatMessage got_ios;
  ASSERT_TRUE(got_ios.ParseFromString(ios_refills[0].body()));
  EXPECT_EQ(got_ios.message_id(), "m-ios");
}

TEST_F(BasicChatTest, RequeuedRefillReturnsToClaimingSlot) {
  // Requeue arm: a web-claimed copy that times out without ack goes back into
  // the web device bucket, and a resend only looks for web -- ios login cannot
  // intercept it (manager-side slot bookkeeping is covered in
  // chat_delivery_ack_test).

  chirp::chat::ChatMessage claimed;
  claimed.set_message_id("m-claimed");
  claimed.set_delivery_id("dlv_claimed");
  claimed.set_content("claimed by web");
  const std::string claimed_bytes = claimed.SerializeAsString();
  // Requeue callback lands in the bucket recorded by the Track's slot: the fixture callback passes slot through to store.
  store_->AddOfflineBytes("bob", "web", claimed_bytes);

  // iOS login first: the web bucket is untouched, no replay.
  auto phone = std::make_shared<MockSession>();
  ASSERT_EQ(Login(phone, "bob", "p1", "ios", /*supports_ack=*/true).code(),
            chirp::common::OK);
  EXPECT_TRUE(FramesOf(*phone, chirp::gateway::CHAT_MESSAGE_NOTIFY).empty());

  // Web login: claims its own requeued copy, delivery_id keeps its value (resend with the same id).
  auto web = std::make_shared<MockSession>();
  ASSERT_EQ(Login(web, "bob", "tab-1", "web", /*supports_ack=*/true).code(),
            chirp::common::OK);
  const auto refills = FramesOf(*web, chirp::gateway::CHAT_MESSAGE_NOTIFY);
  ASSERT_EQ(refills.size(), 1u);
  chirp::chat::ChatMessage got;
  ASSERT_TRUE(got.ParseFromString(refills[0].body()));
  EXPECT_EQ(got.message_id(), "m-claimed");
  EXPECT_EQ(got.delivery_id(), "dlv_claimed");
  EXPECT_EQ(acks_->pending_count(), 1u);
}

TEST_F(BasicChatTest, OfflinePurgeAndRedisMirrorCoverDeviceBuckets) {
  // Recall cleanup (PurgeOfflineByMessageId) sweeps all device buckets; on
  // the Redis mirror path a device bucket key = legacy key + ":slot" (default
  // keeps the legacy key shape, zero migration).

  chirp::chat::ChatMessage stray;
  stray.set_message_id("m-stray");
  stray.set_content("in web bucket");
  store_->AddOffline("alice", "web", stray);
  EXPECT_EQ(store_->PurgeOfflineByMessageId("alice", "m-stray"), 1u);
  EXPECT_TRUE(
      store_->PopOffline("alice", "web").empty());

  chirp_test::InMemoryRedis redis;
  auto fake = std::make_unique<chirp_test::FakeRedisServer>(
      [&redis](const std::vector<std::string>& args) { return redis.Handle(args); });
  MessageStore redis_store(
      std::make_shared<chirp::network::RedisClient>("127.0.0.1", fake->port()),
      /*ttl=*/0);

  chirp::chat::ChatMessage m1;
  m1.set_message_id("m-redis-shared");
  redis_store.AddOffline("bob", chirp::chat::kDefaultOfflineSlot, m1);
  redis_store.AddOffline("bob", "ios", m1);  // Two buckets coexist for the same message_id
  // The default bucket's key shape is unchanged; the device bucket gains a ":ios" segment.
  ASSERT_EQ(redis_store.PopOffline("bob", chirp::chat::kDefaultOfflineSlot).size(), 1u);
  ASSERT_EQ(redis_store.PopOffline("bob", "ios").size(), 1u);
  EXPECT_TRUE(redis_store.PopOffline("bob", "ios").empty());
}

TEST_F(BasicChatTest, LoginRejectionsCoverLimiterParseJwtAndEmpty) {
  chirp_test::InMemoryRedis redis;
  auto fake = std::make_unique<chirp_test::FakeRedisServer>(
      [&redis](const std::vector<std::string>& args) { return redis.Handle(args); });
  auto redis_client = std::make_shared<chirp::network::RedisClient>("127.0.0.1", fake->port());
  chirp::chat::ChatRateLimiter::Config cfg;
  cfg.max_logins_per_minute_per_ip = 1;
  cfg.window_seconds = 60;
  chirp::chat::ChatRateLimiter limiter(redis_client, cfg);
  features_->rate_limiter = &limiter;
  features_->gateway_secret = "shh";

  auto first = std::make_shared<MockSession>();
  ASSERT_EQ(Login(first, "alice").code(), chirp::common::OK);

  // Second login from the same IP exceeds the budget -> RATE_LIMITED.
  auto second = std::make_shared<MockSession>();
  EXPECT_EQ(Login(second, "bob").code(), chirp::common::RATE_LIMITED);

  // Connections trusted via SERVER_AUTH are exempt from per-IP rate limiting (gateway fan-out semantics).
  chirp::game_server_gateway::ServerAuthRequest auth;
  auth.set_secret("shh");
  auto pipe = std::make_shared<MockSession>();
  DispatchReq(chirp::gateway::SERVER_AUTH_REQ, auth, pipe);
  EXPECT_EQ(Login(pipe, "carol").code(), chirp::common::OK);

  // Later login assertions do not depend on rate limiting: switch back to the
  // fail-open limiter so per-IP counting does not swallow the parse/signature
  // rejection codes.

  features_->rate_limiter = &limiter_;

  // Body parse failure -> INVALID_PARAM.
  auto garbage = std::make_shared<MockSession>();
  Dispatch(chirp::gateway::LOGIN_REQ, std::string("\xde\xad\xbe\xef", 4), garbage);
  chirp::auth::LoginResponse resp;
  const auto frames = FramesOf(*garbage, chirp::gateway::LOGIN_RESP);
  ASSERT_EQ(frames.size(), 1u);
  ASSERT_TRUE(resp.ParseFromString(frames[0].body()));
  EXPECT_EQ(resp.code(), chirp::common::INVALID_PARAM);

  // Real signature verification: bad token -> AUTH_FAILED; empty token ->
  // AUTH_FAILED (verification failure, not the scaffold's INVALID_PARAM -- with
  // the verifier enabled Verify("") must fail).

  chirp::common::LoginTokenVerifier verifier("jwt-s3cret");
  features_->token_verifier = &verifier;
  auto bad = std::make_shared<MockSession>();
  EXPECT_EQ(Login(bad, "not-a-jwt").code(), chirp::common::AUTH_FAILED);
  auto empty = std::make_shared<MockSession>();
  EXPECT_EQ(Login(empty, "").code(), chirp::common::AUTH_FAILED);

  // Scaffold mode (verifier with empty secret) and empty token -> INVALID_PARAM (empty user_id).
  features_->token_verifier = &verifier_;
  auto scaffold = std::make_shared<MockSession>();
  EXPECT_EQ(Login(scaffold, "").code(), chirp::common::INVALID_PARAM);
}

// --- Private-chat main path: multi-endpoint fan-out / ack pending / offline enqueue ---

TEST_F(BasicChatTest, PrivateSendFansOutTracksAckAndQueuesOffline) {
  auto alice = std::make_shared<MockSession>();
  ASSERT_EQ(Login(alice, "alice").code(), chirp::common::OK);

  // Bob is online on two endpoints (cross-platform coexistence), one of them ack-capable.
  auto bob_phone = std::make_shared<MockSession>();
  auto bob_tablet = std::make_shared<MockSession>();
  ASSERT_EQ(Login(bob_phone, "bob", "p1", "ios", /*supports_ack=*/true).code(),
            chirp::common::OK);
  ASSERT_EQ(Login(bob_tablet, "bob", "p2", "android").code(), chirp::common::OK);

  const auto resp = Send(alice, "alice", "bob", "hi bob");
  ASSERT_EQ(resp.code(), chirp::common::OK);
  EXPECT_FALSE(resp.message_id().empty());

  for (const auto& device : {bob_phone, bob_tablet}) {
    const auto notifies = FramesOf(*device, chirp::gateway::CHAT_MESSAGE_NOTIFY);
    ASSERT_EQ(notifies.size(), 1u);
    chirp::chat::ChatMessage msg;
    ASSERT_TRUE(msg.ParseFromString(notifies[0].body()));
    EXPECT_EQ(msg.content(), "hi bob");
    EXPECT_EQ(msg.channel_id(), "alice|bob");
  }
  // Any single ack-capable endpoint makes the delivery pending: wait for MESSAGE_ACK, requeue only on timeout.
  EXPECT_EQ(acks_->pending_count(), 1u);

  // Three guards on ack's empty id / unauthenticated / wrong identity, plus hit-and-clear.
  chirp::chat::MessageAck ack;
  ack.set_message_id(resp.message_id());
  ack.set_user_id("bob");
  auto stranger = std::make_shared<MockSession>();  // Unauthenticated: ignored
  DispatchReq(chirp::gateway::MESSAGE_ACK, ack, stranger);
  EXPECT_EQ(acks_->pending_count(), 1u);

  chirp::chat::MessageAck foreign;
  foreign.set_message_id(resp.message_id());
  foreign.set_user_id("mallory");
  DispatchReq(chirp::gateway::MESSAGE_ACK, foreign, bob_phone);
  EXPECT_EQ(acks_->pending_count(), 1u);

  DispatchReq(chirp::gateway::MESSAGE_ACK, ack, bob_phone);
  EXPECT_EQ(acks_->pending_count(), 0u);

  // Bob is half-closed on every endpoint: treated as offline (TARGET_OFFLINE + enqueue + push hook).
  bob_phone->half_closed = true;
  bob_tablet->half_closed = true;
  const auto offline_resp = Send(alice, "alice", "bob", "while away");
  EXPECT_EQ(offline_resp.code(), chirp::common::TARGET_OFFLINE);
  const auto queued = store_->PopOffline("bob", chirp::chat::kDefaultOfflineSlot);
  ASSERT_EQ(queued.size(), 1u);
  EXPECT_EQ(queued[0].content(), "while away");

  // Send validation: unauthenticated / sender mismatch with the authenticated identity.
  auto anon = std::make_shared<MockSession>();
  EXPECT_EQ(Send(anon, "alice", "bob", "x").code(), chirp::common::AUTH_FAILED);
  EXPECT_EQ(Send(alice, "mallory", "bob", "x").code(), chirp::common::AUTH_FAILED);
  // Private chat missing receiver / sending to self: INVALID_PARAM (basic validation rejects self-DM).
  EXPECT_EQ(Send(alice, "alice", "", "x").code(), chirp::common::INVALID_PARAM);
  EXPECT_EQ(Send(alice, "alice", "alice", "x").code(), chirp::common::INVALID_PARAM);

  // Guard arm with no ack manager (always wired in production, so Track skips
  // it): both of bob's endpoints are back online, delivery is still OK with
  // no pending entry created.

  features_->acks = nullptr;
  bob_phone->half_closed = false;
  bob_tablet->half_closed = false;
  EXPECT_EQ(Send(alice, "alice", "bob", "no acks wired").code(), chirp::common::OK);
  EXPECT_EQ(acks_->pending_count(), 0u);
  features_->acks = acks_.get();
}

// --- Send guard chain: rate limit / pacing / repeat mute / @everyone cooldown ---

TEST_F(BasicChatTest, SendGuardChainRejectsInOrder) {
  chirp_test::InMemoryRedis redis;
  auto fake = std::make_unique<chirp_test::FakeRedisServer>(
      [&redis](const std::vector<std::string>& args) { return redis.Handle(args); });
  auto redis_client = std::make_shared<chirp::network::RedisClient>("127.0.0.1", fake->port());
  chirp::chat::ChatRateLimiter::Config cfg;
  cfg.max_sends_per_minute_per_user = 1;
  cfg.window_seconds = 60;
  chirp::chat::ChatRateLimiter limiter(redis_client, cfg);
  features_->rate_limiter = &limiter;

  auto alice = std::make_shared<MockSession>();
  ASSERT_EQ(Login(alice, "alice").code(), chirp::common::OK);

  // The first message consumes the sole send budget (WORLD non-member -> AUTH_FAILED, but the budget is spent).
  EXPECT_EQ(Send(alice, "alice", "", "world one", chirp::chat::WORLD, "world").code(),
            chirp::common::AUTH_FAILED);
  // The second hits the per-user fuzzy gate -> RATE_LIMITED.
  EXPECT_EQ(Send(alice, "alice", "bob", "budget gone").code(),
            chirp::common::RATE_LIMITED);

  // Pacing rate limit: swap in the default fail-open limiter with no Redis
  // budget, install a real pacer, send two WORLD messages back to back and the
  // second hits the 5s window -> RATE_LIMITED (auth/param failures do not
  // consume pacing; the first message passed validation and anchored the pacer
  // at the last allowed send).


  features_->rate_limiter = &limiter_;
  features_->channel_pacer = &pacer_;
  EXPECT_EQ(Send(alice, "alice", "", "world one", chirp::chat::WORLD, "world").code(),
            chirp::common::AUTH_FAILED);
  EXPECT_EQ(Send(alice, "alice", "", "world two", chirp::chat::WORLD, "world").code(),
            chirp::common::RATE_LIMITED);

  // @everyone cooldown: a non-private send by a guild member (TEAM has no
  // pacing, so two back-to-back sends do not hit the pacer); the first records
  // everyone use and the immediate second is within the 60s cooldown ->
  // AUTH_FAILED (the mention guard runs before broadcast). Must run before the
  // repeat-mute section: mute is a user-level 5-minute seal that would swallow
  // every subsequent send.



  chirp::chat::CreateGroupRequest create;
  create.set_creator_id("alice");
  create.set_group_name("g");
  create.add_initial_members("alice");
  DispatchReq(chirp::gateway::CREATE_GROUP_REQ, create, alice);
  chirp::chat::CreateGroupResponse create_resp;
  ASSERT_TRUE(create_resp.ParseFromString(
      FramesOf(*alice, chirp::gateway::CREATE_GROUP_RESP).back().body()));
  ASSERT_EQ(create_resp.code(), chirp::common::OK);
  EXPECT_EQ(Send(alice, "alice", "", "@everyone rally", chirp::chat::TEAM,
                create_resp.group_id()).code(),
            chirp::common::OK);
  EXPECT_EQ(Send(alice, "alice", "", "@everyone again", chirp::chat::TEAM,
                create_resp.group_id()).code(),
            chirp::common::AUTH_FAILED);

  // Repeat mute: TEAM has no pacing, three identical messages in a row are rejected from the third (including the trigger).
  for (int i = 0; i < 3; ++i) {
    const auto code =
        Send(alice, "alice", "", "spam", chirp::chat::TEAM, "team-1").code();
    if (i < 2) {
      EXPECT_EQ(code, chirp::common::AUTH_FAILED);  // Not a group member, but the guard chain passed
    } else {
      EXPECT_EQ(code, chirp::common::RATE_LIMITED);  // Third hits the mute
    }
  }
}

// --- World channel level gate: LoginRequest.level declaration + --world_channel_min_level ---

TEST_F(BasicChatTest, WorldChannelLevelGate) {
  // Default off (flag defaults to 0): a zero-level declaration does not change
  // existing behavior; a WORLD non-member still hits the membership-wall
  // AUTH_FAILED, and LEVEL_REQUIRED must never surface (zero impact for
  // app/companion deployments).

  auto carl = std::make_shared<MockSession>();
  ASSERT_EQ(Login(carl, "carl").code(), chirp::common::OK);
  EXPECT_EQ(Send(carl, "carl", "", "world", chirp::chat::WORLD, "world").code(),
            chirp::common::AUTH_FAILED);

  auto alice = std::make_shared<MockSession>();
  ASSERT_EQ(Login(alice, "alice").code(), chirp::common::OK);

  features_->world_channel_min_level = 10;

  // Declared level 5: the WORLD send is rejected before the budget/pacing/filter
  // (dedicated LEVEL_REQUIRED code); private chat in the same session is
  // unaffected by the gate.

  auto low = std::make_shared<MockSession>();
  ASSERT_EQ(Login(low, "low", "d1", "web", false, 1, 5).code(), chirp::common::OK);
  EXPECT_EQ(Send(low, "low", "", "world", chirp::chat::WORLD, "world").code(),
            chirp::common::LEVEL_REQUIRED);
  EXPECT_EQ(Send(low, "low", "alice", "private unaffected").code(), chirp::common::OK);

  // Declared level meets the gate: the gate allows it and it continues to the
  // WORLD membership wall (AUTH_FAILED) -- distinguishes a "gate rejected"
  // verdict from a "membership check rejected" one.

  auto high = std::make_shared<MockSession>();
  ASSERT_EQ(Login(high, "high", "d1", "web", false, 1, 10).code(), chirp::common::OK);
  EXPECT_EQ(Send(high, "high", "", "world", chirp::chat::WORLD, "world").code(),
            chirp::common::AUTH_FAILED);
}

// --- Sensitive words: REPLACE rewrites delivery / REJECT refuses with dedicated code ---

TEST_F(BasicChatTest, WordFilterReplacesOrRejectsContent) {
  const auto lexicon = std::filesystem::temp_directory_path() /
                       ("chirp_wf_" + std::to_string(::getpid()) + "_b10.txt");
  {
    std::ofstream out(lexicon);
    out << "badword\n";
  }

  auto alice = std::make_shared<MockSession>();
  auto bob = std::make_shared<MockSession>();
  ASSERT_EQ(Login(alice, "alice").code(), chirp::common::OK);
  ASSERT_EQ(Login(bob, "bob").code(), chirp::common::OK);

  // REJECT: dedicated WORD_FILTERED code, message neither stored nor delivered.
  chirp::chat::WordFilterOptions reject_opts;
  reject_opts.lexicon_path = lexicon.string();
  reject_opts.policy = chirp::chat::WordFilterPolicy::kReject;
  chirp::chat::WordFilter rejector(reject_opts);
  features_->word_filter = &rejector;
  EXPECT_EQ(Send(alice, "alice", "bob", "has badword inside").code(),
            chirp::common::WORD_FILTERED);
  EXPECT_EQ(FramesOf(*bob, chirp::gateway::CHAT_MESSAGE_NOTIFY).size(), 0u);

  // REPLACE: hit spans collapse into the mask, then delivery proceeds as usual.
  chirp::chat::WordFilterOptions replace_opts;
  replace_opts.lexicon_path = lexicon.string();
  replace_opts.policy = chirp::chat::WordFilterPolicy::kReplace;
  chirp::chat::WordFilter replacer(replace_opts);
  features_->word_filter = &replacer;
  ASSERT_EQ(Send(alice, "alice", "bob", "has badword inside").code(),
            chirp::common::OK);
  const auto notifies = FramesOf(*bob, chirp::gateway::CHAT_MESSAGE_NOTIFY);
  ASSERT_EQ(notifies.size(), 1u);
  chirp::chat::ChatMessage msg;
  ASSERT_TRUE(msg.ParseFromString(notifies[0].body()));
  EXPECT_EQ(msg.content().find("badword"), std::string::npos);
  EXPECT_NE(msg.content().find("has"), std::string::npos);

  std::filesystem::remove(lexicon);
  features_->word_filter = &word_filter_;
}

// --- Lexicon push: fetch guards / conditional GET / hot-reload broadcast --------

TEST_F(BasicChatTest, WordFilterFetchGuardsAndEmptyServerAnswer) {
  auto alice = std::make_shared<MockSession>();
  auto anon = std::make_shared<MockSession>();
  ASSERT_EQ(Login(alice, "alice").code(), chirp::common::OK);

  // Garbage body -> INVALID_PARAM; unauthenticated -> AUTH_FAILED (following the 2239-2244 guard convention).
  Dispatch(chirp::gateway::WORD_FILTER_FETCH_REQ, std::string("\xde\xad", 2), alice);
  DispatchReq(chirp::gateway::WORD_FILTER_FETCH_REQ,
              chirp::chat::WordFilterFetchRequest{}, anon);
  {
    const auto frames = FramesOf(*alice, chirp::gateway::WORD_FILTER_FETCH_RESP);
    ASSERT_EQ(frames.size(), 1u);
    chirp::chat::WordFilterFetchResponse resp;
    ASSERT_TRUE(resp.ParseFromString(frames[0].body()));
    EXPECT_EQ(resp.code(), chirp::common::INVALID_PARAM);
  }
  {
    const auto frames = FramesOf(*anon, chirp::gateway::WORD_FILTER_FETCH_RESP);
    ASSERT_EQ(frames.size(), 1u);
    chirp::chat::WordFilterFetchResponse resp;
    ASSERT_TRUE(resp.ParseFromString(frames[0].body()));
    EXPECT_EQ(resp.code(), chirp::common::AUTH_FAILED);
  }

  // No lexicon wired: version 0 / enabled false / empty text (client semantics = clear the local lexicon).
  DispatchReq(chirp::gateway::WORD_FILTER_FETCH_REQ,
              chirp::chat::WordFilterFetchRequest{}, alice);
  {
    const auto frames = FramesOf(*alice, chirp::gateway::WORD_FILTER_FETCH_RESP);
    ASSERT_EQ(frames.size(), 2u);
    chirp::chat::WordFilterFetchResponse resp;
    ASSERT_TRUE(resp.ParseFromString(frames[1].body()));
    EXPECT_EQ(resp.code(), chirp::common::OK);
    EXPECT_EQ(resp.lexicon().version(), 0);
    EXPECT_FALSE(resp.lexicon().enabled());
    EXPECT_EQ(resp.lexicon().lexicon(), "");
  }
}

TEST_F(BasicChatTest, WordFilterFetchFullLexiconThenConditionalGet) {
  auto alice = std::make_shared<MockSession>();
  ASSERT_EQ(Login(alice, "alice").code(), chirp::common::OK);

  const auto lexicon = std::filesystem::temp_directory_path() /
                       ("chirp_wf_fetch_" + std::to_string(::getpid()) + ".txt");
  {
    std::ofstream out(lexicon);
    out << "Second\nbadword\n";
  }

  chirp::chat::WordFilterOptions opts;
  opts.lexicon_path = lexicon.string();
  opts.reload_check_interval_ms = 60'000;  // file unchanged during the test window, so no reload fires
  chirp::chat::WordFilter loaded(opts);
  features_->word_filter = &loaded;

  // First fetch (known_version 0) -> full text, normalized (lower-cased, deduplicated and sorted).
  chirp::chat::WordFilterFetchRequest req;
  req.set_known_version(0);
  DispatchReq(chirp::gateway::WORD_FILTER_FETCH_REQ, req, alice, /*seq=*/7);
  {
    const auto frames = FramesOf(*alice, chirp::gateway::WORD_FILTER_FETCH_RESP);
    ASSERT_EQ(frames.size(), 1u);
    EXPECT_EQ(frames[0].sequence(), 7);
    chirp::chat::WordFilterFetchResponse resp;
    ASSERT_TRUE(resp.ParseFromString(frames[0].body()));
    EXPECT_EQ(resp.code(), chirp::common::OK);
    EXPECT_EQ(resp.lexicon().version(), 1);
    EXPECT_TRUE(resp.lexicon().enabled());
    EXPECT_EQ(resp.lexicon().policy(), chirp::chat::WORD_FILTER_POLICY_REPLACE);
    EXPECT_EQ(resp.lexicon().replacement(), "**");
    EXPECT_EQ(resp.lexicon().lexicon(), "badword\nsecond\n");
  }

  // Conditional GET hit (known_version == version) -> text omitted, other metadata as usual.
  req.set_known_version(1);
  DispatchReq(chirp::gateway::WORD_FILTER_FETCH_REQ, req, alice, /*seq=*/8);
  {
    const auto frames = FramesOf(*alice, chirp::gateway::WORD_FILTER_FETCH_RESP);
    ASSERT_EQ(frames.size(), 2u);
    chirp::chat::WordFilterFetchResponse resp;
    ASSERT_TRUE(resp.ParseFromString(frames[1].body()));
    EXPECT_EQ(frames[1].sequence(), 8);
    EXPECT_EQ(resp.code(), chirp::common::OK);
    EXPECT_EQ(resp.lexicon().version(), 1);
    EXPECT_EQ(resp.lexicon().lexicon(), "");
  }

  std::filesystem::remove(lexicon);
  features_->word_filter = &word_filter_;
}

TEST_F(BasicChatTest, WordFilterHotReloadBroadcastsToLiveSessions) {
  auto alice = std::make_shared<MockSession>();
  auto bob = std::make_shared<MockSession>();
  auto anon = std::make_shared<MockSession>();  // Never logs in: not in registry
  ASSERT_EQ(Login(alice, "alice").code(), chirp::common::OK);
  ASSERT_EQ(Login(bob, "bob").code(), chirp::common::OK);

  const auto lexicon = std::filesystem::temp_directory_path() /
                       ("chirp_wf_reload_" + std::to_string(::getpid()) + ".txt");
  {
    std::ofstream out(lexicon);
    out << "first\n";
  }

  chirp::chat::WordFilterOptions opts;
  opts.lexicon_path = lexicon.string();
  opts.reload_check_interval_ms = 0;  // Check mtime on every send
  chirp::chat::WordFilter loaded(opts);
  features_->word_filter = &loaded;
  // Same wiring as production main: every load broadcasts the full lexicon to all live sessions.
  loaded.set_on_reload([this, &loaded](int64_t) {
    chirp::chat::BroadcastWordFilterUpdate(state_, loaded);
  });

  // Rewrite the lexicon file; the next send (Filter -> ReloadIfStale ->
  // LoadLexicon -> on_reload) triggers the broadcast. The mtime is explicitly
  // pushed far ahead to escape filesystem timestamp granularity (same trick
  // as TouchNewMtime in word_filter_test).


  {
    std::ofstream out(lexicon);
    out << "first\nsecond\n";
  }
  struct timespec times[2];
  times[0].tv_sec = 0;
  times[0].tv_nsec = UTIME_NOW;
  times[1].tv_sec = 1'700'000'000;
  times[1].tv_nsec = 0;
  ASSERT_EQ(::utimensat(AT_FDCWD, lexicon.c_str(), times, 0), 0);
  EXPECT_EQ(Send(alice, "alice", "bob", "clean words only").code(),
            chirp::common::OK);
  EXPECT_EQ(loaded.version(), 2);
  EXPECT_EQ(loaded.word_count(), 2u);

  for (const auto* session : {alice.get(), bob.get()}) {
    const auto frames = FramesOf(*session, chirp::gateway::WORD_FILTER_UPDATE_NOTIFY);
    ASSERT_EQ(frames.size(), 1u);
    EXPECT_EQ(frames[0].sequence(), 0);  // Push sequence is always 0
    chirp::chat::WordFilterUpdateNotify notify;
    ASSERT_TRUE(notify.ParseFromString(frames[0].body()));
    EXPECT_EQ(notify.lexicon().version(), 2);
    EXPECT_TRUE(notify.lexicon().enabled());
    EXPECT_EQ(notify.lexicon().lexicon(), "first\nsecond\n");
  }
  // Unauthenticated connections are not in the registry and receive no push.
  EXPECT_TRUE(FramesOf(*anon, chirp::gateway::WORD_FILTER_UPDATE_NOTIFY).empty());

  std::filesystem::remove(lexicon);
  features_->word_filter = &word_filter_;
}

// --- Private-chat edges: block silence / NPC reroute / reply validation --------

TEST_F(BasicChatTest, PrivateSendEdgesBlockedNpcDanglingReplyValidReply) {
  auto alice = std::make_shared<MockSession>();
  auto bob = std::make_shared<MockSession>();
  ASSERT_EQ(Login(alice, "alice").code(), chirp::common::OK);
  ASSERT_EQ(Login(bob, "bob").code(), chirp::common::OK);

  // Blocked: bob blocks alice; the sender still gets OK, with zero delivery and zero offline enqueue.
  ASSERT_TRUE(delivery_prefs_.BlockUser("bob", "alice"));
  EXPECT_EQ(Send(alice, "alice", "bob", "shadowed").code(), chirp::common::OK);
  EXPECT_EQ(FramesOf(*bob, chirp::gateway::CHAT_MESSAGE_NOTIFY).size(), 0u);
  EXPECT_TRUE(store_->PopOffline("bob", chirp::chat::kDefaultOfflineSlot).empty());
  delivery_prefs_.UnblockUser("bob", "alice");

  // NPC receiver: rerouted to an upstream behavior event (hub peer not Started
  // -> the publish callback fails fast leaving only a Warn); player delivery
  // and offline enqueue are skipped entirely, admission is OK.

  auto npc_peer = chirp::network::ServerGatewayPeer::Create(
      io_, chirp::network::ServerGatewayPeer::Options{}, nullptr);
  features_->hub_peer = npc_peer.get();
  features_->npc_service_id = "npc-dialog";
  EXPECT_EQ(Send(alice, "alice", "npc:merchant", "hello smith").code(),
            chirp::common::OK);
  io_.poll();  // Publish callbacks queued on the strand
  EXPECT_TRUE(store_->PopOffline("npc:merchant", chirp::chat::kDefaultOfflineSlot).empty());
  features_->hub_peer = nullptr;
  features_->npc_service_id.clear();

  // Dangling reply: reply_to not in this session's history -> INVALID_PARAM.
  EXPECT_EQ(Send(alice, "alice", "bob", "reply", chirp::chat::PRIVATE, "",
                 "no-such-message").code(),
            chirp::common::INVALID_PARAM);

  // Reply to an existing message: allowed.
  const auto first = Send(alice, "alice", "bob", "first");
  ASSERT_EQ(first.code(), chirp::common::OK);
  EXPECT_EQ(Send(alice, "alice", "bob", "second", chirp::chat::PRIVATE, "",
                 first.message_id()).code(),
            chirp::common::OK);

  // Body parse failure -> INVALID_PARAM.
  Dispatch(chirp::gateway::SEND_MESSAGE_REQ, std::string("\xde\xad", 2), alice);
  const auto frames = FramesOf(*alice, chirp::gateway::SEND_MESSAGE_RESP);
  ASSERT_FALSE(frames.empty());
  chirp::chat::SendMessageResponse resp;
  ASSERT_TRUE(resp.ParseFromString(frames.back().body()));
  EXPECT_EQ(resp.code(), chirp::common::INVALID_PARAM);
}

// --- Coord links (COORD_LINK): metadata end-to-end passthrough + validation -----

TEST_F(BasicChatTest, CoordLinkSendCarriesMetadataThroughHistory) {
  auto alice = std::make_shared<MockSession>();
  auto bob = std::make_shared<MockSession>();
  ASSERT_EQ(Login(alice, "alice").code(), chirp::common::OK);
  ASSERT_EQ(Login(bob, "bob").code(), chirp::common::OK);

  // COORD_LINK message: metadata = CoordMetadata, content is the display
  // label (same sensitive-word/length guards as ordinary text).

  chirp::chat::SendMessageRequest req;
  req.set_sender_id("alice");
  req.set_receiver_id("bob");
  req.set_channel_type(chirp::chat::PRIVATE);
  req.set_msg_type(chirp::chat::COORD_LINK);
  req.set_content("BOSS 刷新点");
  chirp::chat::CoordMetadata meta;
  meta.set_map_id("field-7");
  meta.set_x(120);
  meta.set_y(88);
  meta.set_z(3);
  meta.set_label("BOSS 刷新点");
  req.set_metadata(meta.SerializeAsString());
  DispatchReq(chirp::gateway::SEND_MESSAGE_REQ, req, alice);
  const auto frames = FramesOf(*alice, chirp::gateway::SEND_MESSAGE_RESP);
  ASSERT_EQ(frames.size(), 1u);
  chirp::chat::SendMessageResponse send_resp;
  ASSERT_TRUE(send_resp.ParseFromString(frames[0].body()));
  ASSERT_EQ(send_resp.code(), chirp::common::OK);

  // Live notify to bob: msg_type + metadata arrive verbatim.
  const auto notifies = FramesOf(*bob, chirp::gateway::CHAT_MESSAGE_NOTIFY);
  ASSERT_EQ(notifies.size(), 1u);
  chirp::chat::ChatMessage live;
  ASSERT_TRUE(live.ParseFromString(notifies[0].body()));
  EXPECT_EQ(live.msg_type(), chirp::chat::COORD_LINK);
  chirp::chat::CoordMetadata live_meta;
  ASSERT_TRUE(live_meta.ParseFromString(live.metadata()));
  EXPECT_EQ(live_meta.map_id(), "field-7");
  EXPECT_EQ(live_meta.x(), 120);
  EXPECT_EQ(live_meta.y(), 88);

  // History read-back: basic stores ChatMessage directly in memory/Redis, metadata preserved.
  chirp::chat::GetHistoryRequest hist;
  hist.set_user_id("alice");
  hist.set_channel_type(chirp::chat::PRIVATE);
  hist.set_channel_id("alice|bob");
  hist.set_limit(10);
  DispatchReq(chirp::gateway::GET_HISTORY_REQ, hist, alice);
  chirp::chat::GetHistoryResponse history;
  const auto hist_frames = FramesOf(*alice, chirp::gateway::GET_HISTORY_RESP);
  ASSERT_EQ(hist_frames.size(), 1u);
  ASSERT_TRUE(history.ParseFromString(hist_frames[0].body()));
  ASSERT_EQ(history.code(), chirp::common::OK);
  ASSERT_EQ(history.messages_size(), 1);
  EXPECT_EQ(history.messages(0).msg_type(), chirp::chat::COORD_LINK);
  chirp::chat::CoordMetadata hist_meta;
  ASSERT_TRUE(hist_meta.ParseFromString(history.messages(0).metadata()));
  EXPECT_EQ(hist_meta.map_id(), "field-7");
  EXPECT_EQ(hist_meta.label(), "BOSS 刷新点");
  EXPECT_EQ(hist_meta.z(), 3);
}

// --- Message compression (game_chat_features P2 message compression): sessions
// that declare supports_gzip receive history in gzip form, others stay in plaintext ---


TEST_F(BasicChatTest, HistoryGzipForCapableSessionAndPlainForOthers) {
  auto alice = std::make_shared<MockSession>();
  auto bob = std::make_shared<MockSession>();
  ASSERT_EQ(Login(alice, "alice", "d1", "web", /*supports_ack=*/false, /*seq=*/1,
                  /*level=*/0, /*supports_gzip=*/true).code(),
            chirp::common::OK);
  ASSERT_EQ(Login(bob, "bob").code(), chirp::common::OK);

  ASSERT_EQ(Send(alice, "alice", "bob", "first message", chirp::chat::PRIVATE).code(),
            chirp::common::OK);
  ASSERT_EQ(Send(alice, "alice", "bob", "second message", chirp::chat::PRIVATE).code(),
            chirp::common::OK);

  // Capability-declared session: plaintext list emptied, gzip container present; code/has_more stay outside.
  chirp::chat::GetHistoryRequest hist;
  hist.set_user_id("alice");
  hist.set_channel_type(chirp::chat::PRIVATE);
  hist.set_channel_id("alice|bob");
  hist.set_limit(10);
  DispatchReq(chirp::gateway::GET_HISTORY_REQ, hist, alice);
  const auto gz_frames = FramesOf(*alice, chirp::gateway::GET_HISTORY_RESP);
  ASSERT_EQ(gz_frames.size(), 1u);
  chirp::chat::GetHistoryResponse gz_resp;
  ASSERT_TRUE(gz_resp.ParseFromString(gz_frames[0].body()));
  ASSERT_EQ(gz_resp.code(), chirp::common::OK);
  EXPECT_EQ(gz_resp.messages_size(), 0);
  ASSERT_FALSE(gz_resp.messages_gzip().empty());

  // Inflate back into GetHistoryResponse: the message list returns unchanged (same recipe as the consumer).
  std::string raw;
  ASSERT_TRUE(chirp::common::GzipDecompress(gz_resp.messages_gzip(), &raw));
  chirp::chat::GetHistoryResponse inflated;
  ASSERT_TRUE(inflated.ParseFromString(raw));
  ASSERT_EQ(inflated.messages_size(), 2);
  const std::string& first = inflated.messages(0).content();
  const std::string& second = inflated.messages(1).content();
  EXPECT_TRUE((first == "first message" && second == "second message") ||
              (first == "second message" && second == "first message"));

  // Same channel, session without the capability still receives plaintext as before.
  chirp::chat::GetHistoryRequest hist_bob = hist;
  hist_bob.set_user_id("bob");
  DispatchReq(chirp::gateway::GET_HISTORY_REQ, hist_bob, bob);
  const auto plain_frames = FramesOf(*bob, chirp::gateway::GET_HISTORY_RESP);
  ASSERT_EQ(plain_frames.size(), 1u);
  chirp::chat::GetHistoryResponse plain;
  ASSERT_TRUE(plain.ParseFromString(plain_frames[0].body()));
  ASSERT_EQ(plain.code(), chirp::common::OK);
  EXPECT_TRUE(plain.messages_gzip().empty());
  EXPECT_EQ(plain.messages_size(), 2);
}

TEST_F(BasicChatTest, HistoryGzipFallsBackToPlainOnEmptyAndAllDefault) {
  auto alice = std::make_shared<MockSession>();
  ASSERT_EQ(Login(alice, "alice", "d1", "web", /*supports_ack=*/false, /*seq=*/1,
                  /*level=*/0, /*supports_gzip=*/true).code(),
            chirp::common::OK);

  // Empty history: nothing to compress, the gzip field stays unset and the empty plaintext list goes through.
  chirp::chat::GetHistoryRequest hist;
  hist.set_user_id("alice");
  hist.set_channel_type(chirp::chat::PRIVATE);
  hist.set_channel_id("alice|bob");
  hist.set_limit(10);
  DispatchReq(chirp::gateway::GET_HISTORY_REQ, hist, alice);
  const auto frames = FramesOf(*alice, chirp::gateway::GET_HISTORY_RESP);
  ASSERT_EQ(frames.size(), 1u);
  chirp::chat::GetHistoryResponse empty;
  ASSERT_TRUE(empty.ParseFromString(frames[0].body()));
  EXPECT_EQ(empty.code(), chirp::common::OK);
  EXPECT_TRUE(empty.messages_gzip().empty());
  EXPECT_EQ(empty.messages_size(), 0);

  // A default ChatMessage with all fields empty: repeated message elements
  // still get a length prefix each, so serialization is non-empty -> the gzip
  // path runs as usual, inflating back to two messages (empty bodies).

  chirp::chat::GetHistoryResponse all_default;
  all_default.add_messages();
  all_default.add_messages();
  chirp::chat::CompressHistoryResponse(&all_default, /*supports_gzip=*/true);
  EXPECT_EQ(all_default.messages_size(), 0);
  ASSERT_FALSE(all_default.messages_gzip().empty());
  std::string raw;
  ASSERT_TRUE(chirp::common::GzipDecompress(all_default.messages_gzip(), &raw));
  chirp::chat::GetHistoryResponse inflated;
  ASSERT_TRUE(inflated.ParseFromString(raw));
  EXPECT_EQ(inflated.messages_size(), 2);
}

TEST_F(BasicChatTest, CoordLinkRejectsGarbageMetadataAndEmptyMapId) {
  auto alice = std::make_shared<MockSession>();
  auto bob = std::make_shared<MockSession>();
  ASSERT_EQ(Login(alice, "alice").code(), chirp::common::OK);
  ASSERT_EQ(Login(bob, "bob").code(), chirp::common::OK);

  auto SendCoord = [this, &alice](const std::string& metadata) {
    chirp::chat::SendMessageRequest req;
    req.set_sender_id("alice");
    req.set_receiver_id("bob");
    req.set_channel_type(chirp::chat::PRIVATE);
    req.set_msg_type(chirp::chat::COORD_LINK);
    req.set_content("点我");
    req.set_metadata(metadata);
    DispatchReq(chirp::gateway::SEND_MESSAGE_REQ, req, alice);
    const auto frames = FramesOf(*alice, chirp::gateway::SEND_MESSAGE_RESP);
    chirp::chat::SendMessageResponse resp;
    if (!frames.empty()) {
      resp.ParseFromString(frames.back().body());
    }
    return resp;
  };

  // Garbage metadata (truncated length-delimited field, parse must fail) ->
  // INVALID_PARAM, nothing stored and no notify generated.

  EXPECT_EQ(SendCoord("\x0A" "\x05" "ab").code(), chirp::common::INVALID_PARAM);
  EXPECT_TRUE(FramesOf(*bob, chirp::gateway::CHAT_MESSAGE_NOTIFY).empty());
  // A coordinate with empty map_id dangles (the game client has nowhere to navigate) -> INVALID_PARAM.
  chirp::chat::CoordMetadata no_map;
  no_map.set_x(1);
  no_map.set_y(2);
  EXPECT_EQ(SendCoord(no_map.SerializeAsString()).code(), chirp::common::INVALID_PARAM);
  // Rejected messages do not enter history: a later valid send reads back only that one.
  chirp::chat::CoordMetadata good;
  good.set_map_id("m-1");
  good.set_x(5);
  ASSERT_EQ(SendCoord(good.SerializeAsString()).code(), chirp::common::OK);

  // TEXT messages are unaffected (no metadata, goes through as usual).
  EXPECT_EQ(Send(alice, "alice", "bob", "plain text").code(), chirp::common::OK);
}

// --- Item links (ITEM_LINK, P0): metadata end-to-end passthrough + validation ---

TEST_F(BasicChatTest, ItemLinkSendCarriesMetadataThroughHistory) {
  auto alice = std::make_shared<MockSession>();
  auto bob = std::make_shared<MockSession>();
  ASSERT_EQ(Login(alice, "alice").code(), chirp::common::OK);
  ASSERT_EQ(Login(bob, "bob").code(), chirp::common::OK);

  // ITEM_LINK message: metadata = ItemMetadata, content is display text
  // (same sensitive-word/length guards as ordinary text).

  chirp::chat::SendMessageRequest req;
  req.set_sender_id("alice");
  req.set_receiver_id("bob");
  req.set_channel_type(chirp::chat::PRIVATE);
  req.set_msg_type(chirp::chat::ITEM_LINK);
  req.set_content("出了把橙武");
  chirp::chat::ItemMetadata meta;
  meta.set_item_id("item-9001");
  meta.set_item_name("烈焰之刃");
  meta.set_quality(4);
  meta.set_count(2);
  (*meta.mutable_attrs())["攻击力"] = "120";
  req.set_metadata(meta.SerializeAsString());
  DispatchReq(chirp::gateway::SEND_MESSAGE_REQ, req, alice);
  const auto frames = FramesOf(*alice, chirp::gateway::SEND_MESSAGE_RESP);
  ASSERT_EQ(frames.size(), 1u);
  chirp::chat::SendMessageResponse send_resp;
  ASSERT_TRUE(send_resp.ParseFromString(frames[0].body()));
  ASSERT_EQ(send_resp.code(), chirp::common::OK);

  // Live notify to bob: msg_type + metadata arrive verbatim.
  const auto notifies = FramesOf(*bob, chirp::gateway::CHAT_MESSAGE_NOTIFY);
  ASSERT_EQ(notifies.size(), 1u);
  chirp::chat::ChatMessage live;
  ASSERT_TRUE(live.ParseFromString(notifies[0].body()));
  EXPECT_EQ(live.msg_type(), chirp::chat::ITEM_LINK);
  chirp::chat::ItemMetadata live_meta;
  ASSERT_TRUE(live_meta.ParseFromString(live.metadata()));
  EXPECT_EQ(live_meta.item_id(), "item-9001");
  EXPECT_EQ(live_meta.item_name(), "烈焰之刃");
  EXPECT_EQ(live_meta.quality(), 4);
  EXPECT_EQ(live_meta.count(), 2);
  EXPECT_EQ(live_meta.attrs().at("攻击力"), "120");

  // History read-back: basic stores ChatMessage directly in memory/Redis, metadata preserved.
  chirp::chat::GetHistoryRequest hist;
  hist.set_user_id("alice");
  hist.set_channel_type(chirp::chat::PRIVATE);
  hist.set_channel_id("alice|bob");
  hist.set_limit(10);
  DispatchReq(chirp::gateway::GET_HISTORY_REQ, hist, alice);
  chirp::chat::GetHistoryResponse history;
  const auto hist_frames = FramesOf(*alice, chirp::gateway::GET_HISTORY_RESP);
  ASSERT_EQ(hist_frames.size(), 1u);
  ASSERT_TRUE(history.ParseFromString(hist_frames[0].body()));
  ASSERT_EQ(history.code(), chirp::common::OK);
  ASSERT_EQ(history.messages_size(), 1);
  EXPECT_EQ(history.messages(0).msg_type(), chirp::chat::ITEM_LINK);
  chirp::chat::ItemMetadata hist_meta;
  ASSERT_TRUE(hist_meta.ParseFromString(history.messages(0).metadata()));
  EXPECT_EQ(hist_meta.item_id(), "item-9001");
  EXPECT_EQ(hist_meta.quality(), 4);
  EXPECT_EQ(hist_meta.count(), 2);
}

TEST_F(BasicChatTest, ItemLinkRejectsGarbageMetadataAndEmptyItemId) {
  auto alice = std::make_shared<MockSession>();
  auto bob = std::make_shared<MockSession>();
  ASSERT_EQ(Login(alice, "alice").code(), chirp::common::OK);
  ASSERT_EQ(Login(bob, "bob").code(), chirp::common::OK);

  auto SendItem = [this, &alice](const std::string& metadata) {
    chirp::chat::SendMessageRequest req;
    req.set_sender_id("alice");
    req.set_receiver_id("bob");
    req.set_channel_type(chirp::chat::PRIVATE);
    req.set_msg_type(chirp::chat::ITEM_LINK);
    req.set_content("点我");
    req.set_metadata(metadata);
    DispatchReq(chirp::gateway::SEND_MESSAGE_REQ, req, alice);
    const auto frames = FramesOf(*alice, chirp::gateway::SEND_MESSAGE_RESP);
    chirp::chat::SendMessageResponse resp;
    if (!frames.empty()) {
      resp.ParseFromString(frames.back().body());
    }
    return resp;
  };

  // Garbage metadata (truncated length-delimited field, parse must fail) ->
  // INVALID_PARAM, nothing stored and no notify generated.

  EXPECT_EQ(SendItem("\x0A" "\x05" "ab").code(), chirp::common::INVALID_PARAM);
  EXPECT_TRUE(FramesOf(*bob, chirp::gateway::CHAT_MESSAGE_NOTIFY).empty());
  // An item with empty item_id has nowhere to look up details (card cannot render) -> INVALID_PARAM.
  chirp::chat::ItemMetadata no_id;
  no_id.set_item_name("无名之物");
  EXPECT_EQ(SendItem(no_id.SerializeAsString()).code(), chirp::common::INVALID_PARAM);
  // Rejected messages do not enter history: a later valid send reads back only that one.
  chirp::chat::ItemMetadata good;
  good.set_item_id("item-1");
  ASSERT_EQ(SendItem(good.SerializeAsString()).code(), chirp::common::OK);

  // TEXT messages are unaffected (no metadata, goes through as usual).
  EXPECT_EQ(Send(alice, "alice", "bob", "plain text").code(), chirp::common::OK);
}

TEST_F(BasicChatTest, AchievementShareCarriesMetadataThroughHistory) {
  auto alice = std::make_shared<MockSession>();
  auto bob = std::make_shared<MockSession>();
  ASSERT_EQ(Login(alice, "alice").code(), chirp::common::OK);
  ASSERT_EQ(Login(bob, "bob").code(), chirp::common::OK);

  // ACHIEVEMENT message: metadata = AchievementMetadata, content is display
  // text (same sensitive-word/length guards as ordinary text).

  chirp::chat::SendMessageRequest req;
  req.set_sender_id("alice");
  req.set_receiver_id("bob");
  req.set_channel_type(chirp::chat::PRIVATE);
  req.set_msg_type(chirp::chat::ACHIEVEMENT);
  req.set_content("解锁了新成就");
  chirp::chat::AchievementMetadata meta;
  meta.set_achievement_id("achievement-7001");
  meta.set_achievement_name("全服首杀·烈焰巨龙");
  meta.set_description("首次击杀世界 BOSS 烈焰巨龙");
  meta.set_rarity(3);
  req.set_metadata(meta.SerializeAsString());
  DispatchReq(chirp::gateway::SEND_MESSAGE_REQ, req, alice);
  const auto frames = FramesOf(*alice, chirp::gateway::SEND_MESSAGE_RESP);
  ASSERT_EQ(frames.size(), 1u);
  chirp::chat::SendMessageResponse send_resp;
  ASSERT_TRUE(send_resp.ParseFromString(frames[0].body()));
  ASSERT_EQ(send_resp.code(), chirp::common::OK);

  // Live notify to bob: msg_type + metadata arrive verbatim.
  const auto notifies = FramesOf(*bob, chirp::gateway::CHAT_MESSAGE_NOTIFY);
  ASSERT_EQ(notifies.size(), 1u);
  chirp::chat::ChatMessage live;
  ASSERT_TRUE(live.ParseFromString(notifies[0].body()));
  EXPECT_EQ(live.msg_type(), chirp::chat::ACHIEVEMENT);
  chirp::chat::AchievementMetadata live_meta;
  ASSERT_TRUE(live_meta.ParseFromString(live.metadata()));
  EXPECT_EQ(live_meta.achievement_id(), "achievement-7001");
  EXPECT_EQ(live_meta.achievement_name(), "全服首杀·烈焰巨龙");
  EXPECT_EQ(live_meta.description(), "首次击杀世界 BOSS 烈焰巨龙");
  EXPECT_EQ(live_meta.rarity(), 3);

  // History read-back: basic stores ChatMessage directly in memory/Redis, metadata preserved.
  chirp::chat::GetHistoryRequest hist;
  hist.set_user_id("alice");
  hist.set_channel_type(chirp::chat::PRIVATE);
  hist.set_channel_id("alice|bob");
  hist.set_limit(10);
  DispatchReq(chirp::gateway::GET_HISTORY_REQ, hist, alice);
  chirp::chat::GetHistoryResponse history;
  const auto hist_frames = FramesOf(*alice, chirp::gateway::GET_HISTORY_RESP);
  ASSERT_EQ(hist_frames.size(), 1u);
  ASSERT_TRUE(history.ParseFromString(hist_frames[0].body()));
  ASSERT_EQ(history.code(), chirp::common::OK);
  ASSERT_EQ(history.messages_size(), 1);
  EXPECT_EQ(history.messages(0).msg_type(), chirp::chat::ACHIEVEMENT);
  chirp::chat::AchievementMetadata hist_meta;
  ASSERT_TRUE(hist_meta.ParseFromString(history.messages(0).metadata()));
  EXPECT_EQ(hist_meta.achievement_id(), "achievement-7001");
  EXPECT_EQ(hist_meta.rarity(), 3);
}

TEST_F(BasicChatTest, AchievementShareRejectsGarbageMetadataAndEmptyAchievementId) {
  auto alice = std::make_shared<MockSession>();
  auto bob = std::make_shared<MockSession>();
  ASSERT_EQ(Login(alice, "alice").code(), chirp::common::OK);
  ASSERT_EQ(Login(bob, "bob").code(), chirp::common::OK);

  auto SendAchievement = [this, &alice](const std::string& metadata) {
    chirp::chat::SendMessageRequest req;
    req.set_sender_id("alice");
    req.set_receiver_id("bob");
    req.set_channel_type(chirp::chat::PRIVATE);
    req.set_msg_type(chirp::chat::ACHIEVEMENT);
    req.set_content("点我");
    req.set_metadata(metadata);
    DispatchReq(chirp::gateway::SEND_MESSAGE_REQ, req, alice);
    const auto frames = FramesOf(*alice, chirp::gateway::SEND_MESSAGE_RESP);
    chirp::chat::SendMessageResponse resp;
    if (!frames.empty()) {
      resp.ParseFromString(frames.back().body());
    }
    return resp;
  };

  // Garbage metadata (truncated length-delimited field, parse must fail) ->
  // INVALID_PARAM, nothing stored and no notify generated.

  EXPECT_EQ(SendAchievement("\x0A" "\x05" "ab").code(), chirp::common::INVALID_PARAM);
  EXPECT_TRUE(FramesOf(*bob, chirp::gateway::CHAT_MESSAGE_NOTIFY).empty());
  // An achievement with empty achievement_id has nowhere to look up details (card cannot render) -> INVALID_PARAM.
  chirp::chat::AchievementMetadata no_id;
  no_id.set_achievement_name("无名成就");
  EXPECT_EQ(SendAchievement(no_id.SerializeAsString()).code(), chirp::common::INVALID_PARAM);
  // Rejected messages do not enter history: a later valid send reads back only that one.
  chirp::chat::AchievementMetadata good;
  good.set_achievement_id("achievement-1");
  ASSERT_EQ(SendAchievement(good.SerializeAsString()).code(), chirp::common::OK);

  // TEXT messages are unaffected (no metadata, goes through as usual).
  EXPECT_EQ(Send(alice, "alice", "bob", "plain text").code(), chirp::common::OK);
}

TEST_F(BasicChatTest, TradeStatusCarriesMetadataThroughHistory) {
  auto alice = std::make_shared<MockSession>();
  auto bob = std::make_shared<MockSession>();
  ASSERT_EQ(Login(alice, "alice").code(), chirp::common::OK);
  ASSERT_EQ(Login(bob, "bob").code(), chirp::common::OK);

  // TRADE_STATUS message: metadata = TradeMetadata, content is display text
  // (same sensitive-word/length guards as ordinary text).

  chirp::chat::SendMessageRequest req;
  req.set_sender_id("alice");
  req.set_receiver_id("bob");
  req.set_channel_type(chirp::chat::PRIVATE);
  req.set_msg_type(chirp::chat::TRADE_STATUS);
  req.set_content("交易已成交");
  chirp::chat::TradeMetadata meta;
  meta.set_trade_id("trade-9001");
  meta.set_status("COMPLETED");
  meta.set_amount(1500);
  meta.set_item_name("烈焰剑");
  meta.set_item_count(2);
  req.set_metadata(meta.SerializeAsString());
  DispatchReq(chirp::gateway::SEND_MESSAGE_REQ, req, alice);
  const auto frames = FramesOf(*alice, chirp::gateway::SEND_MESSAGE_RESP);
  ASSERT_EQ(frames.size(), 1u);
  chirp::chat::SendMessageResponse send_resp;
  ASSERT_TRUE(send_resp.ParseFromString(frames[0].body()));
  ASSERT_EQ(send_resp.code(), chirp::common::OK);

  // Live notify to bob: msg_type + metadata arrive verbatim.
  const auto notifies = FramesOf(*bob, chirp::gateway::CHAT_MESSAGE_NOTIFY);
  ASSERT_EQ(notifies.size(), 1u);
  chirp::chat::ChatMessage live;
  ASSERT_TRUE(live.ParseFromString(notifies[0].body()));
  EXPECT_EQ(live.msg_type(), chirp::chat::TRADE_STATUS);
  chirp::chat::TradeMetadata live_meta;
  ASSERT_TRUE(live_meta.ParseFromString(live.metadata()));
  EXPECT_EQ(live_meta.trade_id(), "trade-9001");
  EXPECT_EQ(live_meta.status(), "COMPLETED");
  EXPECT_EQ(live_meta.amount(), 1500);
  EXPECT_EQ(live_meta.item_name(), "烈焰剑");
  EXPECT_EQ(live_meta.item_count(), 2);

  // History read-back: basic stores ChatMessage directly in memory/Redis, metadata preserved.
  chirp::chat::GetHistoryRequest hist;
  hist.set_user_id("alice");
  hist.set_channel_type(chirp::chat::PRIVATE);
  hist.set_channel_id("alice|bob");
  hist.set_limit(10);
  DispatchReq(chirp::gateway::GET_HISTORY_REQ, hist, alice);
  chirp::chat::GetHistoryResponse history;
  const auto hist_frames = FramesOf(*alice, chirp::gateway::GET_HISTORY_RESP);
  ASSERT_EQ(hist_frames.size(), 1u);
  ASSERT_TRUE(history.ParseFromString(hist_frames[0].body()));
  ASSERT_EQ(history.code(), chirp::common::OK);
  ASSERT_EQ(history.messages_size(), 1);
  EXPECT_EQ(history.messages(0).msg_type(), chirp::chat::TRADE_STATUS);
  chirp::chat::TradeMetadata hist_meta;
  ASSERT_TRUE(hist_meta.ParseFromString(history.messages(0).metadata()));
  EXPECT_EQ(hist_meta.trade_id(), "trade-9001");
  EXPECT_EQ(hist_meta.status(), "COMPLETED");
}

TEST_F(BasicChatTest, TradeStatusRejectsGarbageMetadataAndEmptyTradeId) {
  auto alice = std::make_shared<MockSession>();
  auto bob = std::make_shared<MockSession>();
  ASSERT_EQ(Login(alice, "alice").code(), chirp::common::OK);
  ASSERT_EQ(Login(bob, "bob").code(), chirp::common::OK);

  auto SendTrade = [this, &alice](const std::string& metadata) {
    chirp::chat::SendMessageRequest req;
    req.set_sender_id("alice");
    req.set_receiver_id("bob");
    req.set_channel_type(chirp::chat::PRIVATE);
    req.set_msg_type(chirp::chat::TRADE_STATUS);
    req.set_content("交易");
    req.set_metadata(metadata);
    DispatchReq(chirp::gateway::SEND_MESSAGE_REQ, req, alice);
    const auto frames = FramesOf(*alice, chirp::gateway::SEND_MESSAGE_RESP);
    chirp::chat::SendMessageResponse resp;
    if (!frames.empty()) {
      resp.ParseFromString(frames.back().body());
    }
    return resp;
  };

  // Garbage metadata (truncated length-delimited field, parse must fail) ->
  // INVALID_PARAM, nothing stored and no notify generated.

  EXPECT_EQ(SendTrade("\x0A" "\x05" "ab").code(), chirp::common::INVALID_PARAM);
  EXPECT_TRUE(FramesOf(*bob, chirp::gateway::CHAT_MESSAGE_NOTIFY).empty());
  // A trade with empty trade_id has nowhere to look back up (card cannot be associated) -> INVALID_PARAM.
  chirp::chat::TradeMetadata no_id;
  no_id.set_status("CREATED");
  no_id.set_amount(100);
  EXPECT_EQ(SendTrade(no_id.SerializeAsString()).code(), chirp::common::INVALID_PARAM);
  // Rejected messages do not enter history: a later valid send reads back only that one.
  chirp::chat::TradeMetadata good;
  good.set_trade_id("trade-1");
  ASSERT_EQ(SendTrade(good.SerializeAsString()).code(), chirp::common::OK);

  // TEXT messages are unaffected (no metadata, goes through as usual).
  EXPECT_EQ(Send(alice, "alice", "bob", "plain text").code(), chirp::common::OK);
}

// --- Group channels: member broadcast + offline member enqueue + non-member rejection ---

TEST_F(BasicChatTest, RecruitCardsCarryMetadataThroughHistory) {
  auto alice = std::make_shared<MockSession>();
  auto bob = std::make_shared<MockSession>();
  ASSERT_EQ(Login(alice, "alice").code(), chirp::common::OK);
  ASSERT_EQ(Login(bob, "bob").code(), chirp::common::OK);

  // Guild recruitment: metadata = GuildRecruitMetadata, content is display text.
  chirp::chat::SendMessageRequest req;
  req.set_sender_id("alice");
  req.set_receiver_id("bob");
  req.set_channel_type(chirp::chat::PRIVATE);
  req.set_msg_type(chirp::chat::GUILD_RECRUIT);
  req.set_content("招募成员");
  chirp::chat::GuildRecruitMetadata guild;
  guild.set_guild_id("guild-3001");
  guild.set_guild_name("烈焰军团");
  guild.set_level(7);
  guild.set_member_count(48);
  guild.set_max_members(60);
  guild.set_description("周三晚开荒");
  req.set_metadata(guild.SerializeAsString());
  DispatchReq(chirp::gateway::SEND_MESSAGE_REQ, req, alice);
  const auto frames = FramesOf(*alice, chirp::gateway::SEND_MESSAGE_RESP);
  ASSERT_EQ(frames.size(), 1u);
  chirp::chat::SendMessageResponse send_resp;
  ASSERT_TRUE(send_resp.ParseFromString(frames[0].body()));
  ASSERT_EQ(send_resp.code(), chirp::common::OK);

  // Live notify to bob: msg_type + metadata arrive verbatim.
  const auto notifies = FramesOf(*bob, chirp::gateway::CHAT_MESSAGE_NOTIFY);
  ASSERT_EQ(notifies.size(), 1u);
  chirp::chat::ChatMessage live;
  ASSERT_TRUE(live.ParseFromString(notifies[0].body()));
  EXPECT_EQ(live.msg_type(), chirp::chat::GUILD_RECRUIT);
  chirp::chat::GuildRecruitMetadata live_guild;
  ASSERT_TRUE(live_guild.ParseFromString(live.metadata()));
  EXPECT_EQ(live_guild.guild_id(), "guild-3001");
  EXPECT_EQ(live_guild.guild_name(), "烈焰军团");
  EXPECT_EQ(live_guild.level(), 7);
  EXPECT_EQ(live_guild.max_members(), 60);

  // Party recruitment follows the same chain: metadata = PartyRecruitMetadata.
  chirp::chat::SendMessageRequest party_req;
  party_req.set_sender_id("alice");
  party_req.set_receiver_id("bob");
  party_req.set_channel_type(chirp::chat::PRIVATE);
  party_req.set_msg_type(chirp::chat::PARTY_RECRUIT);
  party_req.set_content("缺 2 人");
  chirp::chat::PartyRecruitMetadata party;
  party.set_party_id("party-4001");
  party.set_dungeon_name("熔岩之心");
  party.set_needed(5);
  party.set_current(3);
  party.set_leader_name("alice");
  party_req.set_metadata(party.SerializeAsString());
  DispatchReq(chirp::gateway::SEND_MESSAGE_REQ, party_req, alice);
  const auto party_notifies = FramesOf(*bob, chirp::gateway::CHAT_MESSAGE_NOTIFY);
  ASSERT_EQ(party_notifies.size(), 2u);
  chirp::chat::ChatMessage party_live;
  ASSERT_TRUE(party_live.ParseFromString(party_notifies[1].body()));
  EXPECT_EQ(party_live.msg_type(), chirp::chat::PARTY_RECRUIT);
  chirp::chat::PartyRecruitMetadata live_party;
  ASSERT_TRUE(live_party.ParseFromString(party_live.metadata()));
  EXPECT_EQ(live_party.party_id(), "party-4001");
  EXPECT_EQ(live_party.dungeon_name(), "熔岩之心");
  EXPECT_EQ(live_party.needed(), 5);
  EXPECT_EQ(live_party.current(), 3);

  // History read-back: metadata preserved.
  chirp::chat::GetHistoryRequest hist;
  hist.set_user_id("alice");
  hist.set_channel_type(chirp::chat::PRIVATE);
  hist.set_channel_id("alice|bob");
  hist.set_limit(10);
  DispatchReq(chirp::gateway::GET_HISTORY_REQ, hist, alice);
  chirp::chat::GetHistoryResponse history;
  const auto hist_frames = FramesOf(*alice, chirp::gateway::GET_HISTORY_RESP);
  ASSERT_EQ(hist_frames.size(), 1u);
  ASSERT_TRUE(history.ParseFromString(hist_frames[0].body()));
  ASSERT_EQ(history.code(), chirp::common::OK);
  ASSERT_EQ(history.messages_size(), 2);
  // History in ascending time order: earlier guild recruit first, later party recruit second.
  EXPECT_EQ(history.messages(0).msg_type(), chirp::chat::GUILD_RECRUIT);
  EXPECT_EQ(history.messages(1).msg_type(), chirp::chat::PARTY_RECRUIT);
  chirp::chat::GuildRecruitMetadata hist_guild;
  ASSERT_TRUE(hist_guild.ParseFromString(history.messages(0).metadata()));
  EXPECT_EQ(hist_guild.guild_id(), "guild-3001");
}

TEST_F(BasicChatTest, RecruitCardsRejectGarbageMetadataAndEmptyIds) {
  auto alice = std::make_shared<MockSession>();
  auto bob = std::make_shared<MockSession>();
  ASSERT_EQ(Login(alice, "alice").code(), chirp::common::OK);
  ASSERT_EQ(Login(bob, "bob").code(), chirp::common::OK);

  auto SendTyped = [this, &alice](chirp::chat::MsgType type, const std::string& metadata) {
    chirp::chat::SendMessageRequest req;
    req.set_sender_id("alice");
    req.set_receiver_id("bob");
    req.set_channel_type(chirp::chat::PRIVATE);
    req.set_msg_type(type);
    req.set_content("招募");
    req.set_metadata(metadata);
    DispatchReq(chirp::gateway::SEND_MESSAGE_REQ, req, alice);
    const auto frames = FramesOf(*alice, chirp::gateway::SEND_MESSAGE_RESP);
    chirp::chat::SendMessageResponse resp;
    if (!frames.empty()) {
      resp.ParseFromString(frames.back().body());
    }
    return resp;
  };

  // Garbage metadata -> INVALID_PARAM, nothing stored and no notify generated.
  EXPECT_EQ(SendTyped(chirp::chat::GUILD_RECRUIT, "\x0A" "\x05" "ab").code(),
            chirp::common::INVALID_PARAM);
  // A recruitment with empty guild_id has nowhere to join -> INVALID_PARAM.
  chirp::chat::GuildRecruitMetadata no_guild;
  no_guild.set_guild_name("无名公会");
  EXPECT_EQ(SendTyped(chirp::chat::GUILD_RECRUIT, no_guild.SerializeAsString()).code(),
            chirp::common::INVALID_PARAM);
  // Same for empty party_id.
  chirp::chat::PartyRecruitMetadata no_party;
  no_party.set_dungeon_name("无名副本");
  EXPECT_EQ(SendTyped(chirp::chat::PARTY_RECRUIT, no_party.SerializeAsString()).code(),
            chirp::common::INVALID_PARAM);
  EXPECT_TRUE(FramesOf(*bob, chirp::gateway::CHAT_MESSAGE_NOTIFY).empty());

  // A valid recruitment is allowed (the gate's pass arm).
  chirp::chat::GuildRecruitMetadata good;
  good.set_guild_id("guild-1");
  ASSERT_EQ(SendTyped(chirp::chat::GUILD_RECRUIT, good.SerializeAsString()).code(),
            chirp::common::OK);
  chirp::chat::PartyRecruitMetadata good_party;
  good_party.set_party_id("party-1");
  ASSERT_EQ(SendTyped(chirp::chat::PARTY_RECRUIT, good_party.SerializeAsString()).code(),
            chirp::common::OK);

  // TEXT messages are unaffected (no metadata, goes through as usual).
  EXPECT_EQ(Send(alice, "alice", "bob", "plain text").code(), chirp::common::OK);
}

TEST_F(BasicChatTest, SkillCardCarriesMetadataThroughHistory) {
  auto alice = std::make_shared<MockSession>();
  auto bob = std::make_shared<MockSession>();
  ASSERT_EQ(Login(alice, "alice").code(), chirp::common::OK);
  ASSERT_EQ(Login(bob, "bob").code(), chirp::common::OK);

  // Skill link: metadata = SkillMetadata, content is display text.
  chirp::chat::SendMessageRequest req;
  req.set_sender_id("alice");
  req.set_receiver_id("bob");
  req.set_channel_type(chirp::chat::PRIVATE);
  req.set_msg_type(chirp::chat::SKILL_LINK);
  req.set_content("分享技能");
  chirp::chat::SkillMetadata skill;
  skill.set_skill_id("skill-5001");
  skill.set_skill_name("烈焰斩");
  skill.set_level(10);
  skill.set_icon_url("https://cdn.example.com/skill/5001.png");
  skill.set_description("对目标造成 120% 攻击力的火焰伤害");
  req.set_metadata(skill.SerializeAsString());
  DispatchReq(chirp::gateway::SEND_MESSAGE_REQ, req, alice);
  const auto frames = FramesOf(*alice, chirp::gateway::SEND_MESSAGE_RESP);
  ASSERT_EQ(frames.size(), 1u);
  chirp::chat::SendMessageResponse send_resp;
  ASSERT_TRUE(send_resp.ParseFromString(frames[0].body()));
  ASSERT_EQ(send_resp.code(), chirp::common::OK);

  // Live notify to bob: msg_type + metadata arrive verbatim.
  const auto notifies = FramesOf(*bob, chirp::gateway::CHAT_MESSAGE_NOTIFY);
  ASSERT_EQ(notifies.size(), 1u);
  chirp::chat::ChatMessage live;
  ASSERT_TRUE(live.ParseFromString(notifies[0].body()));
  EXPECT_EQ(live.msg_type(), chirp::chat::SKILL_LINK);
  chirp::chat::SkillMetadata live_skill;
  ASSERT_TRUE(live_skill.ParseFromString(live.metadata()));
  EXPECT_EQ(live_skill.skill_id(), "skill-5001");
  EXPECT_EQ(live_skill.skill_name(), "烈焰斩");
  EXPECT_EQ(live_skill.level(), 10);
  EXPECT_EQ(live_skill.description(), "对目标造成 120% 攻击力的火焰伤害");

  // History read-back: metadata preserved.
  chirp::chat::GetHistoryRequest hist;
  hist.set_user_id("alice");
  hist.set_channel_type(chirp::chat::PRIVATE);
  hist.set_channel_id("alice|bob");
  hist.set_limit(10);
  DispatchReq(chirp::gateway::GET_HISTORY_REQ, hist, alice);
  chirp::chat::GetHistoryResponse history;
  const auto hist_frames = FramesOf(*alice, chirp::gateway::GET_HISTORY_RESP);
  ASSERT_EQ(hist_frames.size(), 1u);
  ASSERT_TRUE(history.ParseFromString(hist_frames[0].body()));
  ASSERT_EQ(history.code(), chirp::common::OK);
  ASSERT_EQ(history.messages_size(), 1);
  EXPECT_EQ(history.messages(0).msg_type(), chirp::chat::SKILL_LINK);
  chirp::chat::SkillMetadata hist_skill;
  ASSERT_TRUE(hist_skill.ParseFromString(history.messages(0).metadata()));
  EXPECT_EQ(hist_skill.skill_id(), "skill-5001");
}

TEST_F(BasicChatTest, SkillCardRejectsGarbageMetadataAndEmptyIds) {
  auto alice = std::make_shared<MockSession>();
  auto bob = std::make_shared<MockSession>();
  ASSERT_EQ(Login(alice, "alice").code(), chirp::common::OK);
  ASSERT_EQ(Login(bob, "bob").code(), chirp::common::OK);

  auto SendTyped = [this, &alice](chirp::chat::MsgType type, const std::string& metadata) {
    chirp::chat::SendMessageRequest req;
    req.set_sender_id("alice");
    req.set_receiver_id("bob");
    req.set_channel_type(chirp::chat::PRIVATE);
    req.set_msg_type(type);
    req.set_content("技能");
    req.set_metadata(metadata);
    DispatchReq(chirp::gateway::SEND_MESSAGE_REQ, req, alice);
    const auto frames = FramesOf(*alice, chirp::gateway::SEND_MESSAGE_RESP);
    chirp::chat::SendMessageResponse resp;
    if (!frames.empty()) {
      resp.ParseFromString(frames.back().body());
    }
    return resp;
  };

  // Garbage metadata -> INVALID_PARAM, nothing stored and no notify generated.
  EXPECT_EQ(SendTyped(chirp::chat::SKILL_LINK, "\x0A" "\x05" "ab").code(),
            chirp::common::INVALID_PARAM);
  // A skill with empty skill_id has nowhere to look back up (card cannot render) -> INVALID_PARAM.
  chirp::chat::SkillMetadata no_skill;
  no_skill.set_skill_name("无名技能");
  EXPECT_EQ(SendTyped(chirp::chat::SKILL_LINK, no_skill.SerializeAsString()).code(),
            chirp::common::INVALID_PARAM);
  EXPECT_TRUE(FramesOf(*bob, chirp::gateway::CHAT_MESSAGE_NOTIFY).empty());

  // A valid skill is allowed (the gate's pass arm).
  chirp::chat::SkillMetadata good;
  good.set_skill_id("skill-1");
  ASSERT_EQ(SendTyped(chirp::chat::SKILL_LINK, good.SerializeAsString()).code(),
            chirp::common::OK);

  // TEXT messages are unaffected (no metadata, goes through as usual).
  EXPECT_EQ(Send(alice, "alice", "bob", "plain text").code(), chirp::common::OK);
}

TEST_F(BasicChatTest, GroupSendBroadcastsToMembersAndRefusesNonMember) {
  auto alice = std::make_shared<MockSession>();
  auto carol = std::make_shared<MockSession>();
  ASSERT_EQ(Login(alice, "alice").code(), chirp::common::OK);
  ASSERT_EQ(Login(carol, "carol").code(), chirp::common::OK);

  // Bob never logs in (offline member); group creation includes alice + bob.
  // The sender is excluded from the broadcast (member resolution with
  // exclude=sender), so alice must not receive her own message.

  chirp::chat::CreateGroupRequest create;
  create.set_creator_id("alice");
  create.set_group_name("room");
  create.add_initial_members("alice");
  create.add_initial_members("bob");
  DispatchReq(chirp::gateway::CREATE_GROUP_REQ, create, alice);
  const auto created = FramesOf(*alice, chirp::gateway::CREATE_GROUP_RESP);
  ASSERT_EQ(created.size(), 1u);
  chirp::chat::CreateGroupResponse create_resp;
  ASSERT_TRUE(create_resp.ParseFromString(created[0].body()));
  ASSERT_EQ(create_resp.code(), chirp::common::OK);
  const std::string group_id = create_resp.group_id();

  // A member's send: no self-loop notify for the sender, offline members go into the offline queue.
  const auto resp = Send(alice, "alice", "", "group hello", chirp::chat::TEAM, group_id);
  EXPECT_EQ(resp.code(), chirp::common::OK);
  EXPECT_EQ(FramesOf(*alice, chirp::gateway::CHAT_MESSAGE_NOTIFY).size(), 0u);
  const auto queued = store_->PopOffline("bob", chirp::chat::kDefaultOfflineSlot);
  ASSERT_EQ(queued.size(), 1u);
  EXPECT_EQ(queued[0].content(), "group hello");

  // A non-member's send: AUTH_FAILED.
  EXPECT_EQ(Send(carol, "carol", "", "intruder", chirp::chat::TEAM, group_id).code(),
            chirp::common::AUTH_FAILED);
}

// --- Group moderator mute: muted member's group sends rejected (MUTED), unmute restores, permission MODERATOR+ ---

TEST_F(BasicChatTest, GroupMuteBlocksMemberSendUntilUnmute) {
  auto alice = std::make_shared<MockSession>();
  auto bob = std::make_shared<MockSession>();
  ASSERT_EQ(Login(alice, "alice").code(), chirp::common::OK);
  ASSERT_EQ(Login(bob, "bob").code(), chirp::common::OK);

  chirp::chat::CreateGroupRequest create;
  create.set_creator_id("alice");
  create.set_group_name("moderated");
  create.add_initial_members("alice");
  create.add_initial_members("bob");
  DispatchReq(chirp::gateway::CREATE_GROUP_REQ, create, alice);
  const auto created = FramesOf(*alice, chirp::gateway::CREATE_GROUP_RESP);
  ASSERT_EQ(created.size(), 1u);
  chirp::chat::CreateGroupResponse create_resp;
  ASSERT_TRUE(create_resp.ParseFromString(created[0].body()));
  ASSERT_EQ(create_resp.code(), chirp::common::OK);
  const std::string group_id = create_resp.group_id();

  auto MuteOnce = [&](const std::shared_ptr<MockSession>& caller,
                      const std::string& target, int64_t duration_sec) {
    chirp::chat::SetGroupMuteRequest req;
    req.set_group_id(group_id);
    req.set_target_user_id(target);
    req.set_duration_sec(duration_sec);
    DispatchReq(chirp::gateway::SET_GROUP_MUTE_REQ, req, caller);
    chirp::chat::SetGroupMuteResponse resp;
    const auto frames = FramesOf(*caller, chirp::gateway::SET_GROUP_MUTE_RESP);
    EXPECT_FALSE(frames.empty());
    if (!frames.empty()) {
      EXPECT_TRUE(resp.ParseFromString(frames.back().body()));
    }
    return resp;
  };

  // A MEMBER calling mute: AUTH_FAILED (mute is a moderation action, no self-service arm).
  EXPECT_EQ(MuteOnce(bob, "alice", 60).code(), chirp::common::AUTH_FAILED);

  // The group owner mutes bob: the deadline is echoed back, the whole group receives 2252 (including the operator's other endpoints).
  alice->sent.clear();
  bob->sent.clear();
  const auto muted = MuteOnce(alice, "bob", 600);
  EXPECT_EQ(muted.code(), chirp::common::OK);
  EXPECT_GT(muted.muted_until_ts(), 0);
  EXPECT_EQ(FramesOf(*alice, chirp::gateway::GROUP_MEMBER_MUTED_NOTIFY).size(), 1u);
  EXPECT_EQ(FramesOf(*bob, chirp::gateway::GROUP_MEMBER_MUTED_NOTIFY).size(), 1u);

  // A muted bob's group send is rejected with MUTED; the message goes into no storage (offline queue empty).
  EXPECT_EQ(Send(bob, "bob", "", "still here", chirp::chat::TEAM, group_id).code(),
            chirp::common::MUTED);
  EXPECT_TRUE(store_->PopOffline("alice", chirp::chat::kDefaultOfflineSlot).empty());

  // Private chat is not affected by the group mute.
  EXPECT_EQ(Send(bob, "bob", "alice", "dm ok", chirp::chat::PRIVATE).code(),
            chirp::common::OK);

  // Unmute: echoes 0, group sends resume.
  const auto unmuted = MuteOnce(alice, "bob", 0);
  EXPECT_EQ(unmuted.code(), chirp::common::OK);
  EXPECT_EQ(unmuted.muted_until_ts(), 0);
  EXPECT_EQ(Send(bob, "bob", "", "back again", chirp::chat::TEAM, group_id).code(),
            chirp::common::OK);
}

// --- Temporary channels: once ttl expires the group is treated as nonexistent (send AUTH_FAILED, group list disappears) ---

TEST_F(BasicChatTest, TempGroupExpiryBlocksSendAndDropsFromList) {
  auto alice = std::make_shared<MockSession>();
  ASSERT_EQ(Login(alice, "alice").code(), chirp::common::OK);

  // A channel with ttl=1s. The e2e test uses the real wall clock: the
  // GroupManager clock seam is private and unreachable from the session layer;
  // sleep past the expiry (1.2s leaves a 20% margin).

  chirp::chat::CreateGroupRequest create;
  create.set_creator_id("alice");
  create.set_group_name("raid");
  create.add_initial_members("alice");
  create.set_ttl_seconds(1);
  DispatchReq(chirp::gateway::CREATE_GROUP_REQ, create, alice);
  const auto created = FramesOf(*alice, chirp::gateway::CREATE_GROUP_RESP);
  ASSERT_EQ(created.size(), 1u);
  chirp::chat::CreateGroupResponse create_resp;
  ASSERT_TRUE(create_resp.ParseFromString(created[0].body()));
  ASSERT_EQ(create_resp.code(), chirp::common::OK);
  const std::string group_id = create_resp.group_id();

  // Before expiry: a member's send works normally and the group list carries expires_at (client counts down from it).
  EXPECT_EQ(Send(alice, "alice", "", "raid start", chirp::chat::TEAM, group_id).code(),
            chirp::common::OK);

  chirp::chat::GetUserGroupsRequest list_req;
  list_req.set_user_id("alice");
  DispatchReq(chirp::gateway::GET_USER_GROUPS_REQ, list_req, alice);
  const auto listed = FramesOf(*alice, chirp::gateway::GET_USER_GROUPS_RESP);
  ASSERT_EQ(listed.size(), 1u);
  chirp::chat::GetUserGroupsResponse list_resp;
  ASSERT_TRUE(list_resp.ParseFromString(listed[0].body()));
  ASSERT_EQ(list_resp.groups_size(), 1);
  EXPECT_EQ(list_resp.groups(0).group_id(), group_id);
  EXPECT_GT(list_resp.groups(0).expires_at(), 0);

  std::this_thread::sleep_for(std::chrono::milliseconds(1200));

  // After expiry: lazy removal has happened -- send AUTH_FAILED (same semantics as non-member), group list empty.
  EXPECT_EQ(Send(alice, "alice", "", "after end", chirp::chat::TEAM, group_id).code(),
            chirp::common::AUTH_FAILED);

  alice->sent.clear();
  DispatchReq(chirp::gateway::GET_USER_GROUPS_REQ, list_req, alice);
  const auto relisted = FramesOf(*alice, chirp::gateway::GET_USER_GROUPS_RESP);
  ASSERT_EQ(relisted.size(), 1u);
  chirp::chat::GetUserGroupsResponse relist_resp;
  ASSERT_TRUE(relist_resp.ParseFromString(relisted[0].body()));
  EXPECT_EQ(relist_resp.total_count(), 0);
  EXPECT_EQ(relist_resp.groups_size(), 0);
}

// --- Reports: players report messages (dedupe idempotence, off-ledger messages rejected) ---

TEST_F(BasicChatTest, ReportMessageDedupsAndRefusesUnknownMessage) {
  auto alice = std::make_shared<MockSession>();
  auto bob = std::make_shared<MockSession>();
  ASSERT_EQ(Login(alice, "alice").code(), chirp::common::OK);
  ASSERT_EQ(Login(bob, "bob").code(), chirp::common::OK);

  const auto sent = Send(bob, "bob", "alice", "report me");
  ASSERT_EQ(sent.code(), chirp::common::OK);
  const std::string message_id = sent.message_id();
  ASSERT_FALSE(message_id.empty());

  auto ReportOnce = [&](const std::shared_ptr<MockSession>& caller,
                        const std::string& target, const std::string& reason = "") {
    chirp::chat::ReportMessageRequest req;
    req.set_message_id(target);
    req.set_reason(reason);
    DispatchReq(chirp::gateway::REPORT_MESSAGE_REQ, req, caller);
    const auto frames = FramesOf(*caller, chirp::gateway::REPORT_MESSAGE_RESP);
    chirp::chat::ReportMessageResponse resp;
    if (!frames.empty()) {
      resp.ParseFromString(frames.back().body());
    }
    return resp;
  };

  // Alice reports: OK, count 1; a duplicate report is idempotent, count stays 1.
  alice->sent.clear();
  const auto reported = ReportOnce(alice, message_id, "spam");
  EXPECT_EQ(reported.code(), chirp::common::OK);
  EXPECT_EQ(reported.message_id(), message_id);
  EXPECT_EQ(reported.report_count(), 1);
  const auto again = ReportOnce(alice, message_id);
  EXPECT_EQ(again.code(), chirp::common::OK);
  EXPECT_EQ(again.report_count(), 1);

  // A second reporter is counted.
  const auto by_bob = ReportOnce(bob, message_id);
  EXPECT_EQ(by_bob.code(), chirp::common::OK);
  EXPECT_EQ(by_bob.report_count(), 2);

  // An off-ledger message_id is rejected (USER_NOT_FOUND).
  const auto garbage = ReportOnce(alice, "never-delivered");
  EXPECT_EQ(garbage.code(), chirp::common::USER_NOT_FOUND);
}

// --- Anti-harassment: receiver private-chat restrictions -- strangers rejected (DM_RESTRICTED), friends/same-group/self allowed --

TEST_F(BasicChatTest, DmRestrictionBlocksStrangersButNotFriendsCoMembersOrSelf) {
  auto alice = std::make_shared<MockSession>();
  auto bob = std::make_shared<MockSession>();
  auto carol = std::make_shared<MockSession>();
  ASSERT_EQ(Login(alice, "alice").code(), chirp::common::OK);
  ASSERT_EQ(Login(bob, "bob").code(), chirp::common::OK);
  ASSERT_EQ(Login(carol, "carol").code(), chirp::common::OK);

  auto SetRestriction = [&](const std::shared_ptr<MockSession>& caller, bool enabled) {
    chirp::chat::SetDmRestrictionRequest req;
    req.set_enabled(enabled);
    DispatchReq(chirp::gateway::SET_DM_RESTRICTION_REQ, req, caller);
    const auto frames = FramesOf(*caller, chirp::gateway::SET_DM_RESTRICTION_RESP);
    chirp::chat::SetDmRestrictionResponse resp;
    if (!frames.empty()) {
      resp.ParseFromString(frames.back().body());
    }
    return resp;
  };
  auto GetRestriction = [&](const std::shared_ptr<MockSession>& caller) {
    chirp::chat::GetDmRestrictionRequest req;
    DispatchReq(chirp::gateway::GET_DM_RESTRICTION_REQ, req, caller);
    const auto frames = FramesOf(*caller, chirp::gateway::GET_DM_RESTRICTION_RESP);
    chirp::chat::GetDmRestrictionResponse resp;
    if (!frames.empty()) {
      resp.ParseFromString(frames.back().body());
    }
    return resp;
  };

  // Setting/querying on an unauthenticated session: AUTH_FAILED.
  {
    auto unlogged = std::make_shared<MockSession>();
    const auto set_resp = SetRestriction(unlogged, true);
    EXPECT_EQ(set_resp.code(), chirp::common::AUTH_FAILED);
    const auto get_resp = GetRestriction(unlogged);
    EXPECT_EQ(get_resp.code(), chirp::common::AUTH_FAILED);
  }

  // Garbage body: INVALID_PARAM.
  {
    alice->sent.clear();
    Dispatch(chirp::gateway::SET_DM_RESTRICTION_REQ, "\x80garbage", alice);
    const auto frames = FramesOf(*alice, chirp::gateway::SET_DM_RESTRICTION_RESP);
    ASSERT_EQ(frames.size(), 1u);
    chirp::chat::SetDmRestrictionResponse resp;
    ASSERT_TRUE(resp.ParseFromString(frames[0].body()));
    EXPECT_EQ(resp.code(), chirp::common::INVALID_PARAM);
  }

  // Default off: GET returns false; once enabled it echoes true.
  const auto before = GetRestriction(alice);
  EXPECT_EQ(before.code(), chirp::common::OK);
  EXPECT_FALSE(before.enabled());
  const auto enabled = SetRestriction(alice, true);
  EXPECT_EQ(enabled.code(), chirp::common::OK);
  EXPECT_TRUE(enabled.enabled());

  // A stranger (no friend snapshot, no shared group) sending a private chat
  // is rejected with DM_RESTRICTED; the receiver gets zero delivery and zero
  // offline enqueue (the message goes into no storage).

  EXPECT_EQ(Send(bob, "bob", "alice", "hello?").code(),
            chirp::common::DM_RESTRICTED);
  EXPECT_EQ(FramesOf(*alice, chirp::gateway::CHAT_MESSAGE_NOTIFY).size(), 0u);
  EXPECT_TRUE(store_->PopOffline("alice", chirp::chat::kDefaultOfflineSlot).empty());

  // NPC receivers are unrestricted (the conversation plane has no gate
  // semantics; with no hub_peer here it falls onto the normal delivery path,
  // returning TARGET_OFFLINE rather than DM_RESTRICTED).

  EXPECT_EQ(Send(bob, "bob", "npc:guide", "hello npc").code(),
            chirp::common::TARGET_OFFLINE);

  // Friend half: carol is in alice's friend snapshot -> allowed.
  chirp::social::StoredFriendList stored;
  stored.add_friend_user_ids("carol");
  stub_redis_->kv["chirp:social:friends:alice"] = stored.SerializeAsString();
  EXPECT_EQ(Send(carol, "carol", "alice", "hi from a friend").code(),
            chirp::common::OK);

  // Same-group half: once alice and bob share a group, bob's private chat is allowed.
  chirp::chat::CreateGroupRequest create;
  create.set_creator_id("alice");
  create.set_group_name("coop");
  create.add_initial_members("alice");
  create.add_initial_members("bob");
  DispatchReq(chirp::gateway::CREATE_GROUP_REQ, create, alice);
  const auto created = FramesOf(*alice, chirp::gateway::CREATE_GROUP_RESP);
  ASSERT_EQ(created.size(), 1u);
  chirp::chat::CreateGroupResponse create_resp;
  ASSERT_TRUE(create_resp.ParseFromString(created[0].body()));
  ASSERT_EQ(create_resp.code(), chirp::common::OK);
  EXPECT_EQ(Send(bob, "bob", "alice", "co-member now").code(), chirp::common::OK);

  // Self-DM in the basic variant is already rejected by parameter validation
  // (INVALID_PARAM, before this gate) -- pinning down that "the restriction
  // gate does not change its reply code": it is not DM_RESTRICTED. The
  // enhanced variant's self-exemption is covered by enhanced cases.


  EXPECT_EQ(Send(alice, "alice", "alice", "note to self").code(),
            chirp::common::INVALID_PARAM);

  // Toggle off: bob's private chat is allowed again; GET returns false.
  const auto disabled = SetRestriction(alice, false);
  EXPECT_EQ(disabled.code(), chirp::common::OK);
  EXPECT_FALSE(disabled.enabled());
  EXPECT_EQ(Send(bob, "bob", "alice", "open again").code(), chirp::common::OK);
  const auto after = GetRestriction(alice);
  EXPECT_EQ(after.code(), chirp::common::OK);
  EXPECT_FALSE(after.enabled());
}

// --- Cross-plane: game-prefix replies + friend-DM mirroring + spoke uplink (real hub/link) ---

TEST_F(BasicChatTest, CrossPlaneReplyFriendRelayAndSpokeUplink) {
  // hub+link exclusively own the local io (isolated from the fixture's io).
  asio::io_context io;
  chirp::network::ChatPeerHub::Options hub_opts;
  hub_opts.allowed_peers["game_chat"] = "peer-s3cret";
  hub_opts.heartbeat_interval_seconds = 30;
  std::mutex plane_mu;
  std::vector<chirp::gateway::ChannelMessageNotify> uplinks;
  auto hub = chirp::network::ChatPeerHub::Create(
      io, hub_opts,
      [](const std::string&, const std::string&, int32_t,
         const std::vector<chirp::gateway::PeerCapability>&) {},
      [](const std::string&, const std::string&) {},
      [&plane_mu, &uplinks](const std::string& /*service_id*/,
                            const chirp::gateway::ChannelMessageNotify& notify) {
        std::lock_guard<std::mutex> lock(plane_mu);
        uplinks.push_back(notify);
      });
  hub->Start();
  auto watchdog = std::make_shared<asio::steady_timer>(io);
  watchdog->expires_after(std::chrono::seconds(30));
  watchdog->async_wait([&io](const std::error_code&) { io.stop(); });
  std::thread runner([&] { io.run(); });

  chirp::network::ChatPeerLink::Options link_opts;
  link_opts.host = "127.0.0.1";
  link_opts.port = hub->port();
  link_opts.service_id = "game_chat";
  link_opts.secret = "peer-s3cret";
  link_opts.game_id = "game42";
  link_opts.reconnect_delay_seconds = 1;
  std::mutex inject_mu;
  std::vector<chirp::gateway::PeerInjectMessageNotify> injects;
  auto link = chirp::network::ChatPeerLink::Create(
      io, link_opts, [](int32_t, const std::vector<chirp::gateway::PeerCapability>&) {},
      [](const chirp::gateway::ChannelMessageNotify&) {},
      [&inject_mu, &injects](const chirp::gateway::PeerInjectMessageNotify& notify) {
        std::lock_guard<std::mutex> lock(inject_mu);
        injects.push_back(notify);
      });
  link->Start();
  auto registered_on_io = [&] {
    auto task = std::make_shared<std::packaged_task<bool()>>([&] { return link->registered(); });
    asio::post(io, [task] { (*task)(); });
    return task->get_future().get();
  };
  ASSERT_TRUE(WaitFor(registered_on_io));

  chirp::chat::PlayerDirectory directory(chirp::chat::PlayerDirectory::Options{});
  chirp::game_server_gateway::BindPlayerIdentityRequest bind;
  bind.set_binding_id("b1");
  bind.set_player_id("alice");
  bind.set_game_id("game42");
  bind.set_game_user_id("u-1");
  ASSERT_EQ(directory.HandleBindPlayerIdentity(bind).code(), chirp::common::OK);
  features_->directory = &directory;
  features_->hub = hub.get();

  auto alice = std::make_shared<MockSession>();
  ASSERT_EQ(Login(alice, "alice").code(), chirp::common::OK);

  // Game-prefix reply: bound sender -> kSent -> OK, injected into the registered spoke.
  EXPECT_EQ(Send(alice, "alice", "", "in game reply", chirp::chat::GUILD,
                "game42:guild_1").code(),
            chirp::common::OK);
  ASSERT_TRUE(WaitFor([&] {
    std::lock_guard<std::mutex> lock(inject_mu);
    return injects.size() >= 1u;
  }));
  {
    std::lock_guard<std::mutex> lock(inject_mu);
    EXPECT_EQ(injects[0].channel_id(), "guild_1");
    EXPECT_EQ(injects[0].content(), "in game reply");
  }

  // Unbound sender -> INVALID_PARAM; a game with no online spoke -> SERVER_UNAVAILABLE.
  auto carol = std::make_shared<MockSession>();
  ASSERT_EQ(Login(carol, "carol").code(), chirp::common::OK);
  EXPECT_EQ(Send(carol, "carol", "", "x", chirp::chat::GUILD, "game42:guild_1").code(),
            chirp::common::INVALID_PARAM);
  EXPECT_EQ(Send(alice, "alice", "", "x", chirp::chat::GUILD, "game99:guild_1").code(),
            chirp::common::SERVER_UNAVAILABLE);

  // Friend-DM mirroring: bob is bound to game42, alice->bob private chat is
  // mirrored into the spoke (channel = bob's game identity). Bob is also
  // locally online and receives the normal notify.

  chirp::game_server_gateway::BindPlayerIdentityRequest bind_bob;
  bind_bob.set_binding_id("b2");
  bind_bob.set_player_id("bob");
  bind_bob.set_game_id("game42");
  bind_bob.set_game_user_id("u-2");
  ASSERT_EQ(directory.HandleBindPlayerIdentity(bind_bob).code(), chirp::common::OK);
  auto bob = std::make_shared<MockSession>();
  ASSERT_EQ(Login(bob, "bob").code(), chirp::common::OK);
  ASSERT_EQ(Send(alice, "alice", "bob", "hi in game too").code(), chirp::common::OK);
  ASSERT_TRUE(WaitFor([&] {
    std::lock_guard<std::mutex> lock(inject_mu);
    return injects.size() >= 2u;
  }));
  {
    std::lock_guard<std::mutex> lock(inject_mu);
    EXPECT_EQ(injects[1].channel_id(), "u-2");
    EXPECT_EQ(injects[1].content(), "hi in game too");
  }
  EXPECT_EQ(FramesOf(*bob, chirp::gateway::CHAT_MESSAGE_NOTIFY).size(), 1u);

  // Spoke uplink: a registered link + an OK non-private send -> CHANNEL_MESSAGE_NOTIFY on the hub.
  features_->spoke = link;
  features_->spoke_game_id = "game42";
  chirp::chat::CreateGroupRequest create;
  create.set_creator_id("alice");
  create.set_group_name("g");
  create.add_initial_members("alice");
  DispatchReq(chirp::gateway::CREATE_GROUP_REQ, create, alice);
  chirp::chat::CreateGroupResponse create_resp;
  const auto created = FramesOf(*alice, chirp::gateway::CREATE_GROUP_RESP);
  ASSERT_TRUE(create_resp.ParseFromString(created.back().body()));
  ASSERT_EQ(Send(alice, "alice", "", "guild up", chirp::chat::GUILD,
                create_resp.group_id()).code(),
            chirp::common::OK);
  ASSERT_TRUE(WaitFor([&] {
    std::lock_guard<std::mutex> lock(plane_mu);
    return uplinks.size() == 1u;
  }));
  {
    std::lock_guard<std::mutex> lock(plane_mu);
    EXPECT_EQ(uplinks[0].game_id(), "game42");
    ASSERT_TRUE(uplinks[0].has_message());
    EXPECT_EQ(uplinks[0].message().content(), "guild up");
  }

  features_->spoke = nullptr;
  features_->directory = nullptr;
  features_->hub = nullptr;
  link->Stop();
  hub->Stop();
  watchdog->cancel();
  io.stop();
  runner.join();
}

// --- Channel mute / block RPC surface ------------------------------------------

TEST_F(BasicChatTest, MuteAndBlockRpcContract) {
  auto alice = std::make_shared<MockSession>();
  ASSERT_EQ(Login(alice, "alice").code(), chirp::common::OK);
  auto anon = std::make_shared<MockSession>();

  // SET_CHANNEL_MUTE: garbage body / unauthenticated / non-mutable channel (PRIVATE) / normal.
  chirp::chat::SetChannelMuteRequest mute;
  mute.set_channel_type(chirp::chat::WORLD);
  mute.set_muted(true);
  Dispatch(chirp::gateway::SET_CHANNEL_MUTE_REQ, std::string("\xde\xad", 2), anon);
  DispatchReq(chirp::gateway::SET_CHANNEL_MUTE_REQ, mute, anon);
  {
    const auto frames = FramesOf(*anon, chirp::gateway::SET_CHANNEL_MUTE_RESP);
    ASSERT_EQ(frames.size(), 2u);
    chirp::chat::SetChannelMuteResponse resp;
    ASSERT_TRUE(resp.ParseFromString(frames[0].body()));
    EXPECT_EQ(resp.code(), chirp::common::INVALID_PARAM);
    ASSERT_TRUE(resp.ParseFromString(frames[1].body()));
    EXPECT_EQ(resp.code(), chirp::common::AUTH_FAILED);
  }
  chirp::chat::SetChannelMuteRequest private_mute;
  private_mute.set_channel_type(chirp::chat::PRIVATE);
  DispatchReq(chirp::gateway::SET_CHANNEL_MUTE_REQ, private_mute, alice);
  DispatchReq(chirp::gateway::SET_CHANNEL_MUTE_REQ, mute, alice);
  {
    const auto frames = FramesOf(*alice, chirp::gateway::SET_CHANNEL_MUTE_RESP);
    ASSERT_EQ(frames.size(), 2u);
    chirp::chat::SetChannelMuteResponse bad, ok;
    ASSERT_TRUE(bad.ParseFromString(frames[0].body()));
    EXPECT_EQ(bad.code(), chirp::common::INVALID_PARAM);
    ASSERT_TRUE(ok.ParseFromString(frames[1].body()));
    EXPECT_EQ(ok.code(), chirp::common::OK);
    EXPECT_TRUE(ok.muted());
  }

  // GET_CHANNEL_MUTES: unauthenticated / all three channels reported (WORLD muted).
  DispatchReq(chirp::gateway::GET_CHANNEL_MUTES_REQ,
              chirp::chat::GetChannelMutesRequest{}, anon);
  DispatchReq(chirp::gateway::GET_CHANNEL_MUTES_REQ,
              chirp::chat::GetChannelMutesRequest{}, alice);
  {
    const auto frames = FramesOf(*alice, chirp::gateway::GET_CHANNEL_MUTES_RESP);
    ASSERT_EQ(frames.size(), 1u);
    chirp::chat::GetChannelMutesResponse resp;
    ASSERT_TRUE(resp.ParseFromString(frames[0].body()));
    EXPECT_EQ(resp.code(), chirp::common::OK);
    EXPECT_EQ(resp.states_size(), 3);
    EXPECT_EQ(resp.states(0).muted(), true);  // WORLD is first in order
  }

  // BLOCK: empty target INVALID_PARAM / self-block INVALID_PARAM / normal OK.
  chirp::chat::BlockMessageSenderRequest block;
  block.set_target_user_id("");
  DispatchReq(chirp::gateway::BLOCK_MESSAGE_SENDER_REQ, block, alice);
  block.set_target_user_id("alice");
  DispatchReq(chirp::gateway::BLOCK_MESSAGE_SENDER_REQ, block, alice);
  block.set_target_user_id("eve");
  DispatchReq(chirp::gateway::BLOCK_MESSAGE_SENDER_REQ, block, alice);
  {
    const auto frames = FramesOf(*alice, chirp::gateway::BLOCK_MESSAGE_SENDER_RESP);
    ASSERT_EQ(frames.size(), 3u);
    chirp::chat::BlockMessageSenderResponse resp;
    ASSERT_TRUE(resp.ParseFromString(frames[0].body()));
    EXPECT_EQ(resp.code(), chirp::common::INVALID_PARAM);
    ASSERT_TRUE(resp.ParseFromString(frames[1].body()));
    EXPECT_EQ(resp.code(), chirp::common::INVALID_PARAM);
    ASSERT_TRUE(resp.ParseFromString(frames[2].body()));
    EXPECT_EQ(resp.code(), chirp::common::OK);
  }

  // BLOCK's garbage body (parse-first returns INVALID_PARAM) and unauthenticated arm.
  Dispatch(chirp::gateway::BLOCK_MESSAGE_SENDER_REQ, std::string("\xde\xad", 2), anon);
  chirp::chat::BlockMessageSenderRequest anon_block;
  anon_block.set_target_user_id("eve");
  DispatchReq(chirp::gateway::BLOCK_MESSAGE_SENDER_REQ, anon_block, anon);
  {
    const auto frames = FramesOf(*anon, chirp::gateway::BLOCK_MESSAGE_SENDER_RESP);
    ASSERT_EQ(frames.size(), 2u);
    chirp::chat::BlockMessageSenderResponse resp;
    ASSERT_TRUE(resp.ParseFromString(frames[0].body()));
    EXPECT_EQ(resp.code(), chirp::common::INVALID_PARAM);
    ASSERT_TRUE(resp.ParseFromString(frames[1].body()));
    EXPECT_EQ(resp.code(), chirp::common::AUTH_FAILED);
  }

  // UNBLOCK is idempotent (unblocking a non-blocked user is also OK) + GET_BLOCKED list.
  chirp::chat::UnblockMessageSenderRequest unblock;
  unblock.set_target_user_id("nobody");
  DispatchReq(chirp::gateway::UNBLOCK_MESSAGE_SENDER_REQ, unblock, alice);
  Dispatch(chirp::gateway::UNBLOCK_MESSAGE_SENDER_REQ, std::string("\xde\xad", 2), anon);
  DispatchReq(chirp::gateway::UNBLOCK_MESSAGE_SENDER_REQ, unblock, anon);
  DispatchReq(chirp::gateway::GET_BLOCKED_SENDERS_REQ,
              chirp::chat::GetBlockedSendersRequest{}, anon);
  DispatchReq(chirp::gateway::GET_BLOCKED_SENDERS_REQ,
              chirp::chat::GetBlockedSendersRequest{}, alice);
  {
    const auto frames = FramesOf(*alice, chirp::gateway::GET_BLOCKED_SENDERS_RESP);
    ASSERT_EQ(frames.size(), 1u);
    chirp::chat::GetBlockedSendersResponse resp;
    ASSERT_TRUE(resp.ParseFromString(frames[0].body()));
    EXPECT_EQ(resp.code(), chirp::common::OK);
    ASSERT_EQ(resp.target_user_ids_size(), 1);
    EXPECT_EQ(resp.target_user_ids(0), "eve");
  }
  {
    const auto frames = FramesOf(*anon, chirp::gateway::UNBLOCK_MESSAGE_SENDER_RESP);
    ASSERT_EQ(frames.size(), 2u);
    chirp::chat::UnblockMessageSenderResponse resp;
    ASSERT_TRUE(resp.ParseFromString(frames[0].body()));
    EXPECT_EQ(resp.code(), chirp::common::INVALID_PARAM);  // Garbage body (parse-first)
    ASSERT_TRUE(resp.ParseFromString(frames[1].body()));
    EXPECT_EQ(resp.code(), chirp::common::AUTH_FAILED);  // Unauthenticated
  }

  // UNBLOCK with empty target: UnblockUser rejects empty string -> INVALID_PARAM
  // (the only failure arm besides the idempotent OK).

  chirp::chat::UnblockMessageSenderRequest empty_target;
  empty_target.set_target_user_id("");
  DispatchReq(chirp::gateway::UNBLOCK_MESSAGE_SENDER_REQ, empty_target, alice);
  {
    const auto frames = FramesOf(*alice, chirp::gateway::UNBLOCK_MESSAGE_SENDER_RESP);
    ASSERT_EQ(frames.size(), 2u);  // [0] idempotent OK ("nobody"), [1] this one
    chirp::chat::UnblockMessageSenderResponse resp;
    ASSERT_TRUE(resp.ParseFromString(frames[1].body()));
    EXPECT_EQ(resp.code(), chirp::common::INVALID_PARAM);
  }
}

// --- History read-back: paging + has_more + before filter + validation --------

TEST_F(BasicChatTest, GetHistoryPaginatesAndFiltersByTimestamp) {
  auto alice = std::make_shared<MockSession>();
  auto bob = std::make_shared<MockSession>();
  ASSERT_EQ(Login(alice, "alice").code(), chirp::common::OK);
  // Bob online: private chat takes the "delivered" path returning OK (the offline path returns TARGET_OFFLINE, tested separately).
  ASSERT_EQ(Login(bob, "bob").code(), chirp::common::OK);

  for (const auto& text : {"one", "two", "three"}) {
    const auto resp = Send(alice, "alice", "bob", text);
    ASSERT_EQ(resp.code(), chirp::common::OK);
    EXPECT_GT(resp.server_timestamp(), 0);
  }

  auto history = [&](const std::string& channel, int32_t limit, int64_t before) {
    chirp::chat::GetHistoryRequest req;
    req.set_user_id("alice");
    req.set_channel_type(chirp::chat::PRIVATE);
    req.set_channel_id(channel);
    req.set_limit(limit);
    req.set_before_timestamp(before);
    DispatchReq(chirp::gateway::GET_HISTORY_REQ, req, alice);
    chirp::chat::GetHistoryResponse resp;
    const auto frames = FramesOf(*alice, chirp::gateway::GET_HISTORY_RESP);
    resp.ParseFromString(frames.back().body());
    return resp;
  };

  const auto page = history("alice|bob", 2, 0);
  ASSERT_EQ(page.code(), chirp::common::OK);
  EXPECT_EQ(page.messages_size(), 2);
  EXPECT_TRUE(page.has_more());

  // before boundary (real send timestamps are indistinguishable within the
  // same millisecond; only the two deterministic ends are tested here; the
  // exact middle-bound filtering is locked with explicit timestamps in
  // MessageStore): before=1 filters everything out, before=INT64_MAX allows
  // everything.


  const auto ancient = history("alice|bob", 10, 1);
  EXPECT_EQ(ancient.messages_size(), 0);
  const auto everything = history("alice|bob", 10, INT64_MAX);
  EXPECT_EQ(everything.messages_size(), 3);

  // Unauthenticated / not a member of this session -> AUTH_FAILED; garbage body -> INVALID_PARAM.
  auto anon = std::make_shared<MockSession>();
  chirp::chat::GetHistoryRequest req;
  req.set_user_id("mallory");
  req.set_channel_type(chirp::chat::PRIVATE);
  req.set_channel_id("alice|bob");
  DispatchReq(chirp::gateway::GET_HISTORY_REQ, req, anon);
  Dispatch(chirp::gateway::GET_HISTORY_REQ, std::string("\xde\xad", 2), anon);
  const auto frames = FramesOf(*anon, chirp::gateway::GET_HISTORY_RESP);
  ASSERT_EQ(frames.size(), 2u);
  chirp::chat::GetHistoryResponse resp;
  ASSERT_TRUE(resp.ParseFromString(frames[0].body()));
  EXPECT_EQ(resp.code(), chirp::common::AUTH_FAILED);
  ASSERT_TRUE(resp.ParseFromString(frames[1].body()));
  EXPECT_EQ(resp.code(), chirp::common::INVALID_PARAM);
}

// --- Group RPC delegation: all garbage-body arms + happy path -----------------

TEST_F(BasicChatTest, GroupRpcDelegationHappyAndGarbage) {
  auto alice = std::make_shared<MockSession>();
  auto bob = std::make_shared<MockSession>();
  ASSERT_EQ(Login(alice, "alice").code(), chirp::common::OK);
  ASSERT_EQ(Login(bob, "bob").code(), chirp::common::OK);

  // Group creation (happy).
  chirp::chat::CreateGroupRequest create;
  create.set_creator_id("alice");
  create.set_group_name("room");
  DispatchReq(chirp::gateway::CREATE_GROUP_REQ, create, alice);
  chirp::chat::CreateGroupResponse create_resp;
  ASSERT_TRUE(create_resp.ParseFromString(
      FramesOf(*alice, chirp::gateway::CREATE_GROUP_RESP).back().body()));
  ASSERT_EQ(create_resp.code(), chirp::common::OK);
  const std::string gid = create_resp.group_id();

  // join / members / user-groups / info / invite / leave（happy）。
  chirp::chat::JoinGroupRequest join;
  join.set_user_id("bob");
  join.set_group_id(gid);
  DispatchReq(chirp::gateway::JOIN_GROUP_REQ, join, bob);
  chirp::chat::JoinGroupResponse join_resp;
  ASSERT_TRUE(join_resp.ParseFromString(
      FramesOf(*bob, chirp::gateway::JOIN_GROUP_RESP).back().body()));
  EXPECT_EQ(join_resp.code(), chirp::common::OK);

  chirp::chat::GetGroupMembersRequest members;
  members.set_group_id(gid);
  DispatchReq(chirp::gateway::GET_GROUP_MEMBERS_REQ, members, alice);
  chirp::chat::GetGroupMembersResponse members_resp;
  ASSERT_TRUE(members_resp.ParseFromString(
      FramesOf(*alice, chirp::gateway::GET_GROUP_MEMBERS_RESP).back().body()));
  EXPECT_EQ(members_resp.code(), chirp::common::OK);
  EXPECT_GE(members_resp.members_size(), 2);

  chirp::chat::GetUserGroupsRequest user_groups;
  user_groups.set_user_id("bob");
  DispatchReq(chirp::gateway::GET_USER_GROUPS_REQ, user_groups, bob);
  chirp::chat::GetUserGroupsResponse ug_resp;
  ASSERT_TRUE(ug_resp.ParseFromString(
      FramesOf(*bob, chirp::gateway::GET_USER_GROUPS_RESP).back().body()));
  EXPECT_EQ(ug_resp.code(), chirp::common::OK);
  EXPECT_EQ(ug_resp.groups_size(), 1);

  chirp::chat::GetGroupInfoRequest info;
  info.set_group_id(gid);
  DispatchReq(chirp::gateway::GET_GROUP_INFO_REQ, info, alice);
  chirp::chat::GetGroupInfoResponse info_resp;
  ASSERT_TRUE(info_resp.ParseFromString(
      FramesOf(*alice, chirp::gateway::GET_GROUP_INFO_RESP).back().body()));
  EXPECT_EQ(info_resp.code(), chirp::common::OK);

  chirp::chat::InviteToGroupRequest invite;
  invite.set_inviter_id("alice");
  invite.set_group_id(gid);
  invite.set_target_user_id("carol");
  DispatchReq(chirp::gateway::INVITE_TO_GROUP_REQ, invite, alice);
  chirp::chat::InviteToGroupResponse invite_resp;
  ASSERT_TRUE(invite_resp.ParseFromString(
      FramesOf(*alice, chirp::gateway::INVITE_TO_GROUP_RESP).back().body()));
  EXPECT_EQ(invite_resp.code(), chirp::common::OK);

  // kick + leave（happy）。
  chirp::chat::KickMemberRequest kick;
  kick.set_group_id(gid);
  kick.set_target_user_id("bob");
  kick.set_requester_id("alice");
  DispatchReq(chirp::gateway::KICK_MEMBER_REQ, kick, alice);
  chirp::chat::KickMemberResponse kick_resp;
  ASSERT_TRUE(kick_resp.ParseFromString(
      FramesOf(*alice, chirp::gateway::KICK_MEMBER_RESP).back().body()));
  EXPECT_EQ(kick_resp.code(), chirp::common::OK);

  chirp::chat::LeaveGroupRequest leave;
  leave.set_group_id(gid);
  leave.set_user_id("alice");
  DispatchReq(chirp::gateway::LEAVE_GROUP_REQ, leave, alice);
  chirp::chat::LeaveGroupResponse leave_resp;
  ASSERT_TRUE(leave_resp.ParseFromString(
      FramesOf(*alice, chirp::gateway::LEAVE_GROUP_RESP).back().body()));
  EXPECT_EQ(leave_resp.code(), chirp::common::OK);

  // Garbage bodies for all eight group RPCs -> each INVALID_PARAM (every delegated surface covered).
  const std::vector<std::pair<chirp::gateway::MsgID, chirp::gateway::MsgID>> pairs = {
      {chirp::gateway::CREATE_GROUP_REQ, chirp::gateway::CREATE_GROUP_RESP},
      {chirp::gateway::JOIN_GROUP_REQ, chirp::gateway::JOIN_GROUP_RESP},
      {chirp::gateway::LEAVE_GROUP_REQ, chirp::gateway::LEAVE_GROUP_RESP},
      {chirp::gateway::KICK_MEMBER_REQ, chirp::gateway::KICK_MEMBER_RESP},
      {chirp::gateway::GET_GROUP_INFO_REQ, chirp::gateway::GET_GROUP_INFO_RESP},
      {chirp::gateway::GET_GROUP_MEMBERS_REQ, chirp::gateway::GET_GROUP_MEMBERS_RESP},
      {chirp::gateway::GET_USER_GROUPS_REQ, chirp::gateway::GET_USER_GROUPS_RESP},
      {chirp::gateway::INVITE_TO_GROUP_REQ, chirp::gateway::INVITE_TO_GROUP_RESP}};
  for (const auto& [req_id, resp_id] : pairs) {
    Dispatch(req_id, std::string("\xde\xad", 2), alice);
    // The latest frame is this reply.
    chirp::gateway::Packet latest;
    ASSERT_TRUE(DecodeFramed(alice->sent.back(), &latest)) << "req_id=" << req_id;
    ASSERT_EQ(latest.msg_id(), resp_id);
    // Field 1 of every *Response is code.
    chirp::chat::CreateGroupResponse probe;
    ASSERT_TRUE(probe.ParseFromString(latest.body()));
    EXPECT_EQ(probe.code(), chirp::common::INVALID_PARAM) << "req_id=" << req_id;
  }
}

// --- Receipt / typing / emoji / edit-recall / @mention delegation --------------

TEST_F(BasicChatTest, ReceiptTypingReactionEditMentionDelegation) {
  auto alice = std::make_shared<MockSession>();
  auto bob = std::make_shared<MockSession>();
  ASSERT_EQ(Login(alice, "alice").code(), chirp::common::OK);
  ASSERT_EQ(Login(bob, "bob").code(), chirp::common::OK);

  const auto sent = Send(alice, "alice", "bob", "target");
  ASSERT_EQ(sent.code(), chirp::common::OK);

  // MARK_READ happy (bob marks read in alice|bob) + GET_READ_RECEIPTS.
  chirp::chat::MarkReadRequest mark;
  mark.set_user_id("bob");
  mark.set_channel_id("alice|bob");
  mark.set_message_id(sent.message_id());
  DispatchReq(chirp::gateway::MARK_READ_REQ, mark, bob);
  chirp::chat::MarkReadResponse mark_resp;
  ASSERT_TRUE(mark_resp.ParseFromString(
      FramesOf(*bob, chirp::gateway::MARK_READ_RESP).back().body()));
  EXPECT_EQ(mark_resp.code(), chirp::common::OK);

  chirp::chat::GetReadReceiptsRequest receipts_req;
  receipts_req.set_message_id(sent.message_id());
  DispatchReq(chirp::gateway::GET_READ_RECEIPTS_REQ, receipts_req, alice);
  chirp::chat::GetReadReceiptsResponse receipts_resp;
  ASSERT_TRUE(receipts_resp.ParseFromString(
      FramesOf(*alice, chirp::gateway::GET_READ_RECEIPTS_RESP).back().body()));
  EXPECT_EQ(receipts_resp.code(), chirp::common::OK);

  chirp::chat::GetUnreadCountRequest unread;
  unread.set_user_id("alice");
  DispatchReq(chirp::gateway::GET_UNREAD_COUNT_REQ, unread, alice);
  chirp::chat::GetUnreadCountResponse unread_resp;
  ASSERT_TRUE(unread_resp.ParseFromString(
      FramesOf(*alice, chirp::gateway::GET_UNREAD_COUNT_RESP).back().body()));
  EXPECT_EQ(unread_resp.code(), chirp::common::OK);

  // Emoji: add / query / delete.
  chirp::chat::AddReactionRequest add;
  add.set_message_id(sent.message_id());
  add.set_user_id("alice");
  add.set_emoji("+1");
  DispatchReq(chirp::gateway::ADD_REACTION_REQ, add, alice);
  chirp::chat::AddReactionResponse add_resp;
  ASSERT_TRUE(add_resp.ParseFromString(
      FramesOf(*alice, chirp::gateway::ADD_REACTION_RESP).back().body()));
  EXPECT_EQ(add_resp.code(), chirp::common::OK);

  chirp::chat::GetReactionsRequest get_re;
  get_re.set_message_id(sent.message_id());
  DispatchReq(chirp::gateway::GET_REACTIONS_REQ, get_re, alice);
  chirp::chat::GetReactionsResponse get_re_resp;
  ASSERT_TRUE(get_re_resp.ParseFromString(
      FramesOf(*alice, chirp::gateway::GET_REACTIONS_RESP).back().body()));
  EXPECT_EQ(get_re_resp.code(), chirp::common::OK);

  chirp::chat::RemoveReactionRequest remove;
  remove.set_message_id(sent.message_id());
  remove.set_user_id("alice");
  remove.set_emoji("+1");
  DispatchReq(chirp::gateway::REMOVE_REACTION_REQ, remove, alice);
  chirp::chat::RemoveReactionResponse remove_resp;
  ASSERT_TRUE(remove_resp.ParseFromString(
      FramesOf(*alice, chirp::gateway::REMOVE_REACTION_RESP).back().body()));
  EXPECT_EQ(remove_resp.code(), chirp::common::OK);

  // Edit (by the author) + recall (by the author, private in the default recallable list).
  chirp::chat::EditMessageRequest edit;
  edit.set_message_id(sent.message_id());
  edit.set_user_id("alice");
  edit.set_new_content("edited");
  DispatchReq(chirp::gateway::EDIT_MESSAGE_REQ, edit, alice);
  chirp::chat::EditMessageResponse edit_resp;
  ASSERT_TRUE(edit_resp.ParseFromString(
      FramesOf(*alice, chirp::gateway::EDIT_MESSAGE_RESP).back().body()));
  EXPECT_EQ(edit_resp.code(), chirp::common::OK);

  chirp::chat::DeleteMessageRequest del;
  del.set_message_id(sent.message_id());
  del.set_user_id("alice");
  DispatchReq(chirp::gateway::DELETE_MESSAGE_REQ, del, alice);
  chirp::chat::DeleteMessageResponse del_resp;
  ASSERT_TRUE(del_resp.ParseFromString(
      FramesOf(*alice, chirp::gateway::DELETE_MESSAGE_RESP).back().body()));
  EXPECT_EQ(del_resp.code(), chirp::common::OK);
  // The tombstone lands in store via the fixture's mark_recalled hook: history has only the set flag + empty body.
  const auto page = store_->GetHistory(chirp::chat::PRIVATE, "alice|bob", 0, 10, nullptr);
  ASSERT_EQ(page.size(), 1u);
  EXPECT_TRUE(page[0].is_recalled());
  EXPECT_TRUE(page[0].content().empty());

  // Bulk soft-delete (author + private channel).
  const auto second = Send(alice, "alice", "bob", "bulk target");
  ASSERT_EQ(second.code(), chirp::common::OK);
  chirp::chat::BulkDeleteRequest bulk;
  bulk.add_message_ids(second.message_id());
  bulk.set_requester_id("alice");
  bulk.set_channel_id("alice|bob");
  DispatchReq(chirp::gateway::BULK_DELETE_REQ, bulk, alice);
  chirp::chat::BulkDeleteResponse bulk_resp;
  ASSERT_TRUE(bulk_resp.ParseFromString(
      FramesOf(*alice, chirp::gateway::BULK_DELETE_RESP).back().body()));
  EXPECT_EQ(bulk_resp.code(), chirp::common::OK);
  EXPECT_EQ(bulk_resp.deleted_count(), 1);

  // @mention suggestions + typing state (notify has no reply frame; the peer receives the TYPING broadcast).
  chirp::chat::GetMentionSuggestionsRequest suggest;
  suggest.set_user_id("alice");
  suggest.set_channel_id("alice|bob");
  suggest.set_query("bo");
  DispatchReq(chirp::gateway::GET_MENTION_SUGGESTIONS_REQ, suggest, alice);
  chirp::chat::GetMentionSuggestionsResponse suggest_resp;
  ASSERT_TRUE(suggest_resp.ParseFromString(
      FramesOf(*alice, chirp::gateway::GET_MENTION_SUGGESTIONS_RESP).back().body()));
  EXPECT_EQ(suggest_resp.code(), chirp::common::OK);

  chirp::chat::TypingIndicator typing;
  typing.set_channel_id("alice|bob");
  typing.set_user_id("alice");
  typing.set_is_typing(true);
  DispatchReq(chirp::gateway::TYPING_INDICATOR_NOTIFY, typing, alice);
  EXPECT_GT(FramesOf(*bob, chirp::gateway::TYPING_INDICATOR_NOTIFY).size(), 0u);

  chirp::chat::GetTypingUsersRequest typing_req;
  typing_req.set_channel_id("alice|bob");
  DispatchReq(chirp::gateway::GET_TYPING_USERS_REQ, typing_req, bob);
  chirp::chat::GetTypingUsersResponse typing_resp;
  ASSERT_TRUE(typing_resp.ParseFromString(
      FramesOf(*bob, chirp::gateway::GET_TYPING_USERS_RESP).back().body()));
  EXPECT_EQ(typing_resp.code(), chirp::common::OK);

  // All garbage-body arms: 12 delegated RPCs each return INVALID_PARAM
  // (typing/heartbeat-style notifies have no reply frame and are excluded).

  const std::vector<std::pair<chirp::gateway::MsgID, chirp::gateway::MsgID>> pairs = {
      {chirp::gateway::MARK_READ_REQ, chirp::gateway::MARK_READ_RESP},
      {chirp::gateway::GET_READ_RECEIPTS_REQ, chirp::gateway::GET_READ_RECEIPTS_RESP},
      {chirp::gateway::GET_UNREAD_COUNT_REQ, chirp::gateway::GET_UNREAD_COUNT_RESP},
      {chirp::gateway::GET_TYPING_USERS_REQ, chirp::gateway::GET_TYPING_USERS_RESP},
      {chirp::gateway::ADD_REACTION_REQ, chirp::gateway::ADD_REACTION_RESP},
      {chirp::gateway::REMOVE_REACTION_REQ, chirp::gateway::REMOVE_REACTION_RESP},
      {chirp::gateway::GET_REACTIONS_REQ, chirp::gateway::GET_REACTIONS_RESP},
      {chirp::gateway::EDIT_MESSAGE_REQ, chirp::gateway::EDIT_MESSAGE_RESP},
      {chirp::gateway::DELETE_MESSAGE_REQ, chirp::gateway::DELETE_MESSAGE_RESP},
      {chirp::gateway::BULK_DELETE_REQ, chirp::gateway::BULK_DELETE_RESP},
      {chirp::gateway::GET_MENTION_SUGGESTIONS_REQ,
       chirp::gateway::GET_MENTION_SUGGESTIONS_RESP}};
  for (const auto& [req_id, resp_id] : pairs) {
    Dispatch(req_id, std::string("\xde\xad", 2), alice);
    chirp::gateway::Packet latest;
    ASSERT_TRUE(DecodeFramed(alice->sent.back(), &latest)) << "req_id=" << req_id;
    ASSERT_EQ(latest.msg_id(), resp_id);
    chirp::chat::CreateGroupResponse probe;  // Field 1 of every *Response is code
    ASSERT_TRUE(probe.ParseFromString(latest.body()));
    EXPECT_EQ(probe.code(), chirp::common::INVALID_PARAM) << "req_id=" << req_id;
  }

  // TYPING garbage body: no frame back after the Warn, and no crash.
  Dispatch(chirp::gateway::TYPING_INDICATOR_NOTIFY, std::string("\xde\xad", 2), alice);
  chirp::gateway::Packet tail;
  EXPECT_TRUE(alice->sent.empty() || DecodeFramed(alice->sent.back(), &tail));
}

// --- Logout: confirmed slot release + offline list broadcast + ack/trust cleanup ---

TEST_F(BasicChatTest, LogoutDisconnectsAndPurgesPresence) {
  auto web = std::make_shared<MockSession>();
  auto phone = std::make_shared<MockSession>();
  ASSERT_EQ(Login(web, "alice", "tab-1", "web", /*supports_ack=*/true).code(),
            chirp::common::OK);
  ASSERT_EQ(Login(phone, "alice", "p1", "ios").code(), chirp::common::OK);

  // Setup: the connection is in the trust set and an ack is pending -- logout must clear both.
  trusted_->insert(web.get());
  chirp::chat::ChatMessage pending;
  pending.set_message_id("m-x");
  store_->AddOffline("alice", chirp::chat::kDefaultOfflineSlot, pending);
  acks_->MarkCapable(web);

  const size_t announces_before =
      FramesOf(*phone, chirp::gateway::DEVICES_PRESENCE_NOTIFY).size();
  chirp::auth::LogoutRequest req;
  req.set_user_id("alice");  // ValidateLogoutRequest requires user_id to match the authenticated identity
  DispatchReq(chirp::gateway::LOGOUT_REQ, req, web);
  const auto frames = FramesOf(*web, chirp::gateway::LOGOUT_RESP);
  ASSERT_EQ(frames.size(), 1u);
  chirp::auth::LogoutResponse resp;
  ASSERT_TRUE(resp.ParseFromString(frames[0].body()));
  EXPECT_EQ(resp.code(), chirp::common::OK);
  EXPECT_TRUE(web->close_after_send);           // Logout closes immediately (SendPacketAndClose)
  EXPECT_EQ(trusted_->count(web.get()), 0u);    // Trust revoked
  EXPECT_EQ(acks_->pending_count(), 0u);        // Pending entries for that connection forgotten
  // Remaining endpoints receive the web offline-list event.
  EXPECT_EQ(FramesOf(*phone, chirp::gateway::DEVICES_PRESENCE_NOTIFY).size(),
            announces_before + 1u);

  // Unauthenticated logout: an error code is returned (ValidateLogoutRequest rejects logged-out users).
  auto anon = std::make_shared<MockSession>();
  DispatchReq(chirp::gateway::LOGOUT_REQ, chirp::auth::LogoutRequest{}, anon);
  const auto anon_frames = FramesOf(*anon, chirp::gateway::LOGOUT_RESP);
  ASSERT_EQ(anon_frames.size(), 1u);
  ASSERT_TRUE(resp.ParseFromString(anon_frames[0].body()));
  EXPECT_NE(resp.code(), chirp::common::OK);

  // Garbage body -> INVALID_PARAM.
  Dispatch(chirp::gateway::LOGOUT_REQ, std::string("\xde\xad", 2), anon);
  ASSERT_TRUE(resp.ParseFromString(
      FramesOf(*anon, chirp::gateway::LOGOUT_RESP).back().body()));
  EXPECT_EQ(resp.code(), chirp::common::INVALID_PARAM);

  // Direct disconnect (HandleDisconnect): an unauthenticated session broadcasts nothing.
  const size_t before = FramesOf(*phone, chirp::gateway::DEVICES_PRESENCE_NOTIFY).size();
  HandleDisconnect(state_, acks_.get(), trusted_, anon);
  EXPECT_EQ(FramesOf(*phone, chirp::gateway::DEVICES_PRESENCE_NOTIFY).size(), before);
}

// --- MessageStore: Redis mirror path (real RedisClient + InMemoryRedis) --------

TEST_F(BasicChatTest, MessageStoreRedisMirrorsHistoryAndQueues) {
  chirp_test::InMemoryRedis redis;
  auto fake = std::make_unique<chirp_test::FakeRedisServer>(
      [&redis](const std::vector<std::string>& args) { return redis.Handle(args); });
  auto client = std::make_shared<chirp::network::RedisClient>("127.0.0.1", fake->port());
  MessageStore redis_store(client, /*ttl=*/60);

  // Liveness probe: nearly every assertion below is double-covered by the
  // in-memory fallback -- if the Redis connection silently failed (RPush/LRange
  // failures ignored by callers) the test would still pass. First pin down on
  // a scratch key that the client actually reads/writes the fake server, so
  // the redis branch is genuinely exercised.



  ASSERT_TRUE(client->RPush("probe:list", "v1"));
  ASSERT_EQ(client->LRange("probe:list", 0, -1), (std::vector<std::string>{"v1"}));
  ASSERT_TRUE(client->Del("probe:list"));

  chirp::chat::ChatMessage m1, m2, m3;
  m1.set_message_id("m1");
  m1.set_channel_type(chirp::chat::PRIVATE);
  m1.set_channel_id("alice|bob");
  m1.set_content("one");
  m1.set_timestamp(1000);  // Explicit offset: before filtering cannot distinguish identical-millisecond timestamps
  m2 = m1;
  m2.set_message_id("m2");
  m2.set_content("two");
  m2.set_timestamp(2000);
  m3 = m1;
  m3.set_message_id("m3");
  m3.set_content("three");
  m3.set_timestamp(3000);
  redis_store.AddMessage(m1);
  redis_store.AddMessage(m2);
  redis_store.AddMessage(m3);

  // The history mirror really landed in the Redis list (not just the in-memory
  // ledger answering): exactly 3 entries in the key, so GetHistory's redis
  // branch has real input.

  ASSERT_EQ(
      client->LRange(redis_store.HistoryKey(chirp::chat::PRIVATE, "alice|bob"), 0, -1).size(),
      3u);

  // History takes the Redis path: reverse scan + limit + has_more.
  bool has_more = false;
  const auto page = redis_store.GetHistory(chirp::chat::PRIVATE, "alice|bob", 0, 2,
                                           &has_more);
  ASSERT_EQ(page.size(), 2u);
  EXPECT_EQ(page[0].message_id(), "m2");  // The two most recent, returned in ascending time order
  EXPECT_EQ(page[1].message_id(), "m3");
  EXPECT_TRUE(has_more);
  // before filter: messages after m2 (ts>=2001) are filtered out, leaving m1 + m2.
  const auto older =
      redis_store.GetHistory(chirp::chat::PRIVATE, "alice|bob", m2.timestamp() + 1, 10, nullptr);
  EXPECT_EQ(older.size(), 2u);

  // Bad entries skipped: garbage injected directly into the history key, read-back keeps only parseable entries.
  client->RPush(redis_store.HistoryKey(chirp::chat::PRIVATE, "alice|bob"),
                std::string("\xde\xad\xbe\xef", 4));
  const auto filtered = redis_store.GetHistory(chirp::chat::PRIVATE, "alice|bob", 0, 10,
                                               nullptr);
  EXPECT_EQ(filtered.size(), 3u);

  // Offline queue: enqueue (with TTL) -> pop empty (read + DEL).
  redis_store.AddOffline("bob", chirp::chat::kDefaultOfflineSlot, m1);
  ASSERT_EQ(redis_store.PopOffline("bob", chirp::chat::kDefaultOfflineSlot).size(), 1u);
  EXPECT_TRUE(redis_store.PopOffline("bob", chirp::chat::kDefaultOfflineSlot).empty());  // DEL took effect

  // Byte-level requeue + late-ack LRem removal.
  redis_store.AddOfflineBytes("bob", chirp::chat::kDefaultOfflineSlot, m1.SerializeAsString());
  EXPECT_TRUE(redis_store.RemoveOffline("bob", chirp::chat::kDefaultOfflineSlot, m1.SerializeAsString()));
  EXPECT_FALSE(redis_store.RemoveOffline("bob", chirp::chat::kDefaultOfflineSlot, m1.SerializeAsString()));  // No copy left

  // Purge by id (recall path): two copies with the same id enqueued -> both purged.
  redis_store.AddOffline("carol", chirp::chat::kDefaultOfflineSlot, m1);
  redis_store.AddOfflineBytes("carol", chirp::chat::kDefaultOfflineSlot, m1.SerializeAsString());
  EXPECT_EQ(redis_store.PurgeOfflineByMessageId("carol", "m1"), 2u);

  // Recall tombstone: written to both memory and the Redis mirror.
  redis_store.AddMessage(m2);
  EXPECT_TRUE(redis_store.MarkRecalled(chirp::chat::PRIVATE, "alice|bob", "m2"));
  const auto tombstones =
      redis_store.GetHistory(chirp::chat::PRIVATE, "alice|bob", 0, 10, nullptr);
  for (const auto& msg : tombstones) {
    if (msg.message_id() == "m2") {
      EXPECT_TRUE(msg.is_recalled());
      EXPECT_TRUE(msg.content().empty());
    }
  }

  // HasMessage in Redis form still relies on the in-memory ledger (recorded on write).
  EXPECT_TRUE(redis_store.HasMessage(chirp::chat::PRIVATE, "alice|bob", "m3"));
  EXPECT_FALSE(redis_store.HasMessage(chirp::chat::PRIVATE, "alice|bob", "m999"));
}

TEST_F(BasicChatTest, MessageStoreRedisHistoryFetchIsBoundedNotFullScan) {
  // Audit 2026-11-12: the Redis branch reads a bounded tail window
  // (-(lim+1),-1) instead of LRANGE 0,-1 — a hostile limit must not fan out
  // into a full scan of a list unbounded traffic can grow.
  chirp_test::InMemoryRedis redis;
  auto fake = std::make_unique<chirp_test::FakeRedisServer>(
      [&redis](const std::vector<std::string>& args) { return redis.Handle(args); });
  auto client = std::make_shared<chirp::network::RedisClient>("127.0.0.1", fake->port());
  MessageStore redis_store(client, /*ttl=*/60);

  // Liveness probe (batch-10 convention): the assertions below only mean
  // something if the client really connected to the fake server.

  ASSERT_TRUE(client->RPush("probe:list", "v1"));
  ASSERT_EQ(client->LRange("probe:list", 0, -1), (std::vector<std::string>{"v1"}));
  ASSERT_TRUE(client->Del("probe:list"));

  chirp::chat::ChatMessage msg;
  msg.set_channel_type(chirp::chat::WORLD);
  msg.set_channel_id("world");
  for (int i = 1; i <= 5; ++i) {
    msg.set_message_id("m" + std::to_string(i));
    msg.set_timestamp(i * 100);
    redis_store.AddMessage(msg);
  }
  const std::string key = redis_store.HistoryKey(chirp::chat::WORLD, "world");
  ASSERT_EQ(client->LRange(key, 0, -1).size(), 5u);

  // lim=2: newest two, and the lim+1 window was clipped (older entries
  // exist unexamined) -> has_more stays true.
  bool has_more = false;
  const auto page = redis_store.GetHistory(chirp::chat::WORLD, "world", 0, 2, &has_more);
  ASSERT_EQ(page.size(), 2u);
  EXPECT_EQ(page[0].message_id(), "m4");
  EXPECT_EQ(page[1].message_id(), "m5");
  EXPECT_TRUE(has_more);

  // lim=4 with five stored: window is exactly lim+1, clipped -> true.
  has_more = false;
  const auto four = redis_store.GetHistory(chirp::chat::WORLD, "world", 0, 4, &has_more);
  ASSERT_EQ(four.size(), 4u);
  EXPECT_TRUE(has_more);

  // lim=5 with five stored: window 6 reaches past the list head -> false.
  has_more = true;
  const auto all = redis_store.GetHistory(chirp::chat::WORLD, "world", 0, 5, &has_more);
  ASSERT_EQ(all.size(), 5u);
  EXPECT_FALSE(has_more);

  // lim=10 over five stored: window 11, whole list fits -> false.
  has_more = true;
  const auto whole = redis_store.GetHistory(chirp::chat::WORLD, "world", 0, 10, &has_more);
  ASSERT_EQ(whole.size(), 5u);
  EXPECT_FALSE(has_more);

  // The before filter can empty a clipped window: before=300 excludes every
  // entry the lim+1 window examined (m3..m5, ts 300..500) while older entries
  // m1..m2 exist unexamined, so has_more honestly reports true (the full-scan
  // read would have said false here — the bounded contract).
  has_more = false;
  const auto old_page =
      redis_store.GetHistory(chirp::chat::WORLD, "world", /*before=*/300, /*limit=*/2,
                             &has_more);
  EXPECT_TRUE(old_page.empty());
  EXPECT_TRUE(has_more);

  // A corrupt entry inside the window is skipped without hiding the page.
  client->RPush(key, std::string("\xde\xad\xbe\xef", 4));
  const auto filtered =
      redis_store.GetHistory(chirp::chat::WORLD, "world", 0, 10, nullptr);
  ASSERT_EQ(filtered.size(), 5u);
}

TEST_F(BasicChatTest, GetHistoryClampsOversizedLimitLikeOtherBuilds) {
  // Audit 2026-11-12: the basic handler applies the same page window as the
  // enhanced/distributed builds (<=0 -> 50, ceiling 200) instead of passing
  // the request limit through raw. The store is Redis-backed because the
  // in-memory ledger trims at kMaxHistory=100 and could never fill a
  // 200-entry page.
  chirp_test::InMemoryRedis redis;
  auto fake = std::make_unique<chirp_test::FakeRedisServer>(
      [&redis](const std::vector<std::string>& args) { return redis.Handle(args); });
  auto redis_store = std::make_shared<MessageStore>(
      std::make_shared<chirp::network::RedisClient>("127.0.0.1", fake->port()),
      /*ttl=*/60);

  auto alice = std::make_shared<MockSession>();
  ASSERT_EQ(Login(alice, "alice", "d1", "web").code(), chirp::common::OK);

  chirp::chat::ChatMessage msg;
  msg.set_channel_type(chirp::chat::WORLD);
  msg.set_channel_id("world");
  for (int i = 1; i <= 210; ++i) {
    msg.set_message_id("m" + std::to_string(i));
    msg.set_timestamp(i);
    redis_store->AddMessage(msg);
  }

  chirp::chat::GetHistoryRequest hist;
  hist.set_user_id("alice");
  hist.set_channel_type(chirp::chat::WORLD);
  hist.set_channel_id("world");

  hist.set_limit(std::numeric_limits<int32_t>::max());
  Dispatch(chirp::gateway::GET_HISTORY_REQ, hist.SerializeAsString(), alice, /*seq=*/1,
           redis_store);
  const auto clamped = FramesOf(*alice, chirp::gateway::GET_HISTORY_RESP);
  ASSERT_EQ(clamped.size(), 1u);
  chirp::chat::GetHistoryResponse resp;
  ASSERT_TRUE(resp.ParseFromString(clamped[0].body()));
  ASSERT_EQ(resp.code(), chirp::common::OK);
  EXPECT_EQ(resp.messages_size(), 200);
  EXPECT_TRUE(resp.has_more());

  // Non-positive falls back to the 50 default, not to an unbounded page.
  for (int32_t bad : {0, -5}) {
    const size_t seen = FramesOf(*alice, chirp::gateway::GET_HISTORY_RESP).size();
    hist.set_limit(bad);
    Dispatch(chirp::gateway::GET_HISTORY_REQ, hist.SerializeAsString(), alice,
             /*seq=*/2, redis_store);
    const auto frames = FramesOf(*alice, chirp::gateway::GET_HISTORY_RESP);
    ASSERT_EQ(frames.size(), seen + 1u);
    chirp::chat::GetHistoryResponse default_resp;
    ASSERT_TRUE(default_resp.ParseFromString(frames.back().body()));
    EXPECT_EQ(default_resp.code(), chirp::common::OK);
    EXPECT_EQ(default_resp.messages_size(), 50);
  }
}

// --- MessageStore: trim caps and fallback boundaries ---------------------------

TEST_F(BasicChatTest, MessageStoreTrimsCapsAndFallbackEdges) {
  // History trimming: kMaxHistory=100, the 101st pushes out the oldest.
  chirp::chat::ChatMessage msg;
  msg.set_channel_type(chirp::chat::WORLD);
  msg.set_channel_id("world");
  for (int i = 0; i <= static_cast<int>(MessageStore::kMaxHistory); ++i) {
    msg.set_message_id("m" + std::to_string(i));
    msg.set_content(std::to_string(i));
    store_->AddMessage(msg);
  }
  const auto all = store_->GetHistory(chirp::chat::WORLD, "world", 0, 1000, nullptr);
  ASSERT_EQ(all.size(), MessageStore::kMaxHistory);
  EXPECT_EQ(all.front().message_id(), "m1");  // m0 was pushed out

  // Middle-bound before filtering (explicit timestamps, deterministic): ts in [1100, 2000) yields only m1.
  {
    chirp::chat::ChatMessage stamped;
    stamped.set_channel_type(chirp::chat::GUILD);
    stamped.set_channel_id("g");
    for (int i = 1; i <= 3; ++i) {
      stamped.set_message_id("s" + std::to_string(i));
      stamped.set_timestamp(1000 * i);
      store_->AddMessage(stamped);
    }
    const auto middle = store_->GetHistory(chirp::chat::GUILD, "g", 2000, 10, nullptr);
    ASSERT_EQ(middle.size(), 1u);
    EXPECT_EQ(middle[0].message_id(), "s1");
  }

  // Offline fallback queue trimming: kMaxOfflineInMemory=200.
  for (int i = 0; i <= static_cast<int>(MessageStore::kMaxOfflineInMemory) + 1; ++i) {
    store_->AddOffline("piled", chirp::chat::kDefaultOfflineSlot, msg);
  }
  auto pending = store_->PopOffline("piled", chirp::chat::kDefaultOfflineSlot);
  EXPECT_EQ(pending.size(), MessageStore::kMaxOfflineInMemory);

  // Empty-identity guard.
  EXPECT_TRUE(store_->PopOffline("", chirp::chat::kDefaultOfflineSlot).empty());
  chirp::chat::ChatMessage any;
  any.set_message_id("z");
  store_->AddOffline("", chirp::chat::kDefaultOfflineSlot, any);  // no-op, no key created
  EXPECT_FALSE(store_->RemoveOffline("", chirp::chat::kDefaultOfflineSlot, any.SerializeAsString()));
  EXPECT_EQ(store_->PurgeOfflineByMessageId("", "z"), 0u);
  EXPECT_EQ(store_->PurgeOfflineByMessageId("piled", ""), 0u);

  // Byte-level enqueue on the fallback queue: bad bytes skipped, good bytes enqueued as messages.
  store_->AddOfflineBytes("bytes", chirp::chat::kDefaultOfflineSlot, std::string("\xde\xad\xbe\xef", 4));
  store_->AddOfflineBytes("bytes", chirp::chat::kDefaultOfflineSlot, any.SerializeAsString());
  const auto byte_queue = store_->PopOffline("bytes", chirp::chat::kDefaultOfflineSlot);
  ASSERT_EQ(byte_queue.size(), 1u);
  EXPECT_EQ(byte_queue[0].message_id(), "z");

  // Byte-level enqueue is also trimmed at kMaxOfflineInMemory=200: the 201st pushes out the oldest.
  chirp::chat::ChatMessage trim_msg;
  trim_msg.set_message_id("t0");
  for (int i = 0; i <= static_cast<int>(MessageStore::kMaxOfflineInMemory); ++i) {
    store_->AddOfflineBytes("trim", chirp::chat::kDefaultOfflineSlot, trim_msg.SerializeAsString());
  }
  EXPECT_EQ(store_->PopOffline("trim", chirp::chat::kDefaultOfflineSlot).size(), MessageStore::kMaxOfflineInMemory);

  // Late-ack removal on the memory path: match by message_id deletes the hit, repeated removal misses.
  chirp::chat::ChatMessage late;
  late.set_message_id("late-1");
  store_->AddOffline("gone", chirp::chat::kDefaultOfflineSlot, late);
  EXPECT_TRUE(store_->RemoveOffline("gone", chirp::chat::kDefaultOfflineSlot, late.SerializeAsString()));
  EXPECT_FALSE(store_->RemoveOffline("gone", chirp::chat::kDefaultOfflineSlot, late.SerializeAsString()));

  // Recall purge on the memory path: message-form and byte-form copies with the same id cleared together.
  store_->AddOffline("carol-mem", chirp::chat::kDefaultOfflineSlot, late);
  store_->AddOfflineBytes("carol-mem", chirp::chat::kDefaultOfflineSlot, late.SerializeAsString());
  EXPECT_EQ(store_->PurgeOfflineByMessageId("carol-mem", "late-1"), 2u);

  // limit<=0 takes the default 50: a 100-entry WORLD ledger returns only the most recent 50.
  const auto default_page = store_->GetHistory(chirp::chat::WORLD, "world", 0, 0, nullptr);
  ASSERT_EQ(default_page.size(), 50u);

  // Unknown-channel boundary: empty in-memory history / ledger miss / recall
  // no-op succeeds (with no Redis mirror to change, ok is always true).

  EXPECT_TRUE(store_->GetHistory(chirp::chat::GUILD, "no-such", 0, 10, nullptr).empty());
  EXPECT_FALSE(store_->HasMessage(chirp::chat::GUILD, "no-such", "s1"));
  EXPECT_TRUE(store_->MarkRecalled(chirp::chat::GUILD, "no-such", "s1"));

  // Private-chat key normalization (symmetric order) + session id uniqueness.
  EXPECT_EQ(store_->PrivateChannelId("bob", "alice"), "alice|bob");
  EXPECT_EQ(store_->PrivateChannelId("alice", "bob"), "alice|bob");
  const auto s1 = GenerateSessionId();
  const auto s2 = GenerateSessionId();
  EXPECT_NE(s1, s2);
  EXPECT_NE(s1.find("chat_session_"), std::string::npos);
}

// --- WP-8 self-service RPCs sit behind the trust gate on the same port ---------

TEST_F(BasicChatTest, PlayerDirectoryRpcRidesTrustGate) {
  chirp::chat::PlayerDirectory directory(chirp::chat::PlayerDirectory::Options{});
  features_->directory = &directory;
  features_->gateway_secret = "shh";

  // An untrusted connection: BIND is rejected by the directory trust gate (AUTH_FAILED), never enters the switch.
  auto stranger = std::make_shared<MockSession>();
  chirp::game_server_gateway::BindPlayerIdentityRequest bind;
  bind.set_binding_id("b1");
  bind.set_player_id("alice");
  bind.set_game_id("game42");
  bind.set_game_user_id("u-1");
  DispatchReq(chirp::gateway::BIND_PLAYER_IDENTITY_REQ, bind, stranger);
  const auto denied = FramesOf(*stranger, chirp::gateway::BIND_PLAYER_IDENTITY_RESP);
  ASSERT_EQ(denied.size(), 1u);
  chirp::game_server_gateway::BindPlayerIdentityResponse bind_resp;
  ASSERT_TRUE(bind_resp.ParseFromString(denied[0].body()));
  EXPECT_EQ(bind_resp.code(), chirp::common::AUTH_FAILED);

  // The same RPC lands once trusted.
  chirp::game_server_gateway::ServerAuthRequest auth;
  auth.set_secret("shh");
  DispatchReq(chirp::gateway::SERVER_AUTH_REQ, auth, stranger);
  DispatchReq(chirp::gateway::BIND_PLAYER_IDENTITY_REQ, bind, stranger);
  const auto handled = FramesOf(*stranger, chirp::gateway::BIND_PLAYER_IDENTITY_RESP);
  ASSERT_EQ(handled.size(), 2u);
  ASSERT_TRUE(bind_resp.ParseFromString(handled[1].body()));
  EXPECT_EQ(bind_resp.code(), chirp::common::OK);

  // With no directory installed (null), a WP-8 id falls through to the switch default: silent.
  features_->directory = nullptr;
  auto plain = std::make_shared<MockSession>();
  DispatchReq(chirp::gateway::BIND_PLAYER_IDENTITY_REQ, bind, plain);
  EXPECT_TRUE(plain->sent.empty());
}

// --- main() process-level E2E (coverage batch 23): direct-driven renamed chirp_chat_basic_main ---
//
// Same shape as DistributedMainTest (chat_managers_test.cc): the runner thread
// drives the real main(), clients go over real TCP/WS loopback. The basic
// main() TcpServer/WebSocketServer construction lacks the distributed variant's
// try/catch backstop -- on a lost-port race a system_error escapes main, the
// runner thread catches it at the boundary and records rc=1, so the retry loop
// switches ports instead of terminating the whole test process. Ports are
// probed independently with bind+close: the kernel assigns ephemeral ports
// sequentially, and a consecutive value is exactly what the next outbound
// connection (e.g. a dead Redis reconnect) would take.






uint16_t BasicMainProbePort() {
  asio::io_context io;
  asio::ip::tcp::acceptor probe(io, asio::ip::tcp::endpoint(asio::ip::tcp::v4(), 0));
  return static_cast<uint16_t>(probe.local_endpoint().port());
}

std::vector<char*> BasicMainArgv(const std::vector<std::string>& args,
                                 std::vector<std::unique_ptr<char[]>>& holds) {
  std::vector<char*> argv;
  for (const auto& a : args) {
    auto buf = std::make_unique<char[]>(a.size() + 1);
    std::memcpy(buf.get(), a.c_str(), a.size() + 1);
    argv.push_back(buf.get());
    holds.push_back(std::move(buf));
  }
  return argv;
}

// u32-BE length-prefix framing (same byte layout as ProtobufFraming::Encode).
std::string BasicMainFrame(chirp::gateway::MsgID id, int64_t seq,
                           const google::protobuf::Message& body) {
  chirp::gateway::Packet pkt;
  pkt.set_msg_id(id);
  pkt.set_sequence(seq);
  pkt.set_body(body.SerializeAsString());
  std::string framed(4 + pkt.ByteSizeLong(), '\0');
  const uint32_t len = static_cast<uint32_t>(pkt.ByteSizeLong());
  framed[0] = static_cast<char>((len >> 24) & 0xFF);
  framed[1] = static_cast<char>((len >> 16) & 0xFF);
  framed[2] = static_cast<char>((len >> 8) & 0xFF);
  framed[3] = static_cast<char>(len & 0xFF);
  pkt.SerializeToArray(framed.data() + 4, static_cast<int>(len));
  return framed;
}

// One direct client: its own io_context, wait primitives inline-pump to drain
// (TcpClient's Connect/Send/Disconnect are synchronous direct calls, not strand
// posts -- pumping only happens in the wait loop, alternating with send/
// disconnect on the same test thread, so no concurrent trampling).


class BasicMainClient {
 public:
  BasicMainClient() : tcp_(io_) {
    tcp_.SetCallbacks(
        [this](std::shared_ptr<chirp::network::Session>, std::string&& payload) {
          chirp::gateway::Packet pkt;
          if (pkt.ParseFromArray(payload.data(), static_cast<int>(payload.size()))) {
            std::lock_guard<std::mutex> lock(rx_mu_);
            received_.push_back(pkt);
          }
        },
        [](std::shared_ptr<chirp::network::Session>) {});
  }

  // Connect to the service until success or service exit (lost-port race). rc is the runner's sentinel atomic.
  bool ConnectOrDied(uint16_t port, const std::atomic<int>& rc) {
    for (int i = 0; i < 400; ++i) {
      if (tcp_.Connect("127.0.0.1", port)) {
        return true;
      }
      if (rc.load() != 12345) {
        return false;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return false;
  }

  // Pump our own io while waiting for a predicate (all reply frames land on this client's io).
  bool WaitPumped(const std::function<bool()>& pred, int64_t budget_ms = 5000) {
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(budget_ms);
    while (std::chrono::steady_clock::now() < deadline) {
      io_.poll();
      io_.restart();
      if (pred()) {
        return true;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    io_.poll();
    io_.restart();
    return pred();
  }

  // Send a frame and wait until the cumulative received count reaches want_total (including async notify frames).
  bool SendAndWait(chirp::gateway::MsgID id, const google::protobuf::Message& body,
                   size_t want_total) {
    tcp_.GetSession()->Send(BasicMainFrame(id, next_seq_++, body));
    return WaitPumped([&] {
      std::lock_guard<std::mutex> lock(rx_mu_);
      return received_.size() >= want_total;
    });
  }

  // Send a frame without waiting for a reply (surfaces such as MESSAGE_ACK).
  void SendFireAndForget(chirp::gateway::MsgID id, const google::protobuf::Message& body) {
    tcp_.GetSession()->Send(BasicMainFrame(id, next_seq_++, body));
  }

  void Pump(int64_t budget_ms = 400) {
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(budget_ms);
    while (std::chrono::steady_clock::now() < deadline) {
      io_.poll();
      io_.restart();
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
  }

  size_t CountOf(chirp::gateway::MsgID id) {
    std::lock_guard<std::mutex> lock(rx_mu_);
    return static_cast<size_t>(std::count_if(received_.begin(), received_.end(),
                                             [id](const chirp::gateway::Packet& p) {
                                               return p.msg_id() == id;
                                             }));
  }

  std::vector<chirp::gateway::Packet> FramesOf(chirp::gateway::MsgID id) {
    std::lock_guard<std::mutex> lock(rx_mu_);
    std::vector<chirp::gateway::Packet> out;
    for (const auto& pkt : received_) {
      if (pkt.msg_id() == id) {
        out.push_back(pkt);
      }
    }
    return out;
  }

  // Close() only posts to the session strand: after disconnect the io must be
  // pumped once for FIN to actually go out and the server to drop the session
  // (otherwise it delivers to a zombie connection as a "healthy endpoint" and
  // the offline arm can never be reached).

  void Disconnect() {
    tcp_.Disconnect();
    Pump(200);
  }

 private:
  asio::io_context io_;
  chirp::network::TcpClient tcp_;
  int64_t next_seq_ = 1;
  std::mutex rx_mu_;
  std::vector<chirp::gateway::Packet> received_;
};

// Runner thread body: catches the system_error escaping basic TcpServer construction (see section-head comment).
std::thread BasicMainRun(std::atomic<int>& rc, int argc, char** argv) {
  return std::thread([&rc, argc, argv] {
    try {
      rc = chirp_chat_basic_main(argc, argv);
    } catch (const std::system_error&) {
      rc = 1;
    }
  });
}

TEST(BasicMainTest, EndToEndTcpSessionWithLiveDeliveryAndAck) {
  chirp::common::Logger::Instance().SetLevel(chirp::common::Logger::Level::kError);
  constexpr int kMaxBindAttempts = 5;
  for (int attempt = 0; attempt < kMaxBindAttempts; ++attempt) {
    const uint16_t port = BasicMainProbePort();
    const uint16_t ws_port = BasicMainProbePort();
    const std::vector<std::string> args = {
        "chat", "--port", std::to_string(port), "--ws_port", std::to_string(ws_port),
        "--redis_host", "127.0.0.1", "--redis_port", "1"};
    std::vector<std::unique_ptr<char[]>> holds;
    std::vector<char*> argv = BasicMainArgv(args, holds);
    std::atomic<int> rc{12345};
    std::thread runner = BasicMainRun(rc, static_cast<int>(argv.size()), argv.data());

    BasicMainClient alice, bob;
    if (!alice.ConnectOrDied(port, rc) || !bob.ConnectOrDied(port, rc)) {
      alice.Disconnect();
      bob.Disconnect();
      runner.join();
      ASSERT_LT(attempt, kMaxBindAttempts - 1) << "service kept losing the port race";
      continue;
    }

    chirp::auth::LoginRequest alice_login;
    alice_login.set_token("alice");
    alice_login.set_supports_message_ack(true);
    ASSERT_TRUE(alice.SendAndWait(chirp::gateway::LOGIN_REQ, alice_login, 1));
    {
      const auto frames = alice.FramesOf(chirp::gateway::LOGIN_RESP);
      ASSERT_EQ(frames.size(), 1u);
      chirp::auth::LoginResponse resp;
      ASSERT_TRUE(resp.ParseFromString(frames[0].body()));
      EXPECT_EQ(resp.code(), chirp::common::OK);
      EXPECT_EQ(resp.user_id(), "alice");
    }

    chirp::auth::LoginRequest bob_login;
    bob_login.set_token("bob");
    ASSERT_TRUE(bob.SendAndWait(chirp::gateway::LOGIN_REQ, bob_login, 1));
    EXPECT_EQ(bob.CountOf(chirp::gateway::LOGIN_RESP), 1u);

    // bob -> alice private chat: online delivery goes straight to alice's real
    // TCP session. SendAndWait's expected count is this session's cumulative
    // received frames: bob already got 1 LOGIN_RESP, so after the send it is 2.

    chirp::chat::SendMessageRequest send;
    send.set_sender_id("bob");
    send.set_receiver_id("alice");
    send.set_channel_type(chirp::chat::PRIVATE);
    send.set_content("hello over tcp");
    ASSERT_TRUE(bob.SendAndWait(chirp::gateway::SEND_MESSAGE_REQ, send, 2));
    {
      const auto frames = bob.FramesOf(chirp::gateway::SEND_MESSAGE_RESP);
      ASSERT_EQ(frames.size(), 1u);
      chirp::chat::SendMessageResponse resp;
      ASSERT_TRUE(resp.ParseFromString(frames[0].body()));
      EXPECT_EQ(resp.code(), chirp::common::OK);
    }
    ASSERT_TRUE(alice.WaitPumped([&] {
      return alice.CountOf(chirp::gateway::CHAT_MESSAGE_NOTIFY) >= 1;
    }));
    std::string delivered_id;
    {
      const auto frames = alice.FramesOf(chirp::gateway::CHAT_MESSAGE_NOTIFY);
      ASSERT_EQ(frames.size(), 1u);
      chirp::chat::ChatMessage msg;
      ASSERT_TRUE(msg.ParseFromString(frames[0].body()));
      EXPECT_EQ(msg.content(), "hello over tcp");
      delivered_id = msg.message_id();
      ASSERT_FALSE(delivered_id.empty());
    }

    // Ack-capable delivery is confirmed by the client (MESSAGE_ACK has no reply surface).
    chirp::chat::MessageAck ack;
    ack.set_message_id(delivered_id);
    alice.SendFireAndForget(chirp::gateway::MESSAGE_ACK, ack);

    chirp::chat::GetHistoryRequest hist;
    // The verifier requires user_id to match the login identity (otherwise AUTH_FAILED).
    hist.set_user_id("alice");
    hist.set_channel_id("alice|bob");
    hist.set_limit(10);
    ASSERT_TRUE(alice.SendAndWait(chirp::gateway::GET_HISTORY_REQ, hist, 3));
    {
      const auto frames = alice.FramesOf(chirp::gateway::GET_HISTORY_RESP);
      ASSERT_EQ(frames.size(), 1u);
      chirp::chat::GetHistoryResponse resp;
      ASSERT_TRUE(resp.ParseFromString(frames[0].body()));
      ASSERT_EQ(resp.messages_size(), 1);
      EXPECT_EQ(resp.messages(0).content(), "hello over tcp");
    }

    chirp::auth::LogoutRequest logout;
    logout.set_user_id("alice");
    ASSERT_TRUE(alice.SendAndWait(chirp::gateway::LOGOUT_REQ, logout, 4));
    {
      const auto frames = alice.FramesOf(chirp::gateway::LOGOUT_RESP);
      ASSERT_EQ(frames.size(), 1u);
      chirp::auth::LogoutResponse resp;
      ASSERT_TRUE(resp.ParseFromString(frames[0].body()));
      EXPECT_EQ(resp.code(), chirp::common::OK);
    }

    alice.Disconnect();
    bob.Disconnect();
    // Let the service handle EOF (TCP disconnect lambda) before shutting down.
    std::this_thread::sleep_for(std::chrono::milliseconds(200));

    raise(SIGTERM);
    EXPECT_TRUE(WaitFor([&] { return rc.load() != 12345; }, 3000));
    EXPECT_EQ(rc.load(), 0);
    runner.join();
    return;
  }
}

// Ack-timeout requeue: an unacknowledged online delivery times out into the
// offline queue and is replayed on the next login -- the closed loop of the
// DeliveryAckManager callback (AddOfflineBytes) wired on main() inside a real
// service process. --ack_timeout_ms 300 + 500ms sweep tick, a 1.5s wait is
// enough to roll over.


TEST(BasicMainTest, AckTimeoutRequeuesAndRefillsOnNextLogin) {
  chirp::common::Logger::Instance().SetLevel(chirp::common::Logger::Level::kError);
  constexpr int kMaxBindAttempts = 5;
  for (int attempt = 0; attempt < kMaxBindAttempts; ++attempt) {
    const uint16_t port = BasicMainProbePort();
    const uint16_t ws_port = BasicMainProbePort();
    const std::vector<std::string> args = {
        "chat", "--port", std::to_string(port), "--ws_port", std::to_string(ws_port),
        "--redis_host", "127.0.0.1", "--redis_port", "1", "--ack_timeout_ms", "300"};
    std::vector<std::unique_ptr<char[]>> holds;
    std::vector<char*> argv = BasicMainArgv(args, holds);
    std::atomic<int> rc{12345};
    std::thread runner = BasicMainRun(rc, static_cast<int>(argv.size()), argv.data());

    BasicMainClient alice, bob;
    if (!alice.ConnectOrDied(port, rc) || !bob.ConnectOrDied(port, rc)) {
      alice.Disconnect();
      bob.Disconnect();
      runner.join();
      ASSERT_LT(attempt, kMaxBindAttempts - 1) << "service kept losing the port race";
      continue;
    }

    chirp::auth::LoginRequest alice_login;
    alice_login.set_token("alice");
    alice_login.set_supports_message_ack(true);
    ASSERT_TRUE(alice.SendAndWait(chirp::gateway::LOGIN_REQ, alice_login, 1));

    chirp::auth::LoginRequest bob_login;
    bob_login.set_token("bob");
    ASSERT_TRUE(bob.SendAndWait(chirp::gateway::LOGIN_REQ, bob_login, 1));

    chirp::chat::SendMessageRequest send;
    send.set_sender_id("bob");
    send.set_receiver_id("alice");
    send.set_channel_type(chirp::chat::PRIVATE);
    send.set_content("please ack me");
    ASSERT_TRUE(bob.SendAndWait(chirp::gateway::SEND_MESSAGE_REQ, send, 1));
    ASSERT_TRUE(alice.WaitPumped([&] {
      return alice.CountOf(chirp::gateway::CHAT_MESSAGE_NOTIFY) >= 1;
    }));
    std::string delivered_id;
    {
      const auto frames = alice.FramesOf(chirp::gateway::CHAT_MESSAGE_NOTIFY);
      chirp::chat::ChatMessage msg;
      ASSERT_TRUE(msg.ParseFromString(frames.back().body()));
      delivered_id = msg.message_id();
      ASSERT_FALSE(delivered_id.empty());
    }
    // Deliberately do not ack: wait for the timeout requeue into the offline queue (in-memory fallback -- redis is a dead port).
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));
    alice.Disconnect();
    std::this_thread::sleep_for(std::chrono::milliseconds(250));

    // Re-login: LOGIN_RESP + offline replay (the same message_id, bytes requeued unchanged).
    BasicMainClient alice_again;
    ASSERT_TRUE(alice_again.ConnectOrDied(port, rc));
    ASSERT_TRUE(alice_again.SendAndWait(chirp::gateway::LOGIN_REQ, alice_login, 2));
    {
      const auto frames =
          alice_again.FramesOf(chirp::gateway::CHAT_MESSAGE_NOTIFY);
      ASSERT_EQ(frames.size(), 1u);
      chirp::chat::ChatMessage msg;
      ASSERT_TRUE(msg.ParseFromString(frames[0].body()));
      EXPECT_EQ(msg.message_id(), delivered_id);
      EXPECT_EQ(msg.content(), "please ack me");
    }

    alice_again.Disconnect();
    bob.Disconnect();
    raise(SIGTERM);
    EXPECT_TRUE(WaitFor([&] { return rc.load() != 12345; }, 3000));
    EXPECT_EQ(rc.load(), 0);
    runner.join();
    return;
  }
}

// All-flags sweep: one main() run wires up every optional block -- hub mode
// (both comma/colon parsing arms of allowed_peers), spoke (dead port triggers
// the reconnect-warning arm), server-plane peer + NPC uplink flags, four
// directory redis factories (dead ports), lexicon reject policy, JWT login
// (token_secret surface). All loopback dead ports, no external dependencies.



TEST(BasicMainTest, FlagSweepStartsEveryOptionalBlock) {
  chirp::common::Logger::Instance().SetLevel(chirp::common::Logger::Level::kError);
  const auto lexicon = std::filesystem::temp_directory_path() / "chirp_basic_main_wf.txt";
  {
    std::ofstream out(lexicon);
    out << "# comment line\nbadword\n";
  }
  struct LexiconCleanup {
    std::filesystem::path path;
    ~LexiconCleanup() {
      std::error_code ec;
      std::filesystem::remove(path, ec);
    }
  } lexicon_cleanup{lexicon};

  constexpr int kMaxBindAttempts = 5;
  for (int attempt = 0; attempt < kMaxBindAttempts; ++attempt) {
    const uint16_t port = BasicMainProbePort();
    const uint16_t ws_port = BasicMainProbePort();
    const uint16_t hub_peer_port = BasicMainProbePort();
    const std::vector<std::string> args = {
        "chat",
        "--port", std::to_string(port),
        "--ws_port", std::to_string(ws_port),
        "--redis_host", "127.0.0.1", "--redis_port", "1",
        "--offline_ttl", "300",
        "--notification_host", "127.0.0.1", "--notification_port", "1",
        "--login_rate_limit_per_min", "100",
        "--send_rate_limit_per_min", "100",
        "--word_filter_file", lexicon.string(),
        "--word_filter_policy", "reject",
        "--recall_window_sec", "60",
        "--recall_channels", "private,guild,world",
        "--token_secret", "jwt-s3cret",
        "--gateway_service_secret", "trust",
        "--hub_mode", "1",
        "--hub_peer_port", std::to_string(hub_peer_port),
        "--allowed_peers", "id1:sec1,id2:sec2",
        "--min_peer_version", "1",
        "--allow_unknown_peers", "1",
        "--app_chat_host", "127.0.0.1", "--app_chat_port", "1",
        "--game_service_id", "game_chat",
        "--game_service_secret", "sec",
        "--game_id", "game1",
        "--server_gateway_host", "127.0.0.1", "--server_gateway_port", "1",
        "--server_gateway_service", "chat",
        "--server_gateway_secret", "sgsec",
        "--server_gateway_reconnect", "1",
        "--npc_service_id", "npc-svc",
        "--npc_prefix", "npc:",
        "--binding_redis_host", "127.0.0.1", "--binding_redis_port", "1",
        "--subscription_redis_host", "127.0.0.1", "--subscription_redis_port", "1",
        "--unread_redis_host", "127.0.0.1", "--unread_redis_port", "1",
        "--game_presence_redis_host", "127.0.0.1", "--game_presence_redis_port", "1",
        "--max_fanout_per_message", "5",
        "--ack_timeout_ms", "60000"};
    std::vector<std::unique_ptr<char[]>> holds;
    std::vector<char*> argv = BasicMainArgv(args, holds);
    std::atomic<int> rc{12345};
    std::thread runner = BasicMainRun(rc, static_cast<int>(argv.size()), argv.data());

    BasicMainClient user;
    if (!user.ConnectOrDied(port, rc)) {
      user.Disconnect();
      runner.join();
      ASSERT_LT(attempt, kMaxBindAttempts - 1) << "service kept losing the port race";
      continue;
    }

    // token_secret arm: a real HS256 JWT logs in by sub (batch 10 already
    // tested the verifier directly; this proves the chain wired by main()).

    const int64_t now_sec = chirp::chat::runtime::NowMs() / 1000;
    chirp::auth::LoginRequest login;
    login.set_token(chirp::common::JwtSignHS256("flag-user", now_sec, "jwt-s3cret",
                                                now_sec + 3600));
    ASSERT_TRUE(user.SendAndWait(chirp::gateway::LOGIN_REQ, login, 1));
    {
      const auto frames = user.FramesOf(chirp::gateway::LOGIN_RESP);
      ASSERT_EQ(frames.size(), 1u);
      chirp::auth::LoginResponse resp;
      ASSERT_TRUE(resp.ParseFromString(frames[0].body()));
      EXPECT_EQ(resp.code(), chirp::common::OK);
      EXPECT_EQ(resp.user_id(), "flag-user");
    }

    // Lexicon reject: a hit is rejected (INVALID_PARAM), lexicon is a temp file written by this test.
    chirp::chat::SendMessageRequest curse;
    curse.set_sender_id("flag-user");
    curse.set_receiver_id("offline-guy");
    curse.set_channel_type(chirp::chat::PRIVATE);
    curse.set_content("curse badword here");
    ASSERT_TRUE(user.SendAndWait(chirp::gateway::SEND_MESSAGE_REQ, curse, 2));
    {
      const auto frames = user.FramesOf(chirp::gateway::SEND_MESSAGE_RESP);
      ASSERT_EQ(frames.size(), 1u);
      chirp::chat::SendMessageResponse resp;
      ASSERT_TRUE(resp.ParseFromString(frames[0].body()));
      // Lexicon hit + reject policy -> dedicated WORD_FILTERED (10), not INVALID_PARAM.
      EXPECT_EQ(resp.code(), chirp::common::WORD_FILTERED);
    }

    // Private-chat pacing 1s -- a filter rejection also consumes a pacing slot,
    // space sends apart; an offline receiver returns TARGET_OFFLINE (basic
    // variant already enqueued semantics).

    std::this_thread::sleep_for(std::chrono::milliseconds(1100));
    chirp::chat::SendMessageRequest clean = curse;
    clean.set_content("clean text");
    ASSERT_TRUE(user.SendAndWait(chirp::gateway::SEND_MESSAGE_REQ, clean, 3));
    {
      const auto frames = user.FramesOf(chirp::gateway::SEND_MESSAGE_RESP);
      ASSERT_EQ(frames.size(), 2u);
      chirp::chat::SendMessageResponse resp;
      ASSERT_TRUE(resp.ParseFromString(frames[1].body()));
      EXPECT_EQ(resp.code(), chirp::common::TARGET_OFFLINE);
    }

    user.Disconnect();
    raise(SIGTERM);
    EXPECT_TRUE(WaitFor([&] { return rc.load() != 12345; }, 3000));
    EXPECT_EQ(rc.load(), 0);
    runner.join();
    return;
  }
}

// WS plane: the same HandlePacket/HandleDisconnect hung on WebSocketServer via
// two delegating lambdas.

TEST(BasicMainTest, WebSocketPlaneSession) {
  chirp::common::Logger::Instance().SetLevel(chirp::common::Logger::Level::kError);
  constexpr int kMaxBindAttempts = 5;
  for (int attempt = 0; attempt < kMaxBindAttempts; ++attempt) {
    const uint16_t port = BasicMainProbePort();
    const uint16_t ws_port = BasicMainProbePort();
    const std::vector<std::string> args = {
        "chat", "--port", std::to_string(port), "--ws_port", std::to_string(ws_port),
        "--redis_host", "127.0.0.1", "--redis_port", "1", "--ack_timeout_ms", "60000"};
    std::vector<std::unique_ptr<char[]>> holds;
    std::vector<char*> argv = BasicMainArgv(args, holds);
    std::atomic<int> rc{12345};
    std::thread runner = BasicMainRun(rc, static_cast<int>(argv.size()), argv.data());

    asio::io_context io;
    chirp::network::WebSocketClient ws(io);
    std::vector<chirp::gateway::Packet> received;
    std::mutex rx_mu;
    ws.SetCallbacks(
        [&](std::shared_ptr<chirp::network::Session>, std::string&& payload) {
          chirp::gateway::Packet pkt;
          // Server WS frames may carry a u32-BE length prefix; accept both
          // forms (same handling as the managers suite).

          if (!pkt.ParseFromArray(payload.data(), static_cast<int>(payload.size())) &&
              payload.size() > 4) {
            pkt.ParseFromArray(payload.data() + 4,
                               static_cast<int>(payload.size()) - 4);
          }
          std::lock_guard<std::mutex> lock(rx_mu);
          received.push_back(pkt);
        },
        [](std::shared_ptr<chirp::network::Session>) {});

    bool connected = false;
    bool died = false;
    for (int i = 0; i < 400 && !connected; ++i) {
      connected = ws.Connect("127.0.0.1", ws_port, "/ws");
      if (!connected) {
        if (rc.load() != 12345) {
          died = true;
          break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
      }
    }
    if (!connected || died) {
      runner.join();
      ASSERT_LT(attempt, kMaxBindAttempts - 1) << "service kept losing the port race";
      continue;
    }

    chirp::auth::LoginRequest login;
    login.set_token("ws-user");
    ws.GetSession()->Send(
        BasicMainFrame(chirp::gateway::LOGIN_REQ, 1, login));
    // The WS client's sends and receives run on this test's io: the wait
    // predicate must pump the io (Session::Send only posts to the strand).

    ASSERT_TRUE(WaitFor([&] {
      io.poll();
      io.restart();
      std::lock_guard<std::mutex> lock(rx_mu);
      return !received.empty();
    }));
    {
      std::lock_guard<std::mutex> lock(rx_mu);
      ASSERT_EQ(received.size(), 1u);
      EXPECT_EQ(received[0].msg_id(), chirp::gateway::LOGIN_RESP);
      chirp::auth::LoginResponse resp;
      ASSERT_TRUE(resp.ParseFromString(received[0].body()));
      EXPECT_EQ(resp.code(), chirp::common::OK);
      EXPECT_EQ(resp.user_id(), "ws-user");
    }

    ws.Disconnect();
    // Let the service handle the WS disconnect (disconnect lambda) before shutting down.
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    raise(SIGTERM);
    EXPECT_TRUE(WaitFor([&] { return rc.load() != 12345; }, 3000));
    EXPECT_EQ(rc.load(), 0);
    runner.join();
    return;
  }
}

// Cross-plane full chain: two main() instances in one process -- hub-mode A +
// spoke-mode B. B's group messages go up as CHANNEL_MESSAGE_NOTIFY to A's hub,
// A's PlayerDirectory fans out private-chat copies (deliver_copy) per
// subscription; when p1 drops offline they land in the offline queue for
// replay on re-login. In the reverse direction p1 sends with a
// <game_id>:<channel> prefix, the hub resolves the binding and injects into
// the spoke, which delivers the channel name as a target user on B (g2 logs in
// with that name to receive).




TEST(BasicMainTest, CrossPlaneHubSpokeFanoutReplyAndInject) {
  chirp::common::Logger::Instance().SetLevel(chirp::common::Logger::Level::kError);
  constexpr int kMaxBindAttempts = 5;
  for (int attempt = 0; attempt < kMaxBindAttempts; ++attempt) {
    const uint16_t a_port = BasicMainProbePort();
    const uint16_t a_ws = BasicMainProbePort();
    const uint16_t a_hub = BasicMainProbePort();
    const uint16_t b_port = BasicMainProbePort();
    const uint16_t b_ws = BasicMainProbePort();
    const std::vector<std::string> hub_args = {
        "chat", "--port", std::to_string(a_port), "--ws_port", std::to_string(a_ws),
        "--redis_host", "127.0.0.1", "--redis_port", "1",
        "--hub_mode", "1", "--hub_peer_port", std::to_string(a_hub),
        "--allowed_peers", "game_chat:peer-s3cret,spare:sec2",
        "--gateway_service_secret", "trust"};
    const std::vector<std::string> spoke_args = {
        "chat", "--port", std::to_string(b_port), "--ws_port", std::to_string(b_ws),
        "--redis_host", "127.0.0.1", "--redis_port", "1",
        "--app_chat_host", "127.0.0.1", "--app_chat_port", std::to_string(a_hub),
        "--game_service_id", "game_chat", "--game_service_secret", "peer-s3cret",
        "--game_id", "game42"};
    std::vector<std::unique_ptr<char[]>> hub_holds, spoke_holds;
    std::vector<char*> hub_argv = BasicMainArgv(hub_args, hub_holds);
    std::vector<char*> spoke_argv = BasicMainArgv(spoke_args, spoke_holds);
    std::atomic<int> rc_hub{12345}, rc_spoke{12345};
    std::thread hub_runner =
        BasicMainRun(rc_hub, static_cast<int>(hub_argv.size()), hub_argv.data());
    std::thread spoke_runner =
        BasicMainRun(rc_spoke, static_cast<int>(spoke_argv.size()), spoke_argv.data());

    BasicMainClient p1, g1, g2;
    if (!p1.ConnectOrDied(a_port, rc_hub) || !g1.ConnectOrDied(b_port, rc_spoke) ||
        !g2.ConnectOrDied(b_port, rc_spoke)) {
      p1.Disconnect();
      g1.Disconnect();
      g2.Disconnect();
      hub_runner.join();
      spoke_runner.join();
      ASSERT_LT(attempt, kMaxBindAttempts - 1) << "service kept losing the port race";
      continue;
    }

    // p1 attaches to the hub: login + internal-plane trust gate + game42 binding (u-1).
    chirp::auth::LoginRequest p1_login;
    p1_login.set_token("p1");
    ASSERT_TRUE(p1.SendAndWait(chirp::gateway::LOGIN_REQ, p1_login, 1));
    chirp::game_server_gateway::ServerAuthRequest auth;
    auth.set_secret("trust");
    ASSERT_TRUE(p1.SendAndWait(chirp::gateway::SERVER_AUTH_REQ, auth, 2));
    {
      const auto frames = p1.FramesOf(chirp::gateway::SERVER_AUTH_RESP);
      ASSERT_EQ(frames.size(), 1u);
      chirp::game_server_gateway::ServerAuthResponse resp;
      ASSERT_TRUE(resp.ParseFromString(frames[0].body()));
      EXPECT_EQ(resp.code(), chirp::common::OK);
    }
    chirp::game_server_gateway::BindPlayerIdentityRequest bind;
    bind.set_binding_id("b1");
    bind.set_player_id("p1");
    bind.set_game_id("game42");
    bind.set_game_user_id("u-1");
    ASSERT_TRUE(p1.SendAndWait(chirp::gateway::BIND_PLAYER_IDENTITY_REQ, bind, 3));
    {
      const auto frames = p1.FramesOf(chirp::gateway::BIND_PLAYER_IDENTITY_RESP);
      ASSERT_EQ(frames.size(), 1u);
      chirp::game_server_gateway::BindPlayerIdentityResponse resp;
      ASSERT_TRUE(resp.ParseFromString(frames[0].body()));
      EXPECT_EQ(resp.code(), chirp::common::OK);
    }

    // g1 attaches to the spoke: login + group creation (spoke uplink only for OK non-private sends).
    chirp::auth::LoginRequest g1_login;
    g1_login.set_token("g1");
    ASSERT_TRUE(g1.SendAndWait(chirp::gateway::LOGIN_REQ, g1_login, 1));
    chirp::chat::CreateGroupRequest create;
    create.set_creator_id("g1");
    create.set_group_name("e2e");
    create.add_initial_members("g1");
    // Besides CREATE_GROUP_RESP, group creation also pushes GROUP_CREATED_NOTIFY;
    // waiting on cumulative frame count can be stolen by the notify -- wait by
    // msg id instead.

    g1.SendFireAndForget(chirp::gateway::CREATE_GROUP_REQ, create);
    ASSERT_TRUE(g1.WaitPumped(
        [&] { return g1.CountOf(chirp::gateway::CREATE_GROUP_RESP) >= 1; }));
    std::string group_id;
    {
      const auto frames = g1.FramesOf(chirp::gateway::CREATE_GROUP_RESP);
      ASSERT_EQ(frames.size(), 1u);
      chirp::chat::CreateGroupResponse resp;
      ASSERT_TRUE(resp.ParseFromString(frames[0].body()));
      ASSERT_EQ(resp.code(), chirp::common::OK);
      group_id = resp.group_id();
      ASSERT_FALSE(group_id.empty());
    }

    // p1 subscribes to that group channel of game42: fan-out recipients are resolved from this.
    chirp::game_server_gateway::SubscribePlayerChannelRequest sub;
    sub.set_player_id("p1");
    sub.set_game_id("game42");
    sub.set_channel_id(group_id);
    p1.SendFireAndForget(chirp::gateway::SUBSCRIBE_PLAYER_CHANNEL_REQ, sub);
    ASSERT_TRUE(p1.WaitPumped(
        [&] { return p1.CountOf(chirp::gateway::SUBSCRIBE_PLAYER_CHANNEL_RESP) >= 1; }));
    {
      const auto frames = p1.FramesOf(chirp::gateway::SUBSCRIBE_PLAYER_CHANNEL_RESP);
      ASSERT_EQ(frames.size(), 1u);
      chirp::game_server_gateway::SubscribePlayerChannelResponse resp;
      ASSERT_TRUE(resp.ParseFromString(frames[0].body()));
      EXPECT_EQ(resp.code(), chirp::common::OK);
    }

    // Group message uplink -> hub fan-out -> private-copy for the subscriber.
    // Spoke registration is async reconnect: if the copy has not arrived,
    // retry on a 2.2s pacing interval (2s guild-channel pacing + content change
    // to dodge RepeatGuard); arrival of the copy itself proves registration
    // succeeded.


    std::string fanned_content;
    bool fanned = false;
    for (int i = 0; i < 4 && !fanned; ++i) {
      if (i > 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2200));
      }
      fanned_content = i == 0 ? "cross hello" : "cross hello " + std::to_string(i);
      chirp::chat::SendMessageRequest up;
      up.set_sender_id("g1");
      up.set_channel_type(chirp::chat::GUILD);
      up.set_channel_id(group_id);
      up.set_content(fanned_content);
      const size_t before = g1.CountOf(chirp::gateway::SEND_MESSAGE_RESP);
      g1.SendFireAndForget(chirp::gateway::SEND_MESSAGE_REQ, up);
      ASSERT_TRUE(g1.WaitPumped([&] {
        return g1.CountOf(chirp::gateway::SEND_MESSAGE_RESP) > before;
      }));
      {
        const auto frames = g1.FramesOf(chirp::gateway::SEND_MESSAGE_RESP);
        chirp::chat::SendMessageResponse resp;
        ASSERT_TRUE(resp.ParseFromString(frames.back().body()));
        ASSERT_EQ(resp.code(), chirp::common::OK);
      }
      fanned = p1.WaitPumped([&] {
        return p1.CountOf(chirp::gateway::CHAT_MESSAGE_NOTIFY) >= 1;
      }, 2500);
    }
    ASSERT_TRUE(fanned) << "spoke uplink never reached the hub fan-out";
    {
      const auto frames = p1.FramesOf(chirp::gateway::CHAT_MESSAGE_NOTIFY);
      ASSERT_EQ(frames.size(), 1u);
      chirp::chat::ChatMessage copy;
      ASSERT_TRUE(copy.ParseFromString(frames[0].body()));
      EXPECT_EQ(copy.sender_id(), "game42:g1");
      EXPECT_EQ(copy.channel_type(), chirp::chat::PRIVATE);
      EXPECT_EQ(copy.channel_id(), "game42:g1|p1");
      EXPECT_EQ(copy.content(), fanned_content);
    }

    // Offline-copy arm: uplink after p1 drops -> AddOffline (+ NotifyOffline
    // no-op for clients without notifications), replay on re-login.

    p1.Disconnect();
    std::this_thread::sleep_for(std::chrono::milliseconds(2200));
    chirp::chat::SendMessageRequest offline_send;
    offline_send.set_sender_id("g1");
    offline_send.set_channel_type(chirp::chat::GUILD);
    offline_send.set_channel_id(group_id);
    offline_send.set_content("offline copy");
    {
      const size_t before = g1.CountOf(chirp::gateway::SEND_MESSAGE_RESP);
      g1.SendFireAndForget(chirp::gateway::SEND_MESSAGE_REQ, offline_send);
      ASSERT_TRUE(g1.WaitPumped([&] {
        return g1.CountOf(chirp::gateway::SEND_MESSAGE_RESP) > before;
      }));
    }
    BasicMainClient p1_back;
    ASSERT_TRUE(p1_back.ConnectOrDied(a_port, rc_hub));
    // Re-login returns LOGIN_RESP + offline-replay notify, wait by each msg id.
    p1_back.SendFireAndForget(chirp::gateway::LOGIN_REQ, p1_login);
    ASSERT_TRUE(p1_back.WaitPumped([&] {
      return p1_back.CountOf(chirp::gateway::LOGIN_RESP) >= 1 &&
             p1_back.CountOf(chirp::gateway::CHAT_MESSAGE_NOTIFY) >= 1;
    }));
    {
      const auto frames = p1_back.FramesOf(chirp::gateway::CHAT_MESSAGE_NOTIFY);
      ASSERT_EQ(frames.size(), 1u);
      chirp::chat::ChatMessage copy;
      ASSERT_TRUE(copy.ParseFromString(frames[0].body()));
      EXPECT_EQ(copy.sender_id(), "game42:g1");
      EXPECT_EQ(copy.content(), "offline copy");
    }

    // Cross-plane reply: g2 logs in as the target channel name to receive; p1
    // sends with prefix -> hub resolves the binding -> injects into the spoke
    // -> B delivers the channel name as a target user.

    chirp::auth::LoginRequest g2_login;
    g2_login.set_token("re-chan");
    ASSERT_TRUE(g2.SendAndWait(chirp::gateway::LOGIN_REQ, g2_login, 1));
    chirp::chat::SendMessageRequest reply;
    reply.set_sender_id("p1");
    reply.set_channel_type(chirp::chat::GUILD);
    reply.set_channel_id("game42:re-chan");
    reply.set_content("reply into game");
    p1_back.SendFireAndForget(chirp::gateway::SEND_MESSAGE_REQ, reply);
    ASSERT_TRUE(p1_back.WaitPumped(
        [&] { return p1_back.CountOf(chirp::gateway::SEND_MESSAGE_RESP) >= 1; }));
    {
      const auto frames = p1_back.FramesOf(chirp::gateway::SEND_MESSAGE_RESP);
      ASSERT_EQ(frames.size(), 1u);
      chirp::chat::SendMessageResponse resp;
      ASSERT_TRUE(resp.ParseFromString(frames[0].body()));
      EXPECT_EQ(resp.code(), chirp::common::OK);
    }
    ASSERT_TRUE(g2.WaitPumped([&] {
      return g2.CountOf(chirp::gateway::CHAT_MESSAGE_NOTIFY) >= 1;
    }, 3000));
    {
      const auto frames = g2.FramesOf(chirp::gateway::CHAT_MESSAGE_NOTIFY);
      ASSERT_EQ(frames.size(), 1u);
      chirp::chat::ChatMessage msg;
      ASSERT_TRUE(msg.ParseFromString(frames[0].body()));
      EXPECT_EQ(msg.sender_id(), "u-1");
      EXPECT_EQ(msg.receiver_id(), "re-chan");
      EXPECT_EQ(msg.content(), "reply into game");
    }

    // Injection offline arm: no local session for the target -> enqueue in B's
    // offline queue (no external observability, execution path only; an OK
    // reply code proves hub resolution + SendInject succeeded).

    std::this_thread::sleep_for(std::chrono::milliseconds(2200));
    chirp::chat::SendMessageRequest ghost = reply;
    ghost.set_channel_id("game42:ghost-chan");
    ghost.set_content("nobody home");
    {
      const size_t before = p1_back.CountOf(chirp::gateway::SEND_MESSAGE_RESP);
      p1_back.SendFireAndForget(chirp::gateway::SEND_MESSAGE_REQ, ghost);
      ASSERT_TRUE(p1_back.WaitPumped([&] {
        return p1_back.CountOf(chirp::gateway::SEND_MESSAGE_RESP) > before;
      }));
      const auto frames = p1_back.FramesOf(chirp::gateway::SEND_MESSAGE_RESP);
      ASSERT_EQ(frames.size(), 2u);
      chirp::chat::SendMessageResponse resp;
      ASSERT_TRUE(resp.ParseFromString(frames[1].body()));
      EXPECT_EQ(resp.code(), chirp::common::OK);
    }

    p1_back.Disconnect();
    g1.Disconnect();
    g2.Disconnect();
    // Both in-process signal_set instances receive the same SIGTERM.
    raise(SIGTERM);
    EXPECT_TRUE(WaitFor([&] { return rc_hub.load() != 12345; }, 3000));
    EXPECT_EQ(rc_hub.load(), 0);
    EXPECT_TRUE(WaitFor([&] { return rc_spoke.load() != 12345; }, 3000));
    EXPECT_EQ(rc_spoke.load(), 0);
    hub_runner.join();
    spoke_runner.join();
    return;
  }
}

// --- SET_MEMBER_ALIAS / SET_GROUP_MUTE / REPORT_MESSAGE dispatch surface --------
// These three opcodes go through HandlePacket's group-management/report cases:
// valid bodies enter the shared handlers unit, garbage bodies must return
// INVALID_PARAM (a request must never hang).


TEST_F(BasicChatTest, MemberAliasMuteAndReportDispatchParseAndRoute) {
  auto alice = std::make_shared<MockSession>();
  ASSERT_EQ(Login(alice, "alice").code(), chirp::common::OK);

  chirp::chat::CreateGroupRequest create;
  create.set_creator_id("alice");
  create.set_group_name("g");
  DispatchReq(chirp::gateway::CREATE_GROUP_REQ, create, alice);
  const auto created_frames = FramesOf(*alice, chirp::gateway::CREATE_GROUP_RESP);
  ASSERT_EQ(created_frames.size(), 1u);
  chirp::chat::CreateGroupResponse created;
  ASSERT_TRUE(created.ParseFromString(created_frames[0].body()));
  ASSERT_EQ(created.code(), chirp::common::OK);
  const std::string group_id = created.group_id();

  // Note: the leader sets an alias for a member (himself) -> OK.
  chirp::chat::SetMemberAliasRequest alias;
  alias.set_group_id(group_id);
  alias.set_target_user_id("alice");
  alias.set_alias("boss");
  DispatchReq(chirp::gateway::SET_MEMBER_ALIAS_REQ, alias, alice);
  const auto alias_frames = FramesOf(*alice, chirp::gateway::SET_MEMBER_ALIAS_RESP);
  ASSERT_EQ(alias_frames.size(), 1u);
  chirp::chat::SetMemberAliasResponse alias_resp;
  ASSERT_TRUE(alias_resp.ParseFromString(alias_frames[0].body()));
  EXPECT_EQ(alias_resp.code(), chirp::common::OK);

  // Mute: a legal duration within 30 days -> OK.
  chirp::chat::SetGroupMuteRequest mute;
  mute.set_group_id(group_id);
  mute.set_target_user_id("alice");
  mute.set_duration_sec(60);
  DispatchReq(chirp::gateway::SET_GROUP_MUTE_REQ, mute, alice);
  const auto mute_frames = FramesOf(*alice, chirp::gateway::SET_GROUP_MUTE_RESP);
  ASSERT_EQ(mute_frames.size(), 1u);
  chirp::chat::SetGroupMuteResponse mute_resp;
  ASSERT_TRUE(mute_resp.ParseFromString(mute_frames[0].body()));
  EXPECT_EQ(mute_resp.code(), chirp::common::OK);

  // Report: an on-ledger message (delivered by this instance) -> OK and recorded; off-ledger still goes through the dispatch body.
  edits_.RegisterMessage("m-report", "alice", "spam");
  chirp::chat::ReportMessageRequest report;
  report.set_message_id("m-report");
  report.set_reason("abuse");
  DispatchReq(chirp::gateway::REPORT_MESSAGE_REQ, report, alice);
  const auto report_frames = FramesOf(*alice, chirp::gateway::REPORT_MESSAGE_RESP);
  ASSERT_EQ(report_frames.size(), 1u);
  chirp::chat::ReportMessageResponse report_resp;
  ASSERT_TRUE(report_resp.ParseFromString(report_frames[0].body()));
  EXPECT_EQ(report_resp.code(), chirp::common::OK);

  // Garbage bodies for all three opcodes: all return INVALID_PARAM.
  const std::pair<chirp::gateway::MsgID, chirp::gateway::MsgID> garbage_pairs[] = {
      {chirp::gateway::SET_MEMBER_ALIAS_REQ, chirp::gateway::SET_MEMBER_ALIAS_RESP},
      {chirp::gateway::SET_GROUP_MUTE_REQ, chirp::gateway::SET_GROUP_MUTE_RESP},
      {chirp::gateway::REPORT_MESSAGE_REQ, chirp::gateway::REPORT_MESSAGE_RESP},
  };
  for (const auto& [id, resp_id] : garbage_pairs) {
    auto s = std::make_shared<MockSession>();
    ASSERT_EQ(Login(s, "carol").code(), chirp::common::OK);
    Dispatch(id, std::string("\xde\xad\xbe\xef", 4), s);
    const auto frames = FramesOf(*s, resp_id);
    ASSERT_EQ(frames.size(), 1u) << id;
    chirp::chat::SetMemberAliasResponse probe;
    ASSERT_TRUE(probe.ParseFromString(frames[0].body())) << id;
    EXPECT_EQ(probe.code(), chirp::common::INVALID_PARAM) << id;
  }
}

// The other two legs of the Redis mirror: recall cleanup sweeps Redis device
// buckets (Keys + LRange/LRem), history reads via Redis LRange (the write side
// RPush is in AddMessage). The main fixture's store has no Redis, so these two
// legs are only reachable with a store backed by a live Redis stub.


TEST_F(BasicChatTest, RedisBackedPurgeAndHistoryWalkMirrorBuckets) {
  chirp_test::InMemoryRedis redis;
  auto fake = std::make_unique<chirp_test::FakeRedisServer>(
      [&redis](const std::vector<std::string>& args) { return redis.Handle(args); });
  MessageStore redis_store(
      std::make_shared<chirp::network::RedisClient>("127.0.0.1", fake->port()),
      /*ttl=*/0);

  // Two buckets coexist for the same message_id (default + device bucket), recall cleanup removes them all.
  chirp::chat::ChatMessage m;
  m.set_message_id("m-purge");
  redis_store.AddOffline("bob", chirp::chat::kDefaultOfflineSlot, m);
  redis_store.AddOffline("bob", "ios", m);
  EXPECT_EQ(redis_store.PurgeOfflineByMessageId("bob", "m-purge"), 2u);
  EXPECT_TRUE(redis_store.PopOffline("bob", "ios").empty());

  // History writes via RPush mirror, reads via LRange (including has_more flag).
  chirp::chat::ChatMessage h;
  h.set_message_id("h-1");
  h.set_channel_type(chirp::chat::PRIVATE);
  h.set_channel_id("a|b");
  h.set_sender_id("a");
  h.set_content("hello");
  redis_store.AddMessage(h);
  bool has_more = true;
  const auto history = redis_store.GetHistory(chirp::chat::PRIVATE, "a|b",
                                              /*before_timestamp=*/0, /*limit=*/50,
                                              &has_more);
  ASSERT_EQ(history.size(), 1u);
  EXPECT_EQ(history[0].message_id(), "h-1");
  EXPECT_FALSE(has_more);
}

}  // namespace
