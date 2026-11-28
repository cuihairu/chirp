#include "network/service_bridge.h"

#include <array>
#include <chrono>
#include <deque>
#include <utility>
#include <vector>

#include "logger.h"
#include "network/byte_order.h"
#include "network/protobuf_framing.h"
#include "proto/auth.pb.h"
#include "proto/chat.pb.h"
#include "proto/common.pb.h"
#include "proto/gateway.pb.h"
#include "proto/game_server_gateway.pb.h"

namespace chirp::gateway {
namespace {

// Shared frame cap with the other internal-plane peers (server_gateway_peer).
constexpr uint32_t kMaxFrameBytes = 4u * 1024u * 1024u;
// The whole handshake (dial + service auth + login replay) must finish within
// this budget or the client is kicked with a clear reason instead of hanging.
constexpr auto kHandshakeTimeout = std::chrono::seconds(5);
// Bounded queue for 2xxx packets that arrive while the handshake is running.
constexpr size_t kMaxPendingPackets = 64;

std::vector<uint8_t> FramePacket(const chirp::gateway::Packet& pkt) {
  auto framed = chirp::network::ProtobufFraming::Encode(pkt);
  return framed;
}

void SendKickAndClose(const std::shared_ptr<chirp::network::Session>& client,
                      const std::string& reason) {
  chirp::auth::KickNotify kick;
  kick.set_reason(reason.empty() ? "kicked" : reason);

  chirp::gateway::Packet kick_pkt;
  kick_pkt.set_msg_id(chirp::gateway::KICK_NOTIFY);
  kick_pkt.set_sequence(0);
  kick_pkt.set_body(kick.SerializeAsString());

  auto framed = FramePacket(kick_pkt);
  client->SendAndClose(std::string(reinterpret_cast<const char*>(framed.data()), framed.size()));
}

} // namespace

struct ServiceBridge::InternalConn : std::enable_shared_from_this<InternalConn> {
  enum class State { kConnecting, kAuthenticating, kLoggingIn, kReady };

  InternalConn(asio::io_context& io, ServiceBridge* bridge,
               std::shared_ptr<chirp::network::Session> client_in)
      : socket(io),
        handshake_timer(io),
        owner(bridge),
        client(std::move(client_in)) {}

  asio::ip::tcp::socket socket;
  asio::steady_timer handshake_timer;
  ServiceBridge* owner;
  std::weak_ptr<chirp::network::Session> client;

  State state{State::kConnecting};
  // closing: the internal side is down (Detach / failure); in-flight
  // completion handlers must neither fail the client nor re-close.
  // failed: FailClient has already run for this connection - the map entry
  // is gone and the real client has been kicked exactly once (kick mode).
  bool closing{false};
  bool failed{false};
  int64_t next_seq{1};
  // request_id backstop generator (ForwardPacket fills it in for packets left at the default; monotonic, per connection).
  int64_t next_request_id{1};

  std::array<uint8_t, 4> header{};
  std::string body;

  // One-in-flight async write queue: a blocking write on the gateway's main
  // io thread would stall every client, and interleaved async_writes would
  // corrupt the frame stream.
  std::deque<std::vector<uint8_t>> write_q;
  bool writing{false};

  // 2xxx packets captured between Attach() and ready, flushed in order.
  std::deque<std::vector<uint8_t>> pending;

  void Close() {
    if (closing) {
      return;
    }
    closing = true;
    asio::error_code ignored;
    socket.shutdown(asio::ip::tcp::socket::shutdown_both, ignored);
    socket.close(ignored);
    handshake_timer.cancel();
  }

  void EnqueueFrame(std::vector<uint8_t> framed) {
    write_q.push_back(std::move(framed));
    if (!writing) {
      DoWrite();
    }
  }

  void DoWrite() {
    if (closing || write_q.empty()) {
      return;
    }
    writing = true;
    auto self = shared_from_this();
    asio::async_write(
        socket, asio::buffer(write_q.front().data(), write_q.front().size()),
        [self](const std::error_code& ec, std::size_t) {
          self->writing = false;
          if (ec) {
            self->OnConnectionLost();
            return;
          }
          self->write_q.pop_front();
          self->DoWrite();
        });
  }

