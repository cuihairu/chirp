// NPC dialog service: a server-plane client (no player-facing listener).
//
// Dials the hub as a service, receives npc.player_message events, answers
// through the injection path, and acknowledges. Flags mirror the chat
// service's server-gateway flags.
#include <asio.hpp>

#include <csignal>
#include <functional>
#include <memory>
#include <optional>
#include <string>

#include "common/metrics.h"
#include "common/metrics_http_server.h"
#include "common/crash_handler.h"
#include "logger.h"
#include "npc_engine.h"
#include "npc_responder.h"
#include "proto/game_server_gateway.pb.h"
#include "runtime_utils.h"
#include "network/server_gateway_peer.h"

namespace {

using chirp::common::Logger;

}  // namespace

int main(int argc, char** argv) {
  // Crash collection: the first statement in main, before any flag/log
  // initialization (see CRASH_COLLECTION.md).
  chirp::common::crash::Initialize(argc, argv);
  Logger::Instance().SetLevel(Logger::Level::kInfo);

  const std::string hub_host =
      chirp::chat::runtime::GetArg(argc, argv, "--server_gateway_host", "");
  if (hub_host.empty()) {
    Logger::Instance().Warn(
        "no --server_gateway_host configured; the NPC dialog service has "
        "nothing to do without the server plane - exiting");
    return 0;
  }
  const uint16_t hub_port = chirp::chat::runtime::ParseU16Arg(
      argc, argv, "--server_gateway_port", 8100);

  // Rules: --rules_file when given (missing file keeps the demo rules and
  // says so), built-in demo rules otherwise.
  auto engine = std::make_shared<chirp::npc::RuleBasedNpcEngine>(chirp::npc::DemoRules());
  const std::string rules_file =
      chirp::chat::runtime::GetArg(argc, argv, "--rules_file", "");
  if (rules_file.empty()) {
    Logger::Instance().Warn("no --rules_file; using built-in demo rules");
  } else if (!engine->LoadFile(rules_file)) {
    Logger::Instance().Warn("cannot open rules file " + rules_file +
                            "; using built-in demo rules");
  } else {
    Logger::Instance().Info("loaded " + std::to_string(engine->rule_count()) +
                            " npc rules from " + rules_file);
  }
  engine->set_fallback_reply(
      chirp::chat::runtime::GetArg(argc, argv, "--fallback_reply", "..."));

  asio::io_context io;

  chirp::network::ServerGatewayPeer::Options options;
  options.host = hub_host;
  options.port = hub_port;
  options.service_id =
      chirp::chat::runtime::GetArg(argc, argv, "--server_gateway_service", "npc_dialog");
  options.secret =
      chirp::chat::runtime::GetArg(argc, argv, "--server_gateway_secret", "");
  options.reconnect_delay_seconds = chirp::chat::runtime::ParseIntArg(
      argc, argv, "--server_gateway_reconnect", 3);
  const uint16_t metrics_port = chirp::chat::runtime::ParseU16Arg(
      argc, argv, "--metrics_port", 0);

  // The responder needs the peer (to inject replies and ack) and the peer's
  // event handler needs the responder; break the cycle through the peer
  // variable, which outlives the io loop below.
  std::shared_ptr<chirp::network::ServerGatewayPeer> peer;
  auto responder = std::make_shared<chirp::npc::NpcResponder>(
      *engine,
      [&peer](const chirp::game_server_gateway::MessageInjectRequest& req,
              std::function<void(chirp::common::ErrorCode)> cb) {
        CHIRP_COUNTER("chirp_npc_dialog_replies_total", 1);
        peer->SendInject(req, std::move(cb));
      },
      [&peer](const chirp::game_server_gateway::EventAckRequest& req,
              std::function<void(chirp::common::ErrorCode)> cb) {
        peer->SendEventAck(req, std::move(cb));
      });
  peer = chirp::network::ServerGatewayPeer::Create(
      io, std::move(options),
      [](const chirp::game_server_gateway::InjectMessageNotify&) {},  // consumes events only
      [responder](const chirp::game_server_gateway::EventDeliverNotify& event) {
        CHIRP_COUNTER("chirp_npc_dialog_events_total", 1);
        responder->OnEvent(event);
      });
  peer->Start();

  // Minimal metrics endpoint, opt-in via --metrics_port (0 = off; default
  // keeps the listening surface unchanged). Declared after io so it dies
  // first; a failed bind logs and the service continues without metrics.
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
    peer->Stop();
    if (metrics_server) {
      metrics_server->Stop();
    }
    io.stop();
  });

  Logger::Instance().Info("npc_dialog service connecting to " + hub_host + ":" +
                          std::to_string(hub_port) + " as " +
                          (rules_file.empty() ? std::string("demo rules")
                                              : rules_file));
  io.run();
  return 0;
}
