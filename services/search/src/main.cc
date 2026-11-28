// chirp_search: message search service (message_search batch).
//
// MySQL messages table -> SQLite FTS5 index (startup full backfill + 100ms
// tail pump), with a gateway per-client pipe on port 5007: SERVER_AUTH_REQ
// trust gate + LOGIN replay + SEARCH_MESSAGE_REQ search. Topology and protocol
// are in docs/design-notes/message_search.md.
#include <asio.hpp>

#include <csignal>
#include <cstdio>
#include <functional>
#include <memory>
#include <optional>
#include <string>

#include "common/metrics.h"
#include "common/metrics_http_server.h"
#include "common/crash_handler.h"
#include "index_sync.h"
#include "logger.h"
#include "message_search_index.h"
#include "mysql_message_store.h"
#include "network/tcp_server.h"
#include "runtime_utils.h"
#include "search_server.h"

namespace {

using chirp::common::Logger;

}  // namespace

int main(int argc, char** argv) {
  // Crash collection: the first statement in main, before any flag/log
  // initialization (see CRASH_COLLECTION.md).
  chirp::common::crash::Initialize(argc, argv);
  Logger::Instance().SetLevel(Logger::Level::kInfo);

  const std::string host =
      chirp::chat::runtime::GetArg(argc, argv, "--host", "0.0.0.0");
  const uint16_t port =
      chirp::chat::runtime::ParseU16Arg(argc, argv, "--port", 5007);
  const std::string db_path =
      chirp::chat::runtime::GetArg(argc, argv, "--db_path", "search_index.db");
  const uint16_t metrics_port =
      chirp::chat::runtime::ParseU16Arg(argc, argv, "--metrics_port", 0);

  // MySQL is the authoritative source of facts: without it, search has only
  // a potentially stale index (wrong results are worse than no results), so
  // we take the same posture as npc_dialog exiting when there is no hub.
  const std::string mysql_host =
      chirp::chat::runtime::GetArg(argc, argv, "--mysql_host", "");
  if (mysql_host.empty()) {
    Logger::Instance().Warn(
        "no --mysql_host configured; search has no authoritative source to "
        "serve from - exiting");
    return 0;
  }
  const uint16_t mysql_port =
      chirp::chat::runtime::ParseU16Arg(argc, argv, "--mysql_port", 3306);
  const std::string mysql_db =
      chirp::chat::runtime::GetArg(argc, argv, "--mysql_database", "chirp");
  const std::string mysql_user =
      chirp::chat::runtime::GetArg(argc, argv, "--mysql_user", "chirp");
  const std::string mysql_password =
      chirp::chat::runtime::GetArg(argc, argv, "--mysql_password", "");

  chirp::search::SearchServer::Options options;
  // In production the gateway per-client pipe first passes the
  // SERVER_AUTH_REQ trust gate. Leaving both empty = scaffolding form (local
  // direct-connect debugging), same convention as the chat direct entry.
  options.service_secret =
      chirp::chat::runtime::GetArg(argc, argv, "--gateway_service_secret", "");
  options.token_secret =
      chirp::chat::runtime::GetArg(argc, argv, "--token_secret", "");

  asio::io_context io;

  auto pool = std::make_shared<chirp::chat::MySQLConnectionPool>(
      4, mysql_host, mysql_port, mysql_db, mysql_user, mysql_password);

  auto index = std::make_shared<chirp::search::MessageSearchIndex>();
  std::string open_err;
  if (!index->Open(db_path, &open_err)) {
    Logger::Instance().Error("cannot open search index at " + db_path +
                             ": " + open_err);
    return 1;
  }

  auto sync = std::make_shared<chirp::search::MessageIndexSync>(*index, *pool);
  int64_t backfilled = 0;
  std::string backfill_err;
  if (!sync->Backfill(&backfilled, &backfill_err)) {
    Logger::Instance().Error("search index backfill failed: " + backfill_err);
    return 1;
  }
  Logger::Instance().Info("search index ready: " + std::to_string(backfilled) +
                          " messages backfilled from mysql, " +
                          std::to_string(index->DocumentCount()) +
                          " documents in index");

  chirp::search::SearchServer server(*index, sync.get(), std::move(options));

  chirp::network::TcpServer tcp(
      io, port,
      [&server](const std::shared_ptr<chirp::network::Session>& session,
                std::string&& payload) { server.HandleFrame(session, std::move(payload)); },
      [&server](const std::shared_ptr<chirp::network::Session>& session) {
        server.HandleClose(session);
      },
      host);
  tcp.Start();

  // Tail pump: every 100ms, advance new messages above the id cursor into the
  // index. Failures are only logged and retried on the next beat (brief MySQL
  // flakiness should not kill the service).
  asio::steady_timer tail_timer(io);
  std::function<void(const std::error_code&)> pump_tail;
  pump_tail = [&](const std::error_code& ec) {
    if (ec) {
      return;  // canceled / shutting down
    }
    std::string pump_err;
    if (!sync->PumpTail(&pump_err)) {
      Logger::Instance().Warn("search tail pump failed: " + pump_err);
    }
    tail_timer.expires_after(std::chrono::milliseconds(100));
    tail_timer.async_wait(pump_tail);
  };
  tail_timer.expires_after(std::chrono::milliseconds(100));
  tail_timer.async_wait(pump_tail);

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
    Logger::Instance().Info("search service shutting down");
    tail_timer.cancel();
    tcp.Stop();
    if (metrics_server) {
      metrics_server->Stop();
    }
    io.stop();
  });

  Logger::Instance().Info("chirp_search listening on " + host + ":" +
                          std::to_string(port) + " (index: " + db_path + ")");
  io.run();
  Logger::Instance().Info("search service stopped.");
  return 0;
}