  void ReadHeader() {
    auto self = shared_from_this();
    asio::async_read(socket, asio::buffer(header), [self](const std::error_code& ec, std::size_t) {
      if (self->closing || ec) {
        self->OnConnectionLost();
        return;
      }
      const uint32_t size = chirp::network::ReadU32BE(self->header.data());
      if (size == 0 || size > kMaxFrameBytes) {
        chirp::common::Logger::Instance().Warn("service bridge: invalid frame size from backend");
        self->OnConnectionLost();
        return;
      }
      self->ReadBody(size);
    });
  }

  void ReadBody(uint32_t size) {
    auto self = shared_from_this();
    body.resize(size);
    asio::async_read(socket, asio::buffer(body.data(), body.size()),
                     [self](const std::error_code& ec, std::size_t) {
                       if (self->closing || ec) {
                         self->OnConnectionLost();
                         return;
                       }
                       chirp::gateway::Packet pkt;
                       if (!pkt.ParseFromArray(self->body.data(),
                                               static_cast<int>(self->body.size()))) {
                         chirp::common::Logger::Instance().Warn(
                             "service bridge: failed to parse Packet from backend");
                         self->OnConnectionLost();
                         return;
                       }
                       self->HandleFrame(pkt);
                       if (!self->closing) {
                         self->ReadHeader();
                       }
                     });
  }

  void HandleFrame(const chirp::gateway::Packet& pkt) {
    switch (state) {
    case State::kAuthenticating: {
      if (pkt.msg_id() != chirp::gateway::SERVER_AUTH_RESP) {
        chirp::common::Logger::Instance().Warn(
            "service bridge: unexpected first frame from backend, msg_id=" +
            std::to_string(static_cast<int>(pkt.msg_id())));
        owner->FailClient(*this, "chat unavailable");
        return;
      }
      chirp::game_server_gateway::ServerAuthResponse resp;
      if (!resp.ParseFromString(pkt.body()) || resp.code() != chirp::common::OK) {
        chirp::common::Logger::Instance().Warn("service bridge: backend rejected the service auth");
        owner->FailClient(*this, "chat unavailable");
        return;
      }
      state = State::kLoggingIn;
      // The handshake timer keeps running: login must land within the same
      // budget, a half-open dial should not strand the client either way.
      break;
    }
    case State::kLoggingIn: {
      if (pkt.msg_id() != chirp::gateway::LOGIN_RESP) {
        chirp::common::Logger::Instance().Warn(
            "service bridge: unexpected frame while logging in, msg_id=" +
            std::to_string(static_cast<int>(pkt.msg_id())));
        owner->FailClient(*this, "chat unavailable");
        return;
      }
      chirp::auth::LoginResponse resp;
      if (!resp.ParseFromString(pkt.body()) || resp.code() != chirp::common::OK) {
        chirp::common::Logger::Instance().Warn("service bridge: backend rejected the login replay");
        owner->FailClient(*this, "chat session rejected");
        return;
      }
      state = State::kReady;
      handshake_timer.cancel();
      while (!pending.empty()) {
        EnqueueFrame(std::move(pending.front()));
        pending.pop_front();
      }
      break;
    }
    case State::kReady: {
      // Verbatim pipe: responses and every push backend emits for this user go
      // straight back to the one client behind this connection. 2249
      // SEARCH_MESSAGE_RESP arrives here for the search instance.
      if (auto c = client.lock()) {
        auto framed = FramePacket(pkt);
        c->Send(std::string(reinterpret_cast<const char*>(framed.data()), framed.size()));
      }
      break;
    }
    case State::kConnecting:
      break;  // unreachable: reads start only after connect
    }
  }

