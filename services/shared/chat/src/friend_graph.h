#ifndef CHIRP_CHAT_FRIEND_GRAPH_H_
#define CHIRP_CHAT_FRIEND_GRAPH_H_

#include <memory>
#include <string>

#include "network/redis_client.h"
#include "proto/social.pb.h"

namespace chirp {
namespace chat {

// Anti-harassment friend check (game_chat_features P2, 2255-2258): reads
// the friend snapshot persisted by the social plane. The key contract
// shares a source with kFriendsPrefix in services/social/src/main.cc
// (chirp:social:friends:<user_id>, value = StoredFriendList) -- a
// cross-service read-only consumer; this class never writes back, and the
// constants on both sides must change together.
//
// Snapshot semantics: friendships are persisted by the social plane in
// both directions (accepting a request writes a copy for each side), so
// reading the receiver's copy alone suffices. The check is best-effort --
// when Redis is unavailable, the key is missing (social configured without
// Redis or never had friends) or the payload is corrupt, everything is
// treated as "not friends" and the switch's decision collapses to the
// shared-group half alone: the degradation direction tightens (strangers
// are not mistakenly let through), never widens.
//
// Lock-free: the same io-thread contract as DeliveryPrefs; the send gate
// is called on the connection thread.
class FriendGraph {
 public:
  // With a null redis (deployment without --redis_host) the instance is
  // still usable and AreFriends is always false.
  explicit FriendGraph(std::shared_ptr<chirp::network::RedisClient> redis);

  // Whether sender appears in receiver's friend snapshot. Only called on
  // DM sends where the receiver has DM restrictions on. No cache -- one
  // Get per decision keeps it always fresh, and the snapshot itself has no
  // TTL.
  bool AreFriends(const std::string& receiver_id, const std::string& sender_id);

 private:
  std::shared_ptr<chirp::network::RedisClient> redis_;
};

}  // namespace chat
}  // namespace chirp

#endif  // CHIRP_CHAT_FRIEND_GRAPH_H_
