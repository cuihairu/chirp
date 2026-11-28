// Enhanced chat build (app_chat) session semantics: DistributedChatState
// must share the basic build's (user, device) mutual-kick kernel from
// libs/network/session_registry (TODO: enhanced session semantics fix) and fan local
// delivery out to every healthy device instead of one user-dimension slot.

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <functional>
#include <future>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include <asio.hpp>

#include "common/jwt.h"
#include "delivery_ack_manager.h"
#include "friend_graph.h"
#include "network/chat_peer_hub.h"
#include "network/chat_peer_link.h"
#include "network/message_router.h"
#include "network/server_gateway_peer.h"
#include "network/session.h"
#include "proto/auth.pb.h"
#include "proto/chat.pb.h"
#include "proto/common.pb.h"
#include "proto/game_server_gateway.pb.h"
#include "proto/gateway.pb.h"

#include "fake_mysql.h"
#include "fake_servers.h"
#include "in_memory_redis.h"

// The enhanced main keeps its session internals (DistributedChatState,
// HandleLogin, HandleSendMessage, HealthyLocalSessions, ...) in an anonymous
// namespace; pull the file in with main() renamed so the tests below can
// drive them directly - the same pattern chat_managers_test.cc uses for
// main_distributed.cc.
#define main chirp_chat_enhanced_main
#include "main_enhanced.cc"
#undef main

