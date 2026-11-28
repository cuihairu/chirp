#include <gtest/gtest.h>

#include <memory>

#include "chat_validation.h"
#include "network/protobuf_framing.h"
#include "network/session.h"
#include "proto/gateway.pb.h"

namespace chirp::chat {
namespace {

class FakeSession : public chirp::network::Session {
public:
  void Send(std::string bytes) override { last_sent = std::move(bytes); }
  void SendAndClose(std::string bytes) override {
    send_and_close_called = true;
    last_sent = std::move(bytes);
    closed = true;
  }
  void Close() override { closed = true; }
  std::string RemoteAddress() const override { return "127.0.0.1"; }
  bool IsClosed() const override { return closed; }

  std::string last_sent;
  bool send_and_close_called{false};
  bool closed{false};
};

TEST(ChatValidationTest, RejectsSpoofedSenderId) {
  SendMessageRequest req;
  req.set_sender_id("mallory");
  req.set_receiver_id("bob");
  req.set_channel_type(PRIVATE);

  EXPECT_EQ(ValidateSendMessageRequest(req, "alice"), chirp::common::AUTH_FAILED);
}

TEST(ChatValidationTest, RejectsPrivateMessageToSelf) {
  SendMessageRequest req;
  req.set_sender_id("alice");
  req.set_receiver_id("alice");
  req.set_channel_type(PRIVATE);

  EXPECT_EQ(ValidateSendMessageRequest(req, "alice"), chirp::common::INVALID_PARAM);
}

TEST(ChatValidationTest, ToleratesPrivateMessageWithExplicitChannelId) {
  // Clients (send client, core SDK) may fill channel_id for convenience;
  // the service derives the canonical private channel from the pair itself.
  SendMessageRequest req;
  req.set_sender_id("alice");
  req.set_receiver_id("bob");
  req.set_channel_type(PRIVATE);
  req.set_channel_id("alice|bob");

  EXPECT_EQ(ValidateSendMessageRequest(req, "alice"), chirp::common::OK);
}

TEST(ChatValidationTest, AcceptsValidPrivateMessage) {
  SendMessageRequest req;
  req.set_sender_id("alice");
  req.set_receiver_id("bob");
  req.set_channel_type(PRIVATE);

  EXPECT_EQ(ValidateSendMessageRequest(req, "alice"), chirp::common::OK);
}

TEST(ChatValidationTest, PrivateChannelContainsUserEdgeCases) {
  EXPECT_FALSE(PrivateChannelContainsUser("", "alice"));   // empty channel
  EXPECT_FALSE(PrivateChannelContainsUser("alice|bob", "")); // empty user
  EXPECT_FALSE(PrivateChannelContainsUser("noseparator", "alice"));
  EXPECT_FALSE(PrivateChannelContainsUser("|bob", "alice"));    // empty left side
  EXPECT_FALSE(PrivateChannelContainsUser("alice|", "alice"));  // empty right side
  EXPECT_TRUE(PrivateChannelContainsUser("alice|bob", "bob"));
}

TEST(ChatValidationTest, RejectsUnauthenticatedSend) {
  SendMessageRequest req;
  req.set_sender_id("alice");
  req.set_receiver_id("bob");
  req.set_channel_type(PRIVATE);

  EXPECT_EQ(ValidateSendMessageRequest(req, ""), chirp::common::AUTH_FAILED);
}

TEST(ChatValidationTest, RejectsEmptySenderEvenWhenAuthenticated) {
  SendMessageRequest req;
  req.set_receiver_id("bob");
  req.set_channel_type(PRIVATE);

  EXPECT_EQ(ValidateSendMessageRequest(req, "alice"), chirp::common::AUTH_FAILED);
}

TEST(ChatValidationTest, RejectsPrivateMessageWithoutReceiver) {
  SendMessageRequest req;
  req.set_sender_id("alice");
  req.set_channel_type(PRIVATE);

  EXPECT_EQ(ValidateSendMessageRequest(req, "alice"), chirp::common::INVALID_PARAM);
}

TEST(ChatValidationTest, RejectsGroupSendWithoutChannelId) {
  SendMessageRequest req;
  req.set_sender_id("alice");
  req.set_channel_type(GUILD);

  EXPECT_EQ(ValidateSendMessageRequest(req, "alice"), chirp::common::INVALID_PARAM);
}

TEST(ChatValidationTest, RejectsGroupSendWithReceiverId) {
  SendMessageRequest req;
  req.set_sender_id("alice");
  req.set_channel_type(GUILD);
  req.set_channel_id("g1");
  req.set_receiver_id("bob");

  EXPECT_EQ(ValidateSendMessageRequest(req, "alice"), chirp::common::INVALID_PARAM);
}

TEST(ChatValidationTest, AcceptsValidGroupSend) {
  SendMessageRequest req;
  req.set_sender_id("alice");
  req.set_channel_type(GUILD);
  req.set_channel_id("g1");

  EXPECT_EQ(ValidateSendMessageRequest(req, "alice"), chirp::common::OK);
}

TEST(ChatValidationTest, AcceptsValidGroupHistory) {
  GetHistoryRequest req;
  req.set_user_id("alice");
  req.set_channel_type(GUILD);
  req.set_channel_id("g1");

  EXPECT_EQ(ValidateGetHistoryRequest(req, "alice"), chirp::common::OK);
}

TEST(ChatValidationTest, RejectsHistoryWithoutAuthentication) {
  GetHistoryRequest req;
  req.set_user_id("alice");
  req.set_channel_type(GUILD);
  req.set_channel_id("g1");

  EXPECT_EQ(ValidateGetHistoryRequest(req, ""), chirp::common::AUTH_FAILED);
}

TEST(ChatValidationTest, RejectsHistoryWithEmptyUserId) {
  GetHistoryRequest req;
  req.set_channel_type(GUILD);
  req.set_channel_id("g1");

  EXPECT_EQ(ValidateGetHistoryRequest(req, "alice"), chirp::common::AUTH_FAILED);
}

TEST(ChatValidationTest, RejectsHistoryWithEmptyChannelId) {
  GetHistoryRequest req;
  req.set_user_id("alice");
  req.set_channel_type(GUILD);

  EXPECT_EQ(ValidateGetHistoryRequest(req, "alice"), chirp::common::INVALID_PARAM);
}

TEST(ChatValidationTest, RejectsHistoryForDifferentUser) {
  GetHistoryRequest req;
  req.set_user_id("mallory");
  req.set_channel_type(PRIVATE);
  req.set_channel_id("alice|bob");

  EXPECT_EQ(ValidateGetHistoryRequest(req, "alice"), chirp::common::AUTH_FAILED);
}

TEST(ChatValidationTest, RejectsPrivateHistoryOutsideConversation) {
  GetHistoryRequest req;
  req.set_user_id("alice");
  req.set_channel_type(PRIVATE);
  req.set_channel_id("bob|carol");

  EXPECT_EQ(ValidateGetHistoryRequest(req, "alice"), chirp::common::AUTH_FAILED);
}

TEST(ChatValidationTest, AcceptsPrivateHistoryForParticipant) {
  GetHistoryRequest req;
  req.set_user_id("alice");
  req.set_channel_type(PRIVATE);
  req.set_channel_id("alice|bob");

  EXPECT_EQ(ValidateGetHistoryRequest(req, "alice"), chirp::common::OK);
}

TEST(ChatValidationTest, RejectsGroupHistoryWithoutChannelId) {
  GetHistoryRequest req;
  req.set_user_id("alice");
  req.set_channel_type(GUILD);

  EXPECT_EQ(ValidateGetHistoryRequest(req, "alice"), chirp::common::INVALID_PARAM);
}

TEST(ChatValidationTest, PrivateChannelIdShapeOnlyForMintedPairs) {
  // '|' is reserved by the service for minted private ids; everything else is
  // a group/world style id and must not be treated as private storage.
  EXPECT_TRUE(LooksLikePrivateChannelId("alice|bob"));
  EXPECT_TRUE(LooksLikePrivateChannelId("a|b"));
  EXPECT_FALSE(LooksLikePrivateChannelId(""));
  EXPECT_FALSE(LooksLikePrivateChannelId("g1"));
  EXPECT_FALSE(LooksLikePrivateChannelId("|bob"));
  EXPECT_FALSE(LooksLikePrivateChannelId("alice|"));
  EXPECT_FALSE(LooksLikePrivateChannelId("a|b|c"));
  EXPECT_FALSE(LooksLikePrivateChannelId("a|b|"));
}

TEST(ChatValidationTest, CrossTypePrivateHistoryReadIsRejected) {
  // Audit 2026-11-12: the enhanced/distributed stores key Redis history by
  // channel id alone, so a "a|b" id is private storage whatever channel_type
  // the request reports. A third party reporting TEAM/GUILD/WORLD must not
  // reach alice and bob's conversation.
  const ChannelType non_private_types[] = {TEAM, GUILD, WORLD, SYSTEM_CHANNEL, MARQUEE};
  for (const ChannelType type : non_private_types) {
    GetHistoryRequest req;
    req.set_user_id("carol");
    req.set_channel_type(type);
    req.set_channel_id("alice|bob");
    req.set_limit(10);

    EXPECT_EQ(ValidateGetHistoryRequest(req, "carol"), chirp::common::AUTH_FAILED)
        << "type " << type;
  }
}

TEST(ChatValidationTest, PrivateShapeReadIgnoresReportedType) {
  // A real participant is admitted by the channel id's shape, so a client that
  // reports the wrong non-private type still reads its own conversation.
  GetHistoryRequest req;
  req.set_user_id("alice");
  req.set_channel_type(TEAM);
  req.set_channel_id("alice|bob");
  req.set_limit(10);

  EXPECT_EQ(ValidateGetHistoryRequest(req, "alice"), chirp::common::OK);
}

TEST(ChatValidationTest, RejectsLogoutForAnonymousSession) {
  chirp::auth::LogoutRequest req;
  req.set_user_id("alice");
  req.set_session_id("chat_session_alice");

  EXPECT_EQ(ValidateLogoutRequest(req, "", ""), chirp::common::AUTH_FAILED);
}

TEST(ChatValidationTest, RejectsLogoutForDifferentUser) {
  chirp::auth::LogoutRequest req;
  req.set_user_id("mallory");
  req.set_session_id("chat_session_alice");

  EXPECT_EQ(ValidateLogoutRequest(req, "alice", "chat_session_alice"), chirp::common::AUTH_FAILED);
}

TEST(ChatValidationTest, RejectsLogoutForStaleSessionId) {
  chirp::auth::LogoutRequest req;
  req.set_user_id("alice");
  req.set_session_id("old_session");

  EXPECT_EQ(ValidateLogoutRequest(req, "alice", "chat_session_alice"), chirp::common::SESSION_EXPIRED);
}

TEST(ChatValidationTest, AcceptsLogoutWhenSessionMatches) {
  chirp::auth::LogoutRequest req;
  req.set_user_id("alice");
  req.set_session_id("chat_session_alice");

  EXPECT_EQ(ValidateLogoutRequest(req, "alice", "chat_session_alice"), chirp::common::OK);
}

TEST(ChatValidationTest, AcceptsLogoutWithEmptySessionId) {
  // A request that never carried a session id skips the mismatch check.
  chirp::auth::LogoutRequest req;
  req.set_user_id("alice");

  EXPECT_EQ(ValidateLogoutRequest(req, "alice", "chat_session_alice"), chirp::common::OK);
}

TEST(ChatValidationTest, RejectsLogoutForAuthenticatedEmptyUserId) {
  // Authenticated session but the logout body omitted user_id: the empty
  // arm of `user_id.empty() || user_id != authenticated` fires first.
  chirp::auth::LogoutRequest req;
  req.set_session_id("chat_session_alice");

  EXPECT_EQ(ValidateLogoutRequest(req, "alice", "chat_session_alice"), chirp::common::AUTH_FAILED);
}

// --- content length limits (game_chat_features P0 message length limit) ---

namespace {

// Repeats a 3-byte CJK character n times.
std::string CjkChars(int n) {
  std::string out;
  out.reserve(static_cast<size_t>(n) * 3);
  for (int i = 0; i < n; ++i) {
    out += "你";
  }
  return out;
}

} // namespace

TEST(ChatValidationTest, MaxContentCharsCoversTheCappedChannels) {
  EXPECT_EQ(MaxContentChars(PRIVATE), 200u);
  EXPECT_EQ(MaxContentChars(WORLD), 100u);
  EXPECT_EQ(MaxContentChars(SYSTEM_CHANNEL), 500u);
  // Coordination surfaces are uncapped.
  EXPECT_EQ(MaxContentChars(TEAM), 0u);
  EXPECT_EQ(MaxContentChars(GUILD), 0u);
  EXPECT_EQ(MaxContentChars(MARQUEE), 0u);
}

TEST(ChatValidationTest, PrivateContentAtTheLimitIsAccepted) {
  SendMessageRequest req;
  req.set_channel_type(PRIVATE);
  req.set_content(std::string(200, 'a'));
  EXPECT_EQ(ValidateContentLength(req), chirp::common::OK);

  // 200 CJK chars = 600 UTF-8 bytes but exactly 200 code points.
  req.set_content(CjkChars(200));
  EXPECT_EQ(ValidateContentLength(req), chirp::common::OK);
}

TEST(ChatValidationTest, PrivateContentOverTheLimitIsRejected) {
  SendMessageRequest req;
  req.set_channel_type(PRIVATE);
  req.set_content(std::string(201, 'a'));
  EXPECT_EQ(ValidateContentLength(req), chirp::common::CONTENT_TOO_LONG);

  req.set_content(CjkChars(201));
  EXPECT_EQ(ValidateContentLength(req), chirp::common::CONTENT_TOO_LONG);
}

TEST(ChatValidationTest, MixedScriptIsCountedInCodePoints) {
  SendMessageRequest req;
  req.set_channel_type(PRIVATE);
  // 100 ASCII + 100 CJK = 200 code points in 500 bytes: accepted, which a
  // byte-counting limit would have rejected long before.
  req.set_content(std::string(100, 'a') + CjkChars(100));
  EXPECT_EQ(ValidateContentLength(req), chirp::common::OK);
}

TEST(ChatValidationTest, WorldContentLimitIsEnforced) {
  SendMessageRequest req;
  req.set_channel_type(WORLD);
  req.set_content(std::string(100, 'a'));
  EXPECT_EQ(ValidateContentLength(req), chirp::common::OK);

  req.set_content(std::string(101, 'a'));
  EXPECT_EQ(ValidateContentLength(req), chirp::common::CONTENT_TOO_LONG);
}

TEST(ChatValidationTest, SystemChannelContentLimitIsEnforced) {
  SendMessageRequest req;
  req.set_channel_type(SYSTEM_CHANNEL);
  req.set_content(std::string(500, 'a'));
  EXPECT_EQ(ValidateContentLength(req), chirp::common::OK);

  req.set_content(std::string(501, 'a'));
  EXPECT_EQ(ValidateContentLength(req), chirp::common::CONTENT_TOO_LONG);
}

TEST(ChatValidationTest, ValidateSendMessageRequestPropagatesContentTooLong) {
  // P1 dedicated-code batch: the merged validator propagates the length
  // overrun's dedicated code as-is (previously folded into INVALID_PARAM),
  // and the send entry returns it straight to the client.
  SendMessageRequest req;
  req.set_sender_id("alice");
  req.set_channel_type(PRIVATE);
  req.set_receiver_id("bob");
  req.set_content(std::string(201, 'a'));
  EXPECT_EQ(ValidateSendMessageRequest(req, "alice"), chirp::common::CONTENT_TOO_LONG);
}

TEST(ChatValidationTest, TeamGuildAndMarqueeAreUnlimited) {
  SendMessageRequest req;
  req.set_content(std::string(10'000, 'a'));
  for (const ChannelType type : {TEAM, GUILD, MARQUEE}) {
    req.set_channel_type(type);
    EXPECT_EQ(ValidateContentLength(req), chirp::common::OK) << "channel " << static_cast<int>(type);
  }
}

TEST(ChatValidationTest, SendValidationAppliesTheWorldLengthLimit) {
  // The cap is wired into ValidateSendMessageRequest, so the basic form gets
  // it from the shared validation path without any extra wiring.
  SendMessageRequest req;
  req.set_sender_id("alice");
  req.set_channel_type(WORLD);
  req.set_channel_id("world");

  req.set_content(std::string(100, 'a'));
  EXPECT_EQ(ValidateSendMessageRequest(req, "alice"), chirp::common::OK);

  // After the P1 dedicated-code batch, an overrun in the merged validator is CONTENT_TOO_LONG (no longer folded).
  req.set_content(std::string(101, 'a'));
  EXPECT_EQ(ValidateSendMessageRequest(req, "alice"), chirp::common::CONTENT_TOO_LONG);
}

// ---------------------------------------------------------------------------
// Channel-type allowlist parsing (--recall_channels and friends)
// ---------------------------------------------------------------------------

TEST(ChatValidationTest, ParseChannelTypeListReadsCsvNames) {
  const auto types = ParseChannelTypeList("private,guild");
  ASSERT_EQ(types.size(), 2u);
  EXPECT_EQ(types[0], PRIVATE);
  EXPECT_EQ(types[1], GUILD);

  // Trimming, case folding, the system_channel alias and a trailing comma.
  const auto messy = ParseChannelTypeList(" WORLD , system_channel ,marquee,");
  ASSERT_EQ(messy.size(), 3u);
  EXPECT_EQ(messy[0], WORLD);
  EXPECT_EQ(messy[1], SYSTEM_CHANNEL);
  EXPECT_EQ(messy[2], MARQUEE);

  // Unknown tokens are dropped, so a typo narrows the list instead of
  // widening it.
  const auto typo = ParseChannelTypeList("private,guidl,team");
  ASSERT_EQ(typo.size(), 2u);
  EXPECT_EQ(typo[0], PRIVATE);
  EXPECT_EQ(typo[1], TEAM);

  // "system" is an accepted alias for SYSTEM_CHANNEL, and a token that
  // case-folds to something with punctuation is still just an unknown token.
  const auto alias = ParseChannelTypeList("system, G[ ,team");
  ASSERT_EQ(alias.size(), 2u);
  EXPECT_EQ(alias[0], SYSTEM_CHANNEL);
  EXPECT_EQ(alias[1], TEAM);

  // Digits sit below 'A', so the case-fold lower-bound check takes its
  // not-uppercase arm; the token stays unknown and is dropped as usual.
  const auto numbered = ParseChannelTypeList("guild-2,team");
  ASSERT_EQ(numbered.size(), 1u);
  EXPECT_EQ(numbered[0], TEAM);

  // Empty / whitespace-only lists allow nothing.
  EXPECT_TRUE(ParseChannelTypeList("").empty());
  EXPECT_TRUE(ParseChannelTypeList(" , , ").empty());
}

TEST(ChatValidationTest, ChannelTypeInListMatchesOnlyListedTypes) {
  const auto types = ParseChannelTypeList("private,guild");
  EXPECT_TRUE(ChannelTypeInList(types, PRIVATE));
  EXPECT_TRUE(ChannelTypeInList(types, GUILD));
  EXPECT_FALSE(ChannelTypeInList(types, WORLD));
  EXPECT_FALSE(ChannelTypeInList({}, PRIVATE));
}

TEST(SessionCloseBehaviorTest, LogoutSuccessWouldCloseSessionAfterResponse) {
  auto session = std::make_shared<FakeSession>();

  chirp::auth::LogoutResponse resp;
  resp.set_code(chirp::common::OK);
  resp.set_server_time(1);

  chirp::gateway::Packet pkt;
  pkt.set_msg_id(chirp::gateway::LOGOUT_RESP);
  pkt.set_sequence(7);
  pkt.set_body(resp.SerializeAsString());

  auto framed = chirp::network::ProtobufFraming::Encode(pkt);
  session->SendAndClose(std::string(reinterpret_cast<const char*>(framed.data()), framed.size()));

  EXPECT_TRUE(session->send_and_close_called);
  EXPECT_TRUE(session->IsClosed());
  EXPECT_FALSE(session->last_sent.empty());
}

} // namespace
} // namespace chirp::chat
