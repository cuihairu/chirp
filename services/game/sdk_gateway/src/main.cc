#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <mutex>
#include <optional>
#include <random>
#include <string>
#include <unordered_map>

#include <asio.hpp>

#include "network/auth_client.h"
#include "network/session_registry.h"
#include "network/device_presence.h"
#include "network/service_bridge.h"
#include "logger.h"
#include "network/protobuf_framing.h"
#include "network/redis_session_manager.h"
#include "network/session.h"
#include "network/tcp_server.h"
#include "network/websocket_server.h"
#include "proto/auth.pb.h"
#include "proto/common.pb.h"
#include "proto/gateway.pb.h"

#include "common/metrics.h"
#include "common/metrics_http_server.h"
#include "common/crash_handler.h"

namespace {

int64_t NowMs() {
  using namespace std::chrono;
  return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

std::string GetArg(int argc, char** argv, const std::string& key, const std::string& def) {
  for (int i = 1; i < argc; i++) {
    if (argv[i] == key && i + 1 < argc) {
      return argv[i + 1];
    }
  }
  return def;
}

uint16_t ParseU16Arg(int argc, char** argv, const std::string& key, uint16_t def) {
  return static_cast<uint16_t>(std::atoi(GetArg(argc, argv, key, std::to_string(def)).c_str()));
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

void SendPacketAndClose(const std::shared_ptr<chirp::network::Session>& session,
                        chirp::gateway::MsgID msg_id,
                        int64_t seq,
                        const std::string& body) {
  chirp::gateway::Packet pkt;
  pkt.set_msg_id(msg_id);
  pkt.set_sequence(seq);
  pkt.set_body(body);
  auto framed = chirp::network::ProtobufFraming::Encode(pkt);
  session->SendAndClose(std::string(reinterpret_cast<const char*>(framed.data()), framed.size()));
}

void KickSession(const std::shared_ptr<chirp::network::Session>& session, const std::string& reason) {
  chirp::auth::KickNotify kick;
  kick.set_reason(reason.empty() ? "kicked" : reason);

  chirp::gateway::Packet kick_pkt;
  kick_pkt.set_msg_id(chirp::gateway::KICK_NOTIFY);
  kick_pkt.set_sequence(0);
  kick_pkt.set_body(kick.SerializeAsString());

  auto framed = chirp::network::ProtobufFraming::Encode(kick_pkt);
  session->SendAndClose(std::string(reinterpret_cast<const char*>(framed.data()), framed.size()));
}

void HandleLogin(const std::shared_ptr<chirp::network::Session>& session,
                 const chirp::gateway::Packet& pkt,
                 const chirp::auth::LoginRequest& req,
                 const std::shared_ptr<chirp::network::SessionRegistry>& state,
                 const std::shared_ptr<chirp::gateway::AuthClient>& auth,
                 const std::shared_ptr<chirp::gateway::RedisSessionManager>& redis_mgr,
                 chirp::gateway::ServiceBridge* bridge,
                 chirp::gateway::ServiceBridge* search_bridge) {
  const int64_t seq = pkt.sequence();
  auto send_err = [session, seq](chirp::common::ErrorCode code) {
    chirp::auth::LoginResponse resp;
    resp.set_code(code);
    resp.set_server_time(NowMs());
    SendPacket(session, chirp::gateway::LOGIN_RESP, seq, resp.SerializeAsString());
  };

  if (!auth) {
    chirp::auth::LoginResponse resp;
    resp.set_code(req.token().empty() ? chirp::common::INVALID_PARAM : chirp::common::OK);
    resp.set_server_time(NowMs());
    resp.set_user_id(req.token());
    resp.set_session_id(RandomHex(16));
    resp.set_kick_previous(true);
    resp.mutable_kick()->set_reason(chirp::network::LoginKickReason(req.platform()));
    // Same as the auth-backed path below: bind the session registry even in
    // the scaffolding fallback, or the 2xxx forwarding gate would silently
    // drop every chat packet for token-authenticated deployments (the
    // game-plane shape, where game_chat verifies tokens locally).
    if (!resp.user_id().empty()) {
      // Multi-device online (P0): slot key (user, platform) -- same platform
      // takes over, cross-platform coexists; the initial roster goes out with
      // the response and other online devices receive a presence event.
      auto old = chirp::network::BindAuthenticatedSession(state, resp.user_id(), resp.session_id(),
                                                          req.device_id(), session,
                                                          req.platform());
      if (old && old.get() != session.get()) {
        KickSession(old, chirp::network::LoginKickReason(req.platform()));
      }
      // Slot accounting (see the auth-backed path below for the reasoning).
      if (!old) {
        CHIRP_GAUGE_INC("chirp_game_gateway_sessions");
      }
      CHIRP_COUNTER("chirp_game_gateway_logins_total", 1);
      chirp::network::FillOnlineDevices(state, resp.user_id(), &resp, session.get());
      chirp::network::BroadcastDevicePresence(state, resp.user_id(), req.platform(),
                                              chirp::network::NormalizeDeviceId(req.device_id()),
                                              /*online=*/true, session.get());
    }
    SendPacket(session, chirp::gateway::LOGIN_RESP, seq, resp.SerializeAsString());
    if (bridge) {
      bridge->Attach(session, req.token(), req.device_id());
    }
    if (search_bridge) {
      search_bridge->Attach(session, req.token(), req.device_id());
    }
    return;
  }

  auth->AsyncLogin(req, seq,
                   [session, seq, req, state, redis_mgr, bridge, search_bridge, send_err](const chirp::auth::LoginResponse& auth_resp) {
    chirp::auth::LoginResponse resp = auth_resp;
    if (resp.code() != chirp::common::OK) {
      SendPacket(session, chirp::gateway::LOGIN_RESP, seq, resp.SerializeAsString());
      return;
    }

    const std::string user_id = resp.user_id().empty() ? req.token() : resp.user_id();
    if (user_id.empty()) {
      send_err(chirp::common::INVALID_PARAM);
      return;
    }

    auto old = chirp::network::BindAuthenticatedSession(state, user_id, resp.session_id(),
                                                        req.device_id(), session,
                                                        req.platform());

    if (old && old.get() != session.get()) {
      const std::string reason = resp.has_kick() && !resp.kick().reason().empty()
                                     ? resp.kick().reason()
                                     : chirp::network::LoginKickReason(req.platform());
      KickSession(old, reason);
    }
    // Slot accounting: a null displaced session means the (user, platform)
    // slot is new (gauge inc); a displaced one replaced an existing slot
    // (count unchanged - the kicked session's release lands as a no-op).
    if (!old) {
      CHIRP_GAUGE_INC("chirp_game_gateway_sessions");
    }
    CHIRP_COUNTER("chirp_game_gateway_logins_total", 1);
    // Multi-device online (P0): the initial online-device roster (excluding
    // this session) goes out with the login response, and other online
    // devices receive this device's presence event.
    chirp::network::FillOnlineDevices(state, user_id, &resp, session.get());
    chirp::network::BroadcastDevicePresence(state, user_id, req.platform(),
                                            chirp::network::NormalizeDeviceId(req.device_id()),
                                            /*online=*/true, session.get());

    if (redis_mgr) {
      redis_mgr->AsyncClaim(user_id, req.platform(),
                            [session, seq, resp, bridge, search_bridge, req](std::optional<std::string> /*prev_owner*/) mutable {
          SendPacket(session, chirp::gateway::LOGIN_RESP, seq, resp.SerializeAsString());
          if (bridge) {
            bridge->Attach(session, req.token(), req.device_id());
          }
          if (search_bridge) {
            search_bridge->Attach(session, req.token(), req.device_id());
          }
        });
    } else {
      SendPacket(session, chirp::gateway::LOGIN_RESP, seq, resp.SerializeAsString());
      if (bridge) {
        bridge->Attach(session, req.token(), req.device_id());
      }
      if (search_bridge) {
        search_bridge->Attach(session, req.token(), req.device_id());
      }
    }
  });
}

void HandleLogout(const std::shared_ptr<chirp::network::Session>& session,
                  const chirp::gateway::Packet& pkt,
                  const chirp::auth::LogoutRequest& req,
                  const std::shared_ptr<chirp::network::SessionRegistry>& state,
                  const std::shared_ptr<chirp::gateway::AuthClient>& auth,
                  const std::shared_ptr<chirp::gateway::RedisSessionManager>& redis_mgr) {
  const int64_t seq = pkt.sequence();
  auto send = [session, seq](chirp::common::ErrorCode code, bool close) {
    chirp::auth::LogoutResponse resp;
    resp.set_code(code);
    resp.set_server_time(NowMs());
    if (close) {
      SendPacketAndClose(session, chirp::gateway::LOGOUT_RESP, seq, resp.SerializeAsString());
    } else {
      SendPacket(session, chirp::gateway::LOGOUT_RESP, seq, resp.SerializeAsString());
    }
  };

  if (req.user_id().empty()) {
    send(chirp::common::INVALID_PARAM, false);
    return;
  }

  const auto current = chirp::network::GetAuthenticatedSession(state, session);
  const std::string& cur_user = current.user_id;
  const std::string& cur_session_id = current.session_id;

  if (cur_user.empty() || cur_user != req.user_id()) {
    send(chirp::common::AUTH_FAILED, false);
    return;
  }
  if (!req.session_id().empty() && !cur_session_id.empty() && req.session_id() != cur_session_id) {
    send(chirp::common::SESSION_EXPIRED, false);
    return;
  }

  auto finalize = [session, seq, req, state, redis_mgr, send](const chirp::auth::LogoutResponse& auth_resp) mutable {
    chirp::auth::LogoutResponse resp = auth_resp;
    if (resp.code() == chirp::common::OK) {
      bool should_release = false;
      std::string removed_user_id;
      std::string removed_device_id;
      std::string removed_platform;
      should_release = chirp::network::RemoveAuthenticatedSession(state, session, &removed_user_id,
                                                                  &removed_device_id,
                                                                  &removed_platform);
      if (should_release) {
        CHIRP_GAUGE_DEC("chirp_game_gateway_sessions");
        if (redis_mgr) {
          redis_mgr->AsyncRelease(removed_user_id.empty() ? req.user_id() : removed_user_id,
                                  removed_platform);
        }
        // Multi-device online (P0): only a confirmed release broadcasts the
        // presence drop; a kicked old session does not broadcast.
        if (!removed_user_id.empty()) {
          chirp::network::BroadcastDevicePresence(state, removed_user_id, removed_platform,
                                                  removed_device_id, /*online=*/false);
        }
      }
      SendPacketAndClose(session, chirp::gateway::LOGOUT_RESP, seq, resp.SerializeAsString());
      return;
    }
    SendPacket(session, chirp::gateway::LOGOUT_RESP, seq, resp.SerializeAsString());
  };

  if (auth) {
    auth->AsyncLogout(req, seq, finalize);
  } else {
    chirp::auth::LogoutResponse resp;
    resp.set_code(chirp::common::OK);
    resp.set_server_time(NowMs());
    finalize(resp);
  }
}

// Single dispatch shared by the TCP and WS entry points (they used to be two
// copy-pasted switches). Chat business packets (2xxx) are piped to chat
// through the bridge when one is configured, 2248 goes to the search bridge
// (degrade semantics live in the bridge); unauthenticated 2xxx and every
// other unknown msg_id keep the historical silent-drop behavior.
void HandleClientPacket(const std::shared_ptr<chirp::network::SessionRegistry>& state,
                        const std::shared_ptr<chirp::gateway::AuthClient>& auth,
                        const std::shared_ptr<chirp::gateway::RedisSessionManager>& redis_mgr,
                        chirp::gateway::ServiceBridge* bridge,
                        chirp::gateway::ServiceBridge* search_bridge,
                        const std::shared_ptr<chirp::network::Session>& session,
                        const chirp::gateway::Packet& pkt) {
  switch (pkt.msg_id()) {
  case chirp::gateway::LOGIN_REQ: {
    chirp::auth::LoginRequest req;
    if (!req.ParseFromArray(pkt.body().data(), static_cast<int>(pkt.body().size()))) {
      chirp::auth::LoginResponse resp;
      resp.set_code(chirp::common::INVALID_PARAM);
      resp.set_server_time(NowMs());
      SendPacket(session, chirp::gateway::LOGIN_RESP, pkt.sequence(), resp.SerializeAsString());
      return;
    }
    HandleLogin(session, pkt, req, state, auth, redis_mgr, bridge, search_bridge);
    break;
  }
  case chirp::gateway::LOGOUT_REQ: {
    chirp::auth::LogoutRequest req;
    if (!req.ParseFromArray(pkt.body().data(), static_cast<int>(pkt.body().size()))) {
      chirp::auth::LogoutResponse resp;
      resp.set_code(chirp::common::INVALID_PARAM);
      resp.set_server_time(NowMs());
      SendPacket(session, chirp::gateway::LOGOUT_RESP, pkt.sequence(), resp.SerializeAsString());
      return;
    }
    HandleLogout(session, pkt, req, state, auth, redis_mgr);
    break;
  }
  case chirp::gateway::HEARTBEAT_PING: {
    chirp::gateway::HeartbeatPing ping;
    if (!ping.ParseFromArray(pkt.body().data(), static_cast<int>(pkt.body().size()))) {
      chirp::common::Logger::Instance().Warn("failed to parse HeartbeatPing body");
      return;
    }

    chirp::gateway::HeartbeatPong pong;
    pong.set_timestamp(ping.timestamp());
    pong.set_server_time(NowMs());

    SendPacket(session, chirp::gateway::HEARTBEAT_PONG, pkt.sequence(), pong.SerializeAsString());
    break;
  }
  default: {
    const auto id = static_cast<int>(pkt.msg_id());
    // 2248 (SEARCH_MESSAGE_REQ) is routed ahead of the chat 2xxx wildcard:
    // search goes through the search bridge's per-client pipe, whose
    // degradation semantics (no kick, pipe drop returns SERVER_UNAVAILABLE,
    // automatic redial) all live inside the bridge. When search is not
    // configured (search_bridge is empty) it falls back to the chat wildcard,
    // byte-identical to the boundary behavior before search was attached.
    if (search_bridge != nullptr && id == chirp::gateway::SEARCH_MESSAGE_REQ) {
      if (!chirp::network::GetAuthenticatedSession(state, session).user_id.empty()) {
        search_bridge->ForwardPacket(session.get(), pkt, id);
      }
      break;
    }
    // Chat business packets relay through the per-client pipeline once the
    // client is authenticated; chat answers on the same connection, so the
    // edge never synthesizes responses for them. Without a bridge (or before
    // login) they stay ignored, matching the pre-bridge edge behavior.
    if (bridge != nullptr && id >= 2001 && id <= 2999) {
      if (!chirp::network::GetAuthenticatedSession(state, session).user_id.empty()) {
        bridge->ForwardPacket(session.get(), pkt, id);
      }
      break;
    }
    // For scaffolding: ignore unknown/unimplemented messages.
    break;
  }
  }
}

} // namespace

int main(int argc, char** argv) {
  // Crash collection: the first statement in main, before any flag/log
  // initialization (see CRASH_COLLECTION.md).
  chirp::common::crash::Initialize(argc, argv);
  using chirp::common::Logger;

  Logger::Instance().SetLevel(Logger::Level::kInfo);
  const uint16_t port = ParseU16Arg(argc, argv, "--port", 5000);
  const std::string host = GetArg(argc, argv, "--host", "0.0.0.0");

  const uint16_t ws_port = ParseU16Arg(argc, argv, "--ws_port", static_cast<uint16_t>(port + 1));
  const std::string auth_host = GetArg(argc, argv, "--auth_host", "");
  const uint16_t auth_port = ParseU16Arg(argc, argv, "--auth_port", 6000);

  const std::string redis_host = GetArg(argc, argv, "--redis_host", "");
  const uint16_t redis_port = ParseU16Arg(argc, argv, "--redis_port", 6379);
  const int redis_ttl_seconds = std::atoi(GetArg(argc, argv, "--redis_ttl", "3600").c_str());
  const uint16_t metrics_port = ParseU16Arg(argc, argv, "--metrics_port", 0);
  std::string instance_id = GetArg(argc, argv, "--instance_id", "");
  if (instance_id.empty()) {
    instance_id = RandomHex(8);
  }

  const std::string chat_host = GetArg(argc, argv, "--chat_host", "");
  const uint16_t chat_port = ParseU16Arg(argc, argv, "--chat_port", 7000);
  const std::string chat_service_id = GetArg(argc, argv, "--chat_service_id", "gateway");
  const std::string chat_service_secret = GetArg(argc, argv, "--chat_service_secret", "");
  // Search pipeline: 2248 only, degrade failure mode (bridge-internal).
  // Empty --search_host leaves 2248 falling through to the chat catch-all,
  // matching the pre-search edge behavior.
  const std::string search_host = GetArg(argc, argv, "--search_host", "");
  const uint16_t search_port = ParseU16Arg(argc, argv, "--search_port", 5007);

  Logger::Instance().Info("chirp_game_sdk_gateway starting tcp=" + std::to_string(port) + " ws=" + std::to_string(ws_port) +
                          (auth_host.empty() ? "" : (" auth=" + auth_host + ":" + std::to_string(auth_port))) +
                          (redis_host.empty() ? "" : (" redis=" + redis_host + ":" + std::to_string(redis_port) +
                                                      " instance=" + instance_id)) +
                          (chat_host.empty() ? "" : (" chat=" + chat_host + ":" + std::to_string(chat_port))) +
                          (search_host.empty() ? "" : (" search=" + search_host + ":" + std::to_string(search_port))));

  asio::io_context io;

  auto state = std::make_shared<chirp::network::SessionRegistry>();
  std::shared_ptr<chirp::gateway::AuthClient> auth;
  if (!auth_host.empty()) {
    auth = std::make_shared<chirp::gateway::AuthClient>(io, auth_host, auth_port);
  }

  std::unique_ptr<chirp::gateway::ServiceBridge> bridge;
  if (!chat_host.empty()) {
    bridge = std::make_unique<chirp::gateway::ServiceBridge>(io, chat_host, chat_port,
                                                             chat_service_id, chat_service_secret);
  }
  // Search pipe (dedicated to 2248, with degradation semantics): same gate as
  // the chat bridge (service_id/secret reuse the chat configuration; the
  // search side just needs the same --gateway_service_secret).
  std::unique_ptr<chirp::gateway::ServiceBridge> search_bridge;
  if (!search_host.empty()) {
    search_bridge = std::make_unique<chirp::gateway::ServiceBridge>(
        io, search_host, search_port, chat_service_id, chat_service_secret,
        /*search_degrade=*/true);
  }

  std::shared_ptr<chirp::gateway::RedisSessionManager> redis_mgr;
  if (!redis_host.empty()) {
    redis_mgr = std::make_shared<chirp::gateway::RedisSessionManager>(
        io, redis_host, redis_port, instance_id, redis_ttl_seconds,
        // The payload carries the normalized platform: kick exactly the
        // session logged in from the same platform, other platforms coexist
        // (cross-instance half of multi-device takeover, slot key consistent
        // with the local registry).
        [state](const std::string& user_id, const std::string& platform) {
          if (auto s = chirp::network::GetSession(state, user_id, platform)) {
            KickSession(s, "login from another gateway instance");
          }
        });
  }

  // One dispatch pair shared by TCP and WS (the two on_frame switches used
  // to be copy-pasted copies of each other).
  auto on_frame = [state, auth, redis_mgr,
                   bridge_raw = bridge.get(),
                   search_bridge_raw = search_bridge.get()](std::shared_ptr<chirp::network::Session> session,
                                                            std::string&& payload) {
    chirp::gateway::Packet pkt;
    if (!pkt.ParseFromArray(payload.data(), static_cast<int>(payload.size()))) {
      Logger::Instance().Warn("failed to parse Packet from client");
      return;
    }
    CHIRP_COUNTER("chirp_game_gateway_packets_total", 1);
    HandleClientPacket(state, auth, redis_mgr, bridge_raw, search_bridge_raw, session, pkt);
  };
  auto on_close = [state, redis_mgr,
                   bridge_raw = bridge.get(),
                   search_bridge_raw = search_bridge.get()](std::shared_ptr<chirp::network::Session> session) {
    std::string user_id;
    std::string device_id;
    std::string platform;
    const bool should_release =
        chirp::network::RemoveAuthenticatedSession(state, session, &user_id, &device_id, &platform);
    if (should_release) {
      CHIRP_GAUGE_DEC("chirp_game_gateway_sessions");
      if (redis_mgr) {
        redis_mgr->AsyncRelease(user_id, platform);
      }
      // Multi-device online (P0): only a confirmed release broadcasts the
      // presence drop.
      if (!user_id.empty()) {
        chirp::network::BroadcastDevicePresence(state, user_id, platform, device_id,
                                                /*online=*/false);
      }
    }
    if (bridge_raw) {
      bridge_raw->Detach(session.get());
    }
    if (search_bridge_raw) {
      search_bridge_raw->Detach(session.get());
    }
  };

  chirp::network::TcpServer server(io, port, on_frame, on_close, host);

  chirp::network::WebSocketServer ws_server(io, ws_port, on_frame, on_close, host);

  server.Start();
  ws_server.Start();

  // Minimal metrics endpoint, opt-in via --metrics_port (0 = off; default
  // keeps the listening surface unchanged). Declared after io so it dies
  // first; a failed bind logs and the gateway continues without metrics.
  std::optional<chirp::common::MetricsHttpServer> metrics_server;
  if (metrics_port > 0) {
    metrics_server.emplace(io, metrics_port);
    if (metrics_server->Start()) {
      Logger::Instance().Info("Metrics endpoint listening on TCP:" +
                              std::to_string(metrics_port) + " (/metrics)");
    } else {
      Logger::Instance().Warn("Metrics endpoint failed to bind TCP:" +
                              std::to_string(metrics_port) + "; continuing without metrics");
      metrics_server.reset();
    }
  }

  asio::signal_set signals(io, SIGINT, SIGTERM);
  signals.async_wait([&](const std::error_code& /*ec*/, int /*sig*/) {
    Logger::Instance().Info("shutdown requested");
    server.Stop();
    ws_server.Stop();
    if (metrics_server) {
      metrics_server->Stop();
    }
    io.stop();
  });

  io.run();
  Logger::Instance().Info("chirp_game_sdk_gateway exited");
  return 0;
}