namespace {

using chirp::chat::DeliveryAckManager;
using chirp::gateway::Packet;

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

// Strips the u32-BE length prefix produced by ProtobufFraming::Encode and
// parses the payload (ProtobufFraming::Decode itself expects a bare message).
bool DecodeFramed(const std::string& framed, Packet* out) {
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

// Every frame the session received, decoded as a gateway Packet.
std::vector<Packet> FramesOf(const MockSession& session) {
  std::vector<Packet> frames;
  for (const auto& framed : session.sent) {
    Packet pkt;
    if (DecodeFramed(framed, &pkt)) {
      frames.push_back(std::move(pkt));
    }
  }
  return frames;
}

std::vector<Packet> FramesOf(const MockSession& session, chirp::gateway::MsgID msg_id) {
  std::vector<Packet> matches;
  for (const auto& pkt : FramesOf(session)) {
    if (pkt.msg_id() == msg_id) {
      matches.push_back(pkt);
    }
  }
  return matches;
}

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

// The block-list wiring (in flight elsewhere) threads a DeliveryPrefs*
// through HandleLogin/HandleSendMessage; the committed signatures do not
// carry it. Detect which form is present by casting &HandleLogin to the
// matching function-pointer type (SFINAE in the immediate context), then
// dispatch with if constexpr so only the viable call is instantiated. Both
// call expressions mention `prefs` - a template parameter - so they stay
// type-dependent: otherwise GCC checks arity at definition time and hard-
// errors on the other form instead of discarding it.
using HandleLoginWithPrefsFn = void (*)(const chirp::auth::LoginRequest&,
                                        const std::shared_ptr<chirp::network::Session>&,
                                        const std::shared_ptr<DistributedChatState>&,
                                        const std::shared_ptr<HybridMessageStore>&,
                                        const std::shared_ptr<chirp::network::MessageRouter>&,
                                        const chirp::common::LoginTokenVerifier*,
                                        DeliveryAckManager*,
                                        const chirp::chat::DeliveryPrefs*, int64_t);

using HandleSendMessageWithPrefsFn = void (*)(
    const chirp::chat::SendMessageRequest&,
    const std::shared_ptr<chirp::network::Session>&,
    const std::shared_ptr<DistributedChatState>&, const std::shared_ptr<HybridMessageStore>&,
    const std::shared_ptr<MessageDeliveryTracker>&, DeliveryAckManager*,
    const chirp::chat::DeliveryPrefs*,
    const std::shared_ptr<chirp::network::MessageRouter>&, chirp::network::ServerGatewayPeer*,
    const std::string&, const std::string&, chirp::network::ChatPeerLink*, const std::string&,
    chirp::chat::MessageEditHandlers*, chirp::chat::PlayerDirectory*, chirp::network::ChatPeerHub*,
    chirp::chat::GroupHandlers*, chirp::chat::ReactionHandlers*,
    chirp::chat::FriendGraph*, int64_t);

template <typename Fn, typename = void>
struct CanCastHandleLogin : std::false_type {};
template <typename Fn>
struct CanCastHandleLogin<Fn, std::void_t<decltype(static_cast<Fn>(&HandleLogin))>>
    : std::true_type {};

template <typename Fn, typename = void>
struct CanCastHandleSendMessage : std::false_type {};
template <typename Fn>
struct CanCastHandleSendMessage<Fn, std::void_t<decltype(static_cast<Fn>(&HandleSendMessage))>>
    : std::true_type {};

template <typename Prefs>
void InvokeLogin(const chirp::auth::LoginRequest& req,
                 const std::shared_ptr<chirp::network::Session>& session,
                 const std::shared_ptr<DistributedChatState>& state,
                 const std::shared_ptr<HybridMessageStore>& store,
                 const std::shared_ptr<chirp::network::MessageRouter>& router,
                 const chirp::common::LoginTokenVerifier* verifier, DeliveryAckManager* acks,
                 Prefs* prefs, int64_t seq) {
  if constexpr (CanCastHandleLogin<HandleLoginWithPrefsFn>::value) {
    HandleLogin(req, session, state, store, router, verifier, acks, prefs, seq);
  } else {
    // The always-zero `prefs` term keeps this call type-dependent (and the
    // value unchanged); the branch is only ever instantiated when it fits.
    HandleLogin(req, session, state, store, router, verifier, acks,
                seq + (prefs == nullptr ? int64_t{0} : int64_t{0}));
  }
}

template <typename Prefs>
void InvokeSendMessage(const chirp::chat::SendMessageRequest& req,
                       const std::shared_ptr<chirp::network::Session>& session,
                       const std::shared_ptr<DistributedChatState>& state,
                       const std::shared_ptr<HybridMessageStore>& store,
                       const std::shared_ptr<MessageDeliveryTracker>& tracker,
                       DeliveryAckManager* acks, Prefs* prefs,
                       const std::shared_ptr<chirp::network::MessageRouter>& router,
                       chirp::network::ServerGatewayPeer* hub_peer,
                       const std::string& npc_service_id, const std::string& npc_prefix,
                       chirp::network::ChatPeerLink* spoke_link, const std::string& spoke_game_id,
                       chirp::chat::MessageEditHandlers* edits,
                       chirp::chat::PlayerDirectory* directory, chirp::network::ChatPeerHub* hub,
                       chirp::chat::GroupHandlers* groups,
                       chirp::chat::ReactionHandlers* reactions,
                       chirp::chat::FriendGraph* friend_graph, int64_t seq) {
  if constexpr (CanCastHandleSendMessage<HandleSendMessageWithPrefsFn>::value) {
    HandleSendMessage(req, session, state, store, tracker, acks, prefs, router, hub_peer,
                      npc_service_id, npc_prefix, spoke_link, spoke_game_id, edits, directory, hub,
                      groups, reactions, friend_graph, seq);
  } else {
    HandleSendMessage(req, session, state, store, tracker, acks, router, hub_peer,
                      npc_service_id, npc_prefix, spoke_link, spoke_game_id,
                      seq + (prefs == nullptr ? int64_t{0} : int64_t{0}));
  }
}

class EnhancedSessionTest : public ::testing::Test {
 protected:
  void SetUp() override {
    // The scripted fake MySQL is target-global state; a test that fails a
    // prefix (the async-store callback vector) must not leak it forward.
    chirp_test::fake_mysql::Reset();
    state_ = std::make_shared<DistributedChatState>();
    state_->instance_id = "enh-test";

    // A dead Redis port keeps the store deterministic: history/offline
    // writes fail over to the in-memory fallback instead of a shared
    // server, and the io_context is never run so the posted MySQL writes
    // never reach the fake driver either.
    store_config_.redis_port = 1;
    store_config_.mysql_pool_size = 1;
    store_ = std::make_shared<HybridMessageStore>(io_, store_config_);
    tracker_ = std::make_shared<MessageDeliveryTracker>(io_, store_);
    router_ = std::make_shared<chirp::network::MessageRouter>(io_, "127.0.0.1", 1);
    // The very recall runtime production uses (MakeEnhancedRecallRuntime in
    // main_enhanced.cc, driven directly by the test via #include): default
    // window 2 minutes, recallable channels private+guild.
    recall_ = MakeEnhancedRecallRuntime(state_, store_, edit_config_);
  }

  // Scaffold private send through the real send path; returns the response
  // code, and message_id (optional) receives the server-minted id. store/edits
  // Overrides the default wiring: recall end-to-end cases swap in the variant
  // backed by a live history layer.
  chirp::common::ErrorCode SendPrivate(const std::shared_ptr<MockSession>& sender_session,
                                       const std::string& sender, const std::string& receiver,
                                       const std::string& content, std::string* message_id,
                                       const std::shared_ptr<HybridMessageStore>& store_override =
                                           nullptr,
                                       chirp::chat::MessageEditHandlers* edits_override = nullptr) {
    chirp::chat::SendMessageRequest req;
    req.set_sender_id(sender);
    req.set_receiver_id(receiver);
    req.set_channel_type(chirp::chat::PRIVATE);
    req.set_content(content);
    InvokeSendMessage(req, sender_session, state_, store_override ? store_override : store_, tracker_, /*acks=*/nullptr,
                      &delivery_prefs_, router_, /*hub_peer=*/nullptr, /*npc_service_id=*/"",
                      /*npc_prefix=*/"npc:", /*spoke_link=*/nullptr, /*spoke_game_id=*/"",
                      edits_override ? edits_override : recall_.handlers.get(),
                      /*directory=*/nullptr, /*hub=*/nullptr, /*groups=*/nullptr,
                      /*reactions=*/nullptr, &friend_graph_, /*seq=*/1);
    // Multiple sends in one session accumulate history frames, so this only
    // asserts "there was a response" and takes the latest frame.
    const auto resps = FramesOf(*sender_session, chirp::gateway::SEND_MESSAGE_RESP);
    EXPECT_FALSE(resps.empty());
    if (resps.empty()) {
      return chirp::common::SERVER_UNAVAILABLE;
    }
    chirp::chat::SendMessageResponse resp;
    if (!resp.ParseFromString(resps.back().body())) {
      return chirp::common::INVALID_PARAM;
    }
    if (message_id != nullptr) {
      *message_id = resp.message_id();
    }
    return resp.code();
  }

  // DELETE_MESSAGE dispatch body through the production wiring; returns the
  // response the requester got.
  chirp::chat::DeleteMessageResponse Recall(const std::shared_ptr<MockSession>& session,
                                            const std::string& message_id,
                                            const std::string& user_id,
                                            bool hard_delete = false,
                                            chirp::chat::MessageEditHandlers* edits_override =
                                                nullptr) {
    chirp::chat::DeleteMessageRequest req;
    req.set_message_id(message_id);
    req.set_user_id(user_id);
    req.set_is_hard_delete(hard_delete);
    HandleDeleteMessage(req, session, state_,
                        edits_override ? *edits_override : *recall_.handlers, /*seq=*/9);
    const auto resps = FramesOf(*session, chirp::gateway::DELETE_MESSAGE_RESP);
    chirp::chat::DeleteMessageResponse resp;
    // Sentinel code: no response / unparseable both surface as
    // SERVER_UNAVAILABLE, so the caller's specific code assertion fails
    // immediately and "no reply" is never misread as OK.
    if (resps.empty() || !resp.ParseFromString(resps.back().body())) {
      resp.set_code(chirp::common::SERVER_UNAVAILABLE);
    }
    return resp;
  }

  // Tombstone/history assertions for recall end-to-end need a live history
  // layer: the main fixture's Redis port is dead, and HybridMessageStore has
  // an in-memory fallback only for the offline queue, not the history layer.
  // These cases bring their own InMemoryRedis + store + recall runtime (still
  // the production MakeEnhancedRecallRuntime, merely bound to a store with a
  // live history layer). Built on the caller's stack via out-params so the
  // FakeRedisServer handler reference never dangles across a move of the
  // return value.
  struct LiveHistoryRecall {
    chirp_test::InMemoryRedis redis;
    std::unique_ptr<chirp_test::FakeRedisServer> fake;
    std::shared_ptr<HybridMessageStore> store;
    EnhancedRecallRuntime recall;
  };

  void StartLiveHistory(LiveHistoryRecall& lh) {
    lh.fake = std::make_unique<chirp_test::FakeRedisServer>(
        [&lh](const std::vector<std::string>& args) { return lh.redis.Handle(args); });
    MessageStoreConfig cfg = store_config_;
    cfg.redis_port = lh.fake->port();
    lh.store = std::make_shared<HybridMessageStore>(io_, cfg);
    lh.recall = MakeEnhancedRecallRuntime(state_, lh.store, edit_config_);
  }

  // Scaffold LOGIN_REQ: token doubles as the user id (the verifier stays
  // disabled - nullptr - exactly like a build without --token_secret).
  void Login(const std::shared_ptr<MockSession>& session, const std::string& token,
             const std::string& device_id, int64_t seq, const std::string& platform = "web",
             int32_t level = 0) {
    chirp::auth::LoginRequest req;
    req.set_token(token);
    req.set_device_id(device_id);
    req.set_platform(platform);
    req.set_level(level);
    InvokeLogin(req, session, state_, store_, router_, nullptr, nullptr, &delivery_prefs_, seq);
  }

  // Sends a fully-formed request through the production send path; returns
  // the newest SEND_MESSAGE_RESP code (sentinel SERVER_UNAVAILABLE when no
  // parseable frame came back, so "never answered" cannot read as OK).
  chirp::common::ErrorCode SendReq(
      const chirp::chat::SendMessageRequest& req,
      const std::shared_ptr<MockSession>& sender_session,
      const std::shared_ptr<HybridMessageStore>& store_override = nullptr,
      chirp::chat::MessageEditHandlers* edits_override = nullptr,
      chirp::network::ServerGatewayPeer* hub_peer = nullptr,
      const std::string& npc_service_id = "",
      chirp::network::ChatPeerLink* spoke_link = nullptr,
      const std::string& spoke_game_id = "",
      chirp::chat::PlayerDirectory* directory = nullptr,
      chirp::network::ChatPeerHub* hub = nullptr,
      std::string* message_id = nullptr) {
    InvokeSendMessage(req, sender_session, state_, store_override ? store_override : store_,
                      tracker_, /*acks=*/nullptr, &delivery_prefs_, router_, hub_peer,
                      npc_service_id, /*npc_prefix=*/"npc:", spoke_link, spoke_game_id,
                      edits_override, directory, hub, /*groups=*/nullptr,
                      /*reactions=*/nullptr, &friend_graph_, /*seq=*/1);
    const auto resps = FramesOf(*sender_session, chirp::gateway::SEND_MESSAGE_RESP);
    chirp::chat::SendMessageResponse resp;
    if (resps.empty() || !resp.ParseFromString(resps.back().body())) {
      return chirp::common::SERVER_UNAVAILABLE;
    }
    if (message_id != nullptr) {
      *message_id = resp.message_id();
    }
    return resp.code();
  }

  // LOGIN_REQ with the full custom surface (verifier / acks / router), for
  // the paths the scaffold helper cannot reach.
  void LoginReq(const chirp::auth::LoginRequest& req,
                const std::shared_ptr<MockSession>& session,
                const std::shared_ptr<chirp::network::MessageRouter>& router_override = nullptr,
                const chirp::common::LoginTokenVerifier* verifier = nullptr,
                chirp::chat::DeliveryAckManager* acks = nullptr) {
    InvokeLogin(req, session, state_, store_, router_override ? router_override : router_,
                verifier, acks, &delivery_prefs_, /*seq=*/1);
  }

  asio::io_context io_;
  MessageStoreConfig store_config_;
  std::shared_ptr<DistributedChatState> state_;
  std::shared_ptr<HybridMessageStore> store_;
  std::shared_ptr<MessageDeliveryTracker> tracker_;
  std::shared_ptr<chirp::network::MessageRouter> router_;
  // The Invoke* wrappers always thread this through; the committed handler
  // form drops it (the in-flight one dereferences it per delivery, with no
  // null guard), so hand them a real, empty instance either way.
  chirp::chat::DeliveryPrefs delivery_prefs_;
  // Anti-harassment friend check: an empty Redis stub (AreFriends always
  // false); DM-restriction cases only verify rejection semantics via the
  // delivery_prefs_ toggle, and the friend half is covered by the basic
  // variant with real snapshots.
  chirp::chat::FriendGraph friend_graph_{nullptr};
  // Recall wiring: the default EditConfig (2-minute window, private+guild
  // recallable).
  chirp::chat::EditConfig edit_config_;
  EnhancedRecallRuntime recall_;
};

// --- DistributedChatState over the shared SessionRegistry -----------------

TEST_F(EnhancedSessionTest, AddSessionSamePlatformReturnsPreviousSession) {
  auto first = std::make_shared<MockSession>();
  auto second = std::make_shared<MockSession>();

  EXPECT_EQ(state_->AddSession("alice", "phone", "s1", first, "web"), nullptr);
  auto kicked = state_->AddSession("alice", "tablet", "s2", second, "web");

  // Multi-device presence (P0): a new login takes over the same (user,
  // platform) slot and the old session is handed back to the caller to kick
  // (KICK_NOTIFY) -- never silently overwritten into an orphan. A same
  // device_id reconnect follows this path too (same platform -> same slot,
  // idempotent rebinding).
  ASSERT_TRUE(kicked);
  EXPECT_EQ(kicked, first);
  EXPECT_EQ(state_->GetUserId(second), "alice");
  // The displaced session keeps its identity until its (late) disconnect
  // arrives; the registry only moves the platform slot.
  EXPECT_EQ(state_->GetUserId(first), "alice");
}

TEST_F(EnhancedSessionTest, AddSessionOtherPlatformCoexists) {
  auto web = std::make_shared<MockSession>();
  auto phone = std::make_shared<MockSession>();

  EXPECT_EQ(state_->AddSession("alice", "tab-1", "s1", web, "web"), nullptr);
  EXPECT_EQ(state_->AddSession("alice", "p1", "s2", phone, "ios"), nullptr);

  EXPECT_EQ(state_->GetUserId(web), "alice");
  EXPECT_EQ(state_->GetUserId(phone), "alice");
  EXPECT_EQ(HealthyLocalSessions(state_, "alice").size(), 2u);
}

TEST_F(EnhancedSessionTest, AddSessionEmptyDeviceSharesDefaultSlot) {
  auto legacy_a = std::make_shared<MockSession>();
  auto legacy_b = std::make_shared<MockSession>();

  EXPECT_EQ(state_->AddSession("alice", "", "s1", legacy_a, ""), nullptr);
  // Legacy clients that never send a platform all map onto the "default"
  // slot and keep the historical one-session-per-user kick behavior.
  auto kicked = state_->AddSession("alice", "", "s2", legacy_b, "");
  ASSERT_TRUE(kicked);
  EXPECT_EQ(kicked, legacy_a);
  EXPECT_EQ(HealthyLocalSessions(state_, "alice").size(), 1u);
}

TEST_F(EnhancedSessionTest, StaleDisconnectKeepsNewerSession) {
  auto old_session = std::make_shared<MockSession>();
  auto new_session = std::make_shared<MockSession>();

  // Re-login takes over the (user, device) slot first; the old connection's
  // disconnect only arrives afterwards (e.g. its late FIN). The stale
  // disconnect must not unregister the session that now owns the slot.
  EXPECT_EQ(state_->AddSession("carol", "p1", "s1", old_session, "ios"), nullptr);
  ASSERT_TRUE(state_->AddSession("carol", "p2", "s2", new_session, "ios"));
  state_->RemoveSession(old_session);

  EXPECT_EQ(state_->GetUserId(old_session), "");
  EXPECT_EQ(state_->GetUserId(new_session), "carol");
  auto healthy = HealthyLocalSessions(state_, "carol");
  ASSERT_EQ(healthy.size(), 1u);
  EXPECT_EQ(healthy[0], new_session);
}

TEST_F(EnhancedSessionTest, RemoveSessionOnlyClearsOwnPlatformSlot) {
  auto web = std::make_shared<MockSession>();
  auto phone = std::make_shared<MockSession>();
  state_->AddSession("alice", "tab-1", "s1", web, "web");
  state_->AddSession("alice", "p1", "s2", phone, "ios");

  state_->RemoveSession(phone);

  EXPECT_EQ(state_->GetUserId(phone), "");
  EXPECT_EQ(state_->GetUserId(web), "alice");
  auto healthy = HealthyLocalSessions(state_, "alice");
  ASSERT_EQ(healthy.size(), 1u);
  EXPECT_EQ(healthy[0], web);

  // Removing an unknown session is a no-op.
  state_->RemoveSession(nullptr);
  EXPECT_EQ(state_->GetUserId(web), "alice");
}

TEST_F(EnhancedSessionTest, HealthyLocalSessionsSkipsHalfClosed) {
  auto live = std::make_shared<MockSession>();
  auto half = std::make_shared<MockSession>();
  half->half_closed = true;
  state_->AddSession("alice", "tab-1", "s1", live, "web");
  state_->AddSession("alice", "p1", "s2", half, "ios");

  auto healthy = HealthyLocalSessions(state_, "alice");
  ASSERT_EQ(healthy.size(), 1u);
  EXPECT_EQ(healthy[0], live);

  EXPECT_TRUE(HealthyLocalSessions(state_, "nobody").empty());
}

// --- HandleLogin: kick contract on top of the registry --------------------

TEST_F(EnhancedSessionTest, LoginSamePlatformKicksPreviousSession) {
  auto first = std::make_shared<MockSession>();
  auto second = std::make_shared<MockSession>();

  Login(first, "alice", "tab-1", 1, "web");
  auto first_logins = FramesOf(*first, chirp::gateway::LOGIN_RESP);
  ASSERT_EQ(first_logins.size(), 1u);
  {
    chirp::auth::LoginResponse resp;
    ASSERT_TRUE(resp.ParseFromString(first_logins[0].body()));
    EXPECT_EQ(resp.code(), chirp::common::OK);
    EXPECT_EQ(resp.user_id(), "alice");
    // First login: no other endpoints online, the initial list is empty.
    EXPECT_EQ(resp.online_devices_size(), 0);
  }

  Login(second, "alice", "tab-2", 2, "web");

  // The new session logs in with the kick flags set...
  auto second_logins = FramesOf(*second, chirp::gateway::LOGIN_RESP);
  ASSERT_EQ(second_logins.size(), 1u);
  chirp::auth::LoginResponse resp;
  ASSERT_TRUE(resp.ParseFromString(second_logins[0].body()));
  EXPECT_EQ(resp.code(), chirp::common::OK);
  EXPECT_TRUE(resp.kick_previous());
  EXPECT_EQ(resp.kick().reason(), "logged in on another web");

  // ...and the displaced connection is told instead of silently orphaned.
  auto kicks = FramesOf(*first, chirp::gateway::KICK_NOTIFY);
  ASSERT_EQ(kicks.size(), 1u);
  chirp::auth::KickNotify kick;
  ASSERT_TRUE(kick.ParseFromString(kicks[0].body()));
  EXPECT_EQ(kick.reason(), "logged in on another web");
  EXPECT_TRUE(first->close_after_send);

  // The platform slot now belongs to the new session only.
  auto healthy = HealthyLocalSessions(state_, "alice");
  ASSERT_EQ(healthy.size(), 1u);
  EXPECT_EQ(healthy[0], second);
}

TEST_F(EnhancedSessionTest, LoginOtherPlatformKeepsBothSessionsAndAnnounces) {
  auto web = std::make_shared<MockSession>();
  auto phone = std::make_shared<MockSession>();

  Login(web, "alice", "tab-1", 1, "web");
  Login(phone, "alice", "p1", 2, "ios");

  // Cross-platform coexistence: nobody kicks anybody.
  EXPECT_EQ(FramesOf(*web, chirp::gateway::KICK_NOTIFY).size(), 0u);
  EXPECT_EQ(FramesOf(*phone, chirp::gateway::KICK_NOTIFY).size(), 0u);

  EXPECT_EQ(state_->GetUserId(web), "alice");
  EXPECT_EQ(state_->GetUserId(phone), "alice");
  EXPECT_EQ(HealthyLocalSessions(state_, "alice").size(), 2u);

  // The earlier web endpoint only receives the ios online event (multi-device
  // list change, styled after KICK_NOTIFY).
  auto announces = FramesOf(*web, chirp::gateway::DEVICES_PRESENCE_NOTIFY);
  ASSERT_EQ(announces.size(), 1u);
  chirp::auth::DevicesPresenceNotify notify;
  ASSERT_TRUE(notify.ParseFromString(announces[0].body()));
  ASSERT_EQ(notify.devices_size(), 1);
  EXPECT_EQ(notify.devices(0).platform(), "ios");
  EXPECT_EQ(notify.devices(0).device_id(), "p1");
  EXPECT_TRUE(notify.devices(0).online());
  EXPECT_GT(notify.devices(0).ts(), 0);

  // The later ios endpoint gets the initial list of other online endpoints in
  // its login response (excluding itself).
  auto phone_logins = FramesOf(*phone, chirp::gateway::LOGIN_RESP);
  ASSERT_EQ(phone_logins.size(), 1u);
  chirp::auth::LoginResponse resp;
  ASSERT_TRUE(resp.ParseFromString(phone_logins[0].body()));
  ASSERT_EQ(resp.online_devices_size(), 1);
  EXPECT_EQ(resp.online_devices(0).platform(), "web");
  EXPECT_EQ(resp.online_devices(0).device_id(), "tab-1");
  EXPECT_TRUE(resp.online_devices(0).online());
}

// --- Multi-device presence: list changes on disconnect (slots created by login are released via RemoveSession) ---

TEST_F(EnhancedSessionTest, DisconnectAnnouncesOfflineToRemainingDevices) {
  auto web = std::make_shared<MockSession>();
  auto phone = std::make_shared<MockSession>();
  Login(web, "alice", "tab-1", 1, "web");
  Login(phone, "alice", "p1", 2, "ios");
  // FramesOf is a cumulative snapshot: record the list-change count web has
  // already received, then watch only the delta.
  const size_t announces_before = FramesOf(*web, chirp::gateway::DEVICES_PRESENCE_NOTIFY).size();

  state_->RemoveSession(phone);

  // Remaining endpoints receive the ios offline event; the disconnecting
  // session itself does not need to (and must not) receive one.
  auto announces = FramesOf(*web, chirp::gateway::DEVICES_PRESENCE_NOTIFY);
  ASSERT_EQ(announces.size(), announces_before + 1u);
  chirp::auth::DevicesPresenceNotify notify;
  ASSERT_TRUE(notify.ParseFromString(announces.back().body()));
  ASSERT_EQ(notify.devices_size(), 1);
  EXPECT_EQ(notify.devices(0).platform(), "ios");
  EXPECT_EQ(notify.devices(0).device_id(), "p1");
  EXPECT_FALSE(notify.devices(0).online());
  EXPECT_EQ(FramesOf(*phone, chirp::gateway::DEVICES_PRESENCE_NOTIFY).size(), 0u);

  // A kicked old session does not broadcast on disconnect (it never won the
  // slot): web goes offline then logs back in, and the stale disconnect of the
  // old connection must not produce a fake ios->offline event. web2's login
  // itself makes phone receive a web online event (legitimate), so watch only
  // the delta here as well.
  auto web2 = std::make_shared<MockSession>();
  Login(web2, "alice", "tab-2", 3, "web");
  const size_t phone_before = FramesOf(*phone, chirp::gateway::DEVICES_PRESENCE_NOTIFY).size();
  state_->RemoveSession(web);                                  // stale disconnect
  EXPECT_EQ(FramesOf(*phone, chirp::gateway::DEVICES_PRESENCE_NOTIFY).size(), phone_before);
}

// --- Local delivery fans out to every healthy device ----------------------

TEST_F(EnhancedSessionTest, PrivateSendFansOutToEveryDevice) {
  auto phone = std::make_shared<MockSession>();
  auto tablet = std::make_shared<MockSession>();
  auto sender = std::make_shared<MockSession>();
  state_->AddSession("bob", "p1", "s1", phone, "ios");
  state_->AddSession("bob", "p2", "s2", tablet, "android");

  chirp::chat::SendMessageRequest req;
  req.set_sender_id("alice");
  req.set_receiver_id("bob");
  req.set_channel_type(chirp::chat::PRIVATE);
  req.set_content("hi bob");
  InvokeSendMessage(req, sender, state_, store_, tracker_, /*acks=*/nullptr, &delivery_prefs_,
                    router_, /*hub_peer=*/nullptr, /*npc_service_id=*/"", /*npc_prefix=*/"npc:",
                    /*spoke_link=*/nullptr, /*spoke_game_id=*/"", recall_.handlers.get(),
                    /*directory=*/nullptr, /*hub=*/nullptr, /*groups=*/nullptr,
                    /*reactions=*/nullptr, &friend_graph_, /*seq=*/3);

  auto resps = FramesOf(*sender, chirp::gateway::SEND_MESSAGE_RESP);
  ASSERT_EQ(resps.size(), 1u);
  chirp::chat::SendMessageResponse resp;
  ASSERT_TRUE(resp.ParseFromString(resps[0].body()));
  EXPECT_EQ(resp.code(), chirp::common::OK);
  EXPECT_FALSE(resp.message_id().empty());

  // One copy per device - not one arbitrary slot.
  for (const auto& device : {phone, tablet}) {
    auto notifies = FramesOf(*device, chirp::gateway::CHAT_MESSAGE_NOTIFY);
    ASSERT_EQ(notifies.size(), 1u);
    chirp::chat::ChatMessage msg;
    ASSERT_TRUE(msg.ParseFromString(notifies[0].body()));
    EXPECT_EQ(msg.content(), "hi bob");
    EXPECT_EQ(msg.sender_id(), "alice");
    EXPECT_EQ(msg.receiver_id(), "bob");
    EXPECT_EQ(msg.channel_id(), "alice|bob");
  }
}

TEST_F(EnhancedSessionTest, PrivateSendQueuesOfflineWhenEveryDeviceHalfClosed) {
  auto bob = std::make_shared<MockSession>();
  auto sender = std::make_shared<MockSession>();
  bob->half_closed = true;
  state_->AddSession("bob", "p1", "s1", bob, "ios");

  chirp::chat::SendMessageRequest req;
  req.set_sender_id("alice");
  req.set_receiver_id("bob");
  req.set_channel_type(chirp::chat::PRIVATE);
  req.set_content("hi bob");
  InvokeSendMessage(req, sender, state_, store_, tracker_, /*acks=*/nullptr, &delivery_prefs_,
                    router_, /*hub_peer=*/nullptr, /*npc_service_id=*/"", /*npc_prefix=*/"npc:",
                    /*spoke_link=*/nullptr, /*spoke_game_id=*/"", recall_.handlers.get(),
                    /*directory=*/nullptr, /*hub=*/nullptr, /*groups=*/nullptr,
                    /*reactions=*/nullptr, &friend_graph_, /*seq=*/4);

  // A half-closed connection counts as offline: nothing is written to it.
  EXPECT_TRUE(bob->sent.empty());

  auto offline = store_->PopOfflineMessages("bob", chirp::chat::kDefaultOfflineSlot);
  ASSERT_EQ(offline.size(), 1u);
  EXPECT_EQ(offline[0].content, "hi bob");
}

// --- Ack hold: any ack-capable device is enough ---------------------------

TEST_F(EnhancedSessionTest, TrackAckIfCapableHoldsWhenAnyDeviceIsCapable) {
  DeliveryAckManager::Config cfg;
  cfg.timeout_ms = 10000;
  DeliveryAckManager acks(io_, cfg, nullptr, nullptr);

  auto legacy = std::make_shared<MockSession>();
  auto modern = std::make_shared<MockSession>();

  EXPECT_FALSE(TrackAckIfCapable(&acks, {legacy}, "m1", "", "bob",
                                 chirp::chat::kDefaultOfflineSlot, "payload-1"));
  EXPECT_EQ(acks.pending_count(), 0u);

  acks.MarkCapable(modern);
  EXPECT_TRUE(TrackAckIfCapable(&acks, {legacy, modern}, "m2", "", "bob",
                                  chirp::chat::kDefaultOfflineSlot, "payload-2"));
  EXPECT_EQ(acks.pending_count(), 1u);
}

// --- Recall (DELETE_MESSAGE, game_chat_features P0): enhanced variant end-to-end ---

TEST_F(EnhancedSessionTest, RecallNotifiesEveryDeviceAndErasesHistory) {
  LiveHistoryRecall live;
  StartLiveHistory(live);

  auto alice = std::make_shared<MockSession>();
  auto bob_phone = std::make_shared<MockSession>();
  auto bob_tablet = std::make_shared<MockSession>();
  Login(alice, "alice", "a1", 1);
  // Bob's two device sessions must differ in platform to coexist
  // (multi-device: same type kicks same type).
  Login(bob_phone, "bob", "p1", 2, "ios");
  Login(bob_tablet, "bob", "p2", 3, "android");

  std::string mid;
  EXPECT_EQ(SendPrivate(alice, "alice", "bob", "recall me", &mid, live.store,
                        live.recall.handlers.get()),
            chirp::common::OK);
  EXPECT_FALSE(mid.empty());

  const chirp::chat::DeleteMessageResponse resp =
      Recall(alice, mid, "alice", /*hard_delete=*/false, live.recall.handlers.get());
  EXPECT_EQ(resp.code(), chirp::common::OK);
  EXPECT_FALSE(resp.was_permanently_deleted());

  // The recall broadcast reaches each of bob's device sessions (multi-device
  // coexistence semantics).
  for (const auto& device : {bob_phone, bob_tablet}) {
    const auto notifies = FramesOf(*device, chirp::gateway::MESSAGE_DELETED_NOTIFY);
    ASSERT_EQ(notifies.size(), 1u);
    chirp::chat::MessageDeletedNotify notify;
    ASSERT_TRUE(notify.ParseFromString(notifies[0].body()));
    EXPECT_EQ(notify.message_id(), mid);
    EXPECT_EQ(notify.channel_id(), "alice|bob");
    EXPECT_FALSE(notify.is_hard_delete());
    EXPECT_EQ(notify.deleted_by(), "alice");
  }

  // History keeps only the tombstone: is_recalled set, body wiped.
  const auto page = live.store->GetHistory("alice|bob", 0, 0, 10);
  ASSERT_EQ(page.size(), 1u);
  EXPECT_EQ(page[0].message_id, mid);
  EXPECT_TRUE(page[0].is_recalled);
  EXPECT_TRUE(page[0].content.empty());
}

TEST_F(EnhancedSessionTest, RecallPurgesOfflineCopyOfAbsentReceiver) {
  LiveHistoryRecall live;
  StartLiveHistory(live);

  auto alice = std::make_shared<MockSession>();
  Login(alice, "alice", "a1", 1);
  // Bob never logs in: the message enters the offline queue, he receives no
  // notify on recall, and the copy must be purged -- otherwise the next login
  // would replay the original text.
  std::string mid;
  EXPECT_EQ(SendPrivate(alice, "alice", "bob", "offline secret", &mid, live.store,
                        live.recall.handlers.get()),
            chirp::common::OK);
  ASSERT_EQ(live.store->GetOfflineMessages("bob", chirp::chat::kDefaultOfflineSlot).size(), 1u);

  const chirp::chat::DeleteMessageResponse resp =
      Recall(alice, mid, "alice", /*hard_delete=*/false, live.recall.handlers.get());
  EXPECT_EQ(resp.code(), chirp::common::OK);
  EXPECT_TRUE(live.store->GetOfflineMessages("bob", chirp::chat::kDefaultOfflineSlot).empty());

  const auto page = live.store->GetHistory("alice|bob", 0, 0, 10);
  ASSERT_EQ(page.size(), 1u);
  EXPECT_TRUE(page[0].is_recalled);
  EXPECT_TRUE(page[0].content.empty());
}

TEST_F(EnhancedSessionTest, RecallRejectsNonSenderUnknownWorldChannelAndHardDelete) {
  LiveHistoryRecall live;
  StartLiveHistory(live);

  auto alice = std::make_shared<MockSession>();
  auto bob = std::make_shared<MockSession>();
  Login(alice, "alice", "a1", 1);
  Login(bob, "bob", "p1", 2);

  std::string mid;
  ASSERT_EQ(SendPrivate(alice, "alice", "bob", "mine", &mid, live.store,
                        live.recall.handlers.get()),
            chirp::common::OK);

  // Not the sender: AUTH_FAILED (moderators belong on the governance path;
  // there are no moderators here).
  EXPECT_EQ(Recall(bob, mid, "bob", /*hard_delete=*/false, live.recall.handlers.get())
                .code(),
            chirp::common::AUTH_FAILED);

  // Unknown message (not in the ledger): USER_NOT_FOUND.
  EXPECT_EQ(
      Recall(alice, "no-such-message", "alice", /*hard_delete=*/false,
             live.recall.handlers.get())
          .code(),
      chirp::common::USER_NOT_FOUND);

  // The world channel is not in the default recallable list (private,guild):
  // INVALID_PARAM.
  chirp::chat::SendMessageRequest world_req;
  world_req.set_sender_id("alice");
  world_req.set_channel_type(chirp::chat::WORLD);
  world_req.set_channel_id("world");
  world_req.set_content("world hello");
  InvokeSendMessage(world_req, alice, state_, live.store, tracker_, /*acks=*/nullptr,
                    &delivery_prefs_, router_, /*hub_peer=*/nullptr, /*npc_service_id=*/"",
                    /*npc_prefix=*/"npc:", /*spoke_link=*/nullptr, /*spoke_game_id=*/"",
                    live.recall.handlers.get(), /*directory=*/nullptr, /*hub=*/nullptr,
                    /*groups=*/nullptr, /*reactions=*/nullptr, &friend_graph_, /*seq=*/2);
  std::string world_mid;
  {
    const auto resps = FramesOf(*alice, chirp::gateway::SEND_MESSAGE_RESP);
    ASSERT_GE(resps.size(), 2u);
    chirp::chat::SendMessageResponse resp;
    ASSERT_TRUE(resp.ParseFromString(resps.back().body()));
    ASSERT_EQ(resp.code(), chirp::common::OK);
    world_mid = resp.message_id();
  }
  EXPECT_EQ(
      Recall(alice, world_mid, "alice", /*hard_delete=*/false, live.recall.handlers.get())
          .code(),
      chirp::common::INVALID_PARAM);

  // is_hard_delete is the moderator governance path; enhanced has no role
  // system and is never a moderator -> fail-closed.
  std::string mid2;
  ASSERT_EQ(SendPrivate(alice, "alice", "bob", "hard target", &mid2, live.store,
                        live.recall.handlers.get()),
            chirp::common::OK);
  EXPECT_EQ(
      Recall(alice, mid2, "alice", /*hard_delete=*/true, live.recall.handlers.get()).code(),
      chirp::common::AUTH_FAILED);
  // A rejected hard delete leaves history untouched.
  const auto page = live.store->GetHistory("alice|bob", 0, 0, 10);
  EXPECT_EQ(page.size(), 2u);
}

TEST_F(EnhancedSessionTest, DispatchRoutesDeleteMessageAndRejectsGarbage) {
  chirp::chat::runtime::DistributedDispatchHandlers handlers;
  int calls = 0;
  std::string seen_id;
  handlers.on_delete_message = [&](const std::shared_ptr<chirp::network::Session>&,
                                   const chirp::chat::DeleteMessageRequest& req, int64_t seq) {
    ++calls;
    seen_id = req.message_id();
    EXPECT_EQ(seq, 7);
  };

  auto session = std::make_shared<MockSession>();
  chirp::chat::DeleteMessageRequest req;
  req.set_message_id("m-1");
  req.set_user_id("alice");
  chirp::gateway::Packet pkt;
  pkt.set_msg_id(chirp::gateway::DELETE_MESSAGE_REQ);
  pkt.set_sequence(7);
  pkt.set_body(req.SerializeAsString());
  chirp::chat::runtime::DispatchDistributedPacket(session, pkt, handlers);
  EXPECT_EQ(calls, 1);
  EXPECT_EQ(seen_id, "m-1");

  // Unparseable body: never reaches the handler, but must still return
  // INVALID_PARAM (a recall request must never hang).
  pkt.set_body(std::string("\xde\xad\xbe\xef", 4));
  chirp::chat::runtime::DispatchDistributedPacket(session, pkt, handlers);
  EXPECT_EQ(calls, 1);
  const auto resps = FramesOf(*session, chirp::gateway::DELETE_MESSAGE_RESP);
  ASSERT_EQ(resps.size(), 1u);
  chirp::chat::DeleteMessageResponse resp;
  ASSERT_TRUE(resp.ParseFromString(resps[0].body()));
  EXPECT_EQ(resp.code(), chirp::common::INVALID_PARAM);

  // No handler attached (e.g. old process / new client) likewise does not
  // crash and simply returns INVALID_PARAM.
  chirp::chat::runtime::DistributedDispatchHandlers bare;
  chirp::chat::runtime::DispatchDistributedPacket(session, pkt, bare);
  EXPECT_EQ(FramesOf(*session, chirp::gateway::DELETE_MESSAGE_RESP).size(), 2u);
}

// --- Send-side code boundaries: empty receiver / dangling reply (protocol-surface validation arms) ---

TEST_F(EnhancedSessionTest, PrivateSendRejectsEmptyReceiverAndDanglingReply) {
  LiveHistoryRecall live;
  StartLiveHistory(live);
  auto alice = std::make_shared<MockSession>();

  chirp::chat::SendMessageRequest req;
  req.set_sender_id("alice");
  req.set_channel_type(chirp::chat::PRIVATE);
  req.set_content("to nobody");
  // Private chat missing receiver: INVALID_PARAM, message not stored.
  EXPECT_EQ(SendReq(req, alice, live.store, live.recall.handlers.get()),
            chirp::common::INVALID_PARAM);

  // Dangling reply: reply_to not in the same session (missing from both the
  // hot and cold layers) -> INVALID_PARAM.
  req.set_receiver_id("bob");
  req.set_reply_to_message_id("no-such-message");
  EXPECT_EQ(SendReq(req, alice, live.store, live.recall.handlers.get()),
            chirp::common::INVALID_PARAM);
  EXPECT_TRUE(live.store->GetHistory("alice|bob", 0, 0, 10).empty());

  // Reply to an existing message: allowed (the pass arm of reply validation).
  std::string first_id;
  ASSERT_EQ(SendPrivate(alice, "alice", "bob", "first", &first_id, live.store,
                        live.recall.handlers.get()),
            chirp::common::OK);
  req.set_content("second");
  req.set_reply_to_message_id(first_id);
  EXPECT_EQ(SendReq(req, alice, live.store, live.recall.handlers.get()), chirp::common::OK);
}

// --- Coord links (COORD_LINK, game_chat_features P1): enhanced variant end-to-end ---
// The enhanced send path rebuilds ChatMessage field by field (for replay and
// history read-back); metadata exists only at the proto layer, so a missed
// copy in a rebuild arm means a lost coordinate. Production dispatch pins all
// three arms here.

TEST_F(EnhancedSessionTest, CoordLinkCarriesMetadataThroughNotifyHistoryAndRefill) {
  LiveHistoryRecall live;
  StartLiveHistory(live);
  auto alice = std::make_shared<MockSession>();
  auto bob = std::make_shared<MockSession>();
  Login(bob, "bob", "b1", 2);

  auto CoordOf = [](const std::string& bytes) {
    chirp::chat::CoordMetadata c;
    EXPECT_TRUE(c.ParseFromString(bytes));
    return c;
  };

  chirp::chat::CoordMetadata coord;
  coord.set_map_id("field-7");
  coord.set_x(120);
  coord.set_y(88);
  coord.set_z(3);
  coord.set_label("BOSS 刷新点");

  chirp::chat::SendMessageRequest req;
  req.set_sender_id("alice");
  req.set_receiver_id("bob");
  req.set_channel_type(chirp::chat::PRIVATE);
  req.set_content("BOSS 刷新点");
  req.set_msg_type(chirp::chat::COORD_LINK);
  req.set_metadata(coord.SerializeAsString());

  std::string mid;
  ASSERT_EQ(SendReq(req, alice, live.store, live.recall.handlers.get(), nullptr, "",
                    nullptr, "", nullptr, nullptr, &mid),
            chirp::common::OK);
  ASSERT_FALSE(mid.empty());

  // Online delivery arm: the notify frame carries msg_type and the coordinate
  // bytes.
  const auto notifies = FramesOf(*bob, chirp::gateway::CHAT_MESSAGE_NOTIFY);
  ASSERT_EQ(notifies.size(), 1u);
  chirp::chat::ChatMessage notify;
  ASSERT_TRUE(notify.ParseFromString(notifies[0].body()));
  EXPECT_EQ(notify.msg_type(), chirp::chat::COORD_LINK);
  const auto live_coord = CoordOf(notify.metadata());
  EXPECT_EQ(live_coord.map_id(), "field-7");
  EXPECT_EQ(live_coord.x(), 120);
  EXPECT_EQ(live_coord.y(), 88);
  EXPECT_EQ(live_coord.z(), 3);
  EXPECT_EQ(live_coord.label(), "BOSS 刷新点");

  // History read-back arm: HandleGetHistory rebuilds field by field; the
  // coordinate must survive.
  auto retriever = std::make_shared<chirp::chat::PaginatedHistoryRetriever>(live.store);
  chirp::chat::GetHistoryRequest history_req;
  history_req.set_channel_id("alice|bob");
  history_req.set_channel_type(chirp::chat::PRIVATE);
  history_req.set_user_id("alice");  // history reads are identity-checked
  history_req.set_limit(10);
  HandleGetHistory(history_req, alice, retriever, /*supports_gzip=*/false, /*seq=*/5, "alice");
  const auto resps = FramesOf(*alice, chirp::gateway::GET_HISTORY_RESP);
  ASSERT_EQ(resps.size(), 1u);
  chirp::chat::GetHistoryResponse history_resp;
  ASSERT_TRUE(history_resp.ParseFromString(resps[0].body()));
  ASSERT_EQ(history_resp.messages_size(), 1);
  EXPECT_EQ(history_resp.messages(0).msg_type(), chirp::chat::COORD_LINK);
  const auto hist_coord = CoordOf(history_resp.messages(0).metadata());
  EXPECT_EQ(hist_coord.map_id(), "field-7");
  EXPECT_EQ(hist_coord.x(), 120);

  // Offline replay arm: carol is never online -> offline queue; the message
  // backfilled on her login carries the coordinate. A different coordinate
  // (mine-3) is used: asserting a different map_id proves the replay carries
  // this message's metadata, not residue from the previous one (field-7).
  chirp::chat::CoordMetadata mine_coord;
  mine_coord.set_map_id("mine-3");
  mine_coord.set_x(9);
  mine_coord.set_label("矿点");
  req.set_metadata(mine_coord.SerializeAsString());
  req.set_receiver_id("carol");
  req.set_content("矿点");
  EXPECT_EQ(SendReq(req, alice, live.store, live.recall.handlers.get(), nullptr, "",
                    nullptr, "", nullptr, nullptr, nullptr),
            chirp::common::OK);

  auto carol = std::make_shared<MockSession>();
  chirp::auth::LoginRequest login_req;
  login_req.set_token("carol");
  login_req.set_device_id("c1");
  login_req.set_platform("web");
  InvokeLogin(login_req, carol, state_, live.store, router_, nullptr, nullptr,
              &delivery_prefs_, /*seq=*/6);

  const auto refills = FramesOf(*carol, chirp::gateway::CHAT_MESSAGE_NOTIFY);
  ASSERT_EQ(refills.size(), 1u);
  chirp::chat::ChatMessage refill;
  ASSERT_TRUE(refill.ParseFromString(refills[0].body()));
  EXPECT_EQ(refill.msg_type(), chirp::chat::COORD_LINK);
  EXPECT_EQ(refill.receiver_id(), "carol");
  const auto refill_coord = CoordOf(refill.metadata());
  EXPECT_EQ(refill_coord.map_id(), "mine-3");
  EXPECT_EQ(refill_coord.label(), "矿点");
}

TEST_F(EnhancedSessionTest, CoordLinkRejectsGarbageMetadataAndEmptyMapId) {
  LiveHistoryRecall live;
  StartLiveHistory(live);
  auto alice = std::make_shared<MockSession>();
  auto bob = std::make_shared<MockSession>();
  Login(bob, "bob", "b1", 2);

  auto SendCoord = [&](const std::string& meta) {
    chirp::chat::SendMessageRequest req;
    req.set_sender_id("alice");
    req.set_receiver_id("bob");
    req.set_channel_type(chirp::chat::PRIVATE);
    req.set_content("coord");
    req.set_msg_type(chirp::chat::COORD_LINK);
    req.set_metadata(meta);
    return SendReq(req, alice, live.store, live.recall.handlers.get(), nullptr, "",
                   nullptr, "", nullptr, nullptr, nullptr);
  };

  // Truncated length-delimited field: parsing fails outright; it must not be
  // silently stored as an empty-coordinate message.
  EXPECT_EQ(SendCoord(std::string("\x0A" "\x05" "ab")), chirp::common::INVALID_PARAM);

  // Empty map_id: the coordinate has no destination and the client cannot
  // render a card.
  chirp::chat::CoordMetadata no_map;
  no_map.set_x(1);
  no_map.set_y(2);
  EXPECT_EQ(SendCoord(no_map.SerializeAsString()), chirp::common::INVALID_PARAM);

  // A rejected message: zero delivery, zero storage.
  EXPECT_EQ(FramesOf(*bob, chirp::gateway::CHAT_MESSAGE_NOTIFY).size(), 0u);
  EXPECT_TRUE(live.store->GetHistory("alice|bob", 0, 0, 10).empty());

  // A valid coordinate is allowed (the pass arm of the validation gate).
  chirp::chat::CoordMetadata ok;
  ok.set_map_id("m-1");
  ok.set_x(5);
  EXPECT_EQ(SendCoord(ok.SerializeAsString()), chirp::common::OK);

  // The gate applies only to COORD_LINK: a TEXT message with arbitrary byte
  // metadata still passes.
  chirp::chat::SendMessageRequest plain;
  plain.set_sender_id("alice");
  plain.set_receiver_id("bob");
  plain.set_channel_type(chirp::chat::PRIVATE);
  plain.set_content("plain text");
  plain.set_metadata(std::string("\x00" "\x01" "\x02", 3));
  EXPECT_EQ(SendReq(plain, alice, live.store, live.recall.handlers.get(), nullptr, "",
                    nullptr, "", nullptr, nullptr, nullptr),
            chirp::common::OK);
}

// --- Item links (ITEM_LINK, P0): enhanced variant end-to-end ----------------
// Same story as COORD_LINK: none of the three rebuild arms (notify / history /
// replay) may drop metadata; the validation gate matches basic's contract.

TEST_F(EnhancedSessionTest, ItemLinkCarriesMetadataThroughNotifyHistoryAndRefill) {
  LiveHistoryRecall live;
  StartLiveHistory(live);
  auto alice = std::make_shared<MockSession>();
  auto bob = std::make_shared<MockSession>();
  Login(bob, "bob", "b1", 2);

  auto ItemOf = [](const std::string& bytes) {
    chirp::chat::ItemMetadata i;
    EXPECT_TRUE(i.ParseFromString(bytes));
    return i;
  };

  chirp::chat::ItemMetadata item;
  item.set_item_id("item-9001");
  item.set_item_name("烈焰之刃");
  item.set_quality(4);
  item.set_count(2);
  (*item.mutable_attrs())["攻击力"] = "120";

  chirp::chat::SendMessageRequest req;
  req.set_sender_id("alice");
  req.set_receiver_id("bob");
  req.set_channel_type(chirp::chat::PRIVATE);
  req.set_content("出了把橙武");
  req.set_msg_type(chirp::chat::ITEM_LINK);
  req.set_metadata(item.SerializeAsString());

  std::string mid;
  ASSERT_EQ(SendReq(req, alice, live.store, live.recall.handlers.get(), nullptr, "",
                    nullptr, "", nullptr, nullptr, &mid),
            chirp::common::OK);
  ASSERT_FALSE(mid.empty());

  // Online delivery arm: the notify frame carries msg_type and the item
  // bytes.
  const auto notifies = FramesOf(*bob, chirp::gateway::CHAT_MESSAGE_NOTIFY);
  ASSERT_EQ(notifies.size(), 1u);
  chirp::chat::ChatMessage notify;
  ASSERT_TRUE(notify.ParseFromString(notifies[0].body()));
  EXPECT_EQ(notify.msg_type(), chirp::chat::ITEM_LINK);
  const auto live_item = ItemOf(notify.metadata());
  EXPECT_EQ(live_item.item_id(), "item-9001");
  EXPECT_EQ(live_item.item_name(), "烈焰之刃");
  EXPECT_EQ(live_item.quality(), 4);
  EXPECT_EQ(live_item.count(), 2);
  EXPECT_EQ(live_item.attrs().at("攻击力"), "120");

  // History read-back arm: HandleGetHistory rebuilds field by field; the
  // item must survive.
  auto retriever = std::make_shared<chirp::chat::PaginatedHistoryRetriever>(live.store);
  chirp::chat::GetHistoryRequest history_req;
  history_req.set_channel_id("alice|bob");
  history_req.set_channel_type(chirp::chat::PRIVATE);
  history_req.set_user_id("alice");  // history reads are identity-checked
  history_req.set_limit(10);
  HandleGetHistory(history_req, alice, retriever, /*supports_gzip=*/false, /*seq=*/5, "alice");
  const auto resps = FramesOf(*alice, chirp::gateway::GET_HISTORY_RESP);
  ASSERT_EQ(resps.size(), 1u);
  chirp::chat::GetHistoryResponse history_resp;
  ASSERT_TRUE(history_resp.ParseFromString(resps[0].body()));
  ASSERT_EQ(history_resp.messages_size(), 1);
  EXPECT_EQ(history_resp.messages(0).msg_type(), chirp::chat::ITEM_LINK);
  const auto hist_item = ItemOf(history_resp.messages(0).metadata());
  EXPECT_EQ(hist_item.item_id(), "item-9001");
  EXPECT_EQ(hist_item.quality(), 4);

  // Offline replay arm: carol is never online -> offline queue; the message
  // backfilled on login carries this item (a separate item_id proves it is
  // not residue from the previous message).
  chirp::chat::ItemMetadata mine_item;
  mine_item.set_item_id("item-42");
  mine_item.set_item_name("铁矿");
  req.set_metadata(mine_item.SerializeAsString());
  req.set_receiver_id("carol");
  req.set_content("铁矿");
  EXPECT_EQ(SendReq(req, alice, live.store, live.recall.handlers.get(), nullptr, "",
                    nullptr, "", nullptr, nullptr, nullptr),
            chirp::common::OK);

  auto carol = std::make_shared<MockSession>();
  chirp::auth::LoginRequest login_req;
  login_req.set_token("carol");
  login_req.set_device_id("c1");
  login_req.set_platform("web");
  InvokeLogin(login_req, carol, state_, live.store, router_, nullptr, nullptr,
              &delivery_prefs_, /*seq=*/6);

  const auto refills = FramesOf(*carol, chirp::gateway::CHAT_MESSAGE_NOTIFY);
  ASSERT_EQ(refills.size(), 1u);
  chirp::chat::ChatMessage refill;
  ASSERT_TRUE(refill.ParseFromString(refills[0].body()));
  EXPECT_EQ(refill.msg_type(), chirp::chat::ITEM_LINK);
  EXPECT_EQ(refill.receiver_id(), "carol");
  const auto refill_item = ItemOf(refill.metadata());
  EXPECT_EQ(refill_item.item_id(), "item-42");
  EXPECT_EQ(refill_item.item_name(), "铁矿");
}

TEST_F(EnhancedSessionTest, ItemLinkRejectsGarbageMetadataAndEmptyItemId) {
  LiveHistoryRecall live;
  StartLiveHistory(live);
  auto alice = std::make_shared<MockSession>();
  auto bob = std::make_shared<MockSession>();
  Login(bob, "bob", "b1", 2);

  auto SendItem = [&](const std::string& meta) {
    chirp::chat::SendMessageRequest req;
    req.set_sender_id("alice");
    req.set_receiver_id("bob");
    req.set_channel_type(chirp::chat::PRIVATE);
    req.set_content("item");
    req.set_msg_type(chirp::chat::ITEM_LINK);
    req.set_metadata(meta);
    return SendReq(req, alice, live.store, live.recall.handlers.get(), nullptr, "",
                   nullptr, "", nullptr, nullptr, nullptr);
  };

  // Truncated length-delimited field: parsing fails outright; it must not be
  // silently stored as an empty-item message.
  EXPECT_EQ(SendItem(std::string("\x0A" "\x05" "ab")), chirp::common::INVALID_PARAM);

  // Empty item_id: the card has nowhere to look up details.
  chirp::chat::ItemMetadata no_id;
  no_id.set_item_name("无名之物");
  EXPECT_EQ(SendItem(no_id.SerializeAsString()), chirp::common::INVALID_PARAM);

  // A rejected message: zero delivery, zero storage.
  EXPECT_EQ(FramesOf(*bob, chirp::gateway::CHAT_MESSAGE_NOTIFY).size(), 0u);
  EXPECT_TRUE(live.store->GetHistory("alice|bob", 0, 0, 10).empty());

  // A valid item is allowed (the pass arm of the validation gate).
  chirp::chat::ItemMetadata ok;
  ok.set_item_id("item-1");
  EXPECT_EQ(SendItem(ok.SerializeAsString()), chirp::common::OK);

  // The gate applies only to ITEM_LINK: a TEXT message with arbitrary byte
  // metadata still passes (same as the coordinate gate).
  chirp::chat::SendMessageRequest plain;
  plain.set_sender_id("alice");
  plain.set_receiver_id("bob");
  plain.set_channel_type(chirp::chat::PRIVATE);
  plain.set_content("plain text");
  plain.set_metadata(std::string("\x00" "\x01" "\x02", 3));
  EXPECT_EQ(SendReq(plain, alice, live.store, live.recall.handlers.get(), nullptr, "",
                    nullptr, "", nullptr, nullptr, nullptr),
            chirp::common::OK);
}

TEST_F(EnhancedSessionTest, AchievementShareCarriesMetadataThroughNotifyHistoryAndRefill) {
  LiveHistoryRecall live;
  StartLiveHistory(live);
  auto alice = std::make_shared<MockSession>();
  auto bob = std::make_shared<MockSession>();
  Login(bob, "bob", "b1", 2);

  auto AchievementOf = [](const std::string& bytes) {
    chirp::chat::AchievementMetadata a;
    EXPECT_TRUE(a.ParseFromString(bytes));
    return a;
  };

  chirp::chat::AchievementMetadata achievement;
  achievement.set_achievement_id("achievement-7001");
  achievement.set_achievement_name("全服首杀·烈焰巨龙");
  achievement.set_description("首次击杀世界 BOSS 烈焰巨龙");
  achievement.set_rarity(3);

  chirp::chat::SendMessageRequest req;
  req.set_sender_id("alice");
  req.set_receiver_id("bob");
  req.set_channel_type(chirp::chat::PRIVATE);
  req.set_content("解锁了新成就");
  req.set_msg_type(chirp::chat::ACHIEVEMENT);
  req.set_metadata(achievement.SerializeAsString());

  std::string mid;
  ASSERT_EQ(SendReq(req, alice, live.store, live.recall.handlers.get(), nullptr, "",
                    nullptr, "", nullptr, nullptr, &mid),
            chirp::common::OK);
  ASSERT_FALSE(mid.empty());

  // Online delivery arm: the notify frame carries msg_type and the
  // achievement bytes.
  const auto notifies = FramesOf(*bob, chirp::gateway::CHAT_MESSAGE_NOTIFY);
  ASSERT_EQ(notifies.size(), 1u);
  chirp::chat::ChatMessage notify;
  ASSERT_TRUE(notify.ParseFromString(notifies[0].body()));
  EXPECT_EQ(notify.msg_type(), chirp::chat::ACHIEVEMENT);
  const auto live_achievement = AchievementOf(notify.metadata());
  EXPECT_EQ(live_achievement.achievement_id(), "achievement-7001");
  EXPECT_EQ(live_achievement.achievement_name(), "全服首杀·烈焰巨龙");
  EXPECT_EQ(live_achievement.rarity(), 3);

  // History read-back arm: HandleGetHistory rebuilds field by field; the
  // achievement must survive.
  auto retriever = std::make_shared<chirp::chat::PaginatedHistoryRetriever>(live.store);
  chirp::chat::GetHistoryRequest history_req;
  history_req.set_channel_id("alice|bob");
  history_req.set_channel_type(chirp::chat::PRIVATE);
  history_req.set_user_id("alice");  // history reads are identity-checked
  history_req.set_limit(10);
  HandleGetHistory(history_req, alice, retriever, /*supports_gzip=*/false, /*seq=*/5, "alice");
  const auto resps = FramesOf(*alice, chirp::gateway::GET_HISTORY_RESP);
  ASSERT_EQ(resps.size(), 1u);
  chirp::chat::GetHistoryResponse history_resp;
  ASSERT_TRUE(history_resp.ParseFromString(resps[0].body()));
  ASSERT_EQ(history_resp.messages_size(), 1);
  EXPECT_EQ(history_resp.messages(0).msg_type(), chirp::chat::ACHIEVEMENT);
  const auto hist_achievement = AchievementOf(history_resp.messages(0).metadata());
  EXPECT_EQ(hist_achievement.achievement_id(), "achievement-7001");
  EXPECT_EQ(hist_achievement.rarity(), 3);

  // Offline replay arm: carol is never online -> offline queue; the message
  // backfilled on login carries this achievement (a separate achievement_id
  // proves it is not residue from the previous message).
  chirp::chat::AchievementMetadata mine_achievement;
  mine_achievement.set_achievement_id("achievement-42");
  mine_achievement.set_achievement_name("铁矿大亨");
  req.set_metadata(mine_achievement.SerializeAsString());
  req.set_receiver_id("carol");
  req.set_content("成就");
  EXPECT_EQ(SendReq(req, alice, live.store, live.recall.handlers.get(), nullptr, "",
                    nullptr, "", nullptr, nullptr, nullptr),
            chirp::common::OK);

  auto carol = std::make_shared<MockSession>();
  chirp::auth::LoginRequest login_req;
  login_req.set_token("carol");
  login_req.set_device_id("c1");
  login_req.set_platform("web");
  InvokeLogin(login_req, carol, state_, live.store, router_, nullptr, nullptr,
              &delivery_prefs_, /*seq=*/6);

  const auto refills = FramesOf(*carol, chirp::gateway::CHAT_MESSAGE_NOTIFY);
  ASSERT_EQ(refills.size(), 1u);
  chirp::chat::ChatMessage refill;
  ASSERT_TRUE(refill.ParseFromString(refills[0].body()));
  EXPECT_EQ(refill.msg_type(), chirp::chat::ACHIEVEMENT);
  EXPECT_EQ(refill.receiver_id(), "carol");
  const auto refill_achievement = AchievementOf(refill.metadata());
  EXPECT_EQ(refill_achievement.achievement_id(), "achievement-42");
  EXPECT_EQ(refill_achievement.achievement_name(), "铁矿大亨");
}

TEST_F(EnhancedSessionTest, AchievementShareRejectsGarbageMetadataAndEmptyAchievementId) {
  LiveHistoryRecall live;
  StartLiveHistory(live);
  auto alice = std::make_shared<MockSession>();
  auto bob = std::make_shared<MockSession>();
  Login(bob, "bob", "b1", 2);

  auto SendAchievement = [&](const std::string& meta) {
    chirp::chat::SendMessageRequest req;
    req.set_sender_id("alice");
    req.set_receiver_id("bob");
    req.set_channel_type(chirp::chat::PRIVATE);
    req.set_content("achievement");
    req.set_msg_type(chirp::chat::ACHIEVEMENT);
    req.set_metadata(meta);
    return SendReq(req, alice, live.store, live.recall.handlers.get(), nullptr, "",
                   nullptr, "", nullptr, nullptr, nullptr);
  };

  // Truncated length-delimited field: parsing fails outright; it must not be
  // silently stored as an empty-achievement message.
  EXPECT_EQ(SendAchievement(std::string("\x0A" "\x05" "ab")), chirp::common::INVALID_PARAM);

  // Empty achievement_id: the card has nowhere to look up details.
  chirp::chat::AchievementMetadata no_id;
  no_id.set_achievement_name("无名成就");
  EXPECT_EQ(SendAchievement(no_id.SerializeAsString()), chirp::common::INVALID_PARAM);

  // A rejected message: zero delivery, zero storage.
  EXPECT_EQ(FramesOf(*bob, chirp::gateway::CHAT_MESSAGE_NOTIFY).size(), 0u);
  EXPECT_TRUE(live.store->GetHistory("alice|bob", 0, 0, 10).empty());

  // A valid achievement is allowed (the pass arm of the validation gate).
  chirp::chat::AchievementMetadata ok;
  ok.set_achievement_id("achievement-1");
  EXPECT_EQ(SendAchievement(ok.SerializeAsString()), chirp::common::OK);

  // The gate applies only to ACHIEVEMENT: a TEXT message with arbitrary byte
  // metadata still passes (same as the coordinate gate).
  chirp::chat::SendMessageRequest plain;
  plain.set_sender_id("alice");
  plain.set_receiver_id("bob");
  plain.set_channel_type(chirp::chat::PRIVATE);
  plain.set_content("plain text");
  plain.set_metadata(std::string("\x00" "\x01" "\x02", 3));
  EXPECT_EQ(SendReq(plain, alice, live.store, live.recall.handlers.get(), nullptr, "",
                    nullptr, "", nullptr, nullptr, nullptr),
            chirp::common::OK);
}

TEST_F(EnhancedSessionTest, TradeStatusCarriesMetadataThroughNotifyHistoryAndRefill) {
  LiveHistoryRecall live;
  StartLiveHistory(live);
  auto alice = std::make_shared<MockSession>();
  auto bob = std::make_shared<MockSession>();
  Login(bob, "bob", "b1", 2);

  auto TradeOf = [](const std::string& bytes) {
    chirp::chat::TradeMetadata t;
    EXPECT_TRUE(t.ParseFromString(bytes));
    return t;
  };

  chirp::chat::TradeMetadata trade;
  trade.set_trade_id("trade-9001");
  trade.set_status("COMPLETED");
  trade.set_amount(1500);
  trade.set_item_name("烈焰剑");
  trade.set_item_count(2);

  chirp::chat::SendMessageRequest req;
  req.set_sender_id("alice");
  req.set_receiver_id("bob");
  req.set_channel_type(chirp::chat::PRIVATE);
  req.set_content("交易已成交");
  req.set_msg_type(chirp::chat::TRADE_STATUS);
  req.set_metadata(trade.SerializeAsString());

  std::string mid;
  ASSERT_EQ(SendReq(req, alice, live.store, live.recall.handlers.get(), nullptr, "",
                    nullptr, "", nullptr, nullptr, &mid),
            chirp::common::OK);
  ASSERT_FALSE(mid.empty());

  // Online delivery arm: the notify frame carries msg_type and the trade
  // bytes.
  const auto notifies = FramesOf(*bob, chirp::gateway::CHAT_MESSAGE_NOTIFY);
  ASSERT_EQ(notifies.size(), 1u);
  chirp::chat::ChatMessage notify;
  ASSERT_TRUE(notify.ParseFromString(notifies[0].body()));
  EXPECT_EQ(notify.msg_type(), chirp::chat::TRADE_STATUS);
  const auto live_trade = TradeOf(notify.metadata());
  EXPECT_EQ(live_trade.trade_id(), "trade-9001");
  EXPECT_EQ(live_trade.status(), "COMPLETED");
  EXPECT_EQ(live_trade.amount(), 1500);
  EXPECT_EQ(live_trade.item_name(), "烈焰剑");
  EXPECT_EQ(live_trade.item_count(), 2);

  // History read-back arm: HandleGetHistory rebuilds field by field; the
  // trade must survive.
  auto retriever = std::make_shared<chirp::chat::PaginatedHistoryRetriever>(live.store);
  chirp::chat::GetHistoryRequest history_req;
  history_req.set_channel_id("alice|bob");
  history_req.set_channel_type(chirp::chat::PRIVATE);
  history_req.set_user_id("alice");  // history reads are identity-checked
  history_req.set_limit(10);
  HandleGetHistory(history_req, alice, retriever, /*supports_gzip=*/false, /*seq=*/5, "alice");
  const auto resps = FramesOf(*alice, chirp::gateway::GET_HISTORY_RESP);
  ASSERT_EQ(resps.size(), 1u);
  chirp::chat::GetHistoryResponse history_resp;
  ASSERT_TRUE(history_resp.ParseFromString(resps[0].body()));
  ASSERT_EQ(history_resp.messages_size(), 1);
  EXPECT_EQ(history_resp.messages(0).msg_type(), chirp::chat::TRADE_STATUS);
  const auto hist_trade = TradeOf(history_resp.messages(0).metadata());
  EXPECT_EQ(hist_trade.trade_id(), "trade-9001");
  EXPECT_EQ(hist_trade.status(), "COMPLETED");

  // Offline replay arm: carol is never online -> offline queue; the message
  // backfilled on login carries this trade (a separate trade_id proves it is
  // not residue from the previous message).
  chirp::chat::TradeMetadata mine_trade;
  mine_trade.set_trade_id("trade-42");
  mine_trade.set_status("ACCEPTED");
  mine_trade.set_item_name("铁矿");
  req.set_metadata(mine_trade.SerializeAsString());
  req.set_receiver_id("carol");
  req.set_content("交易");
  ASSERT_EQ(SendReq(req, alice, live.store, live.recall.handlers.get(), nullptr, "",
                    nullptr, "", nullptr, nullptr, nullptr),
            chirp::common::OK);

  auto carol = std::make_shared<MockSession>();
  chirp::auth::LoginRequest login_req;
  login_req.set_token("carol");
  login_req.set_device_id("c1");
  login_req.set_platform("web");
  InvokeLogin(login_req, carol, state_, live.store, router_, nullptr, nullptr,
              &delivery_prefs_, /*seq=*/6);

  const auto refills = FramesOf(*carol, chirp::gateway::CHAT_MESSAGE_NOTIFY);
  ASSERT_EQ(refills.size(), 1u);
  chirp::chat::ChatMessage refill;
  ASSERT_TRUE(refill.ParseFromString(refills[0].body()));
  EXPECT_EQ(refill.msg_type(), chirp::chat::TRADE_STATUS);
  EXPECT_EQ(refill.receiver_id(), "carol");
  const auto refill_trade = TradeOf(refill.metadata());
  EXPECT_EQ(refill_trade.trade_id(), "trade-42");
  EXPECT_EQ(refill_trade.status(), "ACCEPTED");
}

TEST_F(EnhancedSessionTest, TradeStatusRejectsGarbageMetadataAndEmptyTradeId) {
  LiveHistoryRecall live;
  StartLiveHistory(live);
  auto alice = std::make_shared<MockSession>();
  auto bob = std::make_shared<MockSession>();
  Login(bob, "bob", "b1", 2);

  auto SendTrade = [&](const std::string& meta) {
    chirp::chat::SendMessageRequest req;
    req.set_sender_id("alice");
    req.set_receiver_id("bob");
    req.set_channel_type(chirp::chat::PRIVATE);
    req.set_content("trade");
    req.set_msg_type(chirp::chat::TRADE_STATUS);
    req.set_metadata(meta);
    return SendReq(req, alice, live.store, live.recall.handlers.get(), nullptr, "",
                   nullptr, "", nullptr, nullptr, nullptr);
  };

  // Truncated length-delimited field: parsing fails outright; it must not be
  // silently stored as an empty-trade message.
  EXPECT_EQ(SendTrade(std::string("\x0A" "\x05" "ab")), chirp::common::INVALID_PARAM);

  // Empty trade_id: the card has nowhere to look back up.
  chirp::chat::TradeMetadata no_id;
  no_id.set_status("CREATED");
  no_id.set_amount(100);
  EXPECT_EQ(SendTrade(no_id.SerializeAsString()), chirp::common::INVALID_PARAM);

  // A rejected message: zero delivery, zero storage.
  EXPECT_EQ(FramesOf(*bob, chirp::gateway::CHAT_MESSAGE_NOTIFY).size(), 0u);
  EXPECT_TRUE(live.store->GetHistory("alice|bob", 0, 0, 10).empty());

  // A valid trade is allowed (the pass arm of the validation gate).
  chirp::chat::TradeMetadata ok;
  ok.set_trade_id("trade-1");
  EXPECT_EQ(SendTrade(ok.SerializeAsString()), chirp::common::OK);

  // The gate applies only to TRADE_STATUS: a TEXT message with arbitrary byte
  // metadata still passes (same as the coordinate gate).
  chirp::chat::SendMessageRequest plain;
  plain.set_sender_id("alice");
  plain.set_receiver_id("bob");
  plain.set_channel_type(chirp::chat::PRIVATE);
  plain.set_content("plain text");
  plain.set_metadata(std::string("\x00" "\x01" "\x02", 3));
  EXPECT_EQ(SendReq(plain, alice, live.store, live.recall.handlers.get(), nullptr, "",
                    nullptr, "", nullptr, nullptr, nullptr),
            chirp::common::OK);
}

// --- Recruitment cards (guild/party): passthrough of the notify/history/offline-replay arms + validation rejection ---

TEST_F(EnhancedSessionTest, RecruitCardsCarryMetadataThroughNotifyHistoryAndRefill) {
  LiveHistoryRecall live;
  StartLiveHistory(live);
  auto alice = std::make_shared<MockSession>();
  auto bob = std::make_shared<MockSession>();
  Login(bob, "bob", "b1", 2);

  chirp::chat::GuildRecruitMetadata guild;
  guild.set_guild_id("guild-3001");
  guild.set_guild_name("烈焰军团");
  guild.set_level(7);
  guild.set_member_count(48);
  guild.set_max_members(60);

  chirp::chat::SendMessageRequest req;
  req.set_sender_id("alice");
  req.set_receiver_id("bob");
  req.set_channel_type(chirp::chat::PRIVATE);
  req.set_content("招募成员");
  req.set_msg_type(chirp::chat::GUILD_RECRUIT);
  req.set_metadata(guild.SerializeAsString());

  std::string mid;
  ASSERT_EQ(SendReq(req, alice, live.store, live.recall.handlers.get(), nullptr, "",
                    nullptr, "", nullptr, nullptr, &mid),
            chirp::common::OK);
  ASSERT_FALSE(mid.empty());

  // Online delivery arm: the notify frame carries msg_type and the guild
  // recruitment bytes.
  const auto notifies = FramesOf(*bob, chirp::gateway::CHAT_MESSAGE_NOTIFY);
  ASSERT_EQ(notifies.size(), 1u);
  chirp::chat::ChatMessage notify;
  ASSERT_TRUE(notify.ParseFromString(notifies[0].body()));
  EXPECT_EQ(notify.msg_type(), chirp::chat::GUILD_RECRUIT);
  chirp::chat::GuildRecruitMetadata live_guild;
  ASSERT_TRUE(live_guild.ParseFromString(notify.metadata()));
  EXPECT_EQ(live_guild.guild_id(), "guild-3001");
  EXPECT_EQ(live_guild.guild_name(), "烈焰军团");
  EXPECT_EQ(live_guild.level(), 7);

  // History read-back arm: HandleGetHistory rebuilds field by field; the
  // recruitment must survive.
  auto retriever = std::make_shared<chirp::chat::PaginatedHistoryRetriever>(live.store);
  chirp::chat::GetHistoryRequest history_req;
  history_req.set_channel_id("alice|bob");
  history_req.set_channel_type(chirp::chat::PRIVATE);
  history_req.set_user_id("alice");  // history reads are identity-checked
  history_req.set_limit(10);
  HandleGetHistory(history_req, alice, retriever, /*supports_gzip=*/false, /*seq=*/5, "alice");
  const auto resps = FramesOf(*alice, chirp::gateway::GET_HISTORY_RESP);
  ASSERT_EQ(resps.size(), 1u);
  chirp::chat::GetHistoryResponse history_resp;
  ASSERT_TRUE(history_resp.ParseFromString(resps[0].body()));
  ASSERT_EQ(history_resp.messages_size(), 1);
  EXPECT_EQ(history_resp.messages(0).msg_type(), chirp::chat::GUILD_RECRUIT);
  chirp::chat::GuildRecruitMetadata hist_guild;
  ASSERT_TRUE(hist_guild.ParseFromString(history_resp.messages(0).metadata()));
  EXPECT_EQ(hist_guild.guild_id(), "guild-3001");

  // Offline replay arm: carol is never online -> offline queue; the party
  // recruitment uses a separate party_id to prove it is not residue from the
  // previous message.
  chirp::chat::PartyRecruitMetadata party;
  party.set_party_id("party-42");
  party.set_dungeon_name("熔岩之心");
  party.set_needed(5);
  party.set_current(3);
  req.set_msg_type(chirp::chat::PARTY_RECRUIT);
  req.set_metadata(party.SerializeAsString());
  req.set_receiver_id("carol");
  req.set_content("缺 2 人");
  ASSERT_EQ(SendReq(req, alice, live.store, live.recall.handlers.get(), nullptr, "",
                    nullptr, "", nullptr, nullptr, nullptr),
            chirp::common::OK);

  auto carol = std::make_shared<MockSession>();
  chirp::auth::LoginRequest login_req;
  login_req.set_token("carol");
  login_req.set_device_id("c1");
  login_req.set_platform("web");
  InvokeLogin(login_req, carol, state_, live.store, router_, nullptr, nullptr,
              &delivery_prefs_, /*seq=*/6);

  const auto refills = FramesOf(*carol, chirp::gateway::CHAT_MESSAGE_NOTIFY);
  ASSERT_EQ(refills.size(), 1u);
  chirp::chat::ChatMessage refill;
  ASSERT_TRUE(refill.ParseFromString(refills[0].body()));
  EXPECT_EQ(refill.msg_type(), chirp::chat::PARTY_RECRUIT);
  EXPECT_EQ(refill.receiver_id(), "carol");
  chirp::chat::PartyRecruitMetadata refill_party;
  ASSERT_TRUE(refill_party.ParseFromString(refill.metadata()));
  EXPECT_EQ(refill_party.party_id(), "party-42");
  EXPECT_EQ(refill_party.dungeon_name(), "熔岩之心");
}

TEST_F(EnhancedSessionTest, RecruitCardsRejectGarbageMetadataAndEmptyIds) {
  LiveHistoryRecall live;
  StartLiveHistory(live);
  auto alice = std::make_shared<MockSession>();
  auto bob = std::make_shared<MockSession>();
  Login(bob, "bob", "b1", 2);

  auto SendTyped = [&](chirp::chat::MsgType type, const std::string& meta) {
    chirp::chat::SendMessageRequest req;
    req.set_sender_id("alice");
    req.set_receiver_id("bob");
    req.set_channel_type(chirp::chat::PRIVATE);
    req.set_content("recruit");
    req.set_msg_type(type);
    req.set_metadata(meta);
    return SendReq(req, alice, live.store, live.recall.handlers.get(), nullptr, "",
                   nullptr, "", nullptr, nullptr, nullptr);
  };

  // Truncated length-delimited field: parsing fails outright; it must not be
  // silently stored as an empty-recruitment message.
  EXPECT_EQ(SendTyped(chirp::chat::GUILD_RECRUIT, std::string("\x0A" "\x05" "ab")),
            chirp::common::INVALID_PARAM);
  EXPECT_EQ(SendTyped(chirp::chat::PARTY_RECRUIT, std::string("\x0A" "\x05" "ab")),
            chirp::common::INVALID_PARAM);

  // Empty guild_id / party_id: the card has nowhere to look back up.
  chirp::chat::GuildRecruitMetadata no_guild;
  no_guild.set_guild_name("无名公会");
  EXPECT_EQ(SendTyped(chirp::chat::GUILD_RECRUIT, no_guild.SerializeAsString()),
            chirp::common::INVALID_PARAM);
  chirp::chat::PartyRecruitMetadata no_party;
  no_party.set_dungeon_name("无名副本");
  EXPECT_EQ(SendTyped(chirp::chat::PARTY_RECRUIT, no_party.SerializeAsString()),
            chirp::common::INVALID_PARAM);

  // A rejected message: zero delivery, zero storage.
  EXPECT_EQ(FramesOf(*bob, chirp::gateway::CHAT_MESSAGE_NOTIFY).size(), 0u);
  EXPECT_TRUE(live.store->GetHistory("alice|bob", 0, 0, 10).empty());

  // A valid recruitment is allowed (the pass arm of the validation gate).
  chirp::chat::GuildRecruitMetadata ok;
  ok.set_guild_id("guild-1");
  EXPECT_EQ(SendTyped(chirp::chat::GUILD_RECRUIT, ok.SerializeAsString()),
            chirp::common::OK);
  chirp::chat::PartyRecruitMetadata ok_party;
  ok_party.set_party_id("party-1");
  EXPECT_EQ(SendTyped(chirp::chat::PARTY_RECRUIT, ok_party.SerializeAsString()),
            chirp::common::OK);

  // The gate applies only to recruitment types: a TEXT message with arbitrary
  // byte metadata still passes (same as the coordinate gate).
  chirp::chat::SendMessageRequest plain;
  plain.set_sender_id("alice");
  plain.set_receiver_id("bob");
  plain.set_channel_type(chirp::chat::PRIVATE);
  plain.set_content("plain text");
  plain.set_metadata(std::string("\x00" "\x01" "\x02", 3));
  EXPECT_EQ(SendReq(plain, alice, live.store, live.recall.handlers.get(), nullptr, "",
                    nullptr, "", nullptr, nullptr, nullptr),
            chirp::common::OK);
}

TEST_F(EnhancedSessionTest, SkillCardCarriesMetadataAndRejectsGarbage) {
  LiveHistoryRecall live;
  StartLiveHistory(live);
  auto alice = std::make_shared<MockSession>();
  auto bob = std::make_shared<MockSession>();
  Login(bob, "bob", "b1", 2);

  auto SendSkill = [&](const std::string& meta) {
    chirp::chat::SendMessageRequest req;
    req.set_sender_id("alice");
    req.set_receiver_id("bob");
    req.set_channel_type(chirp::chat::PRIVATE);
    req.set_content("分享技能");
    req.set_msg_type(chirp::chat::SKILL_LINK);
    req.set_metadata(meta);
    return SendReq(req, alice, live.store, live.recall.handlers.get(), nullptr, "",
                   nullptr, "", nullptr, nullptr, nullptr);
  };

  // Truncated length-delimited field and empty skill_id: nothing stored,
  // zero delivery.
  EXPECT_EQ(SendSkill(std::string("\x0A" "\x05" "ab")), chirp::common::INVALID_PARAM);
  chirp::chat::SkillMetadata no_skill;
  no_skill.set_skill_name("无名技能");
  EXPECT_EQ(SendSkill(no_skill.SerializeAsString()), chirp::common::INVALID_PARAM);
  EXPECT_EQ(FramesOf(*bob, chirp::gateway::CHAT_MESSAGE_NOTIFY).size(), 0u);
  EXPECT_TRUE(live.store->GetHistory("alice|bob", 0, 0, 10).empty());

  // A valid skill link: the notify carries msg_type and the skill bytes, and
  // history read-back preserves them.
  chirp::chat::SkillMetadata skill;
  skill.set_skill_id("skill-5001");
  skill.set_skill_name("烈焰斩");
  skill.set_level(10);
  skill.set_description("对目标造成 120% 攻击力的火焰伤害");
  EXPECT_EQ(SendSkill(skill.SerializeAsString()), chirp::common::OK);

  const auto notifies = FramesOf(*bob, chirp::gateway::CHAT_MESSAGE_NOTIFY);
  ASSERT_EQ(notifies.size(), 1u);
  chirp::chat::ChatMessage notify;
  ASSERT_TRUE(notify.ParseFromString(notifies[0].body()));
  EXPECT_EQ(notify.msg_type(), chirp::chat::SKILL_LINK);
  chirp::chat::SkillMetadata live_skill;
  ASSERT_TRUE(live_skill.ParseFromString(notify.metadata()));
  EXPECT_EQ(live_skill.skill_id(), "skill-5001");
  EXPECT_EQ(live_skill.skill_name(), "烈焰斩");
  EXPECT_EQ(live_skill.level(), 10);
}

// --- Blocklist: private chat succeeds silently, delivered to neither side, never offline-queued ---

TEST_F(EnhancedSessionTest, PrivateSendSilentlyDropsBlockedReceiver) {
  auto alice = std::make_shared<MockSession>();
  auto bob = std::make_shared<MockSession>();
  Login(bob, "bob", "p1", 1);

  ASSERT_TRUE(delivery_prefs_.BlockUser("bob", "alice"));

  // The block is not exposed: the sender still gets OK, the receiver gets
  // zero delivery.
  EXPECT_EQ(SendPrivate(alice, "alice", "bob", "shadowed", nullptr), chirp::common::OK);
  EXPECT_EQ(FramesOf(*bob, chirp::gateway::CHAT_MESSAGE_NOTIFY).size(), 0u);
  // The "delivered" reply prevents offline enqueue: no copy on the replay
  // path either.
  EXPECT_TRUE(store_->GetOfflineMessages("bob", chirp::chat::kDefaultOfflineSlot).empty());

  // Draining the io reaches the MySQL write callback: when the injection
  // fails (the scripted fake refuses the INSERT) the async store's failure
  // branch leaves only a Warn and does not affect the send result.
  chirp_test::fake_mysql::FailQueriesMatching("INSERT INTO messages");
  io_.poll();
}

// --- NPC receivers: private chat rerouted to an upstream behavior event, player delivery path skipped entirely ---

TEST_F(EnhancedSessionTest, NpcReceiverPublishesUtteranceEvent) {
  chirp::common::Logger::Instance().SetLevel(chirp::common::Logger::Level::kError);
  // A hub peer that was never Started: SendEventPublish fails fast on the
  // strand (SERVER_UNAVAILABLE) and the publish callback takes the failure-
  // alert arm -- reachability of the event uplink is proven separately by the
  // npc smoke path (--smoke-npc); what is locked here is the rerouting
  // semantics itself.
  auto npc_peer = chirp::network::ServerGatewayPeer::Create(
      io_, chirp::network::ServerGatewayPeer::Options{}, nullptr);

  auto alice = std::make_shared<MockSession>();
  chirp::chat::SendMessageRequest req;
  req.set_sender_id("alice");
  req.set_receiver_id("npc:merchant");
  req.set_channel_type(chirp::chat::PRIVATE);
  req.set_content("hello smith");
  EXPECT_EQ(SendReq(req, alice, nullptr, nullptr, /*hub_peer=*/npc_peer.get(),
                    /*npc_service_id=*/"npc-dialog"),
            chirp::common::OK);

  // OK reply = event accepted; an NPC is not a user: no local delivery and no
  // copy left in the offline queue.
  io_.poll();  // Publish callbacks queued on the strand (fail-fast arm)
  EXPECT_TRUE(store_->GetOfflineMessages("npc:merchant", chirp::chat::kDefaultOfflineSlot).empty());
}

// --- Internal-plane trust gate (SERVER_AUTH_REQ): ignore without secret / reject and close on bad secret ---

TEST_F(EnhancedSessionTest, ServerAuthGateIgnoresWithoutSecretAndRejectsBad) {
  auto session = std::make_shared<MockSession>();
  std::unordered_set<const chirp::network::Session*> trusted;

  chirp::game_server_gateway::ServerAuthRequest auth;
  auth.set_secret("shh");
  chirp::gateway::Packet pkt;
  pkt.set_msg_id(chirp::gateway::SERVER_AUTH_REQ);
  pkt.set_sequence(11);
  pkt.set_body(auth.SerializeAsString());

  // No secret configured: the frame is ignored (historical enhanced
  // behavior).
  EXPECT_FALSE(HandleServerAuth(pkt, session, "", &trusted));
  EXPECT_TRUE(session->sent.empty());
  EXPECT_TRUE(trusted.empty());

  // Correct secret: enters the trust set + OK reply, sequence carried back
  // unchanged.
  EXPECT_TRUE(HandleServerAuth(pkt, session, "shh", &trusted));
  EXPECT_EQ(trusted.count(session.get()), 1u);
  const auto resps = FramesOf(*session, chirp::gateway::SERVER_AUTH_RESP);
  ASSERT_EQ(resps.size(), 1u);
  chirp::game_server_gateway::ServerAuthResponse resp;
  ASSERT_TRUE(resp.ParseFromString(resps[0].body()));
  EXPECT_EQ(resp.code(), chirp::common::OK);
  EXPECT_GT(resp.server_time_ms(), 0);
  EXPECT_EQ(resps[0].sequence(), 11);
  EXPECT_FALSE(session->close_after_send);

  // Wrong secret: AUTH_FAILED, close right after replying (nothing may linger
  // in the gateway pipe), not added to the trust set.
  auto stranger = std::make_shared<MockSession>();
  auth.set_secret("nope");
  pkt.set_body(auth.SerializeAsString());
  EXPECT_TRUE(HandleServerAuth(pkt, stranger, "shh", &trusted));
  EXPECT_EQ(trusted.count(stranger.get()), 0u);
  const auto denies = FramesOf(*stranger, chirp::gateway::SERVER_AUTH_RESP);
  ASSERT_EQ(denies.size(), 1u);
  ASSERT_TRUE(resp.ParseFromString(denies[0].body()));
  EXPECT_EQ(resp.code(), chirp::common::AUTH_FAILED);
  EXPECT_TRUE(stranger->close_after_send);

  // Garbage body: parse failure gives the same AUTH_FAILED; the caller shape
  // with an empty trusted set is exercised too.
  auto garbage = std::make_shared<MockSession>();
  pkt.set_body(std::string("\xde\xad\xbe\xef", 4));
  EXPECT_TRUE(HandleServerAuth(pkt, garbage, "shh", nullptr));
  const auto bad = FramesOf(*garbage, chirp::gateway::SERVER_AUTH_RESP);
  ASSERT_EQ(bad.size(), 1u);
  ASSERT_TRUE(resp.ParseFromString(bad[0].body()));
  EXPECT_EQ(resp.code(), chirp::common::AUTH_FAILED);
}

// --- Login contract: JWT verification both ways + scaffold rejects empty token ---

TEST_F(EnhancedSessionTest, LoginVerifiesJwtBothWays) {
  const int64_t now_s = std::chrono::duration_cast<std::chrono::seconds>(
                            std::chrono::system_clock::now().time_since_epoch())
                            .count();
  chirp::common::LoginTokenVerifier verifier("jwt-s3cret");

  // Valid HS256 (sub=alice, exp in the future): logged in by sub.
  auto session = std::make_shared<MockSession>();
  chirp::auth::LoginRequest req;
  req.set_token(chirp::common::JwtSignHS256("alice", now_s - 10, "jwt-s3cret", now_s + 600));
  req.set_device_id("a1");
  req.set_platform("web");
  LoginReq(req, session, nullptr, &verifier);
  auto logins = FramesOf(*session, chirp::gateway::LOGIN_RESP);
  ASSERT_EQ(logins.size(), 1u);
  chirp::auth::LoginResponse ok_resp;
  ASSERT_TRUE(ok_resp.ParseFromString(logins[0].body()));
  EXPECT_EQ(ok_resp.code(), chirp::common::OK);
  EXPECT_EQ(ok_resp.user_id(), "alice");

  // Bad token: AUTH_FAILED; the token itself is never taken as identity.
  auto denied = std::make_shared<MockSession>();
  req.set_token("not-a-jwt");
  LoginReq(req, denied, nullptr, &verifier);
  logins = FramesOf(*denied, chirp::gateway::LOGIN_RESP);
  ASSERT_EQ(logins.size(), 1u);
  chirp::auth::LoginResponse deny;
  ASSERT_TRUE(deny.ParseFromString(logins[0].body()));
  EXPECT_EQ(deny.code(), chirp::common::AUTH_FAILED);
  EXPECT_TRUE(deny.user_id().empty());
  EXPECT_EQ(state_->GetUserId(denied), "");

  // In scaffold mode (no verifier) an empty token is an empty identity:
  // INVALID_PARAM.
  auto scaffold = std::make_shared<MockSession>();
  req.set_token("");
  LoginReq(req, scaffold);
  logins = FramesOf(*scaffold, chirp::gateway::LOGIN_RESP);
  ASSERT_EQ(logins.size(), 1u);
  chirp::auth::LoginResponse empty;
  ASSERT_TRUE(empty.ParseFromString(logins[0].body()));
  EXPECT_EQ(empty.code(), chirp::common::INVALID_PARAM);
}

// --- Login replay: offline messages replay after LOGIN_RESP, ack-capable endpoints track pending ---

TEST_F(EnhancedSessionTest, LoginMarksAckCapableAndRefillsOfflineTracked) {
  DeliveryAckManager::Config cfg;
  cfg.timeout_ms = 10000;
  DeliveryAckManager acks(io_, cfg, nullptr, nullptr);

  auto alice = std::make_shared<MockSession>();
  auto bob = std::make_shared<MockSession>();

  // Bob is offline: the private chat enters the offline queue.
  ASSERT_EQ(SendPrivate(alice, "alice", "bob", "offline refill", nullptr), chirp::common::OK);
  ASSERT_EQ(store_->GetOfflineMessages("bob", chirp::chat::kDefaultOfflineSlot).size(), 1u);

  // A login with supports_message_ack: the session is marked ack-capable
  // (later deliveries may go pending) and replay copies are Tracked the same
  // way -- an unacked replay is requeued rather than vanishing with the
  // connection.
  chirp::auth::LoginRequest req;
  req.set_token("bob");
  req.set_device_id("p1");
  req.set_platform("web");
  req.set_supports_message_ack(true);
  LoginReq(req, bob, nullptr, nullptr, &acks);

  const auto notifies = FramesOf(*bob, chirp::gateway::CHAT_MESSAGE_NOTIFY);
  ASSERT_EQ(notifies.size(), 1u);
  chirp::chat::ChatMessage msg;
  ASSERT_TRUE(msg.ParseFromString(notifies[0].body()));
  EXPECT_EQ(msg.content(), "offline refill");
  EXPECT_EQ(acks.pending_count(), 1u);
  EXPECT_TRUE(store_->GetOfflineMessages("bob", chirp::chat::kDefaultOfflineSlot).empty());
}

// --- Cross-instance delivery (Redis pub/sub callback): bad body / blocklist / no healthy session / fan-out ---

TEST_F(EnhancedSessionTest, CrossInstanceDeliveryFiltersAndFansOut) {
  chirp::common::Logger::Instance().SetLevel(chirp::common::Logger::Level::kError);
  chirp_test::InMemoryRedis redis;
  auto fake = std::make_unique<chirp_test::FakeRedisServer>(
      [&redis](const std::vector<std::string>& args) { return redis.Handle(args); });
  auto router =
      std::make_shared<chirp::network::MessageRouter>(io_, "127.0.0.1", fake->port());
  ASSERT_TRUE(router->Start());

  auto bob = std::make_shared<MockSession>();
  chirp::auth::LoginRequest lreq;
  lreq.set_token("bob");
  lreq.set_device_id("p1");
  lreq.set_platform("web");
  LoginReq(lreq, bob, router);

  const std::string channel = chirp::network::RouterChannels::UserChat("bob");
  auto notify_count = [&] { return FramesOf(*bob, chirp::gateway::CHAT_MESSAGE_NOTIFY).size(); };
  auto make_msg = [](const std::string& sender, const std::string& content) {
    chirp::chat::ChatMessage msg;
    msg.set_message_id("m-" + content);
    msg.set_sender_id(sender);
    msg.set_receiver_id("bob");
    msg.set_channel_type(chirp::chat::PRIVATE);
    msg.set_channel_id("x|bob");
    msg.set_content(content);
    return msg;
  };
  // Deliver until the predicate holds: pushes made before the subscriber's
  // connection is established are lost, so retry rides out the connection
  // race. io_ has no standing work, so run_for returns immediately -- poll to
  // drain ready handlers plus sleep while waiting for the subscriber thread
  // to post the message in.
  auto settle = [&](int ms) {
    for (int i = 0; i < ms / 5; ++i) {
      io_.poll();
      io_.restart();  // After draining, the io is stopped and later polls are no-ops -- it must be restarted
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
  };
  auto deliver_until = [&](const chirp::chat::ChatMessage& msg, size_t want) {
    for (int i = 0; i < 100 && notify_count() < want; ++i) {
      fake->Publish(channel, msg.SerializeAsString());
      settle(50);
    }
    return notify_count() == want;
  };

  // First prove the link is alive: a valid message fans out to every healthy
  // session on this instance.
  const auto good = make_msg("dave", "live from dave");
  ASSERT_TRUE(deliver_until(good, 1u));

  // Bad body: parse failure dropped silently, the link is unharmed.
  fake->Publish(channel, std::string("\xde\xad\xbe\xef", 4));
  settle(150);
  EXPECT_EQ(notify_count(), 1u);

  // Blocklist: bob blocked the sender, so cross-instance delivery stops here
  // (the blocked state is not exposed).
  ASSERT_TRUE(delivery_prefs_.BlockUser("bob", "eve"));
  fake->Publish(channel, make_msg("eve", "blocked").SerializeAsString());
  settle(150);
  EXPECT_EQ(notify_count(), 1u);

  // A half-closed connection is not a healthy delivery target: nobody to
  // deliver to, dropped.
  bob->half_closed = true;
  fake->Publish(channel, make_msg("cara", "half closed").SerializeAsString());
  settle(150);
  bob->half_closed = false;
  EXPECT_EQ(notify_count(), 1u);

  router->Stop();
}

// --- History paging: GetPageBefore mapped back to the protocol (recalled tombstones and reply fields included) ---

TEST_F(EnhancedSessionTest, GetHistoryServesPaginationAndTombstones) {
  LiveHistoryRecall live;
  StartLiveHistory(live);
  auto alice = std::make_shared<MockSession>();
  Login(alice, "alice", "a1", 1);

  std::string m1;
  ASSERT_EQ(SendPrivate(alice, "alice", "bob", "one", &m1, live.store,
                        live.recall.handlers.get()),
            chirp::common::OK);
  // A message replying to m1: history read-back must carry
  // reply_to_message_id.
  chirp::chat::SendMessageRequest req;
  req.set_sender_id("alice");
  req.set_receiver_id("bob");
  req.set_channel_type(chirp::chat::PRIVATE);
  req.set_content("two");
  req.set_reply_to_message_id(m1);
  std::string m2;
  ASSERT_EQ(SendReq(req, alice, live.store, live.recall.handlers.get(),
                    nullptr, "", nullptr, "", nullptr, nullptr, &m2),
            chirp::common::OK);
  std::string m3;
  ASSERT_EQ(SendPrivate(alice, "alice", "bob", "three", &m3, live.store,
                        live.recall.handlers.get()),
            chirp::common::OK);
  ASSERT_EQ(Recall(alice, m2, "alice", false, live.recall.handlers.get()).code(),
            chirp::common::OK);

  auto retriever = std::make_shared<chirp::chat::PaginatedHistoryRetriever>(live.store);
  chirp::chat::GetHistoryRequest history_req;
  history_req.set_channel_id("alice|bob");
  history_req.set_channel_type(chirp::chat::PRIVATE);
  history_req.set_user_id("alice");  // history reads are identity-checked
  history_req.set_limit(2);
  HandleGetHistory(history_req, alice, retriever, /*supports_gzip=*/false, /*seq=*/5, "alice");

  const auto resps = FramesOf(*alice, chirp::gateway::GET_HISTORY_RESP);
  ASSERT_EQ(resps.size(), 1u);
  chirp::chat::GetHistoryResponse resp;
  ASSERT_TRUE(resp.ParseFromString(resps[0].body()));
  EXPECT_EQ(resp.code(), chirp::common::OK);
  EXPECT_TRUE(resp.has_more());
  ASSERT_EQ(resp.messages_size(), 2);

  auto by_id = [&](const std::string& id) -> const chirp::chat::ChatMessage* {
    for (const auto& m : resp.messages()) {
      if (m.message_id() == id) {
        return &m;
      }
    }
    return nullptr;
  };
  // Recalled tombstones map as usual: flag set + body wiped.
  const auto* tomb = by_id(m2);
  ASSERT_TRUE(tomb != nullptr);
  EXPECT_TRUE(tomb->is_recalled());
  EXPECT_TRUE(tomb->content().empty());
  EXPECT_EQ(tomb->sender_id(), "alice");
  // Regular entries carry all fields (reply chain included).
  const auto* latest = by_id(m3);
  ASSERT_TRUE(latest != nullptr);
  EXPECT_FALSE(latest->is_recalled());
  EXPECT_EQ(latest->content(), "three");
  const auto* reply = by_id(m1);
  if (reply != nullptr) {  // With limit=2 an older entry may fall outside the page
    EXPECT_EQ(reply->reply_to_message_id(), "");
  }
}

// Audit fix: enhanced GET_HISTORY runs the basic validator - an empty or
// mismatched identity is refused with AUTH_FAILED before any store lookup -
// and the page size clamps instead of reaching the store raw.
TEST_F(EnhancedSessionTest, GetHistoryRejectsUnbackedIdentityAndClampsPage) {
  LiveHistoryRecall live;
  StartLiveHistory(live);
  auto alice = std::make_shared<MockSession>();
  Login(alice, "alice", "a1", 1);
  std::string m1;
  ASSERT_EQ(SendPrivate(alice, "alice", "bob", "one", &m1, live.store,
                        live.recall.handlers.get()),
            chirp::common::OK);
  auto retriever = std::make_shared<chirp::chat::PaginatedHistoryRetriever>(live.store);

  // Empty authenticated identity (never logged in): AUTH_FAILED.
  chirp::chat::GetHistoryRequest req;
  req.set_channel_id("alice|bob");
  req.set_channel_type(chirp::chat::PRIVATE);
  req.set_user_id("alice");
  req.set_limit(10);
  HandleGetHistory(req, alice, retriever, /*supports_gzip=*/false, /*seq=*/5, "");
  const auto empty_user = FramesOf(*alice, chirp::gateway::GET_HISTORY_RESP);
  ASSERT_EQ(empty_user.size(), 1u);
  chirp::chat::GetHistoryResponse resp;
  ASSERT_TRUE(resp.ParseFromString(empty_user[0].body()));
  EXPECT_EQ(resp.code(), chirp::common::AUTH_FAILED);
  EXPECT_FALSE(resp.has_more());

  // Claiming someone else's identity: AUTH_FAILED, again without store work.
  HandleGetHistory(req, alice, retriever, /*supports_gzip=*/false, /*seq=*/6, "mallory");
  const auto forged = FramesOf(*alice, chirp::gateway::GET_HISTORY_RESP);
  ASSERT_EQ(forged.size(), 2u);
  ASSERT_TRUE(resp.ParseFromString(forged[1].body()));
  EXPECT_EQ(resp.code(), chirp::common::AUTH_FAILED);

  // Hostile page sizes (zero, negative, int32 max) clamp to the sane window
  // and answer OK with the seeded page instead of fanning out. Frames
  // accumulate on the session, so the expected count grows with the loop.
  const std::vector<int32_t> bad_limits = {0, -5, std::numeric_limits<int32_t>::max()};
  for (size_t i = 0; i < bad_limits.size(); ++i) {
    req.set_limit(bad_limits[i]);
    HandleGetHistory(req, alice, retriever, /*supports_gzip=*/false, /*seq=*/7, "alice");
    const auto clamped = FramesOf(*alice, chirp::gateway::GET_HISTORY_RESP);
    ASSERT_EQ(clamped.size(), 3u + i);
    chirp::chat::GetHistoryResponse ok_resp;
    ASSERT_TRUE(ok_resp.ParseFromString(clamped[2u + i].body()));
    EXPECT_EQ(ok_resp.code(), chirp::common::OK);
    EXPECT_EQ(ok_resp.messages_size(), 1);
  }
}

// Audit fix 2026-11-12: history permission must not read the client's
// channel_type. The hybrid store keys Redis history by channel id alone, so the
// minted pair "alice|bob" is private storage no matter what type a request
// claims — a third party reporting TEAM over that id would otherwise read a
// private conversation (cross-type privilege escalation).
TEST_F(EnhancedSessionTest, HistoryNamespaceIgnoresReportedChannelType) {
  LiveHistoryRecall live;
  StartLiveHistory(live);
  auto alice = std::make_shared<MockSession>();
  Login(alice, "alice", "a1", 1);
  std::string mid;
  ASSERT_EQ(SendPrivate(alice, "alice", "bob", "between alice and bob", &mid, live.store,
                        live.recall.handlers.get()),
            chirp::common::OK);
  auto retriever =
      std::make_shared<chirp::chat::PaginatedHistoryRetriever>(live.store);

  // A third party reporting a group type over the private pair: refused by the
  // id's shape, not by the identity gate (carol == the authenticated user).
  auto mallory = std::make_shared<MockSession>();
  chirp::chat::GetHistoryRequest req;
  req.set_user_id("carol");
  req.set_channel_type(chirp::chat::TEAM);
  req.set_channel_id("alice|bob");
  req.set_limit(10);
  HandleGetHistory(req, mallory, retriever, /*supports_gzip=*/false, /*seq=*/8, "carol");
  const auto denied = FramesOf(*mallory, chirp::gateway::GET_HISTORY_RESP);
  ASSERT_EQ(denied.size(), 1u);
  chirp::chat::GetHistoryResponse denied_resp;
  ASSERT_TRUE(denied_resp.ParseFromString(denied[0].body()));
  EXPECT_EQ(denied_resp.code(), chirp::common::AUTH_FAILED);
  EXPECT_EQ(denied_resp.messages_size(), 0);

  // A real participant is admitted by the id's shape, wrong type report or not.
  req.set_user_id("alice");
  req.set_channel_type(chirp::chat::TEAM);
  HandleGetHistory(req, mallory, retriever, /*supports_gzip=*/false, /*seq=*/9, "alice");
  const auto allowed = FramesOf(*mallory, chirp::gateway::GET_HISTORY_RESP);
  ASSERT_EQ(allowed.size(), 2u);
  chirp::chat::GetHistoryResponse allowed_resp;
  ASSERT_TRUE(allowed_resp.ParseFromString(allowed[1].body()));
  EXPECT_EQ(allowed_resp.code(), chirp::common::OK);
  ASSERT_EQ(allowed_resp.messages_size(), 1);
  EXPECT_EQ(allowed_resp.messages(0).content(), "between alice and bob");

  // Send side: a group-typed send may not plant into the private namespace.
  auto carol = std::make_shared<MockSession>();
  Login(carol, "carol", "c1", 2);
  chirp::chat::SendMessageRequest plant;
  plant.set_sender_id("carol");
  plant.set_channel_type(chirp::chat::TEAM);
  plant.set_channel_id("alice|bob");
  plant.set_content("planted");
  InvokeSendMessage(plant, carol, state_, live.store, tracker_, /*acks=*/nullptr,
                    &delivery_prefs_, router_, /*hub_peer=*/nullptr,
                    /*npc_service_id=*/"", /*npc_prefix=*/"npc:",
                    /*spoke_link=*/nullptr, /*spoke_game_id=*/"",
                    live.recall.handlers.get(), /*directory=*/nullptr,
                    /*hub=*/nullptr, /*groups=*/nullptr, /*reactions=*/nullptr,
                    &friend_graph_, /*seq=*/3);
  const auto plant_resps = FramesOf(*carol, chirp::gateway::SEND_MESSAGE_RESP);
  ASSERT_EQ(plant_resps.size(), 1u);
  chirp::chat::SendMessageResponse plant_resp;
  ASSERT_TRUE(plant_resp.ParseFromString(plant_resps[0].body()));
  EXPECT_EQ(plant_resp.code(), chirp::common::INVALID_PARAM);

  // The private history is untouched: a fresh read as alice still sees
  // exactly the one real message and nothing planted.
  auto verifier = std::make_shared<MockSession>();
  req.set_user_id("alice");
  req.set_channel_type(chirp::chat::TEAM);
  req.set_limit(10);
  HandleGetHistory(req, verifier, retriever, /*supports_gzip=*/false, /*seq=*/10, "alice");
  const auto after = FramesOf(*verifier, chirp::gateway::GET_HISTORY_RESP);
  ASSERT_EQ(after.size(), 1u);
  chirp::chat::GetHistoryResponse after_resp;
  ASSERT_TRUE(after_resp.ParseFromString(after[0].body()));
  EXPECT_EQ(after_resp.code(), chirp::common::OK);
  ASSERT_EQ(after_resp.messages_size(), 1);
  EXPECT_EQ(after_resp.messages(0).content(), "between alice and bob");
}

// --- Paging: assert the actual window per request, >200 entries verify the cap ---

TEST_F(EnhancedSessionTest, GetHistoryWindowAndPageSizeCapWithLargeHistory) {
  LiveHistoryRecall live;
  StartLiveHistory(live);
  auto alice = std::make_shared<MockSession>();
  Login(alice, "alice", "a1", 1);

  // Deterministic seed: 250 entries with staggered second timestamps pushed
  // straight into the Redis hot layer (the same layer production sends use;
  // the MySQL async writes never land because the io does not run). Explicit
  // timestamps avoid same-millisecond ties dropping entries from before
  // paging.
  for (int i = 1; i <= 250; ++i) {
    chirp::chat::MessageData seeded;
    seeded.message_id = "s" + std::to_string(i);
    seeded.sender_id = "alice";
    seeded.receiver_id = "bob";
    seeded.channel_id = "alice|bob";
    seeded.channel_type = 0;
    seeded.content = "body " + std::to_string(i);
    seeded.timestamp = 1000 + i;
    live.store->StoreMessageAsync(seeded, nullptr);
  }
  auto retriever =
      std::make_shared<chirp::chat::PaginatedHistoryRetriever>(live.store);

  chirp::chat::GetHistoryRequest req;
  req.set_user_id("alice");
  req.set_channel_type(chirp::chat::PRIVATE);
  req.set_channel_id("alice|bob");

  // Cap: INT32_MAX clamps to 200; exactly the newest 200 entries come back
  // (s51..s250, in ascending time order).
  req.set_limit(std::numeric_limits<int32_t>::max());
  HandleGetHistory(req, alice, retriever, /*supports_gzip=*/false, /*seq=*/1, "alice");
  const auto capped = FramesOf(*alice, chirp::gateway::GET_HISTORY_RESP);
  ASSERT_EQ(capped.size(), 1u);
  chirp::chat::GetHistoryResponse resp;
  ASSERT_TRUE(resp.ParseFromString(capped[0].body()));
  ASSERT_EQ(resp.code(), chirp::common::OK);
  ASSERT_EQ(resp.messages_size(), 200);
  EXPECT_TRUE(resp.has_more());
  EXPECT_EQ(resp.messages(0).message_id(), "s51");
  EXPECT_EQ(resp.messages(199).message_id(), "s250");

  // Actual window per request: the Redis hot-layer arm takes only the newest
  // limit-entry tail window, and the before cursor applies a strict
  // less-than filter inside it; a window short of limit falls through to the
  // MySQL cold layer (the production backstop -- this test's io does not run
  // so the cold layer never lands, hence only the hot layer's determinable
  // contract is pinned).
  auto read_window = [&](int64_t before, int seq) {
    req.set_before_timestamp(before);
    HandleGetHistory(req, alice, retriever, /*supports_gzip=*/false, seq, "alice");
    const auto frames = FramesOf(*alice, chirp::gateway::GET_HISTORY_RESP);
    chirp::chat::GetHistoryResponse page_resp;
    EXPECT_TRUE(page_resp.ParseFromString(frames.back().body()));
    EXPECT_EQ(page_resp.code(), chirp::common::OK);
    return page_resp;
  };

  // First page with no cursor: exactly the newest 30 entries (s221..s250),
  // ascending time order, has_more reported truthfully.
  req.set_limit(30);
  const auto first = read_window(0, 2);
  ASSERT_EQ(first.messages_size(), 30);
  EXPECT_EQ(first.messages(0).message_id(), "s221");
  EXPECT_EQ(first.messages(29).message_id(), "s250");
  EXPECT_TRUE(first.messages(0).timestamp() < first.messages(29).timestamp());
  EXPECT_TRUE(first.has_more());

  // Cursor inside the window: before=1230 filters out s230..s250 (ts>=1230),
  // leaving exactly 9 entries.
  const auto middle = read_window(1230, 3);
  ASSERT_EQ(middle.messages_size(), 9);
  EXPECT_EQ(middle.messages(0).message_id(), "s221");
  EXPECT_EQ(middle.messages(8).message_id(), "s229");
  EXPECT_TRUE(middle.has_more());

  // Cursor stuck at the oldest window entry (s221, ts=1221): strict
  // less-than excludes everything and the hot-layer window is empty -- the
  // older s220..s1 can only be picked up by the cold layer (the production
  // path); the empty window is pinned truthfully here.
  const auto exhausted = read_window(1221, 4);
  EXPECT_EQ(exhausted.messages_size(), 0);
  EXPECT_FALSE(exhausted.has_more());
}

// --- GET_HISTORY_V2: explicit downgrade (INVALID_PARAM) until the cursor surface is implemented ---

TEST_F(EnhancedSessionTest, GetHistoryV2AlwaysRejects) {
  auto session = std::make_shared<MockSession>();
  HandleGetHistoryV2("{}", session, /*seq=*/3);

  const auto resps = FramesOf(*session, chirp::gateway::GET_HISTORY_V2_RESP);
  ASSERT_EQ(resps.size(), 1u);
  chirp::chat::GetHistoryResponse resp;
  ASSERT_TRUE(resp.ParseFromString(resps[0].body()));
  EXPECT_EQ(resp.code(), chirp::common::INVALID_PARAM);
  EXPECT_FALSE(resp.has_more());
  EXPECT_EQ(resps[0].sequence(), 3);
}

// --- Three empty-list boundaries of recall member resolution (notify is silent when the channel has no ledger membership source) ---

TEST_F(EnhancedSessionTest, RecallMemberResolutionEdgesStaySilent) {
  chirp::common::Logger::Instance().SetLevel(chirp::common::Logger::Level::kError);
  // World-channel recall opened up: a non-private channel has no member
  // ledger, members returns an empty list.
  chirp::chat::EditConfig cfg;
  cfg.recall_channel_types = {chirp::chat::PRIVATE, chirp::chat::GUILD, chirp::chat::WORLD};
  EnhancedRecallRuntime rt = MakeEnhancedRecallRuntime(state_, store_, cfg);

  auto alice = std::make_shared<MockSession>();
  auto bob = std::make_shared<MockSession>();
  Login(alice, "alice", "a1", 1);
  Login(bob, "bob", "p1", 2);

  // World channel: members' non-private branch -- recall succeeds but nobody
  // is available to notify.
  chirp::chat::SendMessageRequest world_req;
  world_req.set_sender_id("alice");
  world_req.set_channel_type(chirp::chat::WORLD);
  world_req.set_channel_id("world");
  world_req.set_content("world hello");
  std::string world_mid;
  ASSERT_EQ(SendReq(world_req, alice, nullptr, rt.handlers.get(), nullptr, "", nullptr, "",
                    nullptr, nullptr, &world_mid),
            chirp::common::OK);
  EXPECT_EQ(Recall(alice, world_mid, "alice", false, rt.handlers.get()).code(),
            chirp::common::OK);

  // Sending to self ("alice|alice"): the peer is the excluder himself, the
  // member list is empty.
  std::string self_mid;
  ASSERT_EQ(SendPrivate(alice, "alice", "alice", "note to self", &self_mid, nullptr,
                        rt.handlers.get()),
            chirp::common::OK);
  EXPECT_EQ(Recall(alice, self_mid, "alice", false, rt.handlers.get()).code(),
            chirp::common::OK);

  // All three recalls succeed, yet not one MESSAGE_DELETED_NOTIFY reaches the
  // online bob.
  EXPECT_EQ(FramesOf(*bob, chirp::gateway::MESSAGE_DELETED_NOTIFY).size(), 0u);
}

// --- Game plane: friend DM injected into the spoke via binding + group-channel spoke uplink ---

TEST_F(EnhancedSessionTest, FriendRelayIntoGameAndSpokeUplink) {
  chirp::common::Logger::Instance().SetLevel(chirp::common::Logger::Level::kError);
  // hub+link exclusively own one local io (isolated from the fixture's io, so
  // neither drains the other's work).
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
  // registered's thread contract lives on the link's io -- read via post to
  // avoid a racy direct read.
  auto registered_on_io = [&] {
    auto task = std::make_shared<std::packaged_task<bool()>>([&] { return link->registered(); });
    asio::post(io, [task] { (*task)(); });
    return task->get_future().get();
  };
  ASSERT_TRUE(WaitFor(registered_on_io));

  // Bob is bound to his game42 identity: the friend-DM mirror injection
  // follows the binding.
  chirp::chat::PlayerDirectory directory(chirp::chat::PlayerDirectory::Options{});
  chirp::game_server_gateway::BindPlayerIdentityRequest bind;
  bind.set_binding_id("b1");
  bind.set_player_id("bob");
  bind.set_game_id("game42");
  bind.set_game_user_id("u-1");
  ASSERT_EQ(directory.HandleBindPlayerIdentity(bind).code(), chirp::common::OK);

  // Private chat alice->bob + directory/hub: local delivery proceeds as
  // usual and the game mirror is injected into the spoke.
  auto alice = std::make_shared<MockSession>();
  Login(alice, "alice", "a1", 1);
  chirp::chat::SendMessageRequest dm;
  dm.set_sender_id("alice");
  dm.set_receiver_id("bob");
  dm.set_channel_type(chirp::chat::PRIVATE);
  dm.set_content("hi in game too");
  ASSERT_EQ(SendReq(dm, alice, nullptr, nullptr, nullptr, "", nullptr, "", &directory,
                    hub.get()),
            chirp::common::OK);
  ASSERT_TRUE(WaitFor([&] {
    std::lock_guard<std::mutex> lock(inject_mu);
    return injects.size() == 1u;
  }));
  {
    std::lock_guard<std::mutex> lock(inject_mu);
    EXPECT_EQ(injects[0].channel_id(), "u-1");  // Target is the bound game identity
    EXPECT_EQ(injects[0].sender_id(), "alice");
    EXPECT_EQ(injects[0].content(), "hi in game too");
  }

  // Group channel + registered spoke: CHANNEL_MESSAGE_NOTIFY goes up to the
  // hub (spoke mode).
  chirp::chat::SendMessageRequest guild;
  guild.set_sender_id("alice");
  guild.set_channel_type(chirp::chat::GUILD);
  guild.set_channel_id("guild_1");
  guild.set_content("guild hello");
  ASSERT_EQ(SendReq(guild, alice, nullptr, nullptr, nullptr, "", link.get(), "game42"),
            chirp::common::OK);
  ASSERT_TRUE(WaitFor([&] {
    std::lock_guard<std::mutex> lock(plane_mu);
    return uplinks.size() == 1u;
  }));
  {
    std::lock_guard<std::mutex> lock(plane_mu);
    EXPECT_EQ(uplinks[0].game_id(), "game42");
    EXPECT_EQ(uplinks[0].channel_id(), "guild_1");
    ASSERT_TRUE(uplinks[0].has_message());
    EXPECT_EQ(uplinks[0].message().content(), "guild hello");
  }

  link->Stop();
  hub->Stop();
  watchdog->cancel();
  io.stop();
  runner.join();
}

// --- Coverage batch 23: main_enhanced's MySQL initialization gate (process-level rc==1) ---
//
// HybridMessageStore::Initialize gates on MySQL first (failure makes the
// whole thing false; redis is only a warning) and main_enhanced returns 1 on
// false. This TU links the fake MySQL implementation
// (chirp_fake_deps_include), so no real database and no dialing are needed:
// making the fake's connect fail deterministically reaches rc==1. The
// redis/mysql entries in argv still point at loopback dead ports, purely for
// wiring-path hygiene.
TEST(EnhancedMainTest, MysqlInitializeFailureExitsOne) {
  chirp::common::Logger::Instance().SetLevel(chirp::common::Logger::Level::kError);
  chirp_test::fake_mysql::SetConnectShouldFail(true);
  struct FakeReset {
    ~FakeReset() { chirp_test::fake_mysql::Reset(); }
  } fake_reset;

  const uint16_t port = [] {
    asio::io_context io;
    asio::ip::tcp::acceptor a(io, asio::ip::tcp::endpoint(asio::ip::tcp::v4(), 0));
    return static_cast<uint16_t>(a.local_endpoint().port());
  }();
  const std::vector<std::string> args = {
      "chat", "--port", std::to_string(port),
      "--ws_port", std::to_string(static_cast<uint16_t>(port + 1)),
      "--redis_host", "127.0.0.1", "--redis_port", "1",
      "--mysql_host", "127.0.0.1", "--mysql_port", "1"};
  std::vector<std::unique_ptr<char[]>> holds;
  std::vector<char*> argv;
  for (const auto& a : args) {
    auto buf = std::make_unique<char[]>(a.size() + 1);
    std::memcpy(buf.get(), a.c_str(), a.size() + 1);
    argv.push_back(buf.get());
    holds.push_back(std::move(buf));
  }

  std::atomic<int> rc{12345};
  std::thread runner([&] {
    rc = chirp_chat_enhanced_main(static_cast<int>(argv.size()), argv.data());
  });
  bool exited = false;
  for (int i = 0; i < 2500 && !exited; ++i) {
    exited = rc.load() != 12345;
    if (!exited) {
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
  }
  ASSERT_TRUE(exited) << "main_enhanced never returned from the store gate";
  EXPECT_EQ(rc.load(), 1);
  runner.join();
}

// --- Lexicon push: shared unit (fetch guards / policy mirroring / broadcast collection) ---

TEST_F(EnhancedSessionTest, WordFilterFetchGuardsPolicyMirrorAndNullFilter) {
  chirp::chat::WordFilter empty(chirp::chat::WordFilterOptions{});
  auto alice = std::make_shared<MockSession>();

  chirp::gateway::Packet pkt;
  pkt.set_msg_id(chirp::gateway::WORD_FILTER_FETCH_REQ);
  pkt.set_sequence(3);
  chirp::chat::WordFilterFetchRequest req;
  pkt.set_body(req.SerializeAsString());

  // Unauthenticated (no such session in the registry) -> AUTH_FAILED.
  chirp::chat::HandleWordFilterFetch(pkt, alice, &empty, state_->GetUserId(alice));
  {
    const auto frames = FramesOf(*alice, chirp::gateway::WORD_FILTER_FETCH_RESP);
    ASSERT_EQ(frames.size(), 1u);
    EXPECT_EQ(frames[0].sequence(), 3);
    chirp::chat::WordFilterFetchResponse resp;
    ASSERT_TRUE(resp.ParseFromString(frames[0].body()));
    EXPECT_EQ(resp.code(), chirp::common::AUTH_FAILED);
  }

  ASSERT_EQ(state_->AddSession("alice", "web", "s1", alice, "web"), nullptr);
  // An unloaded filter -> OK / version 0 / enabled false / empty text.
  chirp::chat::HandleWordFilterFetch(pkt, alice, &empty, state_->GetUserId(alice));
  {
    const auto frames = FramesOf(*alice, chirp::gateway::WORD_FILTER_FETCH_RESP);
    ASSERT_EQ(frames.size(), 2u);
    chirp::chat::WordFilterFetchResponse resp;
    ASSERT_TRUE(resp.ParseFromString(frames[1].body()));
    EXPECT_EQ(resp.code(), chirp::common::OK);
    EXPECT_EQ(resp.lexicon().version(), 0);
    EXPECT_FALSE(resp.lexicon().enabled());
  }

  // Policy mirroring: reject / record enter the enum verbatim (the policy is
  // carried even when enabled=false).
  chirp::chat::WordFilterOptions reject_opts;
  reject_opts.policy = chirp::chat::WordFilterPolicy::kReject;
  chirp::chat::WordFilter rejector(reject_opts);
  chirp::chat::HandleWordFilterFetch(pkt, alice, &rejector, "alice");
  chirp::chat::WordFilterOptions record_opts;
  record_opts.policy = chirp::chat::WordFilterPolicy::kRecord;
  chirp::chat::WordFilter recorder(record_opts);
  chirp::chat::HandleWordFilterFetch(pkt, alice, &recorder, "alice");
  {
    const auto frames = FramesOf(*alice, chirp::gateway::WORD_FILTER_FETCH_RESP);
    ASSERT_EQ(frames.size(), 4u);
    chirp::chat::WordFilterFetchResponse resp;
    ASSERT_TRUE(resp.ParseFromString(frames[2].body()));
    EXPECT_EQ(resp.lexicon().policy(), chirp::chat::WORD_FILTER_POLICY_REJECT);
    ASSERT_TRUE(resp.ParseFromString(frames[3].body()));
    EXPECT_EQ(resp.lexicon().policy(), chirp::chat::WORD_FILTER_POLICY_RECORD);
  }

  // Null filter (a process shape with no lexicon wired): the proto defaults
  // carry the meaning, no crash.
  chirp::chat::HandleWordFilterFetch(pkt, alice, nullptr, "alice");
  {
    const auto frames = FramesOf(*alice, chirp::gateway::WORD_FILTER_FETCH_RESP);
    ASSERT_EQ(frames.size(), 5u);
    chirp::chat::WordFilterFetchResponse resp;
    ASSERT_TRUE(resp.ParseFromString(frames[4].body()));
    EXPECT_EQ(resp.code(), chirp::common::OK);
    EXPECT_EQ(resp.lexicon().version(), 0);
  }
}

TEST_F(EnhancedSessionTest, WordFilterBroadcastSkipsExpiredSessionsAndEmptyRegistry) {
  chirp::chat::WordFilter filter(chirp::chat::WordFilterOptions{});
  // Empty registry: early exit, no crash.
  chirp::chat::BroadcastWordFilterUpdate(state_->registry, filter);

  auto alive = std::make_shared<MockSession>();
  ASSERT_EQ(state_->AddSession("alice", "web", "s1", alive, "web"), nullptr);
  auto dying = std::make_shared<MockSession>();
  ASSERT_EQ(state_->AddSession("bob", "web", "s2", dying, "web"), nullptr);
  dying.reset();  // Dead weak_ptr: skipped during collection, the session is not artificially kept alive

  chirp::chat::BroadcastWordFilterUpdate(state_->registry, filter);
  const auto frames = FramesOf(*alive, chirp::gateway::WORD_FILTER_UPDATE_NOTIFY);
  ASSERT_EQ(frames.size(), 1u);
  EXPECT_EQ(frames[0].sequence(), 0);  // Push sequence is always 0
  chirp::chat::WordFilterUpdateNotify notify;
  ASSERT_TRUE(notify.ParseFromString(frames[0].body()));
  EXPECT_FALSE(notify.lexicon().enabled());
}

// --- Group moderator mute: the enhanced send gate (same semantics as basic, the message enters no storage layer) ---

TEST_F(EnhancedSessionTest, GroupMuteBlocksGuildSendBeforeStore) {
  chirp::chat::GroupManager groups;
  std::vector<std::string> mute_notifies;
  chirp::chat::GroupHandlers handlers(
      groups,
      [&mute_notifies](const std::string& user_id, chirp::gateway::MsgID msg_id,
                       const google::protobuf::Message& /*body*/) {
        if (msg_id == chirp::gateway::GROUP_MEMBER_MUTED_NOTIFY) {
          mute_notifies.push_back(user_id);
        }
        return true;
      });
  const std::string gid = groups.CreateGroup("alice", "g", "", "", 0, {"alice", "bob"});
  chirp::chat::SetGroupMuteRequest mute;
  mute.set_group_id(gid);
  mute.set_target_user_id("bob");
  mute.set_duration_sec(600);
  ASSERT_EQ(handlers.HandleSetGroupMute(mute, "alice").code(), chirp::common::OK);
  EXPECT_EQ(mute_notifies.size(), 2u);  // All online group members (alice+bob)

  auto sender = std::make_shared<MockSession>();
  chirp::chat::SendMessageRequest req;
  req.set_sender_id("bob");
  req.set_channel_type(chirp::chat::GUILD);
  req.set_channel_id(gid);
  req.set_content("muted words");
  InvokeSendMessage(req, sender, state_, store_, tracker_, /*acks=*/nullptr,
                    &delivery_prefs_, router_, /*hub_peer=*/nullptr, /*npc_service_id=*/"",
                    /*npc_prefix=*/"npc:", /*spoke_link=*/nullptr, /*spoke_game_id=*/"",
                    /*edits=*/nullptr, /*directory=*/nullptr, /*hub=*/nullptr, /*groups=*/&handlers,
                    /*reactions=*/nullptr, &friend_graph_, /*seq=*/1);
  const auto resps = FramesOf(*sender, chirp::gateway::SEND_MESSAGE_RESP);
  ASSERT_EQ(resps.size(), 1u);
  chirp::chat::SendMessageResponse resp;
  ASSERT_TRUE(resp.ParseFromString(resps[0].body()));
  EXPECT_EQ(resp.code(), chirp::common::MUTED);
  EXPECT_TRUE(resp.message_id().empty());  // No message id minted: the gate sits before storage

  // Off-ledger channels (the Redis fan-out path) skip this gate: the same
  // sender on a non-ledger channel is admitted as usual.
  chirp::chat::SendMessageRequest world = req;
  world.set_channel_id("world-1");
  InvokeSendMessage(world, sender, state_, store_, tracker_, /*acks=*/nullptr,
                    &delivery_prefs_, router_, /*hub_peer=*/nullptr, /*npc_service_id=*/"",
                    /*npc_prefix=*/"npc:", /*spoke_link=*/nullptr, /*spoke_game_id=*/"",
                    /*edits=*/nullptr, /*directory=*/nullptr, /*hub=*/nullptr, /*groups=*/&handlers,
                    /*reactions=*/nullptr, &friend_graph_, /*seq=*/2);
  const auto world_resps = FramesOf(*sender, chirp::gateway::SEND_MESSAGE_RESP);
  ASSERT_EQ(world_resps.size(), 2u);
  chirp::chat::SendMessageResponse world_resp;
  ASSERT_TRUE(world_resp.ParseFromString(world_resps[1].body()));
  EXPECT_EQ(world_resp.code(), chirp::common::OK);

  // After unmute, the same channel works again.
  chirp::chat::SetGroupMuteRequest unmute;
  unmute.set_group_id(gid);
  unmute.set_target_user_id("bob");
  ASSERT_EQ(handlers.HandleSetGroupMute(unmute, "alice").code(), chirp::common::OK);
  InvokeSendMessage(req, sender, state_, store_, tracker_, /*acks=*/nullptr,
                    &delivery_prefs_, router_, /*hub_peer=*/nullptr, /*npc_service_id=*/"",
                    /*npc_prefix=*/"npc:", /*spoke_link=*/nullptr, /*spoke_game_id=*/"",
                    /*edits=*/nullptr, /*directory=*/nullptr, /*hub=*/nullptr, /*groups=*/&handlers,
                    /*reactions=*/nullptr, &friend_graph_, /*seq=*/3);
  const auto resumed = FramesOf(*sender, chirp::gateway::SEND_MESSAGE_RESP);
  ASSERT_EQ(resumed.size(), 3u);
  chirp::chat::SendMessageResponse resumed_resp;
  ASSERT_TRUE(resumed_resp.ParseFromString(resumed[2].body()));
  EXPECT_EQ(resumed_resp.code(), chirp::common::OK);
}

// --- Group-channel membership gate: ledger channels reject non-member sends (web e2e permission reply-code contract) ---

TEST_F(EnhancedSessionTest, GroupChannelRejectsNonMemberSend) {
  chirp::chat::GroupManager groups;
  chirp::chat::GroupHandlers handlers(
      groups,
      [](const std::string&, chirp::gateway::MsgID, const google::protobuf::Message&) {
        return true;
      });
  const std::string gid = groups.CreateGroup("alice", "g", "", "", 0, {"alice"});

  auto sender = std::make_shared<MockSession>();
  chirp::chat::SendMessageRequest req;
  req.set_sender_id("carol");
  req.set_channel_type(chirp::chat::GUILD);
  req.set_channel_id(gid);
  req.set_content("outsider words");
  InvokeSendMessage(req, sender, state_, store_, tracker_, /*acks=*/nullptr,
                    &delivery_prefs_, router_, /*hub_peer=*/nullptr, /*npc_service_id=*/"",
                    /*npc_prefix=*/"npc:", /*spoke_link=*/nullptr, /*spoke_game_id=*/"",
                    /*edits=*/nullptr, /*directory=*/nullptr, /*hub=*/nullptr, /*groups=*/&handlers,
                    /*reactions=*/nullptr, &friend_graph_, /*seq=*/1);
  const auto resps = FramesOf(*sender, chirp::gateway::SEND_MESSAGE_RESP);
  ASSERT_EQ(resps.size(), 1u);
  chirp::chat::SendMessageResponse resp;
  ASSERT_TRUE(resp.ParseFromString(resps[0].body()));
  EXPECT_EQ(resp.code(), chirp::common::AUTH_FAILED);
  EXPECT_TRUE(resp.message_id().empty());  // Gate before storage: no message id minted

  // A member is admitted as usual (control: the gate only hits non-members on
  // ledger channels).
  chirp::chat::SendMessageRequest member = req;
  member.set_sender_id("alice");
  InvokeSendMessage(member, sender, state_, store_, tracker_, /*acks=*/nullptr,
                    &delivery_prefs_, router_, /*hub_peer=*/nullptr, /*npc_service_id=*/"",
                    /*npc_prefix=*/"npc:", /*spoke_link=*/nullptr, /*spoke_game_id=*/"",
                    /*edits=*/nullptr, /*directory=*/nullptr, /*hub=*/nullptr, /*groups=*/&handlers,
                    /*reactions=*/nullptr, &friend_graph_, /*seq=*/2);
  const auto member_resps = FramesOf(*sender, chirp::gateway::SEND_MESSAGE_RESP);
  ASSERT_EQ(member_resps.size(), 2u);
  chirp::chat::SendMessageResponse member_resp;
  ASSERT_TRUE(member_resp.ParseFromString(member_resps[1].body()));
  EXPECT_EQ(member_resp.code(), chirp::common::OK);
}

// --- Anti-harassment DM restriction (2255-2258): the same receiver gate in the enhanced variant ---
//
// The friend half is covered by the basic variant's StubRedisClient cases
// with real snapshots; friend_graph_ here is an empty stub (always
// non-friend), pinning only the gate itself: default off / on rejects
// strangers / own-session exemption / toggling off restores, and a rejected
// message enters no storage (no message id).

TEST_F(EnhancedSessionTest, DmRestrictionRejectsStrangerButNotSelfOrToggleOff) {
  auto alice = std::make_shared<MockSession>();
  auto bob = std::make_shared<MockSession>();
  state_->AddSession("alice", "p1", "s1", alice, "web");

  // Default off: a stranger's private chat is admitted and delivered as
  // usual.
  std::string mid;
  ASSERT_EQ(SendPrivate(bob, "bob", "alice", "before switch", &mid),
            chirp::common::OK);
  ASSERT_FALSE(mid.empty());

  // On: no shared group (groups=nullptr) and not friends -> the stranger is
  // rejected with DM_RESTRICTED; the gate sits before storage: no message id
  // minted and zero notify frames to the receiver's session.
  delivery_prefs_.SetDmRestricted("alice", true);
  const auto notify_before =
      FramesOf(*alice, chirp::gateway::CHAT_MESSAGE_NOTIFY).size();
  EXPECT_EQ(SendPrivate(bob, "bob", "alice", "stranger words", &mid),
            chirp::common::DM_RESTRICTED);
  EXPECT_TRUE(mid.empty());  // Gate before storage
  EXPECT_EQ(FramesOf(*alice, chirp::gateway::CHAT_MESSAGE_NOTIFY).size(),
            notify_before);
  EXPECT_TRUE(store_->PopOfflineMessages("alice", chirp::chat::kDefaultOfflineSlot)
                  .empty());

  // Own-session exemption (the conversation plane has no gate semantics).
  EXPECT_EQ(SendPrivate(alice, "alice", "alice", "note to self", nullptr),
            chirp::common::OK);

  // Toggling off restores: the stranger can send again.
  delivery_prefs_.SetDmRestricted("alice", false);
  EXPECT_EQ(SendPrivate(bob, "bob", "alice", "after switch off", &mid),
            chirp::common::OK);
}

// --- Coverage batch 24: the enhanced client-plane 20-opcode dispatch body ---
//
// DispatchClientFeaturePacket (the TODO 2026-10-02 note's gap: this batch
// previously existed only in the basic dispatch table, and enhanced-side
// requests hung silently) is called through the main loop's intercept bit.
// Five handlers units are built here in the same shape as the production
// wiring (shared managers + resolve/notify callbacks, shaped after
// main_enhanced 660-701), and each opcode gets a valid frame and a garbage
// frame: valid frames lock "entered the right handler", garbage frames lock
// "parse failure returns INVALID_PARAM, requests never hang". Each handler's
// business semantics are locked by its own unit tests
// (chat_message_handlers_test / chat_group_*) and are not repeated here.

template <typename Resp>
void ExpectClientFeatureResp(MockSession& s, chirp::gateway::MsgID resp_id,
                             chirp::common::ErrorCode code) {
  const auto frames = FramesOf(s, resp_id);
  ASSERT_EQ(frames.size(), 1u) << resp_id;
  EXPECT_EQ(frames[0].sequence(), 3) << resp_id;
  Resp resp;
  ASSERT_TRUE(resp.ParseFromString(frames[0].body())) << resp_id;
  EXPECT_EQ(resp.code(), code) << resp_id;
}

TEST_F(EnhancedSessionTest, ClientFeatureDispatchRoutesEveryOpcode) {
  chirp::chat::GroupManager groups;
  chirp::chat::ReadReceiptManager receipts;
  chirp::chat::TypingManager typing;
  chirp::chat::ReactionManager reactions;
  chirp::chat::ReportLedger reports;
  chirp::chat::MessageEditManager edits(edit_config_);

  chirp::chat::ChannelMemberResolver resolve_members =
      [&groups](chirp::chat::ChannelType channel_type, const std::string& channel_id,
                const std::string& exclude_user_id) -> std::vector<std::string> {
    if (channel_type == chirp::chat::PRIVATE) {
      const size_t sep = channel_id.find('|');
      if (sep == std::string::npos || sep == 0 || sep + 1 >= channel_id.size()) {
        return {};
      }
      const std::string left = channel_id.substr(0, sep);
      const std::string right = channel_id.substr(sep + 1);
      const std::string& other = (left == exclude_user_id) ? right : left;
      if (other.empty() || other == exclude_user_id) {
        return {};
      }
      return {other};
    }
    std::vector<std::string> out;
    for (const auto& member : groups.GetMembers(channel_id)) {
      if (member.user_id() != exclude_user_id) {
        out.push_back(member.user_id());
      }
    }
    return out;
  };
  chirp::chat::UserNotifier notify_member =
      [this](const std::string& user_id, chirp::gateway::MsgID msg_id,
             const google::protobuf::Message& body) -> bool {
    const auto recvs = chirp::network::GetUserSessions(state_->registry, user_id);
    if (recvs.empty()) {
      return false;
    }
    const std::string payload = body.SerializeAsString();
    for (const auto& recv : recvs) {
      chirp::chat::runtime::SendPacket(recv, msg_id, 0, payload);
    }
    return true;
  };
  chirp::chat::ReadReceiptHandlers receipt_handlers(receipts, resolve_members, notify_member);
  chirp::chat::GroupHandlers group_handlers(groups, notify_member);
  chirp::chat::ReportHandlers report_handlers(reports, edits);
  chirp::chat::TypingHandlers typing_handlers(typing, resolve_members, notify_member);
  chirp::chat::ReactionHandlers reaction_handlers(reactions, resolve_members, notify_member);
  chirp::chat::MessageEditHandlers edit_handlers(
      edits, resolve_members,
      [](chirp::chat::ChannelType, const std::string&, const std::string&) { return true; },
      notify_member);

  auto send = [&](chirp::gateway::MsgID id, const google::protobuf::Message& body)
      -> std::shared_ptr<MockSession> {
    chirp::gateway::Packet pkt;
    pkt.set_msg_id(id);
    pkt.set_sequence(3);
    pkt.set_body(body.SerializeAsString());
    auto s = std::make_shared<MockSession>();
    chirp::chat::enhanced::DispatchClientFeaturePacket(
        pkt, s, "u1", &group_handlers, &typing_handlers, &reaction_handlers,
        &receipt_handlers, &edit_handlers, &report_handlers, &delivery_prefs_);
    return s;
  };

  // Group plane: create -> invite -> join -> query/manage, all OK.
  chirp::chat::CreateGroupRequest create;
  create.set_creator_id("u1");
  create.set_group_name("devs");
  auto s = send(chirp::gateway::CREATE_GROUP_REQ, create);
  ExpectClientFeatureResp<chirp::chat::CreateGroupResponse>(*s, chirp::gateway::CREATE_GROUP_RESP,
                                                            chirp::common::OK);
  const auto created = FramesOf(*s, chirp::gateway::CREATE_GROUP_RESP);
  chirp::chat::CreateGroupResponse created_resp;
  ASSERT_TRUE(created_resp.ParseFromString(created[0].body()));
  const std::string gid = created_resp.group_id();

  chirp::chat::InviteToGroupRequest invite;
  invite.set_inviter_id("u1");
  invite.set_group_id(gid);
  invite.set_target_user_id("u2");
  ExpectClientFeatureResp<chirp::chat::InviteToGroupResponse>(
      *send(chirp::gateway::INVITE_TO_GROUP_REQ, invite), chirp::gateway::INVITE_TO_GROUP_RESP,
      chirp::common::OK);

  // Joining binds the authenticated identity (SameUser anti-spoofing): the
  // join must be issued as u2 himself.
  chirp::chat::JoinGroupRequest join;
  join.set_user_id("u2");
  join.set_group_id(gid);
  auto s_join = std::make_shared<MockSession>();
  {
    chirp::gateway::Packet pkt;
    pkt.set_msg_id(chirp::gateway::JOIN_GROUP_REQ);
    pkt.set_sequence(3);
    pkt.set_body(join.SerializeAsString());
    chirp::chat::enhanced::DispatchClientFeaturePacket(
        pkt, s_join, "u2", &group_handlers, &typing_handlers, &reaction_handlers,
        &receipt_handlers, &edit_handlers, &report_handlers, &delivery_prefs_);
  }
  ExpectClientFeatureResp<chirp::chat::JoinGroupResponse>(*s_join,
                                                          chirp::gateway::JOIN_GROUP_RESP,
                                                          chirp::common::OK);

  chirp::chat::GetGroupInfoRequest info;
  info.set_group_id(gid);
  ExpectClientFeatureResp<chirp::chat::GetGroupInfoResponse>(*send(chirp::gateway::GET_GROUP_INFO_REQ, info),
                                                             chirp::gateway::GET_GROUP_INFO_RESP,
                                                             chirp::common::OK);

  chirp::chat::GetGroupMembersRequest members;
  members.set_group_id(gid);
  ExpectClientFeatureResp<chirp::chat::GetGroupMembersResponse>(
      *send(chirp::gateway::GET_GROUP_MEMBERS_REQ, members), chirp::gateway::GET_GROUP_MEMBERS_RESP,
      chirp::common::OK);

  chirp::chat::GetUserGroupsRequest user_groups;
  user_groups.set_user_id("u1");
  ExpectClientFeatureResp<chirp::chat::GetUserGroupsResponse>(
      *send(chirp::gateway::GET_USER_GROUPS_REQ, user_groups), chirp::gateway::GET_USER_GROUPS_RESP,
      chirp::common::OK);

  chirp::chat::SetMemberAliasRequest alias;
  alias.set_group_id(gid);
  alias.set_target_user_id("u1");
  alias.set_alias("boss");
  ExpectClientFeatureResp<chirp::chat::SetMemberAliasResponse>(
      *send(chirp::gateway::SET_MEMBER_ALIAS_REQ, alias), chirp::gateway::SET_MEMBER_ALIAS_RESP,
      chirp::common::OK);

  chirp::chat::SetGroupMuteRequest mute;
  mute.set_group_id(gid);
  mute.set_target_user_id("u1");
  mute.set_duration_sec(60);
  ExpectClientFeatureResp<chirp::chat::SetGroupMuteResponse>(
      *send(chirp::gateway::SET_GROUP_MUTE_REQ, mute), chirp::gateway::SET_GROUP_MUTE_RESP,
      chirp::common::OK);

  chirp::chat::SetDmRestrictionRequest dm;
  dm.set_enabled(true);
  {
    auto s2 = send(chirp::gateway::SET_DM_RESTRICTION_REQ, dm);
    ExpectClientFeatureResp<chirp::chat::SetDmRestrictionResponse>(
        *s2, chirp::gateway::SET_DM_RESTRICTION_RESP, chirp::common::OK);
    const auto frames = FramesOf(*s2, chirp::gateway::SET_DM_RESTRICTION_RESP);
    chirp::chat::SetDmRestrictionResponse resp;
    ASSERT_TRUE(resp.ParseFromString(frames[0].body()));
    EXPECT_TRUE(resp.enabled());  // Echoes the effective toggle state
    EXPECT_TRUE(delivery_prefs_.IsDmRestricted("u1"));
  }
  ExpectClientFeatureResp<chirp::chat::GetDmRestrictionResponse>(
      *send(chirp::gateway::GET_DM_RESTRICTION_REQ, chirp::chat::GetDmRestrictionRequest{}),
      chirp::gateway::GET_DM_RESTRICTION_RESP, chirp::common::OK);
  delivery_prefs_.SetDmRestricted("u1", false);  // Do not leak into later cases

  // Report: an on-ledger message (registered in the edit ledger) -> OK.
  edits.RegisterMessage("m-1", "u1", "x");
  chirp::chat::ReportMessageRequest report;
  report.set_message_id("m-1");
  ExpectClientFeatureResp<chirp::chat::ReportMessageResponse>(
      *send(chirp::gateway::REPORT_MESSAGE_REQ, report), chirp::gateway::REPORT_MESSAGE_RESP,
      chirp::common::OK);

  chirp::chat::GetUnreadCountRequest unread;
  unread.set_user_id("u1");
  ExpectClientFeatureResp<chirp::chat::GetUnreadCountResponse>(
      *send(chirp::gateway::GET_UNREAD_COUNT_REQ, unread), chirp::gateway::GET_UNREAD_COUNT_RESP,
      chirp::common::OK);

  // The typing-notify family: no reply frame (neither start nor stop
  // responds).
  chirp::chat::TypingIndicator typing_on;
  typing_on.set_channel_id("c1");
  typing_on.set_channel_type(chirp::chat::PRIVATE);
  typing_on.set_user_id("u1");
  typing_on.set_is_typing(true);
  EXPECT_TRUE(FramesOf(*send(chirp::gateway::TYPING_INDICATOR_NOTIFY, typing_on)).empty());
  typing_on.set_is_typing(false);
  EXPECT_TRUE(FramesOf(*send(chirp::gateway::TYPING_INDICATOR_NOTIFY, typing_on)).empty());

  chirp::chat::GetTypingUsersRequest typing_q;
  typing_q.set_channel_id("c1");
  ExpectClientFeatureResp<chirp::chat::GetTypingUsersResponse>(
      *send(chirp::gateway::GET_TYPING_USERS_REQ, typing_q), chirp::gateway::GET_TYPING_USERS_RESP,
      chirp::common::OK);

  // Reactions: an off-ledger channel skips the broadcast but still returns
  // OK; add -> query -> delete, all OK.
  chirp::chat::AddReactionRequest add;
  add.set_message_id("m-1");
  add.set_user_id("u1");
  add.set_emoji("👍");
  ExpectClientFeatureResp<chirp::chat::AddReactionResponse>(*send(chirp::gateway::ADD_REACTION_REQ, add),
                                                            chirp::gateway::ADD_REACTION_RESP,
                                                            chirp::common::OK);
  chirp::chat::GetReactionsRequest getr;
  getr.set_message_id("m-1");
  ExpectClientFeatureResp<chirp::chat::GetReactionsResponse>(*send(chirp::gateway::GET_REACTIONS_REQ, getr),
                                                             chirp::gateway::GET_REACTIONS_RESP,
                                                             chirp::common::OK);
  chirp::chat::RemoveReactionRequest rem;
  rem.set_message_id("m-1");
  rem.set_user_id("u1");
  rem.set_emoji("👍");
  ExpectClientFeatureResp<chirp::chat::RemoveReactionResponse>(
      *send(chirp::gateway::REMOVE_REACTION_REQ, rem), chirp::gateway::REMOVE_REACTION_RESP,
      chirp::common::OK);

  // Edit: an on-ledger message + channel registration (edits fetch by
  // channel and decide moderator status) -> OK.
  edits.RegisterMessage("m-2", "u1", "old");
  edit_handlers.TrackMessage("m-2", chirp::chat::PRIVATE, "u1|u2");
  chirp::chat::EditMessageRequest edit;
  edit.set_message_id("m-2");
  edit.set_user_id("u1");
  edit.set_new_content("new");
  ExpectClientFeatureResp<chirp::chat::EditMessageResponse>(*send(chirp::gateway::EDIT_MESSAGE_REQ, edit),
                                                            chirp::gateway::EDIT_MESSAGE_RESP,
                                                            chirp::common::OK);

  // Kick (u1 is the leader, u2 is in the group) -> OK; create another group
  // and have u1 leave it -> OK.
  chirp::chat::KickMemberRequest kick;
  kick.set_requester_id("u1");
  kick.set_group_id(gid);
  kick.set_target_user_id("u2");
  ExpectClientFeatureResp<chirp::chat::KickMemberResponse>(*send(chirp::gateway::KICK_MEMBER_REQ, kick),
                                                           chirp::gateway::KICK_MEMBER_RESP,
                                                           chirp::common::OK);
  chirp::chat::CreateGroupRequest create2;
  create2.set_creator_id("u1");
  create2.set_group_name("temp");
  auto s3 = send(chirp::gateway::CREATE_GROUP_REQ, create2);
  const auto created2 = FramesOf(*s3, chirp::gateway::CREATE_GROUP_RESP);
  chirp::chat::CreateGroupResponse created2_resp;
  ASSERT_TRUE(created2_resp.ParseFromString(created2[0].body()));
  chirp::chat::LeaveGroupRequest leave;
  leave.set_user_id("u1");
  leave.set_group_id(created2_resp.group_id());
  ExpectClientFeatureResp<chirp::chat::LeaveGroupResponse>(*send(chirp::gateway::LEAVE_GROUP_REQ, leave),
                                                           chirp::gateway::LEAVE_GROUP_RESP,
                                                           chirp::common::OK);

  // Unwired / unauthenticated rejection arms: empty prefs, empty
  // authentication, and empty report_handlers each take their own path.
  {
    chirp::gateway::Packet pkt;
    pkt.set_msg_id(chirp::gateway::SET_DM_RESTRICTION_REQ);
    pkt.set_sequence(3);
    pkt.set_body(dm.SerializeAsString());
    auto s4 = std::make_shared<MockSession>();
    chirp::chat::enhanced::DispatchClientFeaturePacket(
        pkt, s4, "u1", &group_handlers, &typing_handlers, &reaction_handlers,
        &receipt_handlers, &edit_handlers, &report_handlers, /*delivery_prefs=*/nullptr);
    ExpectClientFeatureResp<chirp::chat::SetDmRestrictionResponse>(
        *s4, chirp::gateway::SET_DM_RESTRICTION_RESP, chirp::common::AUTH_FAILED);

    // Empty authenticated identity (fully wired but not logged in) -> the
    // same AUTH_FAILED.
    auto s5 = std::make_shared<MockSession>();
    chirp::chat::enhanced::DispatchClientFeaturePacket(
        pkt, s5, "", &group_handlers, &typing_handlers, &reaction_handlers,
        &receipt_handlers, &edit_handlers, &report_handlers, &delivery_prefs_);
    ExpectClientFeatureResp<chirp::chat::SetDmRestrictionResponse>(
        *s5, chirp::gateway::SET_DM_RESTRICTION_RESP, chirp::common::AUTH_FAILED);

    // GET_DM_RESTRICTION: unwired prefs is rejected the same way (no read-side
    // leak).
    chirp::gateway::Packet get_pkt;
    get_pkt.set_msg_id(chirp::gateway::GET_DM_RESTRICTION_REQ);
    get_pkt.set_sequence(3);
    auto s6 = std::make_shared<MockSession>();
    chirp::chat::enhanced::DispatchClientFeaturePacket(
        get_pkt, s6, "u1", &group_handlers, &typing_handlers, &reaction_handlers,
        &receipt_handlers, &edit_handlers, &report_handlers, /*delivery_prefs=*/nullptr);
    ExpectClientFeatureResp<chirp::chat::GetDmRestrictionResponse>(
        *s6, chirp::gateway::GET_DM_RESTRICTION_RESP, chirp::common::AUTH_FAILED);

    // report_handlers unwired: reports are rejected as unwired.
    chirp::gateway::Packet report_pkt;
    report_pkt.set_msg_id(chirp::gateway::REPORT_MESSAGE_REQ);
    report_pkt.set_sequence(3);
    report_pkt.set_body(report.SerializeAsString());
    auto s7 = std::make_shared<MockSession>();
    chirp::chat::enhanced::DispatchClientFeaturePacket(
        report_pkt, s7, "u1", &group_handlers, &typing_handlers, &reaction_handlers,
        &receipt_handlers, &edit_handlers, /*report_handlers=*/nullptr, &delivery_prefs_);
    ExpectClientFeatureResp<chirp::chat::ReportMessageResponse>(
        *s7, chirp::gateway::REPORT_MESSAGE_RESP, chirp::common::AUTH_FAILED);

    // Typing-notify garbage body: no reply frame, swallowed after a warning.
    chirp::gateway::Packet typing_pkt;
    typing_pkt.set_msg_id(chirp::gateway::TYPING_INDICATOR_NOTIFY);
    typing_pkt.set_sequence(3);
    typing_pkt.set_body(std::string("\xde\xad\xbe\xef", 4));
    auto s8 = std::make_shared<MockSession>();
    ASSERT_TRUE(chirp::chat::enhanced::DispatchClientFeaturePacket(
        typing_pkt, s8, "u1", &group_handlers, &typing_handlers, &reaction_handlers,
        &receipt_handlers, &edit_handlers, &report_handlers, &delivery_prefs_));
    EXPECT_TRUE(FramesOf(*s8).empty());
  }

  // Unknown opcode: enters no case -> returns false with zero frames.
  {
    chirp::gateway::Packet pkt;
    pkt.set_msg_id(chirp::gateway::GET_HISTORY_REQ);
    pkt.set_sequence(3);
    auto s5 = std::make_shared<MockSession>();
    EXPECT_FALSE(chirp::chat::enhanced::DispatchClientFeaturePacket(
        pkt, s5, "u1", &group_handlers, &typing_handlers, &reaction_handlers,
        &receipt_handlers, &edit_handlers, &report_handlers, &delivery_prefs_));
    EXPECT_TRUE(FramesOf(*s5).empty());
  }

  // Each of the 18 opcodes with a parse arm is fed one garbage body: all
  // INVALID_PARAM, none hanging (GET_DM_RESTRICTION has an empty request body
  // and no parse arm; a garbage frame still returns the current state, so it
  // is not in the list).
  const std::pair<chirp::gateway::MsgID, chirp::gateway::MsgID> pairs[] = {
      {chirp::gateway::CREATE_GROUP_REQ, chirp::gateway::CREATE_GROUP_RESP},
      {chirp::gateway::JOIN_GROUP_REQ, chirp::gateway::JOIN_GROUP_RESP},
      {chirp::gateway::LEAVE_GROUP_REQ, chirp::gateway::LEAVE_GROUP_RESP},
      {chirp::gateway::KICK_MEMBER_REQ, chirp::gateway::KICK_MEMBER_RESP},
      {chirp::gateway::GET_GROUP_INFO_REQ, chirp::gateway::GET_GROUP_INFO_RESP},
      {chirp::gateway::GET_GROUP_MEMBERS_REQ, chirp::gateway::GET_GROUP_MEMBERS_RESP},
      {chirp::gateway::GET_USER_GROUPS_REQ, chirp::gateway::GET_USER_GROUPS_RESP},
      {chirp::gateway::INVITE_TO_GROUP_REQ, chirp::gateway::INVITE_TO_GROUP_RESP},
      {chirp::gateway::SET_MEMBER_ALIAS_REQ, chirp::gateway::SET_MEMBER_ALIAS_RESP},
      {chirp::gateway::SET_GROUP_MUTE_REQ, chirp::gateway::SET_GROUP_MUTE_RESP},
      {chirp::gateway::SET_DM_RESTRICTION_REQ, chirp::gateway::SET_DM_RESTRICTION_RESP},
      {chirp::gateway::REPORT_MESSAGE_REQ, chirp::gateway::REPORT_MESSAGE_RESP},
      {chirp::gateway::GET_UNREAD_COUNT_REQ, chirp::gateway::GET_UNREAD_COUNT_RESP},
      {chirp::gateway::GET_TYPING_USERS_REQ, chirp::gateway::GET_TYPING_USERS_RESP},
      {chirp::gateway::ADD_REACTION_REQ, chirp::gateway::ADD_REACTION_RESP},
      {chirp::gateway::REMOVE_REACTION_REQ, chirp::gateway::REMOVE_REACTION_RESP},
      {chirp::gateway::GET_REACTIONS_REQ, chirp::gateway::GET_REACTIONS_RESP},
      {chirp::gateway::EDIT_MESSAGE_REQ, chirp::gateway::EDIT_MESSAGE_RESP},
  };
  for (const auto& [req_id, resp_id] : pairs) {
    chirp::gateway::Packet pkt;
    pkt.set_msg_id(req_id);
    pkt.set_sequence(3);
    pkt.set_body(std::string("\xde\xad\xbe\xef", 4));
    auto sg = std::make_shared<MockSession>();
    ASSERT_TRUE(chirp::chat::enhanced::DispatchClientFeaturePacket(
        pkt, sg, "u1", &group_handlers, &typing_handlers, &reaction_handlers,
        &receipt_handlers, &edit_handlers, &report_handlers, &delivery_prefs_)) << req_id;
    const auto frames = FramesOf(*sg, resp_id);
    ASSERT_EQ(frames.size(), 1u) << req_id;
    // Garbage frames only assert "a frame came back", with the code uniformly
    // INVALID_PARAM -- every *_RESP carries code.
    chirp::chat::GetGroupInfoResponse probe;
    ASSERT_TRUE(probe.ParseFromString(frames[0].body())) << req_id;
    EXPECT_EQ(probe.code(), chirp::common::INVALID_PARAM) << req_id;
  }
}

// Reaction registration on the send path: a ledger-backed reactions lets the
// private send record the message_id into the channel ledger (ADD/
// REMOVE_REACTION's channel lookups depend on it); the scaffold always passes
// nullptr, so this leg is added by driving InvokeSendMessage directly.
TEST_F(EnhancedSessionTest, SendPathTracksMessageForReactions) {
  chirp::chat::ReactionManager reactions;
  chirp::chat::ReactionHandlers reaction_handlers(
      reactions,
      [](chirp::chat::ChannelType, const std::string&,
         const std::string&) -> std::vector<std::string> { return {}; },
      [](const std::string&, chirp::gateway::MsgID,
         const google::protobuf::Message&) { return false; });

  auto alice = std::make_shared<MockSession>();
  chirp::chat::SendMessageRequest req;
  req.set_sender_id("alice");
  req.set_receiver_id("bob");
  req.set_channel_type(chirp::chat::PRIVATE);
  req.set_content("track me");
  InvokeSendMessage(req, alice, state_, store_, tracker_, /*acks=*/nullptr, &delivery_prefs_,
                    router_, /*hub_peer=*/nullptr, /*npc_service_id=*/"",
                    /*npc_prefix=*/"npc:", /*spoke_link=*/nullptr, /*spoke_game_id=*/"",
                    recall_.handlers.get(), /*directory=*/nullptr, /*hub=*/nullptr,
                    /*groups=*/nullptr, &reaction_handlers, &friend_graph_, /*seq=*/1);
  const auto resps = FramesOf(*alice, chirp::gateway::SEND_MESSAGE_RESP);
  ASSERT_EQ(resps.size(), 1u);
  chirp::chat::SendMessageResponse resp;
  ASSERT_TRUE(resp.ParseFromString(resps[0].body()));
  ASSERT_EQ(resp.code(), chirp::common::OK);

  // Sending an already-registered message_id -> channel ledger: adding a
  // reaction succeeds with count 1 (the registration semantics are locked by
  // the TrackMessage call line; broadcast-side details live in
  // chat_message_handlers_test).
  chirp::chat::AddReactionRequest add;
  add.set_message_id(resp.message_id());
  add.set_user_id("alice");
  add.set_emoji("👍");
  const auto add_resp = reaction_handlers.HandleAddReaction(add, "alice");
  EXPECT_EQ(add_resp.code(), chirp::common::OK);
  EXPECT_EQ(add_resp.reaction().count(), 1);
}

// The offline half of the recall notify: the receiver never logged in (no
// session) -> notify returns false; the recall still stands and no notify
// frame is left behind.
TEST_F(EnhancedSessionTest, RecallOfflineReceiverStaysSilent) {
  auto alice = std::make_shared<MockSession>();
  Login(alice, "alice", "a1", 1, "web", /*level=*/7);
  // Registry-bound read-back (the main loop takes the authenticated identity
  // per frame through exactly this path).
  EXPECT_EQ(state_->GetUserId(alice), "alice");
  // The level declared at login is likewise read back through the registry
  // (the fetch path of the world-channel gate).
  EXPECT_EQ(state_->GetLevel(alice), 7);
  auto bob = std::make_shared<MockSession>();
  Login(bob, "bob", "b1", 1);
  EXPECT_EQ(state_->GetLevel(bob), 0);  // Undeclared -> 0
  std::string mid;
  ASSERT_EQ(SendPrivate(alice, "alice", "ghost", "to nobody", &mid), chirp::common::OK);
  EXPECT_EQ(Recall(alice, mid, "alice").code(), chirp::common::OK);
}

// Group-channel recall walks the group ledger: create a group (alice+bob);
// the member-resolution loop notifies each ledger member (bob is not logged
// in -> false); the recall still stands.
TEST_F(EnhancedSessionTest, RecallGuildMembersViaGroupLedger) {
  chirp::chat::GroupManager groups;
  const std::string gid = groups.CreateGroup("alice", "devs", "", "", 0, {"alice", "bob"});

  chirp::chat::EditConfig cfg;
  cfg.recall_channel_types = {chirp::chat::PRIVATE, chirp::chat::GUILD};
  EnhancedRecallRuntime rt = MakeEnhancedRecallRuntime(state_, store_, cfg, &groups);

  auto alice = std::make_shared<MockSession>();
  Login(alice, "alice", "a1", 1);
  // Production group-send fan-out (the group ledger's member list): alice is
  // online and gets CHAT_MESSAGE_NOTIFY directly; bob is not logged in ->
  // offline queue for replay.
  chirp::chat::UserNotifier notify =
      [this](const std::string& user_id, chirp::gateway::MsgID msg_id,
             const google::protobuf::Message& body) -> bool {
    const auto recvs = chirp::network::GetUserSessions(state_->registry, user_id);
    if (recvs.empty()) {
      return false;
    }
    const std::string payload = body.SerializeAsString();
    for (const auto& recv : recvs) {
      chirp::chat::runtime::SendPacket(recv, msg_id, 0, payload);
    }
    return true;
  };
  chirp::chat::GroupHandlers group_handlers(groups, notify);

  chirp::chat::SendMessageRequest guild;
  guild.set_sender_id("alice");
  guild.set_channel_type(chirp::chat::GUILD);
  guild.set_channel_id(gid);
  guild.set_content("guild words");
  std::string mid;
  InvokeSendMessage(guild, alice, state_, store_, tracker_, /*acks=*/nullptr,
                    &delivery_prefs_, router_, /*hub_peer=*/nullptr, /*npc_service_id=*/"",
                    /*npc_prefix=*/"npc:", /*spoke_link=*/nullptr, /*spoke_game_id=*/"",
                    rt.handlers.get(), /*directory=*/nullptr, /*hub=*/nullptr,
                    &group_handlers, /*reactions=*/nullptr, &friend_graph_, /*seq=*/1);
  ASSERT_EQ(FramesOf(*alice, chirp::gateway::SEND_MESSAGE_RESP).empty(), false);
  // Bob's offline queue holds the replay copy (fan-out really did take the
  // offline leg by the ledger).
  EXPECT_EQ(store_->GetOfflineMessages("bob", chirp::chat::kDefaultOfflineSlot).size(), 1u);
  const auto guild_frames = FramesOf(*alice, chirp::gateway::SEND_MESSAGE_RESP);
  chirp::chat::SendMessageResponse guild_resp;
  ASSERT_TRUE(guild_resp.ParseFromString(guild_frames.back().body()));
  mid = guild_resp.message_id();
  EXPECT_EQ(Recall(alice, mid, "alice", false, rt.handlers.get()).code(), chirp::common::OK);
}

}  // namespace
