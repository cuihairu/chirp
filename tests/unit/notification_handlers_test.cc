// Unit tests for the notification plane packet handlers (6xxx): routing
// between the Packet envelope and the in-process NotificationService.

#include <gtest/gtest.h>

#include <memory>
#include <string>

#include "notification_handlers.h"
#include "caller_auth.h"
#include "push_transport.h"

using chirp::common::ErrorCode;
using chirp::gateway::Packet;

namespace {

constexpr int64_t kSeq = 77;

// Provider responses are answered inline; handler tests observe routing,
// not transport failures.
class OkTransport : public chirp::app_notification::PushTransport {
 public:
  std::string Post(const chirp::app_notification::PushRequest&) override {
    return "{}";
  }
};

Packet MakePacket(chirp::gateway::MsgID msg_id, const std::string& body) {
  Packet pkt;
  pkt.set_msg_id(msg_id);
  pkt.set_sequence(kSeq);
  pkt.set_body(body);
  return pkt;
}

class NotificationHandlersTest : public ::testing::Test {
 protected:
  chirp::app_notification::NotificationService svc_{
      chirp::app_notification::FCMConfig{}, chirp::app_notification::APNsConfig{},
      std::make_shared<OkTransport>()};
  chirp::app_notification::NotificationHandlers handlers_{svc_};
};

TEST_F(NotificationHandlersTest, RegistersDeviceAndAnswersPairedResp) {
  chirp::app_notification::RegisterDeviceRequest req;
  req.set_user_id("u1");
  req.set_device_id("dev-1");
  req.set_platform("android");
  req.set_fcm_token("tok");

  Packet resp;
  ASSERT_TRUE(handlers_.HandlePacket(
      MakePacket(chirp::gateway::REGISTER_DEVICE_REQ, req.SerializeAsString()), &resp));
  EXPECT_EQ(resp.msg_id(), chirp::gateway::REGISTER_DEVICE_RESP);
  EXPECT_EQ(resp.sequence(), kSeq);

  chirp::app_notification::RegisterDeviceResponse body;
  ASSERT_TRUE(body.ParseFromString(resp.body()));
  EXPECT_EQ(body.code(), ErrorCode::OK);
  EXPECT_GT(body.server_time(), 0);
  EXPECT_EQ(svc_.GetUserDevices("u1").size(), 1u);
}

TEST_F(NotificationHandlersTest, RegisterRejectsGarbageAndMissingIds) {
  Packet resp;
  ASSERT_TRUE(handlers_.HandlePacket(
      MakePacket(chirp::gateway::REGISTER_DEVICE_REQ, "not-proto"), &resp));
  chirp::app_notification::RegisterDeviceResponse bad;
  ASSERT_TRUE(bad.ParseFromString(resp.body()));
  EXPECT_EQ(bad.code(), ErrorCode::INVALID_PARAM);

  chirp::app_notification::RegisterDeviceRequest no_ids;  // user_id/device_id empty
  Packet resp2;
  ASSERT_TRUE(handlers_.HandlePacket(
      MakePacket(chirp::gateway::REGISTER_DEVICE_REQ, no_ids.SerializeAsString()), &resp2));
  ASSERT_TRUE(bad.ParseFromString(resp2.body()));
  EXPECT_EQ(bad.code(), ErrorCode::INVALID_PARAM);
}

TEST_F(NotificationHandlersTest, UnregistersDeviceOrReportsUnknown) {
  chirp::app_notification::DeviceRegistration reg;
  reg.device_id = "dev-2";
  reg.user_id = "u2";
  svc_.RegisterDevice(reg);

  chirp::app_notification::UnregisterDeviceRequest req;
  req.set_user_id("u2");
  req.set_device_id("dev-2");
  Packet resp;
  ASSERT_TRUE(handlers_.HandlePacket(
      MakePacket(chirp::gateway::UNREGISTER_DEVICE_REQ, req.SerializeAsString()), &resp));
  EXPECT_EQ(resp.msg_id(), chirp::gateway::UNREGISTER_DEVICE_RESP);
  chirp::app_notification::UnregisterDeviceResponse ok;
  ASSERT_TRUE(ok.ParseFromString(resp.body()));
  EXPECT_EQ(ok.code(), ErrorCode::OK);

  // Unknown device: USER_NOT_FOUND.
  Packet resp2;
  ASSERT_TRUE(handlers_.HandlePacket(
      MakePacket(chirp::gateway::UNREGISTER_DEVICE_REQ, req.SerializeAsString()), &resp2));
  chirp::app_notification::UnregisterDeviceResponse missing;
  ASSERT_TRUE(missing.ParseFromString(resp2.body()));
  EXPECT_EQ(missing.code(), ErrorCode::USER_NOT_FOUND);

  // Empty device id / garbage body: INVALID_PARAM.
  Packet resp3;
  ASSERT_TRUE(handlers_.HandlePacket(
      MakePacket(chirp::gateway::UNREGISTER_DEVICE_REQ, "garbage"), &resp3));
  chirp::app_notification::UnregisterDeviceResponse bad;
  ASSERT_TRUE(bad.ParseFromString(resp3.body()));
  EXPECT_EQ(bad.code(), ErrorCode::INVALID_PARAM);
}

TEST_F(NotificationHandlersTest, UpdatesFirstNonEmptyToken) {
  chirp::app_notification::DeviceRegistration reg;
  reg.device_id = "dev-3";
  reg.user_id = "u3";
  reg.platform = "ios";
  svc_.RegisterDevice(reg);

  chirp::app_notification::UpdateDeviceTokenRequest req;
  req.set_device_id("dev-3");
  req.set_apns_token("apns-new");
  Packet resp;
  ASSERT_TRUE(handlers_.HandlePacket(
      MakePacket(chirp::gateway::UPDATE_DEVICE_TOKEN_REQ, req.SerializeAsString()), &resp));
  EXPECT_EQ(resp.msg_id(), chirp::gateway::UPDATE_DEVICE_TOKEN_RESP);
  chirp::app_notification::UpdateDeviceTokenResponse ok;
  ASSERT_TRUE(ok.ParseFromString(resp.body()));
  EXPECT_EQ(ok.code(), ErrorCode::OK);
  EXPECT_EQ(svc_.GetUserDevices("u3")[0].apns_token, "apns-new");

  // All token fields empty: INVALID_PARAM.
  chirp::app_notification::UpdateDeviceTokenRequest empty;
  empty.set_device_id("dev-3");
  Packet resp2;
  ASSERT_TRUE(handlers_.HandlePacket(
      MakePacket(chirp::gateway::UPDATE_DEVICE_TOKEN_REQ, empty.SerializeAsString()), &resp2));
  ASSERT_TRUE(ok.ParseFromString(resp2.body()));
  EXPECT_EQ(ok.code(), ErrorCode::INVALID_PARAM);

  // Unknown device: USER_NOT_FOUND.
  req.set_device_id("nope");
  Packet resp3;
  ASSERT_TRUE(handlers_.HandlePacket(
      MakePacket(chirp::gateway::UPDATE_DEVICE_TOKEN_REQ, req.SerializeAsString()), &resp3));
  ASSERT_TRUE(ok.ParseFromString(resp3.body()));
  EXPECT_EQ(ok.code(), ErrorCode::USER_NOT_FOUND);
}

TEST_F(NotificationHandlersTest, ListsUserDevices) {
  chirp::app_notification::DeviceRegistration reg;
  reg.device_id = "dev-4";
  reg.user_id = "u4";
  reg.platform = "web";
  reg.app_version = "1.2";
  reg.os_version = "linux";
  svc_.RegisterDevice(reg);

  chirp::app_notification::GetUserDevicesRequest req;
  req.set_user_id("u4");
  Packet resp;
  ASSERT_TRUE(handlers_.HandlePacket(
      MakePacket(chirp::gateway::GET_USER_DEVICES_REQ, req.SerializeAsString()), &resp));
  EXPECT_EQ(resp.msg_id(), chirp::gateway::GET_USER_DEVICES_RESP);
  chirp::app_notification::GetUserDevicesResponse body;
  ASSERT_TRUE(body.ParseFromString(resp.body()));
  ASSERT_EQ(body.devices_size(), 1);
  EXPECT_EQ(body.devices(0).device_id(), "dev-4");
  EXPECT_EQ(body.devices(0).platform(), "web");
  EXPECT_EQ(body.devices(0).app_version(), "1.2");
  EXPECT_EQ(body.devices(0).os_version(), "linux");
  EXPECT_TRUE(body.devices(0).is_active());

  // Empty user_id / garbage: INVALID_PARAM.
  Packet resp2;
  ASSERT_TRUE(handlers_.HandlePacket(
      MakePacket(chirp::gateway::GET_USER_DEVICES_REQ, "garbage"), &resp2));
  ASSERT_TRUE(body.ParseFromString(resp2.body()));
  EXPECT_EQ(body.code(), ErrorCode::INVALID_PARAM);
}

TEST_F(NotificationHandlersTest, PushesToRegisteredDevice) {
  chirp::app_notification::DeviceRegistration reg;
  reg.device_id = "dev-5";
  reg.user_id = "u5";
  reg.platform = "android";
  reg.fcm_token = "tok";  // untokened devices fail closed now
  svc_.RegisterDevice(reg);

  chirp::app_notification::PushNotificationRequest req;
  req.set_user_id("u5");
  req.set_title("t");
  req.set_body("b");
  (*req.mutable_data())["k"] = "v";
  Packet resp;
  ASSERT_TRUE(handlers_.HandlePacket(
      MakePacket(chirp::gateway::PUSH_NOTIFICATION_REQ, req.SerializeAsString()), &resp));
  EXPECT_EQ(resp.msg_id(), chirp::gateway::PUSH_NOTIFICATION_RESP);
  EXPECT_EQ(resp.sequence(), kSeq);
  chirp::app_notification::PushNotificationResponse ok;
  ASSERT_TRUE(ok.ParseFromString(resp.body()));
  EXPECT_EQ(ok.code(), ErrorCode::OK);

  // A user with no devices: USER_NOT_FOUND.
  req.set_user_id("nobody");
  Packet resp2;
  ASSERT_TRUE(handlers_.HandlePacket(
      MakePacket(chirp::gateway::PUSH_NOTIFICATION_REQ, req.SerializeAsString()), &resp2));
  chirp::app_notification::PushNotificationResponse missing;
  ASSERT_TRUE(missing.ParseFromString(resp2.body()));
  EXPECT_EQ(missing.code(), ErrorCode::USER_NOT_FOUND);

  // Empty user_id / garbage: INVALID_PARAM.
  Packet resp3;
  ASSERT_TRUE(handlers_.HandlePacket(
      MakePacket(chirp::gateway::PUSH_NOTIFICATION_REQ, "garbage"), &resp3));
  chirp::app_notification::PushNotificationResponse bad;
  ASSERT_TRUE(bad.ParseFromString(resp3.body()));
  EXPECT_EQ(bad.code(), ErrorCode::INVALID_PARAM);
}

TEST_F(NotificationHandlersTest, UnknownMsgIdReturnsFalse) {
  Packet resp;
  EXPECT_FALSE(handlers_.HandlePacket(
      MakePacket(chirp::gateway::SEND_MESSAGE_REQ, ""), &resp));
  EXPECT_FALSE(handlers_.HandlePacket(
      MakePacket(chirp::gateway::HEARTBEAT_PING, ""), &resp));  // other plane's id
}

// --- Caller authentication gate (audit table 1, P0 half) ----------------------

TEST(CallerAuthGateTest, OpenPlaneServesEveryPacket) {
  EXPECT_EQ(chirp::app_notification::GateCallerPacket(
                false, "", MakePacket(chirp::gateway::PUSH_NOTIFICATION_REQ, "")),
            chirp::app_notification::CallerAuthVerdict::kServe);
  EXPECT_EQ(chirp::app_notification::GateCallerPacket(
                false, "", MakePacket(chirp::gateway::SERVER_AUTH_REQ, "")),
            chirp::app_notification::CallerAuthVerdict::kServe);
}

TEST(CallerAuthGateTest, TrustedConnectionBypassesHandshake) {
  EXPECT_EQ(chirp::app_notification::GateCallerPacket(
                true, "s3cr3t", MakePacket(chirp::gateway::PUSH_NOTIFICATION_REQ, "")),
            chirp::app_notification::CallerAuthVerdict::kServe);
}

TEST(CallerAuthGateTest, UntrustedHandshakeRoutesToHandshake) {
  EXPECT_EQ(chirp::app_notification::GateCallerPacket(
                false, "s3cr3t", MakePacket(chirp::gateway::SERVER_AUTH_REQ, "")),
            chirp::app_notification::CallerAuthVerdict::kHandshake);
}

TEST(CallerAuthGateTest, UntrustedRpcPacketIsUnauthorized) {
  EXPECT_EQ(chirp::app_notification::GateCallerPacket(
                false, "s3cr3t", MakePacket(chirp::gateway::PUSH_NOTIFICATION_REQ, "")),
            chirp::app_notification::CallerAuthVerdict::kUnauthorized);
  EXPECT_EQ(chirp::app_notification::GateCallerPacket(
                false, "s3cr3t", MakePacket(chirp::gateway::GET_USER_DEVICES_REQ, "")),
            chirp::app_notification::CallerAuthVerdict::kUnauthorized);
}

TEST(CallerAuthGateTest, VerifyCallerSecretAcceptsMatchingSecret) {
  chirp::game_server_gateway::ServerAuthRequest req;
  req.set_service_id("chirp");
  req.set_protocol_version(1);
  req.set_secret("s3cr3t");

  Packet resp;
  ASSERT_TRUE(chirp::app_notification::VerifyCallerSecret(
      MakePacket(chirp::gateway::SERVER_AUTH_REQ, req.SerializeAsString()), "s3cr3t", &resp));
  EXPECT_EQ(resp.msg_id(), chirp::gateway::SERVER_AUTH_RESP);
  EXPECT_EQ(resp.sequence(), kSeq);

  chirp::game_server_gateway::ServerAuthResponse body;
  ASSERT_TRUE(body.ParseFromString(resp.body()));
  EXPECT_EQ(body.code(), ErrorCode::OK);
}

TEST(CallerAuthGateTest, VerifyCallerSecretRejectsWrongSecret) {
  chirp::game_server_gateway::ServerAuthRequest req;
  req.set_secret("other");

  Packet resp;
  ASSERT_FALSE(chirp::app_notification::VerifyCallerSecret(
      MakePacket(chirp::gateway::SERVER_AUTH_REQ, req.SerializeAsString()), "s3cr3t", &resp));
  EXPECT_EQ(resp.msg_id(), chirp::gateway::SERVER_AUTH_RESP);
  chirp::game_server_gateway::ServerAuthResponse body;
  ASSERT_TRUE(body.ParseFromString(resp.body()));
  EXPECT_EQ(body.code(), ErrorCode::AUTH_FAILED);
}

TEST(CallerAuthGateTest, VerifyCallerSecretRejectsMalformedAndNonHandshake) {
  Packet garbage;
  ASSERT_FALSE(chirp::app_notification::VerifyCallerSecret(
      MakePacket(chirp::gateway::SERVER_AUTH_REQ, "\xff\xfe not a proto"), "s3cr3t",
      &garbage));
  chirp::game_server_gateway::ServerAuthResponse body;
  ASSERT_TRUE(body.ParseFromString(garbage.body()));
  EXPECT_EQ(body.code(), ErrorCode::AUTH_FAILED);

  Packet not_auth;
  ASSERT_FALSE(chirp::app_notification::VerifyCallerSecret(
      MakePacket(chirp::gateway::PUSH_NOTIFICATION_REQ, ""), "s3cr3t", &not_auth));
  EXPECT_EQ(not_auth.msg_id(), chirp::gateway::SERVER_AUTH_RESP);
  EXPECT_FALSE(not_auth.body().empty());
}

}  // namespace