  void OnConnectionLost() {
    if (closing) {
      return;  // Detach() or a prior failure already handled this connection
    }
    owner->FailClient(*this, state == State::kReady ? "chat session lost" : "chat unavailable");
  }
};

ServiceBridge::ServiceBridge(asio::io_context& io, std::string host, uint16_t port,
                             std::string service_id, std::string service_secret,
                             bool search_degrade)
    : io_(io),
      enabled_(!host.empty()),
      host_(std::move(host)),
      port_(port),
      service_id_(std::move(service_id)),
      service_secret_(std::move(service_secret)),
      search_degrade_(search_degrade) {}

ServiceBridge::~ServiceBridge() {
  for (auto& entry : conns_) {
    entry.second->Close();
  }
}

ServiceBridge::InternalConn& ServiceBridge::StartConn(
    const std::shared_ptr<chirp::network::Session>& client, const std::string& token,
    const std::string& device_id) {
  auto conn = std::make_shared<InternalConn>(io_, this, client);
  auto [it, inserted] = conns_.emplace(client.get(), conn);
  if (!inserted) {
    // Defensive: a second Attach for a live client replaces the old pipe.
    it->second->Close();
    it->second = conn;
  }

  // Bounded handshake: if backend never answers, the client is kicked with a
  // reason (kick mode) or the pipe is dropped for a later re-dial (degrade).
  conn->handshake_timer.expires_after(kHandshakeTimeout);
  std::weak_ptr<InternalConn> weak = conn;
  conn->handshake_timer.async_wait([weak](const std::error_code& ec) {
    auto conn = weak.lock();
    if (ec || !conn || conn->closing || conn->failed ||
        conn->state == InternalConn::State::kReady) {
      return;
    }
    chirp::common::Logger::Instance().Warn("service bridge: handshake timed out");
    conn->owner->FailClient(*conn, "chat unavailable");
  });

  auto resolver = std::make_shared<asio::ip::tcp::resolver>(io_);
  resolver->async_resolve(host_, std::to_string(port_),
                          [this, conn, resolver, token, device_id](
                              const std::error_code& ec,
                              asio::ip::tcp::resolver::results_type results) {
                            if (conn->closing) {
                              return;
                            }
                            if (ec) {
                              chirp::common::Logger::Instance().Warn(
                                  "service bridge: resolve failed: " + ec.message());
                              FailClient(*conn, "chat unavailable");
                              return;
                            }
                            asio::async_connect(
                                conn->socket, results,
                                [this, conn, token, device_id](
                                    const std::error_code& ec2,
                                    const asio::ip::tcp::endpoint&) {
                                  if (conn->closing) {
                                    return;
                                  }
                                  if (ec2) {
                                    chirp::common::Logger::Instance().Warn(
                                        "service bridge: connect failed: " + ec2.message());
                                    FailClient(*conn, "chat unavailable");
                                    return;
                                  }
                                  conn->state = InternalConn::State::kAuthenticating;
                                  chirp::game_server_gateway::ServerAuthRequest auth;
                                  auth.set_service_id(service_id_);
                                  auth.set_secret(service_secret_);
                                  auth.set_protocol_version(1);
                                  chirp::gateway::Packet auth_pkt;
                                  auth_pkt.set_msg_id(chirp::gateway::SERVER_AUTH_REQ);
                                  auth_pkt.set_sequence(0);
                                  auth_pkt.set_body(auth.SerializeAsString());
                                  conn->EnqueueFrame(FramePacket(auth_pkt));

                                  chirp::auth::LoginRequest login;
                                  login.set_token(token);
                                  login.set_device_id(device_id);
                                  chirp::gateway::Packet login_pkt;
                                  login_pkt.set_msg_id(chirp::gateway::LOGIN_REQ);
                                  login_pkt.set_sequence(conn->next_seq++);
                                  login_pkt.set_body(login.SerializeAsString());
                                  conn->EnqueueFrame(FramePacket(login_pkt));

                                  conn->ReadHeader();
                                });
                          });
  return *conn;
}

void ServiceBridge::Attach(const std::shared_ptr<chirp::network::Session>& client,
                           const std::string& token, const std::string& device_id) {
  if (!enabled_) {
    return;
  }
  // Credential retention: in degrade mode the next query after a dropped pipe
  // auto-redials based on these (kick mode does not need them, but keeping a
  // copy has no side effects, so both modes share one Attach path).
  ClientCreds& creds = creds_[client.get()];
  creds.client = client;
  creds.token = token;
  creds.device_id = device_id;
  StartConn(client, token, device_id);
}

void ServiceBridge::ForwardPacket(chirp::network::Session* client,
                                  const chirp::gateway::Packet& pkt, int msg_id) {
  if (!enabled_) {
    return;
  }
  const auto it = conns_.find(client);
  if (it == conns_.end() || it->second->closing) {
    // No usable pipe (never dialed / disconnected / handshake-failure already
    // cleared). In kick mode the client has been or is about to be kicked, so
    // there is nothing to do here; in search degrade mode answer
    // SERVER_UNAVAILABLE and redial in place - once search recovers, the
    // client's next query automatically gets a fresh pipe.
    if (search_degrade_ && msg_id == static_cast<int>(chirp::gateway::SEARCH_MESSAGE_REQ)) {
      DegradeSearch(*client, pkt);
      ReattachForDegrade(client);
    }
    return;
  }
  auto& conn = *it->second;
  // When request_id defaults to 0, backfill it with the per-connection
  // monotonic value (when the sending-side SDK carries an explicit value it is
  // passed through untouched): the gateway is the egress for client 2xxx
  // packets, so bare-protocol integrations that never generate a request_id
  // are still guaranteed cross-service correlation.
  auto outbound = pkt;
  if (outbound.request_id() == 0) {
    outbound.set_request_id(conn.next_request_id++);
  }
  auto framed = FramePacket(outbound);
  if (conn.state == InternalConn::State::kReady) {
    conn.EnqueueFrame(std::move(framed));
    return;
  }
  if (conn.pending.size() >= kMaxPendingPackets) {
    if (search_degrade_) {
      // Queue full = the backend is persistently unresponsive: degrade the
      // whole pipe (reply to each pending query with a degrade response),
      // reply to this one too, and keep the credentials for the next query to
      // redial. A search instance only receives 2248 per the gateway contract
      // (interception happens at the edge), so there is no need to branch on
      // msg_id here.
      FailClient(conn, "pending queue full");
      DegradeSearch(*client, pkt);
      return;
    }
    chirp::common::Logger::Instance().Warn(
        "service bridge: pending queue full, dropping a 2xxx packet");
    return;
  }
  conn.pending.push_back(std::move(framed));
}

void ServiceBridge::Detach(const chirp::network::Session* client) {
  const auto it = conns_.find(client);
  if (it != conns_.end()) {
    it->second->Close();
    conns_.erase(it);
  }
  creds_.erase(client);
}

void ServiceBridge::FailClient(InternalConn& conn, const std::string& reason) {
  if (conn.failed || conn.closing) {
    return;
  }
  // This function erases its own entry from conns_: hold a shared copy first,
  // and the caller's conn reference must not be touched after the erase.
  auto keep = conn.shared_from_this();
  conn.failed = true;
  conn.Close();
  auto client = conn.client.lock();
  if (client == nullptr) {
    return;
  }
  conns_.erase(client.get());
  if (!search_degrade_) {
    SendKickAndClose(client, reason);
    return;
  }
  // Search degrade semantics: do not kick the client and do not touch its
  // connection. Each pending query is answered SERVER_UNAVAILABLE, and the
  // credentials stay in creds_ - the client's next query auto-redials.
  // (Every pending frame is a 2248 the gateway intercepted and forwarded in,
  // so replying frame by frame is sufficient.)
  chirp::common::Logger::Instance().Warn(
      "service bridge: search pipe lost, degrading 2248 to SERVER_UNAVAILABLE: " + reason);
  while (!conn.pending.empty()) {
    const auto& framed = conn.pending.front();
    chirp::gateway::Packet pending_pkt;
    if (framed.size() > 4 &&
        pending_pkt.ParseFromArray(framed.data() + 4,
                                   static_cast<int>(framed.size() - 4))) {
      DegradeSearch(*client, pending_pkt);
    }
    conn.pending.pop_front();
  }
}

void ServiceBridge::DegradeSearch(chirp::network::Session& client,
                                  const chirp::gateway::Packet& pkt) {
  chirp::chat::SearchMessageResponse resp;
  resp.set_code(chirp::common::SERVER_UNAVAILABLE);

  chirp::gateway::Packet out;
  out.set_msg_id(chirp::gateway::SEARCH_MESSAGE_RESP);
  out.set_sequence(pkt.sequence());
  out.set_body(resp.SerializeAsString());

  auto framed = FramePacket(out);
  client.Send(std::string(reinterpret_cast<const char*>(framed.data()), framed.size()));
}

void ServiceBridge::ReattachForDegrade(const chirp::network::Session* client) {
  const auto it = creds_.find(client);
  if (it == creds_.end()) {
    return;
  }
  auto client_ptr = it->second.client.lock();
  if (client_ptr == nullptr) {
    creds_.erase(it);
    return;
  }
  StartConn(client_ptr, it->second.token, it->second.device_id);
}

} // namespace chirp::gateway
