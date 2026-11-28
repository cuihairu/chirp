#ifndef CHIRP_SERVICES_SEARCH_SEARCH_SERVER_H_
#define CHIRP_SERVICES_SEARCH_SEARCH_SERVER_H_

#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>

#include "message_search_index.h"

namespace chirp {
namespace common {
class LoginTokenVerifier;
}  // namespace common

namespace network {
class Session;
}  // namespace network

namespace gateway {
class Packet;
}  // namespace gateway

namespace search {

class MessageIndexSync;

// Connection-plane protocol handling for chirp_search (message_search
// batch): the SERVER_AUTH_REQ trust gate + LOGIN connection identity +
// SEARCH_MESSAGE_REQ queries. Same trust chain as chat's direct entry --
// a gateway per-client pipe first passes the service gate, then replays
// the client login verbatim; connection identity comes only from the login
// result, and no identity field in the request body is trusted.
//
// Two deliberate differences from chat:
// 1. No login rate limiting -- 5007 is not a public-facing direct entry
//    (production configures both secret and token; direct connections are
//    only for local debugging), and gateway-fanned login floods are
//    stopped upstream by chat's limiter;
// 2. No session slots (multiple endpoints per user coexist) -- a search
//    pipe is a secondary connection, one per client (SessionRegistry's
//    BindAuthenticatedSession would displace the old slot on the same
//    platform, which is the wrong semantics); a local map records the
//    identity and is cleared on disconnect.
class SearchServer {
 public:
  struct Options {
    // Shared service secret; empty = SERVER_AUTH_REQ is ignored (local
    // direct debugging only).
    std::string service_secret;
    // JWT verification key; empty = scaffolding login (the token is the
    // user_id, for local/smoke tests).
    std::string token_secret;
  };

  // sync may be null (the no-MySQL form): queries then fail closed with
  // INTERNAL_ERROR, and all other protocol behavior is unchanged.
  SearchServer(MessageSearchIndex& index, MessageIndexSync* sync, Options options);
  ~SearchServer();

  SearchServer(const SearchServer&) = delete;
  SearchServer& operator=(const SearchServer&) = delete;

  // Single-frame handling entry (TcpServer's on_frame callback).
  void HandleFrame(const std::shared_ptr<network::Session>& session,
                   std::string&& payload);

  // Session close (TcpServer's on_close callback): clears the local
  // identity and trust records.
  void HandleClose(const std::shared_ptr<network::Session>& session);

  // For tests and stats observation.
  size_t trusted_count() const;
  size_t authenticated_count() const;

 private:
  void HandleServerAuth(const std::shared_ptr<network::Session>& session,
                        const chirp::gateway::Packet& pkt);
  void HandleLogin(const std::shared_ptr<network::Session>& session,
                   const chirp::gateway::Packet& pkt);
  void HandleSearch(const std::shared_ptr<network::Session>& session,
                    const chirp::gateway::Packet& pkt);

  MessageSearchIndex& index_;
  MessageIndexSync* sync_;
  Options options_;
  std::unique_ptr<common::LoginTokenVerifier> verifier_;

  // Local (non-registry) connection state: service connections that passed
  // the trust gate + logged-in search connections.
  std::unordered_set<const network::Session*> trusted_;
  std::unordered_map<const network::Session*, std::string> user_of_;
};

}  // namespace search
}  // namespace chirp

#endif  // CHIRP_SERVICES_SEARCH_SEARCH_SERVER_H_
