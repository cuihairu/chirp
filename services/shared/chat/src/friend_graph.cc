#include "friend_graph.h"

#include "logger.h"

namespace chirp {
namespace chat {

namespace {

// Shares a source with kFriendsPrefix in services/social/src/main.cc: the
// friend snapshot key prefix (value = chirp::social::StoredFriendList). A
// contract constant for a cross-service read-only consumer; both sides must
// change together.
constexpr const char* kFriendsPrefix = "chirp:social:friends:";

}  // namespace

FriendGraph::FriendGraph(std::shared_ptr<chirp::network::RedisClient> redis)
    : redis_(std::move(redis)) {}

bool FriendGraph::AreFriends(const std::string& receiver_id,
                             const std::string& sender_id) {
  if (!redis_) {
    return false;
  }
  const auto raw = redis_->Get(std::string(kFriendsPrefix) + receiver_id);
  if (!raw) {
    // No shared Redis, or the receiver has no snapshot (social is in-memory
    // mode / the user never had friends): treat as "not friends" and let the
    // shared-group half backstop the decision.
    return false;
  }
  chirp::social::StoredFriendList stored;
  if (!stored.ParseFromString(*raw)) {
    chirp::common::Logger::Instance().Warn(
        "friend_graph: corrupt friend snapshot for " + receiver_id);
    return false;
  }
  for (const auto& id : stored.friend_user_ids()) {
    if (id == sender_id) {
      return true;
    }
  }
  return false;
}

}  // namespace chat
}  // namespace chirp
