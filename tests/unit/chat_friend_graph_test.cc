// Anti-harassment friend check (game_chat_features P2, 2255-2258): FriendGraph
// read-only consumes the friend snapshot the social plane stores in Redis
// (chirp:social:friends:<receiver>, value = StoredFriendList). RedisClient is
// a virtual interface -- pin the decision matrix directly with a stub that
// only implements Get, without starting a real Redis.

#include "gtest/gtest.h"

#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "network/redis_client.h"
#include "proto/social.pb.h"

#include "friend_graph.h"

namespace chirp {
namespace chat {
namespace {

// Stub RedisClient: answers Get only (table lookup by key); the other
// commands are not reproduced (FriendGraph only calls Get).
class StubRedisClient : public chirp::network::RedisClient {
 public:
  StubRedisClient() : RedisClient("stub", 1) {}

  std::optional<std::string> Get(const std::string& key) override {
    const auto it = kv.find(key);
    return it == kv.end() ? std::nullopt : std::optional<std::string>(it->second);
  }

  std::map<std::string, std::string> kv;
};

std::string StoredFriends(const std::vector<std::string>& ids) {
  chirp::social::StoredFriendList stored;
  for (const auto& id : ids) {
    stored.add_friend_user_ids(id);
  }
  return stored.SerializeAsString();
}

TEST(FriendGraphTest, NullRedisMeansNotFriends) {
  FriendGraph graph(nullptr);
  EXPECT_FALSE(graph.AreFriends("alice", "bob"));
}

TEST(FriendGraphTest, SnapshotHitAndMiss) {
  auto redis = std::make_shared<StubRedisClient>();
  redis->kv["chirp:social:friends:alice"] = StoredFriends({"bob", "carol"});
  FriendGraph graph(redis);
  // Sender present in the receiver's snapshot = friends.
  EXPECT_TRUE(graph.AreFriends("alice", "bob"));
  // Senders absent from the snapshot, and receivers with no snapshot at
  // all, are both treated as non-friends.
  EXPECT_FALSE(graph.AreFriends("alice", "dave"));
  EXPECT_FALSE(graph.AreFriends("nobody", "bob"));
}

TEST(FriendGraphTest, CorruptSnapshotMeansNotFriends) {
  auto redis = std::make_shared<StubRedisClient>();
  redis->kv["chirp:social:friends:alice"] = "not-a-protobuf-payload";
  FriendGraph graph(redis);
  // Corrupt payload tightens to non-friends (only the same-group half of
  // the verdict remains), no throw and no crash.
  EXPECT_FALSE(graph.AreFriends("alice", "bob"));
}

TEST(FriendGraphTest, EmptySnapshotMeansNotFriends) {
  auto redis = std::make_shared<StubRedisClient>();
  // The social plane also persists an empty friend list (after clearing
  // the last friend): an empty list means non-friends.
  redis->kv["chirp:social:friends:alice"] = StoredFriends({});
  FriendGraph graph(redis);
  EXPECT_FALSE(graph.AreFriends("alice", "bob"));
}

}  // namespace
}  // namespace chat
}  // namespace chirp
