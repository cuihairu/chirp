#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <limits>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "distributed_dispatch.h"
#include "distributed_runtime.h"
#include "group_manager.h"
#include "in_memory_redis.h"
#include "jwt.h"
#include "login_token_verifier.h"
#include "network/protobuf_framing.h"
#include "network/tcp_client.h"
#include "network/websocket_client.h"
#include "read_receipt_manager.h"
#include "reaction_manager.h"
#include "runtime_utils.h"
#include "typing_manager.h"

using chirp::chat::GroupInfo;
using chirp::chat::GroupManager;
using chirp::chat::GroupMember;
using chirp::chat::ADMIN;
using chirp::chat::MEMBER;
using chirp::chat::MODERATOR;

namespace {

GroupMember FindMember(const std::vector<GroupMember>& members,
                       const std::string& user_id) {
  for (const auto& m : members) {
    if (m.user_id() == user_id) {
      return m;
    }
  }
  return GroupMember{};
}

class GroupManagerTest : public ::testing::Test {
protected:
  GroupManager mgr_;
};

TEST_F(GroupManagerTest, CreateGroupReturnsUniqueId) {
  std::string id1 = mgr_.CreateGroup("alice", "G1", "d1", "a.png", 10, {});
  std::string id2 = mgr_.CreateGroup("alice", "G2", "d2", "a.png", 10, {});

  EXPECT_FALSE(id1.empty());
  EXPECT_FALSE(id2.empty());
  EXPECT_NE(id1, id2);
  EXPECT_EQ(id1.substr(0, 6), "group_");
}

TEST_F(GroupManagerTest, CreateGroupOwnerIsAdmin) {
  std::string gid = mgr_.CreateGroup("alice", "G1", "desc", "avatar", 50, {});

  auto members = mgr_.GetMembers(gid);
  ASSERT_EQ(members.size(), 1u);
  EXPECT_EQ(members[0].user_id(), "alice");
  EXPECT_EQ(members[0].role(), ADMIN);
}

TEST_F(GroupManagerTest, CreateGroupWithInitialMembers) {
  std::vector<std::string> initial = {"bob", "carol"};
  std::string gid = mgr_.CreateGroup("alice", "G1", "", "", 10, initial);

  auto members = mgr_.GetMembers(gid);
  EXPECT_EQ(members.size(), 3u);

  EXPECT_EQ(FindMember(members, "alice").role(), ADMIN);
  EXPECT_EQ(FindMember(members, "bob").role(), MEMBER);
  EXPECT_EQ(FindMember(members, "carol").role(), MEMBER);
}

TEST_F(GroupManagerTest, CreateGroupIgnoresDuplicateCreatorInInitialMembers) {
  std::vector<std::string> initial = {"alice", "bob"};
  std::string gid = mgr_.CreateGroup("alice", "G1", "", "", 10, initial);

  auto members = mgr_.GetMembers(gid);
  EXPECT_EQ(members.size(), 2u);
  EXPECT_EQ(FindMember(members, "alice").role(), ADMIN);
}

TEST_F(GroupManagerTest, GetGroupPopulatesAllFields) {
  std::string gid =
      mgr_.CreateGroup("alice", "Team", "a team", "http://avatar", 42, {"bob"});

  GroupInfo info;
  ASSERT_TRUE(mgr_.GetGroup(gid, &info));

  EXPECT_EQ(info.group_id(), gid);
  EXPECT_EQ(info.group_name(), "Team");
  EXPECT_EQ(info.description(), "a team");
  EXPECT_EQ(info.avatar_url(), "http://avatar");
  EXPECT_EQ(info.owner_id(), "alice");
  EXPECT_EQ(info.member_count(), 2);
  EXPECT_EQ(info.max_members(), 42);
  EXPECT_GT(info.created_at(), 0);
}

TEST_F(GroupManagerTest, GetGroupMissingReturnsFalse) {
  GroupInfo info;
  EXPECT_FALSE(mgr_.GetGroup("no_such_group", &info));
}

TEST_F(GroupManagerTest, AddMemberDefaultRoleMember) {
  std::string gid = mgr_.CreateGroup("alice", "G", "", "", 10, {});
  ASSERT_TRUE(mgr_.AddMember(gid, "bob"));

  EXPECT_TRUE(mgr_.IsMember(gid, "bob"));
  auto members = mgr_.GetMembers(gid);
  EXPECT_EQ(FindMember(members, "bob").role(), MEMBER);
}

TEST_F(GroupManagerTest, AddMemberWithExplicitRole) {
  std::string gid = mgr_.CreateGroup("alice", "G", "", "", 10, {});
  ASSERT_TRUE(mgr_.AddMember(gid, "bob", MODERATOR));

  auto members = mgr_.GetMembers(gid);
  EXPECT_EQ(FindMember(members, "bob").role(), MODERATOR);
}

TEST_F(GroupManagerTest, AddMemberToMissingGroupFails) {
  EXPECT_FALSE(mgr_.AddMember("missing", "bob"));
}

TEST_F(GroupManagerTest, AddMemberEnforcesMaxMembers) {
  std::string gid = mgr_.CreateGroup("alice", "G", "", "", 2, {});
  EXPECT_TRUE(mgr_.AddMember(gid, "bob"));   // 2 members now
  EXPECT_FALSE(mgr_.AddMember(gid, "carol"));  // exceeds cap
}

TEST_F(GroupManagerTest, AddMemberNoLimitWhenMaxZero) {
  std::string gid = mgr_.CreateGroup("alice", "G", "", "", 0, {});
  for (int i = 0; i < 20; ++i) {
    EXPECT_TRUE(mgr_.AddMember(gid, "user" + std::to_string(i)));
  }
  EXPECT_EQ(mgr_.GetMembers(gid).size(), 21u);
}

TEST_F(GroupManagerTest, AddExistingMemberIsIdempotent) {
  std::string gid = mgr_.CreateGroup("alice", "G", "", "", 10, {"bob"});
  EXPECT_TRUE(mgr_.AddMember(gid, "bob"));
  EXPECT_EQ(mgr_.GetMembers(gid).size(), 2u);
}

TEST_F(GroupManagerTest, RemoveMemberDeletesMembershipAndRole) {
  std::string gid = mgr_.CreateGroup("alice", "G", "", "", 10, {"bob"});

  ASSERT_TRUE(mgr_.RemoveMember(gid, "bob"));
  EXPECT_FALSE(mgr_.IsMember(gid, "bob"));
  EXPECT_EQ(mgr_.GetMembers(gid).size(), 1u);
}

TEST_F(GroupManagerTest, RemoveMemberFromMissingGroupFails) {
  EXPECT_FALSE(mgr_.RemoveMember("missing", "bob"));
}

TEST_F(GroupManagerTest, RemoveMissingMemberStillReturnsTrue) {
  std::string gid = mgr_.CreateGroup("alice", "G", "", "", 10, {});
  EXPECT_TRUE(mgr_.RemoveMember(gid, "ghost"));
}

TEST_F(GroupManagerTest, IsMemberMissingGroupReturnsFalse) {
  EXPECT_FALSE(mgr_.IsMember("missing", "alice"));
}

TEST_F(GroupManagerTest, GetMembersMissingGroupReturnsEmpty) {
  EXPECT_TRUE(mgr_.GetMembers("missing").empty());
}

TEST_F(GroupManagerTest, MemberFieldsPopulated) {
  std::string gid = mgr_.CreateGroup("alice", "G", "", "", 10, {"bob"});
  auto members = mgr_.GetMembers(gid);

  const auto& bob = FindMember(members, "bob");
  EXPECT_EQ(bob.user_id(), "bob");
  EXPECT_GT(bob.joined_at(), 0);
}

TEST_F(GroupManagerTest, SetMemberRole) {
  std::string gid = mgr_.CreateGroup("alice", "G", "", "", 10, {"bob"});

  ASSERT_TRUE(mgr_.SetMemberRole(gid, "bob", ADMIN));
  EXPECT_EQ(FindMember(mgr_.GetMembers(gid), "bob").role(), ADMIN);

  ASSERT_TRUE(mgr_.SetMemberRole(gid, "bob", MEMBER));
  EXPECT_EQ(FindMember(mgr_.GetMembers(gid), "bob").role(), MEMBER);
}

TEST_F(GroupManagerTest, SetMemberRoleForMissingGroupFails) {
  EXPECT_FALSE(mgr_.SetMemberRole("missing", "bob", ADMIN));
}

TEST_F(GroupManagerTest, SetMemberRoleForNonMemberFails) {
  std::string gid = mgr_.CreateGroup("alice", "G", "", "", 10, {});
  EXPECT_FALSE(mgr_.SetMemberRole(gid, "ghost", ADMIN));
}

TEST_F(GroupManagerTest, GetUserGroupsListsAllMemberships) {
  std::string g1 = mgr_.CreateGroup("alice", "G1", "", "", 10, {"bob"});
  std::string g2 = mgr_.CreateGroup("carol", "G2", "", "", 10, {"bob"});

  auto groups = mgr_.GetUserGroups("bob");
  ASSERT_EQ(groups.size(), 2u);

  bool found_g1 = false, found_g2 = false;
  for (const auto& info : groups) {
    if (info.group_id() == g1) {
      found_g1 = true;
      EXPECT_EQ(info.group_name(), "G1");
      EXPECT_EQ(info.owner_id(), "alice");
      EXPECT_EQ(info.member_count(), 2);
    }
    if (info.group_id() == g2) {
      found_g2 = true;
      EXPECT_EQ(info.group_name(), "G2");
    }
  }
  EXPECT_TRUE(found_g1);
  EXPECT_TRUE(found_g2);
}

TEST_F(GroupManagerTest, GetUserGroupsUnknownUserReturnsEmpty) {
  mgr_.CreateGroup("alice", "G", "", "", 10, {});
  EXPECT_TRUE(mgr_.GetUserGroups("nobody").empty());
}

TEST_F(GroupManagerTest, RemovedMemberNoLongerInUserGroups) {
  std::string gid = mgr_.CreateGroup("alice", "G", "", "", 10, {"bob"});
  ASSERT_EQ(mgr_.GetUserGroups("bob").size(), 1u);

  ASSERT_TRUE(mgr_.RemoveMember(gid, "bob"));
  EXPECT_TRUE(mgr_.GetUserGroups("bob").empty());
}

TEST_F(GroupManagerTest, ConcurrentOperationsDoNotDeadlock) {
  std::string gid = mgr_.CreateGroup("alice", "G", "", "", 0, {});

  std::vector<std::thread> threads;
  for (int t = 0; t < 4; ++t) {
    threads.emplace_back([&, t] {
      for (int i = 0; i < 25; ++i) {
        std::string uid = "u" + std::to_string(t) + "_" + std::to_string(i);
        mgr_.AddMember(gid, uid);
        mgr_.IsMember(gid, uid);
        mgr_.GetMembers(gid);
        mgr_.GetUserGroups(uid);
      }
    });
  }
  for (auto& th : threads) {
    th.join();
  }
  EXPECT_EQ(mgr_.GetMembers(gid).size(), 101u);  // owner + 100 members
}

}  // namespace

using chirp::chat::TypingConfig;
using chirp::chat::TypingIndicator;
using chirp::chat::TypingManager;

namespace {

class TypingManagerTest : public ::testing::Test {
protected:
  explicit TypingManagerTest(const TypingConfig& config = TypingConfig())
      : mgr_(config) {}

  TypingManager mgr_;
};

TEST_F(TypingManagerTest, FirstTypingEventNotifies) {
  TypingIndicator notify;
  EXPECT_TRUE(
      mgr_.UserStartedTyping("chan1", chirp::chat::PRIVATE, "alice", "Alice", &notify));

  EXPECT_EQ(notify.channel_id(), "chan1");
  EXPECT_EQ(notify.channel_type(), chirp::chat::PRIVATE);
  EXPECT_EQ(notify.user_id(), "alice");
  EXPECT_EQ(notify.username(), "Alice");
  EXPECT_TRUE(notify.is_typing());
  EXPECT_GT(notify.timestamp(), 0);
}

TEST_F(TypingManagerTest, FirstTypingEventWithoutOutputPointer) {
  EXPECT_TRUE(mgr_.UserStartedTyping("chan1", chirp::chat::PRIVATE, "alice", "Alice"));
}

TEST_F(TypingManagerTest, SubsequentEventsWithinCooldownDoNotNotify) {
  TypingConfig config;
  config.cooldown_ms = 60000;  // Long cooldown
  TypingManager mgr(config);

  EXPECT_TRUE(mgr.UserStartedTyping("c", chirp::chat::PRIVATE, "alice", "A"));
  // First repeat is still broadcast (initial last_broadcast_time is set in the
  // past to force it), the second repeat hits the cooldown and is suppressed.
  EXPECT_TRUE(mgr.UserStartedTyping("c", chirp::chat::PRIVATE, "alice", "A"));
  TypingIndicator notify;
  EXPECT_FALSE(mgr.UserStartedTyping("c", chirp::chat::PRIVATE, "alice", "A", &notify));

  // Different user is unaffected by alice's cooldown
  EXPECT_TRUE(mgr.UserStartedTyping("c", chirp::chat::PRIVATE, "bob", "B"));
}

TEST_F(TypingManagerTest, ZeroCooldownAlwaysNotifies) {
  TypingConfig config;
  config.cooldown_ms = 0;
  TypingManager mgr(config);

  for (int i = 0; i < 5; ++i) {
    EXPECT_TRUE(mgr.UserStartedTyping("c", chirp::chat::PRIVATE, "alice", "A"));
  }
}

TEST_F(TypingManagerTest, ChannelsAreIsolatedByTypeAndId) {
  EXPECT_TRUE(mgr_.UserStartedTyping("c1", chirp::chat::PRIVATE, "alice", "A"));
  // Different channel id: separate channel entry
  EXPECT_TRUE(mgr_.UserStartedTyping("c2", chirp::chat::PRIVATE, "alice", "A"));
  // Same id but different type: separate channel entry
  EXPECT_TRUE(mgr_.UserStartedTyping("c1", chirp::chat::TEAM, "alice", "A"));

  EXPECT_EQ(mgr_.GetActiveChannelCount(), 3u);
}

TEST_F(TypingManagerTest, StopTypingRemovesUser) {
  mgr_.UserStartedTyping("c", chirp::chat::PRIVATE, "alice", "A");
  EXPECT_EQ(mgr_.GetTotalTypingUserCount(), 1u);

  EXPECT_TRUE(mgr_.UserStoppedTyping("c", chirp::chat::PRIVATE, "alice"));
  EXPECT_EQ(mgr_.GetTotalTypingUserCount(), 0u);
  EXPECT_TRUE(mgr_.GetTypingUsers("c", chirp::chat::PRIVATE).empty());
}

TEST_F(TypingManagerTest, StopTypingCleansUpEmptyChannel) {
  mgr_.UserStartedTyping("c", chirp::chat::PRIVATE, "alice", "A");
  EXPECT_EQ(mgr_.GetActiveChannelCount(), 1u);

  EXPECT_TRUE(mgr_.UserStoppedTyping("c", chirp::chat::PRIVATE, "alice"));
  EXPECT_EQ(mgr_.GetActiveChannelCount(), 0u);
}

TEST_F(TypingManagerTest, StopTypingKeepsChannelWhenOthersTyping) {
  mgr_.UserStartedTyping("c", chirp::chat::PRIVATE, "alice", "A");
  mgr_.UserStartedTyping("c", chirp::chat::PRIVATE, "bob", "B");

  EXPECT_TRUE(mgr_.UserStoppedTyping("c", chirp::chat::PRIVATE, "alice"));
  EXPECT_EQ(mgr_.GetActiveChannelCount(), 1u);
  EXPECT_EQ(mgr_.GetTotalTypingUserCount(), 1u);
}

TEST_F(TypingManagerTest, StopTypingUnknownChannelOrUserReturnsFalse) {
  EXPECT_FALSE(mgr_.UserStoppedTyping("c", chirp::chat::PRIVATE, "alice"));

  mgr_.UserStartedTyping("c", chirp::chat::PRIVATE, "alice", "A");
  EXPECT_FALSE(mgr_.UserStoppedTyping("c", chirp::chat::PRIVATE, "bob"));
  // Wrong channel type does not match either
  EXPECT_FALSE(mgr_.UserStoppedTyping("c", chirp::chat::TEAM, "alice"));
}

TEST_F(TypingManagerTest, GetTypingUsersListsActiveUsers) {
  mgr_.UserStartedTyping("c", chirp::chat::WORLD, "alice", "A");
  mgr_.UserStartedTyping("c", chirp::chat::WORLD, "bob", "B");

  auto users = mgr_.GetTypingUsers("c", chirp::chat::WORLD);
  ASSERT_EQ(users.size(), 2u);
  EXPECT_NE(std::find(users.begin(), users.end(), "alice"), users.end());
  EXPECT_NE(std::find(users.begin(), users.end(), "bob"), users.end());
}

TEST_F(TypingManagerTest, GetTypingUsersUnknownChannelEmpty) {
  EXPECT_TRUE(mgr_.GetTypingUsers("c", chirp::chat::PRIVATE).empty());
}

TEST_F(TypingManagerTest, GetTypingUsersRespectsMaxLimit) {
  TypingConfig config;
  config.max_typing_users = 3;
  TypingManager mgr(config);

  for (int i = 0; i < 10; ++i) {
    mgr.UserStartedTyping("c", chirp::chat::PRIVATE, "u" + std::to_string(i), "U");
  }
  EXPECT_EQ(mgr.GetTypingUsers("c", chirp::chat::PRIVATE).size(), 3u);
}

TEST_F(TypingManagerTest, GetTypingIndicatorReturnsStoredState) {
  mgr_.UserStartedTyping("c", chirp::chat::GUILD, "alice", "Alice");

  TypingIndicator ind;
  ASSERT_TRUE(mgr_.GetTypingIndicator("c", chirp::chat::GUILD, "alice", &ind));
  EXPECT_EQ(ind.user_id(), "alice");
  EXPECT_EQ(ind.username(), "Alice");
  EXPECT_EQ(ind.channel_id(), "c");
  EXPECT_EQ(ind.channel_type(), chirp::chat::GUILD);
  EXPECT_TRUE(ind.is_typing());
  EXPECT_GT(ind.timestamp(), 0);
}

TEST_F(TypingManagerTest, GetTypingIndicatorNullPointerReturnsFalse) {
  mgr_.UserStartedTyping("c", chirp::chat::PRIVATE, "alice", "A");
  EXPECT_FALSE(mgr_.GetTypingIndicator("c", chirp::chat::PRIVATE, "alice", nullptr));
}

TEST_F(TypingManagerTest, GetTypingIndicatorUnknownsReturnFalse) {
  TypingIndicator ind;
  EXPECT_FALSE(mgr_.GetTypingIndicator("c", chirp::chat::PRIVATE, "alice", &ind));

  mgr_.UserStartedTyping("c", chirp::chat::PRIVATE, "alice", "A");
  EXPECT_FALSE(mgr_.GetTypingIndicator("c", chirp::chat::PRIVATE, "bob", &ind));
  EXPECT_FALSE(mgr_.GetTypingIndicator("c", chirp::chat::TEAM, "alice", &ind));
}

TEST_F(TypingManagerTest, ExpiredUsersFilteredFromTypingList) {
  TypingConfig config;
  config.typing_timeout_ms = 1;  // 1ms timeout
  TypingManager mgr(config);

  mgr.UserStartedTyping("c", chirp::chat::PRIVATE, "alice", "A");
  mgr.UserStartedTyping("c", chirp::chat::PRIVATE, "bob", "B");

  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  EXPECT_TRUE(mgr.GetTypingUsers("c", chirp::chat::PRIVATE).empty());
}

TEST_F(TypingManagerTest, CleanupExpiredRemovesStaleUsersAndEmptyChannels) {
  TypingConfig config;
  config.typing_timeout_ms = 1;
  TypingManager mgr(config);

  mgr.UserStartedTyping("c1", chirp::chat::PRIVATE, "alice", "A");
  mgr.UserStartedTyping("c2", chirp::chat::PRIVATE, "bob", "B");

  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  mgr.CleanupExpired();

  EXPECT_EQ(mgr.GetActiveChannelCount(), 0u);
  EXPECT_EQ(mgr.GetTotalTypingUserCount(), 0u);
}

TEST_F(TypingManagerTest, CleanupExpiredKeepsActiveUsers) {
  TypingConfig config;
  config.typing_timeout_ms = 60000;
  TypingManager mgr(config);

  mgr.UserStartedTyping("c", chirp::chat::PRIVATE, "alice", "A");
  mgr.CleanupExpired();

  EXPECT_EQ(mgr.GetActiveChannelCount(), 1u);
  EXPECT_EQ(mgr.GetTotalTypingUserCount(), 1u);
}

TEST_F(TypingManagerTest, StatsCountersTrackState) {
  mgr_.UserStartedTyping("c1", chirp::chat::PRIVATE, "alice", "A");
  mgr_.UserStartedTyping("c1", chirp::chat::PRIVATE, "bob", "B");
  mgr_.UserStartedTyping("c2", chirp::chat::TEAM, "carol", "C");

  EXPECT_EQ(mgr_.GetActiveChannelCount(), 2u);
  EXPECT_EQ(mgr_.GetTotalTypingUserCount(), 3u);
}

TEST_F(TypingManagerTest, ConcurrentTypingUpdatesAreSafe) {
  std::vector<std::thread> threads;
  for (int t = 0; t < 4; ++t) {
    threads.emplace_back([&, t] {
      for (int i = 0; i < 25; ++i) {
        std::string uid = "u" + std::to_string(t) + "_" + std::to_string(i);
        mgr_.UserStartedTyping("c", chirp::chat::WORLD, uid, uid);
        mgr_.GetTypingUsers("c", chirp::chat::WORLD);
        if (i % 5 == 0) {
          mgr_.UserStoppedTyping("c", chirp::chat::WORLD, uid);
        }
      }
    });
  }
  for (auto& th : threads) {
    th.join();
  }
  EXPECT_LE(mgr_.GetTotalTypingUserCount(), 100u);
  EXPECT_GE(mgr_.GetActiveChannelCount(), 1u);
}

}  // namespace

using chirp::chat::MessageReaction;
using chirp::chat::ReactionManager;

namespace {

class ReactionManagerTest : public ::testing::Test {
protected:
  ReactionManager mgr_;
};

TEST_F(ReactionManagerTest, AddReactionReturnsPopulatedOutput) {
  MessageReaction out;
  EXPECT_TRUE(mgr_.AddReaction("m1", "alice", "👍", &out));

  EXPECT_EQ(out.message_id(), "m1");
  EXPECT_EQ(out.emoji(), "👍");
  EXPECT_EQ(out.count(), 1);
  ASSERT_EQ(out.user_ids_size(), 1);
  EXPECT_EQ(out.user_ids(0), "alice");
}

TEST_F(ReactionManagerTest, AddReactionWithoutOutputPointer) {
  EXPECT_TRUE(mgr_.AddReaction("m1", "alice", "👍", nullptr));
}

TEST_F(ReactionManagerTest, AddReactionMultipleUsersAggregatesCount) {
  mgr_.AddReaction("m1", "alice", "👍", nullptr);
  MessageReaction out;
  EXPECT_TRUE(mgr_.AddReaction("m1", "bob", "👍", &out));
  EXPECT_EQ(out.count(), 2);
  EXPECT_EQ(out.user_ids_size(), 2);
}

TEST_F(ReactionManagerTest, AddReactionSameUserIsIdempotent) {
  mgr_.AddReaction("m1", "alice", "👍", nullptr);
  MessageReaction out;
  EXPECT_TRUE(mgr_.AddReaction("m1", "alice", "👍", &out));
  EXPECT_EQ(out.count(), 1);
  EXPECT_EQ(out.user_ids_size(), 1);
}

TEST_F(ReactionManagerTest, AddReactionMultipleEmojis) {
  mgr_.AddReaction("m1", "alice", "👍", nullptr);
  MessageReaction out;
  EXPECT_TRUE(mgr_.AddReaction("m1", "bob", "❤️", &out));

  EXPECT_EQ(mgr_.GetReactions("m1").size(), 2u);
  EXPECT_EQ(mgr_.GetTotalReactionCount("m1"), 2u);
}

TEST_F(ReactionManagerTest, RemoveReactionDeletesMembership) {
  mgr_.AddReaction("m1", "alice", "👍", nullptr);
  EXPECT_TRUE(mgr_.HasReacted("m1", "alice", "👍"));

  EXPECT_TRUE(mgr_.RemoveReaction("m1", "alice", "👍"));
  EXPECT_FALSE(mgr_.HasReacted("m1", "alice", "👍"));
}

TEST_F(ReactionManagerTest, RemoveReactionCleansUpEmptyEntries) {
  mgr_.AddReaction("m1", "alice", "👍", nullptr);
  ASSERT_TRUE(mgr_.RemoveReaction("m1", "alice", "👍"));

  // Both the emoji entry and the message entry should be cleaned up
  EXPECT_TRUE(mgr_.GetReactions("m1").empty());
  EXPECT_EQ(mgr_.GetTotalReactionCount("m1"), 0u);
  EXPECT_TRUE(mgr_.GetUserReactions("m1", "alice").empty());
}

TEST_F(ReactionManagerTest, RemoveReactionKeepsOtherUsersAndEmojis) {
  mgr_.AddReaction("m1", "alice", "👍", nullptr);
  mgr_.AddReaction("m1", "bob", "👍", nullptr);
  mgr_.AddReaction("m1", "alice", "❤️", nullptr);

  EXPECT_TRUE(mgr_.RemoveReaction("m1", "alice", "👍"));

  EXPECT_FALSE(mgr_.HasReacted("m1", "alice", "👍"));
  EXPECT_TRUE(mgr_.HasReacted("m1", "bob", "👍"));
  EXPECT_TRUE(mgr_.HasReacted("m1", "alice", "❤️"));
}

TEST_F(ReactionManagerTest, RemoveReactionMissingEntriesReturnsFalse) {
  EXPECT_FALSE(mgr_.RemoveReaction("m1", "alice", "👍"));  // no message entry

  mgr_.AddReaction("m1", "alice", "👍", nullptr);
  EXPECT_FALSE(mgr_.RemoveReaction("m1", "alice", "❤️"));  // no emoji entry
}

TEST_F(ReactionManagerTest, GetReactionsSortedByCountDescending) {
  mgr_.AddReaction("m1", "u1", "👍", nullptr);
  mgr_.AddReaction("m1", "u2", "👍", nullptr);
  mgr_.AddReaction("m1", "u3", "👍", nullptr);
  mgr_.AddReaction("m1", "u1", "❤️", nullptr);

  auto reactions = mgr_.GetReactions("m1");
  ASSERT_EQ(reactions.size(), 2u);
  EXPECT_EQ(reactions[0].emoji(), "👍");
  EXPECT_EQ(reactions[0].count(), 3);
  EXPECT_EQ(reactions[1].emoji(), "❤️");
  EXPECT_EQ(reactions[1].count(), 1);
}

TEST_F(ReactionManagerTest, GetReactionsUnknownMessageEmpty) {
  EXPECT_TRUE(mgr_.GetReactions("missing").empty());
}

TEST_F(ReactionManagerTest, GetReactionSpecificEmoji) {
  mgr_.AddReaction("m1", "alice", "👍", nullptr);
  mgr_.AddReaction("m1", "bob", "👍", nullptr);

  MessageReaction out;
  ASSERT_TRUE(mgr_.GetReaction("m1", "👍", &out));
  EXPECT_EQ(out.emoji(), "👍");
  EXPECT_EQ(out.count(), 2);
  EXPECT_EQ(out.user_ids_size(), 2);
}

TEST_F(ReactionManagerTest, GetReactionNullPointerOrMissingReturnsFalse) {
  mgr_.AddReaction("m1", "alice", "👍", nullptr);

  MessageReaction out;
  EXPECT_FALSE(mgr_.GetReaction("m1", "👍", nullptr));
  EXPECT_FALSE(mgr_.GetReaction("missing", "👍", &out));
  EXPECT_FALSE(mgr_.GetReaction("m1", "❤️", &out));
}

TEST_F(ReactionManagerTest, HasReactedVariousCases) {
  EXPECT_FALSE(mgr_.HasReacted("m1", "alice", "👍"));

  mgr_.AddReaction("m1", "alice", "👍", nullptr);
  EXPECT_TRUE(mgr_.HasReacted("m1", "alice", "👍"));
  EXPECT_FALSE(mgr_.HasReacted("m1", "bob", "👍"));
  EXPECT_FALSE(mgr_.HasReacted("m1", "alice", "❤️"));
  EXPECT_FALSE(mgr_.HasReacted("m2", "alice", "👍"));
}

TEST_F(ReactionManagerTest, GetUserReactionsListsAllEmojis) {
  mgr_.AddReaction("m1", "alice", "👍", nullptr);
  mgr_.AddReaction("m1", "alice", "❤️", nullptr);
  mgr_.AddReaction("m1", "bob", "🎉", nullptr);

  auto alice = mgr_.GetUserReactions("m1", "alice");
  ASSERT_EQ(alice.size(), 2u);
  EXPECT_NE(std::find(alice.begin(), alice.end(), "👍"), alice.end());
  EXPECT_NE(std::find(alice.begin(), alice.end(), "❤️"), alice.end());

  auto bob = mgr_.GetUserReactions("m1", "bob");
  ASSERT_EQ(bob.size(), 1u);
  EXPECT_EQ(bob[0], "🎉");

  EXPECT_TRUE(mgr_.GetUserReactions("m1", "carol").empty());
  EXPECT_TRUE(mgr_.GetUserReactions("missing", "alice").empty());
}

TEST_F(ReactionManagerTest, ClearMessageReactionsRemovesEverything) {
  mgr_.AddReaction("m1", "alice", "👍", nullptr);
  mgr_.AddReaction("m1", "bob", "❤️", nullptr);
  mgr_.AddReaction("m2", "alice", "👍", nullptr);

  mgr_.ClearMessageReactions("m1");

  EXPECT_TRUE(mgr_.GetReactions("m1").empty());
  EXPECT_EQ(mgr_.GetTotalReactionCount("m1"), 0u);
  // Other messages unaffected
  EXPECT_EQ(mgr_.GetTotalReactionCount("m2"), 1u);
}

TEST_F(ReactionManagerTest, ClearMessageReactionsOnUnknownIsNoop) {
  mgr_.ClearMessageReactions("missing");  // Must not crash
  EXPECT_TRUE(mgr_.GetReactions("missing").empty());
}

TEST_F(ReactionManagerTest, GetTotalReactionCountSumsAcrossEmojis) {
  EXPECT_EQ(mgr_.GetTotalReactionCount("m1"), 0u);

  mgr_.AddReaction("m1", "u1", "👍", nullptr);
  mgr_.AddReaction("m1", "u2", "👍", nullptr);
  mgr_.AddReaction("m1", "u1", "❤️", nullptr);
  EXPECT_EQ(mgr_.GetTotalReactionCount("m1"), 3u);
}

TEST_F(ReactionManagerTest, GetTopReactionsAppliesLimit) {
  mgr_.AddReaction("m1", "u1", "👍", nullptr);
  mgr_.AddReaction("m1", "u2", "👍", nullptr);
  mgr_.AddReaction("m1", "u3", "🎉", nullptr);
  mgr_.AddReaction("m1", "u4", "❤️", nullptr);

  auto top2 = mgr_.GetTopReactions("m1", 2);
  ASSERT_EQ(top2.size(), 2u);
  EXPECT_EQ(top2[0].emoji(), "👍");  // Most popular first
  EXPECT_EQ(top2[0].count(), 2);

  auto all = mgr_.GetTopReactions("m1", 10);
  EXPECT_EQ(all.size(), 3u);  // Limit larger than result set
}

TEST_F(ReactionManagerTest, GetReactionsForMessagesBulk) {
  mgr_.AddReaction("m1", "alice", "👍", nullptr);
  mgr_.AddReaction("m2", "bob", "❤️", nullptr);
  mgr_.AddReaction("m2", "carol", "❤️", nullptr);

  auto result = mgr_.GetReactionsForMessages({"m1", "m2", "m3"});

  ASSERT_EQ(result.size(), 3u);

  ASSERT_EQ(result["m1"].size(), 1u);
  EXPECT_EQ(result["m1"][0].emoji(), "👍");
  EXPECT_EQ(result["m1"][0].count(), 1);

  ASSERT_EQ(result["m2"].size(), 1u);
  EXPECT_EQ(result["m2"][0].emoji(), "❤️");
  EXPECT_EQ(result["m2"][0].count(), 2);

  EXPECT_TRUE(result["m3"].empty());  // No reactions -> empty vector
}

TEST_F(ReactionManagerTest, ManyUsersOmitUserIdsList) {
  for (int i = 0; i < 12; ++i) {
    mgr_.AddReaction("m1", "u" + std::to_string(i), "👍", nullptr);
  }

  MessageReaction out;
  ASSERT_TRUE(mgr_.GetReaction("m1", "👍", &out));
  EXPECT_EQ(out.count(), 12);
  EXPECT_EQ(out.user_ids_size(), 0);  // > 10 users: ids omitted
}

TEST_F(ReactionManagerTest, ConcurrentAddsAreSafe) {
  std::vector<std::thread> threads;
  for (int t = 0; t < 4; ++t) {
    threads.emplace_back([&, t] {
      for (int i = 0; i < 25; ++i) {
        std::string uid = "u" + std::to_string(t) + "_" + std::to_string(i);
        mgr_.AddReaction("m1", uid, "👍", nullptr);
        mgr_.GetReactions("m1");
      }
    });
  }
  for (auto& th : threads) {
    th.join();
  }
  EXPECT_EQ(mgr_.GetTotalReactionCount("m1"), 100u);
}

}  // namespace

using chirp::chat::ReadReceipt;
using chirp::chat::ReadReceiptManager;

namespace {

class ReadReceiptManagerTest : public ::testing::Test {
protected:
  ReadReceiptManager mgr_;
};

TEST_F(ReadReceiptManagerTest, MarkReadStoresReceipt) {
  mgr_.MarkRead("alice", "chan", chirp::chat::PRIVATE, "m1", 1000);

  auto receipts = mgr_.GetReadReceipts("m1");
  ASSERT_EQ(receipts.size(), 1u);
  EXPECT_EQ(receipts[0].user_id(), "alice");
  EXPECT_EQ(receipts[0].message_id(), "m1");
  EXPECT_EQ(receipts[0].read_at(), 1000);
}

TEST_F(ReadReceiptManagerTest, MultipleReadersProduceMultipleReceipts) {
  mgr_.MarkRead("alice", "chan", chirp::chat::PRIVATE, "m1", 1000);
  mgr_.MarkRead("bob", "chan", chirp::chat::PRIVATE, "m1", 2000);

  auto receipts = mgr_.GetReadReceipts("m1");
  ASSERT_EQ(receipts.size(), 2u);
  EXPECT_NE(std::find_if(receipts.begin(), receipts.end(),
                         [](const ReadReceipt& r) { return r.user_id() == "alice"; }),
            receipts.end());
  EXPECT_NE(std::find_if(receipts.begin(), receipts.end(),
                         [](const ReadReceipt& r) { return r.user_id() == "bob"; }),
            receipts.end());
}

TEST_F(ReadReceiptManagerTest, SameUserRereadingAppendsReceipt) {
  mgr_.MarkRead("alice", "chan", chirp::chat::PRIVATE, "m1", 1000);
  mgr_.MarkRead("alice", "chan", chirp::chat::PRIVATE, "m1", 3000);

  auto receipts = mgr_.GetReadReceipts("m1");
  EXPECT_EQ(receipts.size(), 2u);
}

TEST_F(ReadReceiptManagerTest, ReceiptsAreScopedPerMessage) {
  mgr_.MarkRead("alice", "chan", chirp::chat::PRIVATE, "m1", 1000);
  mgr_.MarkRead("alice", "chan", chirp::chat::PRIVATE, "m2", 2000);

  EXPECT_EQ(mgr_.GetReadReceipts("m1").size(), 1u);
  EXPECT_EQ(mgr_.GetReadReceipts("m2").size(), 1u);
  EXPECT_TRUE(mgr_.GetReadReceipts("m3").empty());
}

TEST_F(ReadReceiptManagerTest, GetReadCursorReturnsLatestState) {
  mgr_.MarkRead("alice", "chan", chirp::chat::PRIVATE, "m1", 1000);

  std::string last_id;
  int64_t ts = 0;
  ASSERT_TRUE(mgr_.GetReadCursor("alice", "chan", chirp::chat::PRIVATE, &last_id, &ts));
  EXPECT_EQ(last_id, "m1");
  EXPECT_EQ(ts, 1000);

  // Advance the cursor
  mgr_.MarkRead("alice", "chan", chirp::chat::PRIVATE, "m2", 2000);
  ASSERT_TRUE(mgr_.GetReadCursor("alice", "chan", chirp::chat::PRIVATE, &last_id, &ts));
  EXPECT_EQ(last_id, "m2");
  EXPECT_EQ(ts, 2000);
}

TEST_F(ReadReceiptManagerTest, GetReadCursorIsNullTolerant) {
  mgr_.MarkRead("alice", "chan", chirp::chat::PRIVATE, "m1", 1000);
  EXPECT_TRUE(mgr_.GetReadCursor("alice", "chan", chirp::chat::PRIVATE, nullptr, nullptr));
}

TEST_F(ReadReceiptManagerTest, GetReadCursorMissingReturnsFalse) {
  std::string id;
  int64_t ts = 0;
  // Unknown user
  EXPECT_FALSE(mgr_.GetReadCursor("nobody", "chan", chirp::chat::PRIVATE, &id, &ts));

  mgr_.MarkRead("alice", "chan", chirp::chat::PRIVATE, "m1", 1000);
  // Known user, unknown channel
  EXPECT_FALSE(mgr_.GetReadCursor("alice", "other", chirp::chat::PRIVATE, &id, &ts));
  // Known user + channel, different type
  EXPECT_FALSE(mgr_.GetReadCursor("alice", "chan", chirp::chat::TEAM, &id, &ts));
}

TEST_F(ReadReceiptManagerTest, CursorsAreIsolatedPerUserAndChannel) {
  mgr_.MarkRead("alice", "c1", chirp::chat::PRIVATE, "m1", 1000);
  mgr_.MarkRead("alice", "c2", chirp::chat::PRIVATE, "m2", 2000);
  mgr_.MarkRead("bob", "c1", chirp::chat::PRIVATE, "m3", 3000);

  std::string id;
  int64_t ts = 0;

  ASSERT_TRUE(mgr_.GetReadCursor("alice", "c1", chirp::chat::PRIVATE, &id, &ts));
  EXPECT_EQ(id, "m1");
  ASSERT_TRUE(mgr_.GetReadCursor("alice", "c2", chirp::chat::PRIVATE, &id, &ts));
  EXPECT_EQ(id, "m2");
  ASSERT_TRUE(mgr_.GetReadCursor("bob", "c1", chirp::chat::PRIVATE, &id, &ts));
  EXPECT_EQ(id, "m3");
}

TEST_F(ReadReceiptManagerTest, GetUnreadCountForUserWithoutCursors) {
  EXPECT_EQ(mgr_.GetUnreadCount("nobody"), 0);
}

TEST_F(ReadReceiptManagerTest, GetAllUnreadListsTrackedChannels) {
  mgr_.MarkRead("alice", "c1", chirp::chat::TEAM, "m1", 1000);
  mgr_.MarkRead("alice", "c2", chirp::chat::WORLD, "m2", 2000);

  auto unread = mgr_.GetAllUnread("alice");
  ASSERT_EQ(unread.size(), 2u);

  bool saw_c1 = false, saw_c2 = false;
  for (const auto& cu : unread) {
    EXPECT_EQ(cu.count(), 0);  // unread counts are not modified by MarkRead
    if (cu.channel_id() == "c1") {
      saw_c1 = true;
      EXPECT_EQ(cu.channel_type(), chirp::chat::TEAM);
      EXPECT_EQ(cu.last_message_id(), "m1");
    } else if (cu.channel_id() == "c2") {
      saw_c2 = true;
      EXPECT_EQ(cu.channel_type(), chirp::chat::WORLD);
      EXPECT_EQ(cu.last_message_id(), "m2");
    }
  }
  EXPECT_TRUE(saw_c1);
  EXPECT_TRUE(saw_c2);
}

TEST_F(ReadReceiptManagerTest, GetAllUnreadUnknownUserEmpty) {
  EXPECT_TRUE(mgr_.GetAllUnread("nobody").empty());
}

TEST_F(ReadReceiptManagerTest, TrackMessageIsSafeToCall) {
  mgr_.TrackMessage("m1", "chan", chirp::chat::GUILD);
  mgr_.TrackMessage("m1", "other", chirp::chat::TEAM);  // duplicate is ignored
  mgr_.TrackMessage("m2", "chan", chirp::chat::GUILD);

  // Tracking is bookkeeping only: it must not fabricate receipts, read
  // cursors or unread counts for a user that never read anything.
  EXPECT_TRUE(mgr_.GetReadReceipts("m1").empty());
  EXPECT_TRUE(mgr_.GetReadReceipts("m2").empty());
  EXPECT_EQ(mgr_.GetUnreadCount("alice"), 0);
  EXPECT_TRUE(mgr_.GetAllUnread("alice").empty());
  std::string last_id;
  int64_t last_ts = 0;
  EXPECT_FALSE(mgr_.GetReadCursor("alice", "chan", chirp::chat::GUILD, &last_id, &last_ts));
  // A NULL out-param pair must be tolerated too (the caller may only want
  // the "has cursor" answer).
  EXPECT_FALSE(mgr_.GetReadCursor("alice", "chan", chirp::chat::GUILD, nullptr, nullptr));

  // MarkRead on the tracked message still lands its receipt normally.
  mgr_.MarkRead("alice", "chan", chirp::chat::GUILD, "m1", 1234);
  ASSERT_EQ(mgr_.GetReadReceipts("m1").size(), 1u);
  EXPECT_EQ(mgr_.GetReadReceipts("m1")[0].user_id(), "alice");
  EXPECT_EQ(mgr_.GetReadReceipts("m1")[0].read_at(), 1234);
  EXPECT_TRUE(mgr_.GetReadCursor("alice", "chan", chirp::chat::GUILD, &last_id, &last_ts));
  EXPECT_EQ(last_id, "m1");
  EXPECT_EQ(last_ts, 1234);
}

TEST_F(ReadReceiptManagerTest, ConcurrentMarkReadsAreSafe) {
  std::vector<std::thread> threads;
  for (int t = 0; t < 4; ++t) {
    threads.emplace_back([&, t] {
      for (int i = 0; i < 25; ++i) {
        std::string uid = "u" + std::to_string(t);
        std::string mid = "m" + std::to_string(i);
        mgr_.MarkRead(uid, "chan", chirp::chat::PRIVATE, mid, 1000 + i);
        mgr_.GetReadReceipts(mid);
      }
    });
  }
  for (auto& th : threads) {
    th.join();
  }
  // Each message got one receipt per user thread = 4 receipts
  EXPECT_EQ(mgr_.GetReadReceipts("m0").size(), 4u);
  EXPECT_EQ(mgr_.GetReadReceipts("m24").size(), 4u);
}

}  // namespace

// ---------------------------------------------------------------------------
// Distributed dispatch / runtime utils tests (mock Session, no network IO)
// ---------------------------------------------------------------------------

#include <cstring>

#include "distributed_dispatch.h"
#include "distributed_runtime.h"
#include "network/protobuf_framing.h"
#include "runtime_utils.h"

using chirp::network::ProtobufFraming;
using chirp::network::Session;
using chirp::chat::runtime::DistributedDispatchHandlers;
using chirp::chat::runtime::DispatchDistributedPacket;
using chirp::chat::runtime::MakeDistributedTcpServer;
using chirp::chat::runtime::MakeDistributedWsServer;
using chirp::chat::runtime::InstallSignalStop;
using chirp::gateway::HeartbeatPong;
using chirp::gateway::Packet;
namespace {

// Pure in-memory Session mock: records everything sent through it.
class MockSession : public Session {
 public:
  void Send(std::string bytes) override { sent.push_back(std::move(bytes)); }
  void SendAndClose(std::string bytes) override {
    sent.push_back(std::move(bytes));
    close_after_send = true;
  }
  void Close() override { closed = true; }
  bool IsClosed() const override { return closed; }
  std::string RemoteAddress() const override { return "127.0.0.1"; }

  std::vector<std::string> sent;
  bool closed = false;
  bool close_after_send = false;
};

Packet MakePacket(chirp::gateway::MsgID id, int64_t seq, const std::string& body) {
  Packet pkt;
  pkt.set_msg_id(id);
  pkt.set_sequence(seq);
  pkt.set_body(body);
  return pkt;
}

// Strips the u32-BE length prefix produced by ProtobufFraming::Encode and
// parses the payload (ProtobufFraming::Decode itself expects a bare message).
template <typename T>
bool DecodeFramed(const std::string& framed, T* out) {
  if (framed.size() < 4u) {
    return false;
  }
  const uint32_t len =
      (static_cast<uint32_t>(static_cast<uint8_t>(framed[0])) << 24) |
      (static_cast<uint32_t>(static_cast<uint8_t>(framed[1])) << 16) |
      (static_cast<uint32_t>(static_cast<uint8_t>(framed[2])) << 8) |
      static_cast<uint32_t>(static_cast<uint8_t>(framed[3]));
  if (framed.size() != 4u + static_cast<size_t>(len)) {
    return false;
  }
  return out->ParseFromString(framed.substr(4, len));
}

class DispatchTest : public ::testing::Test {
 protected:
  std::shared_ptr<MockSession> session_ = std::make_shared<MockSession>();
};

TEST_F(DispatchTest, LoginRequestDispatched) {
  chirp::auth::LoginRequest req;
  req.set_token("tok");
  req.set_device_id("dev");

  DistributedDispatchHandlers handlers;
  chirp::auth::LoginRequest got;
  int64_t got_seq = -1;
  handlers.on_login = [&](const std::shared_ptr<Session>& s,
                          const chirp::auth::LoginRequest& r, int64_t seq) {
    ASSERT_EQ(s, session_);
    got = r;
    got_seq = seq;
  };

  DispatchDistributedPacket(session_, MakePacket(chirp::gateway::LOGIN_REQ, 42,
                                                 req.SerializeAsString()),
                            handlers);
  EXPECT_EQ(got.token(), "tok");
  EXPECT_EQ(got.device_id(), "dev");
  EXPECT_EQ(got_seq, 42);
}

TEST_F(DispatchTest, MessageAckRequestDispatched) {
  chirp::chat::MessageAck req;
  req.set_message_id("msg_9");
  req.set_user_id("alice");

  DistributedDispatchHandlers handlers;
  chirp::chat::MessageAck got;
  int64_t got_seq = -1;
  handlers.on_message_ack = [&](const std::shared_ptr<Session>& s,
                                const chirp::chat::MessageAck& r, int64_t seq) {
    ASSERT_EQ(s, session_);
    got = r;
    got_seq = seq;
  };

  DispatchDistributedPacket(session_, MakePacket(chirp::gateway::MESSAGE_ACK, 8,
                                                 req.SerializeAsString()),
                            handlers);
  EXPECT_EQ(got.message_id(), "msg_9");
  EXPECT_EQ(got.user_id(), "alice");
  EXPECT_EQ(got_seq, 8);
}

TEST_F(DispatchTest, SetChannelMuteRequestDispatched) {
  chirp::chat::SetChannelMuteRequest req;
  req.set_channel_type(chirp::chat::WORLD);
  req.set_muted(true);

  DistributedDispatchHandlers handlers;
  chirp::chat::SetChannelMuteRequest got;
  int64_t got_seq = -1;
  handlers.on_set_channel_mute = [&](const std::shared_ptr<Session>& s,
                                     const chirp::chat::SetChannelMuteRequest& r,
                                     int64_t seq) {
    ASSERT_EQ(s, session_);
    got = r;
    got_seq = seq;
  };

  DispatchDistributedPacket(session_, MakePacket(chirp::gateway::SET_CHANNEL_MUTE_REQ, 5,
                                                 req.SerializeAsString()),
                            handlers);
  EXPECT_EQ(got.channel_type(), chirp::chat::WORLD);
  EXPECT_TRUE(got.muted());
  EXPECT_EQ(got_seq, 5);
}

TEST_F(DispatchTest, GetChannelMutesRequestDispatched) {
  DistributedDispatchHandlers handlers;
  int64_t got_seq = -1;
  handlers.on_get_channel_mutes = [&](const std::shared_ptr<Session>& s,
                                      const chirp::chat::GetChannelMutesRequest&,
                                      int64_t seq) {
    ASSERT_EQ(s, session_);
    got_seq = seq;
  };

  DispatchDistributedPacket(session_, MakePacket(chirp::gateway::GET_CHANNEL_MUTES_REQ, 6, ""),
                            handlers);
  EXPECT_EQ(got_seq, 6);
}

TEST_F(DispatchTest, BlockMessageSenderRequestDispatched) {
  chirp::chat::BlockMessageSenderRequest req;
  req.set_target_user_id("bob");

  DistributedDispatchHandlers handlers;
  chirp::chat::BlockMessageSenderRequest got;
  int64_t got_seq = -1;
  handlers.on_block_message_sender = [&](const std::shared_ptr<Session>& s,
                                         const chirp::chat::BlockMessageSenderRequest& r,
                                         int64_t seq) {
    ASSERT_EQ(s, session_);
    got = r;
    got_seq = seq;
  };

  DispatchDistributedPacket(session_, MakePacket(chirp::gateway::BLOCK_MESSAGE_SENDER_REQ, 7,
                                                 req.SerializeAsString()),
                            handlers);
  EXPECT_EQ(got.target_user_id(), "bob");
  EXPECT_EQ(got_seq, 7);
}

TEST_F(DispatchTest, UnblockMessageSenderRequestDispatched) {
  chirp::chat::UnblockMessageSenderRequest req;
  req.set_target_user_id("bob");

  DistributedDispatchHandlers handlers;
  chirp::chat::UnblockMessageSenderRequest got;
  int64_t got_seq = -1;
  handlers.on_unblock_message_sender = [&](const std::shared_ptr<Session>& s,
                                           const chirp::chat::UnblockMessageSenderRequest& r,
                                           int64_t seq) {
    ASSERT_EQ(s, session_);
    got = r;
    got_seq = seq;
  };

  DispatchDistributedPacket(session_, MakePacket(chirp::gateway::UNBLOCK_MESSAGE_SENDER_REQ, 8,
                                                 req.SerializeAsString()),
                            handlers);
  EXPECT_EQ(got.target_user_id(), "bob");
  EXPECT_EQ(got_seq, 8);
}

TEST_F(DispatchTest, GetBlockedSendersRequestDispatched) {
  DistributedDispatchHandlers handlers;
  int64_t got_seq = -1;
  handlers.on_get_blocked_senders = [&](const std::shared_ptr<Session>& s,
                                        const chirp::chat::GetBlockedSendersRequest&,
                                        int64_t seq) {
    ASSERT_EQ(s, session_);
    got_seq = seq;
  };

  DispatchDistributedPacket(session_, MakePacket(chirp::gateway::GET_BLOCKED_SENDERS_REQ, 9, ""),
                            handlers);
  EXPECT_EQ(got_seq, 9);
}

TEST_F(DispatchTest, SendMessageRequestDispatched) {
  chirp::chat::SendMessageRequest req;
  req.set_sender_id("alice");
  req.set_content("hi");

  DistributedDispatchHandlers handlers;
  chirp::chat::SendMessageRequest got;
  handlers.on_send_message = [&](const std::shared_ptr<Session>&,
                                 const chirp::chat::SendMessageRequest& r, int64_t seq) {
    got = r;
    EXPECT_EQ(seq, 7);
  };

  DispatchDistributedPacket(session_, MakePacket(chirp::gateway::SEND_MESSAGE_REQ, 7,
                                                 req.SerializeAsString()),
                            handlers);
  EXPECT_EQ(got.sender_id(), "alice");
  EXPECT_EQ(got.content(), "hi");
}

TEST_F(DispatchTest, GetHistoryRequestDispatched) {
  chirp::chat::GetHistoryRequest req;
  req.set_channel_id("c1");

  DistributedDispatchHandlers handlers;
  chirp::chat::GetHistoryRequest got;
  handlers.on_get_history = [&](const std::shared_ptr<Session>&,
                                const chirp::chat::GetHistoryRequest& r, int64_t seq) {
    got = r;
    EXPECT_EQ(seq, 9);
  };

  DispatchDistributedPacket(session_, MakePacket(chirp::gateway::GET_HISTORY_REQ, 9,
                                                 req.SerializeAsString()),
                            handlers);
  EXPECT_EQ(got.channel_id(), "c1");
}

TEST_F(DispatchTest, GetHistoryV2ReceivesRawBody) {
  DistributedDispatchHandlers handlers;
  std::string got_body;
  int64_t got_seq = -1;
  handlers.on_get_history_v2 = [&](const std::shared_ptr<Session>& s,
                                   const std::string& body, int64_t seq) {
    ASSERT_EQ(s, session_);
    got_body = body;
    got_seq = seq;
  };

  DispatchDistributedPacket(session_, MakePacket(chirp::gateway::GET_HISTORY_V2_REQ, 11, "RAWBODY"),
                            handlers);
  EXPECT_EQ(got_body, "RAWBODY");
  EXPECT_EQ(got_seq, 11);
}

TEST_F(DispatchTest, LogoutRequestDispatched) {
  chirp::auth::LogoutRequest req;
  req.set_user_id("alice");

  DistributedDispatchHandlers handlers;
  chirp::auth::LogoutRequest got;
  handlers.on_logout = [&](const std::shared_ptr<Session>&,
                           const chirp::auth::LogoutRequest& r, int64_t seq) {
    got = r;
    EXPECT_EQ(seq, 3);
  };

  DispatchDistributedPacket(session_, MakePacket(chirp::gateway::LOGOUT_REQ, 3,
                                                 req.SerializeAsString()),
                            handlers);
  EXPECT_EQ(got.user_id(), "alice");
}

TEST_F(DispatchTest, HeartbeatPingRepliesWithPong) {
  DistributedDispatchHandlers handlers;  // no handlers needed
  DispatchDistributedPacket(session_, MakePacket(chirp::gateway::HEARTBEAT_PING, 77, ""),
                            handlers);

  ASSERT_EQ(session_->sent.size(), 1u);
  Packet pong;
  ASSERT_TRUE(DecodeFramed(session_->sent[0], &pong));
  EXPECT_EQ(pong.msg_id(), chirp::gateway::HEARTBEAT_PONG);
  EXPECT_EQ(pong.sequence(), 77);

  HeartbeatPong hp;
  ASSERT_TRUE(hp.ParseFromString(pong.body()));
  EXPECT_GT(hp.timestamp(), 0);
  EXPECT_GT(hp.server_time(), 0);
}

TEST_F(DispatchTest, UnknownMsgIdIsIgnored) {
  DistributedDispatchHandlers handlers;
  bool any_called = false;
  handlers.on_login = [&](auto&&, auto&&, auto&&) { any_called = true; };

  DispatchDistributedPacket(session_, MakePacket(chirp::gateway::UNKNOWN, 1, "junk"), handlers);
  EXPECT_FALSE(any_called);
  EXPECT_TRUE(session_->sent.empty());
}

TEST_F(DispatchTest, EmptyHandlersAreSafe) {
  DistributedDispatchHandlers handlers;  // all empty
  DispatchDistributedPacket(session_, MakePacket(chirp::gateway::LOGIN_REQ, 1, ""), handlers);
  DispatchDistributedPacket(session_, MakePacket(chirp::gateway::SEND_MESSAGE_REQ, 2, ""), handlers);
  DispatchDistributedPacket(session_, MakePacket(chirp::gateway::GET_HISTORY_REQ, 3, ""), handlers);
  DispatchDistributedPacket(session_, MakePacket(chirp::gateway::GET_HISTORY_V2_REQ, 4, ""), handlers);
  DispatchDistributedPacket(session_, MakePacket(chirp::gateway::LOGOUT_REQ, 5, ""), handlers);
  // No handlers, but HEARTBEAT still replies
  DispatchDistributedPacket(session_, MakePacket(chirp::gateway::HEARTBEAT_PING, 6, ""), handlers);
  EXPECT_EQ(session_->sent.size(), 1u);
}

TEST_F(DispatchTest, MalformedBodySkipsHandler) {
  DistributedDispatchHandlers handlers;
  bool called = false;
  handlers.on_login = [&](auto&&, auto&&, auto&&) { called = true; };

  // Invalid protobuf body -> handler must not fire
  DispatchDistributedPacket(session_,
                            MakePacket(chirp::gateway::LOGIN_REQ, 1, std::string("\xff\xff\xff\xff", 4)),
                            handlers);
  EXPECT_FALSE(called);

  // Empty body parses as default LoginRequest -> handler fires
  DispatchDistributedPacket(session_, MakePacket(chirp::gateway::LOGIN_REQ, 2, ""), handlers);
  EXPECT_TRUE(called);
}

class RuntimeUtilsTest : public ::testing::Test {};

TEST_F(RuntimeUtilsTest, NowMsAdvances) {
  using chirp::chat::runtime::NowMs;
  int64_t t1 = NowMs();
  EXPECT_GT(t1, 0);
  EXPECT_GE(NowMs(), t1);
}

TEST_F(RuntimeUtilsTest, GetArgFindsValues) {
  using chirp::chat::runtime::GetArg;
  char arg0[] = "prog";
  char arg1[] = "--port";
  char arg2[] = "8080";
  char arg3[] = "--flag";
  char* argv[] = {arg0, arg1, arg2, arg3, nullptr};

  EXPECT_EQ(GetArg(4, argv, "--port", "x"), "8080");
  EXPECT_EQ(GetArg(4, argv, "--missing", "def"), "def");
  // Key present but no value after it -> default
  EXPECT_EQ(GetArg(4, argv, "--flag", "def"), "def");
  EXPECT_EQ(GetArg(0, argv, "--port", "def"), "def");
}

TEST_F(RuntimeUtilsTest, ParseU16Arg) {
  using chirp::chat::runtime::ParseU16Arg;
  char arg0[] = "prog";
  char arg1[] = "--port";
  char arg2[] = "9090";
  char arg3[] = "--bad";
  char arg4[] = "notanumber";
  char* argv[] = {arg0, arg1, arg2, arg3, arg4, nullptr};

  EXPECT_EQ(ParseU16Arg(5, argv, "--port", 1000), 9090);
  EXPECT_EQ(ParseU16Arg(5, argv, "--absent", 1234), 1234);
  EXPECT_EQ(ParseU16Arg(5, argv, "--bad", 77), 0);  // atoi("notanumber") == 0
}

TEST_F(RuntimeUtilsTest, ParseIntArg) {
  using chirp::chat::runtime::ParseIntArg;
  char arg0[] = "prog";
  char arg1[] = "--n";
  char arg2[] = "-5";
  char* argv[] = {arg0, arg1, arg2, nullptr};

  EXPECT_EQ(ParseIntArg(3, argv, "--n", 1), -5);
  EXPECT_EQ(ParseIntArg(3, argv, "--absent", 99), 99);
}

TEST_F(RuntimeUtilsTest, RandomHexFormatAndUniqueness) {
  using chirp::chat::runtime::RandomHex;
  EXPECT_EQ(RandomHex(0).size(), 0u);

  std::string hex = RandomHex(8);
  EXPECT_EQ(hex.size(), 16u);
  for (char c : hex) {
    EXPECT_TRUE((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'));
  }
  EXPECT_NE(RandomHex(8), RandomHex(8));
}

TEST_F(RuntimeUtilsTest, GenerateMessageIdFormatAndUnique) {
  using chirp::chat::runtime::GenerateMessageId;
  std::string id = GenerateMessageId();
  EXPECT_EQ(id.substr(0, 4), "msg_");
  EXPECT_NE(id, GenerateMessageId());
}

TEST_F(RuntimeUtilsTest, IdGeneratorSameSeedSameMsCollides) {
  // Pins the multi-instance collision class: two generators on the same
  // counter range minting in the same millisecond produce identical ids.
  using chirp::chat::runtime::IdGenerator;
  IdGenerator a(7);
  IdGenerator b(7);
  EXPECT_EQ(a.Next("msg", 1711000000000LL), b.Next("msg", 1711000000000LL));
}

TEST_F(RuntimeUtilsTest, IdGeneratorDifferentSeedsDoNotCollide) {
  using chirp::chat::runtime::IdGenerator;
  IdGenerator a(7);
  IdGenerator b(888);
  EXPECT_NE(a.Next("msg", 1711000000000LL), b.Next("msg", 1711000000000LL));
}

TEST_F(RuntimeUtilsTest, IdGeneratorSequentialIdsStayUniqueWithinOneMs) {
  using chirp::chat::runtime::IdGenerator;
  IdGenerator g(0);
  std::set<std::string> seen;
  for (int i = 0; i < 1000; ++i) {
    seen.insert(g.Next("dlv", 1711000000000LL));
  }
  EXPECT_EQ(seen.size(), 1000u);
}

TEST_F(RuntimeUtilsTest, IdGeneratorKeepsPrefixMsCounterShape) {
  using chirp::chat::runtime::IdGenerator;
  IdGenerator g(42);
  EXPECT_EQ(g.Next("msg", 123), "msg_123_43"); // counter starts at seed + 1
}

TEST_F(RuntimeUtilsTest, IdGeneratorRandomSeedDrawsDiffer) {
  using chirp::chat::runtime::IdGenerator;
  EXPECT_NE(IdGenerator::RandomSeed(), IdGenerator::RandomSeed());
}

TEST_F(RuntimeUtilsTest, IdGeneratorSeededFromRandomDrawsDoNotCollide) {
  // Two "instances" drawing independent random seeds mint different ids even
  // in the same millisecond - the collision window the fixed counter start
  // closes.
  using chirp::chat::runtime::IdGenerator;
  IdGenerator a(IdGenerator::RandomSeed());
  IdGenerator b(IdGenerator::RandomSeed());
  EXPECT_NE(a.Next("msg", 1711000000000LL), b.Next("msg", 1711000000000LL));
}

TEST_F(RuntimeUtilsTest, SendPacketFramesCorrectly) {
  using chirp::chat::runtime::SendPacket;
  auto session = std::make_shared<MockSession>();

  SendPacket(session, chirp::gateway::KICK_NOTIFY, 123, "payload");
  ASSERT_EQ(session->sent.size(), 1u);

  Packet pkt;
  ASSERT_TRUE(DecodeFramed(session->sent[0], &pkt));
  EXPECT_EQ(pkt.msg_id(), chirp::gateway::KICK_NOTIFY);
  EXPECT_EQ(pkt.sequence(), 123);
  EXPECT_EQ(pkt.body(), "payload");
}

TEST_F(RuntimeUtilsTest, SendChatNotifyFramesCorrectly) {
  using chirp::chat::runtime::SendChatNotify;
  auto session = std::make_shared<MockSession>();

  chirp::chat::ChatMessage msg;
  msg.set_message_id("m1");
  msg.set_sender_id("alice");
  msg.set_content("hello");

  SendChatNotify(session, msg);
  ASSERT_EQ(session->sent.size(), 1u);

  Packet pkt;
  ASSERT_TRUE(DecodeFramed(session->sent[0], &pkt));
  EXPECT_EQ(pkt.msg_id(), chirp::gateway::CHAT_MESSAGE_NOTIFY);
  EXPECT_EQ(pkt.sequence(), 0);

  chirp::chat::ChatMessage decoded;
  ASSERT_TRUE(decoded.ParseFromString(pkt.body()));
  EXPECT_EQ(decoded.message_id(), "m1");
  EXPECT_EQ(decoded.sender_id(), "alice");
  EXPECT_EQ(decoded.content(), "hello");
}

class DistributedRuntimeTest : public ::testing::Test {};

TEST_F(DistributedRuntimeTest, MakeTcpServerAndStop) {
  asio::io_context io;
  bool called = false;
  auto server = MakeDistributedTcpServer(
      io, /*port=*/0,  // ephemeral port, bind only
      [&](const std::shared_ptr<Session>&, const chirp::gateway::Packet&) { called = true; },
      [](const std::shared_ptr<Session>&) {});
  ASSERT_NE(server, nullptr);
  server->Stop();  // must not block or throw
  EXPECT_FALSE(called);
}

TEST_F(DistributedRuntimeTest, MakeTcpServerHonorsBindHost) {
  asio::io_context io;
  auto server = MakeDistributedTcpServer(
      io, /*port=*/0,
      [](const std::shared_ptr<Session>&, const chirp::gateway::Packet&) {},
      [](const std::shared_ptr<Session>&) {}, "127.0.0.1");
  ASSERT_NE(server, nullptr);
  EXPECT_EQ(server->BoundAddress().to_string(), "127.0.0.1");
  server->Stop();
}

TEST_F(DistributedRuntimeTest, MakeWsServerHonorsBindHost) {
  asio::io_context io;
  auto server = MakeDistributedWsServer(
      io, /*port=*/0,
      [](const std::shared_ptr<Session>&, const chirp::gateway::Packet&) {},
      [](const std::shared_ptr<Session>&) {}, "127.0.0.1");
  ASSERT_NE(server, nullptr);
  EXPECT_EQ(server->BoundAddress().to_string(), "127.0.0.1");
  server->Stop();
}

TEST_F(DistributedRuntimeTest, MakeWsServerAndStop) {
  asio::io_context io;
  auto server = MakeDistributedWsServer(
      io, /*port=*/0,
      [](const std::shared_ptr<Session>&, const chirp::gateway::Packet&) {},
      [](const std::shared_ptr<Session>&) {});
  ASSERT_NE(server, nullptr);
  server->Stop();
}

TEST_F(DistributedRuntimeTest, InstallSignalStopInvokesShutdownOnSigterm) {
  asio::io_context io;
  std::promise<void> promise;
  auto future = promise.get_future();

  InstallSignalStop(io, [&promise] { promise.set_value(); });

  // The signal_set constructor registered its handler, so raise() is
  // captured by asio instead of terminating the process.
  raise(SIGTERM);

  io.run_for(std::chrono::milliseconds(2000));
  ASSERT_EQ(future.wait_for(std::chrono::milliseconds(1000)),
            std::future_status::ready);
}

namespace {

uint16_t FreeTcpPort() {
  asio::io_context io;
  asio::ip::tcp::acceptor a(io, asio::ip::tcp::endpoint(asio::ip::tcp::v4(), 0));
  return static_cast<uint16_t>(a.local_endpoint().port());
}

std::string LpWrapRaw(const std::string& payload) {
  const uint32_t len = static_cast<uint32_t>(payload.size());
  std::string out;
  out.push_back(static_cast<char>((len >> 24) & 0xFF));
  out.push_back(static_cast<char>((len >> 16) & 0xFF));
  out.push_back(static_cast<char>((len >> 8) & 0xFF));
  out.push_back(static_cast<char>(len & 0xFF));
  out += payload;
  return out;
}

bool WaitForCond(const std::function<bool()>& pred, int timeout_ms = 3000) {
  for (int i = 0; i < timeout_ms / 2; ++i) {
    if (pred()) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  return pred();
}

}  // namespace

TEST_F(DistributedRuntimeTest, TcpServerDataAndDisconnectPaths) {
  asio::io_context io;
  auto work = asio::make_work_guard(io);
  std::thread runner([&] { io.run(); });

  const uint16_t port = FreeTcpPort();
  std::atomic<int> packets{0};
  std::atomic<int> disconnects{0};
  auto server = MakeDistributedTcpServer(
      io, port,
      [&](const std::shared_ptr<Session>&, const chirp::gateway::Packet&) { ++packets; },
      [&](const std::shared_ptr<Session>&) { ++disconnects; });
  server->Start();

  chirp::network::TcpClient client(io);
  ASSERT_TRUE(client.Connect("127.0.0.1", port));

  // Garbage payload: DispatchPacket logs the parse failure and drops it.
  client.GetSession()->Send(LpWrapRaw("\xff\xff\xff\xff"));
  // A valid framed packet reaches the handler.
  chirp::gateway::Packet pkt;
  pkt.set_msg_id(chirp::gateway::HEARTBEAT_PING);
  pkt.set_sequence(7);
  client.GetSession()->Send(LpWrapRaw(pkt.SerializeAsString()));

  ASSERT_TRUE(WaitForCond([&] { return packets.load() >= 1; }));
  client.Disconnect();
  EXPECT_TRUE(WaitForCond([&] { return disconnects.load() >= 1; }));

  server->Stop();
  io.stop();
  runner.join();
}

TEST_F(DistributedRuntimeTest, WsServerDataAndDisconnectPaths) {
  asio::io_context io;
  auto work = asio::make_work_guard(io);
  std::thread runner([&] { io.run(); });

  const uint16_t port = FreeTcpPort();
  std::atomic<int> packets{0};
  std::atomic<int> disconnects{0};
  auto server = MakeDistributedWsServer(
      io, port,
      [&](const std::shared_ptr<Session>&, const chirp::gateway::Packet&) { ++packets; },
      [&](const std::shared_ptr<Session>&) { ++disconnects; });
  server->Start();

  chirp::network::WebSocketClient client(io);
  ASSERT_TRUE(client.Connect("127.0.0.1", port, "/ws"));

  chirp::gateway::Packet pkt;
  pkt.set_msg_id(chirp::gateway::HEARTBEAT_PING);
  pkt.set_sequence(1);
  client.GetSession()->Send(LpWrapRaw(pkt.SerializeAsString()));

  ASSERT_TRUE(WaitForCond([&] { return packets.load() >= 1; }));
  client.Disconnect();
  EXPECT_TRUE(WaitForCond([&] { return disconnects.load() >= 1; }));

  server->Stop();
  io.stop();
  runner.join();
}

}  // namespace

// ---------------------------------------------------------------------------
// main_distributed.cc internals: the .cc is included with main() renamed so
// the anonymous-namespace handlers can be exercised directly.
// ---------------------------------------------------------------------------

#ifndef CHIRP_SKIP_MAIN_DISTRIBUTED_INCLUDE
#include "fake_servers.h"
#include "gzip.h"

#define main chirp_chat_distributed_main
#include "main_distributed.cc"
#undef main
#endif

namespace {

using ChatSessionPtr = std::shared_ptr<chirp::network::Session>;

class DistributedInternalsTest : public ::testing::Test {
 protected:
  std::shared_ptr<DistributedChatState> state_ = std::make_shared<DistributedChatState>();
  std::shared_ptr<DistributedMessageStore> store_ = std::make_shared<DistributedMessageStore>();
  // Scaffold login and a disabled push bridge: the internals tests below
  // call the handlers directly.
  chirp::common::LoginTokenVerifier verifier_{""};
  chirp::chat::PushBridge push_{nullptr};
};

TEST_F(DistributedInternalsTest, ChatStateSessionLifecycle) {
  auto s1 = std::make_shared<MockSession>();
  auto s2 = std::make_shared<MockSession>();

  state_->AddSession("alice", s1);
  state_->AddSession("bob", s2);

  EXPECT_TRUE(state_->IsUserLocal("alice"));
  EXPECT_EQ(state_->GetUserId(s1.get()), "alice");
  EXPECT_EQ(state_->GetLocalSession("alice"), s1);

  // Session destroyed -> tracked weak_ptr expires
  state_->AddSession("temp", std::make_shared<MockSession>());
  { auto tmp = state_->GetLocalSession("temp"); }
  // Remove by session pointer
  state_->RemoveSession(s1.get());
  EXPECT_FALSE(state_->IsUserLocal("alice"));
  EXPECT_EQ(state_->GetUserId(s1.get()), "");

  // Removing an unknown session is a no-op
  state_->RemoveSession(nullptr);
  EXPECT_TRUE(state_->IsUserLocal("bob"));
}

TEST_F(DistributedInternalsTest, StaleDisconnectKeepsNewerSession) {
  auto old_session = std::make_shared<MockSession>();
  auto new_session = std::make_shared<MockSession>();

  // The first connection registers, a re-login takes over the user slot,
  // and only THEN the old connection's disconnect arrives (e.g. the send
  // client's late FIN). The stale disconnect must not unregister the
  // session that now owns the user.
  state_->AddSession("carol", old_session);
  state_->AddSession("carol", new_session);
  state_->RemoveSession(old_session.get());

  EXPECT_TRUE(state_->IsUserLocal("carol"));
  EXPECT_EQ(state_->GetLocalSession("carol"), new_session);
  EXPECT_EQ(state_->GetUserId(old_session.get()), "");
  EXPECT_EQ(state_->GetUserId(new_session.get()), "carol");
}

TEST_F(DistributedInternalsTest, MessageStoreKeyHelpers) {
  EXPECT_EQ(store_->OfflineKey("u1", chirp::chat::kDefaultOfflineSlot),
            "chirp:chat:offline:u1");
  EXPECT_EQ(store_->OfflineKey("u1", "ios"), "chirp:chat:offline:u1:ios");
  EXPECT_EQ(store_->HistoryKey("c1"), "chirp:chat:history:c1");
  EXPECT_EQ(store_->PrivateChannelId("a", "b"), "a|b");
  EXPECT_EQ(store_->PrivateChannelId("b", "a"), "a|b");
}

TEST_F(DistributedInternalsTest, MessageStoreWithoutRedisIsNoop) {
  store_->redis = nullptr;  // no Redis configured

  store_->AddOffline("u1", chirp::chat::kDefaultOfflineSlot, "m");                    // returns early
  EXPECT_TRUE(store_->PopOffline("u1", chirp::chat::kDefaultOfflineSlot).empty());    // returns {}
  store_->AddToHistory("c1", "m");                  // returns early
  EXPECT_TRUE(store_->GetHistory("c1", 10).empty());
  SUCCEED();
}

TEST_F(DistributedInternalsTest, HandleLoginSuccessRegistersSession) {
  asio::io_context io;
  auto router = std::make_shared<chirp::network::MessageRouter>(io, "127.0.0.1", 1);
  auto session = std::make_shared<MockSession>();
  state_->instance_id = "inst";

  chirp::auth::LoginRequest req;
  req.set_token("alice");

  HandleLogin(req, session, state_, store_, router, &verifier_, nullptr, /*seq=*/5);

  ASSERT_EQ(session->sent.size(), 1u);
  Packet pkt;
  ASSERT_TRUE(DecodeFramed(session->sent[0], &pkt));
  EXPECT_EQ(pkt.msg_id(), chirp::gateway::LOGIN_RESP);
  EXPECT_EQ(pkt.sequence(), 5);

  chirp::auth::LoginResponse resp;
  ASSERT_TRUE(resp.ParseFromString(pkt.body()));
  EXPECT_EQ(resp.code(), chirp::common::OK);
  EXPECT_EQ(resp.user_id(), "alice");
  EXPECT_TRUE(state_->IsUserLocal("alice"));
}

TEST_F(DistributedInternalsTest, HandleLoginEmptyTokenRejected) {
  asio::io_context io;
  auto router = std::make_shared<chirp::network::MessageRouter>(io, "127.0.0.1", 1);
  auto session = std::make_shared<MockSession>();

  chirp::auth::LoginRequest req;  // empty token
  HandleLogin(req, session, state_, store_, router, &verifier_, nullptr, 1);

  Packet pkt;
  ASSERT_TRUE(DecodeFramed(session->sent[0], &pkt));
  chirp::auth::LoginResponse resp;
  ASSERT_TRUE(resp.ParseFromString(pkt.body()));
  EXPECT_EQ(resp.code(), chirp::common::INVALID_PARAM);
  EXPECT_FALSE(state_->IsUserLocal(""));
}

TEST_F(DistributedInternalsTest, HandleSendMessagePrivateEmptyReceiverRejected) {
  asio::io_context io;
  auto router = std::make_shared<chirp::network::MessageRouter>(io, "127.0.0.1", 1);
  auto session = std::make_shared<MockSession>();

  chirp::chat::SendMessageRequest req;
  req.set_sender_id("alice");
  req.set_channel_type(chirp::chat::PRIVATE);
  req.set_receiver_id("");  // invalid for private messages

  HandleSendMessage(req, session, state_, store_, router, push_, nullptr, /*seq=*/9);

  Packet pkt;
  ASSERT_TRUE(DecodeFramed(session->sent[0], &pkt));
  EXPECT_EQ(pkt.msg_id(), chirp::gateway::SEND_MESSAGE_RESP);
  chirp::chat::SendMessageResponse resp;
  ASSERT_TRUE(resp.ParseFromString(pkt.body()));
  EXPECT_EQ(resp.code(), chirp::common::INVALID_PARAM);
}

TEST_F(DistributedInternalsTest, HandleSendMessageDeliversToOnlineReceiver) {
  asio::io_context io;
  auto router = std::make_shared<chirp::network::MessageRouter>(io, "127.0.0.1", 1);

  auto sender = std::make_shared<MockSession>();
  auto receiver = std::make_shared<MockSession>();
  state_->AddSession("bob", receiver);

  chirp::chat::SendMessageRequest req;
  req.set_sender_id("alice");
  req.set_receiver_id("bob");
  req.set_channel_type(chirp::chat::PRIVATE);
  req.set_content("hi bob");

  HandleSendMessage(req, sender, state_, store_, router, push_, nullptr, /*seq=*/3);

  // Sender got an OK response
  Packet pkt;
  ASSERT_TRUE(DecodeFramed(sender->sent[0], &pkt));
  chirp::chat::SendMessageResponse resp;
  ASSERT_TRUE(resp.ParseFromString(pkt.body()));
  EXPECT_EQ(resp.code(), chirp::common::OK);
  EXPECT_FALSE(resp.message_id().empty());

  // Receiver got a chat notification
  Packet notify;
  ASSERT_TRUE(DecodeFramed(receiver->sent[0], &notify));
  EXPECT_EQ(notify.msg_id(), chirp::gateway::CHAT_MESSAGE_NOTIFY);
  chirp::chat::ChatMessage msg;
  ASSERT_TRUE(msg.ParseFromString(notify.body()));
  EXPECT_EQ(msg.content(), "hi bob");
  EXPECT_EQ(msg.channel_id(), "alice|bob");
}

TEST_F(DistributedInternalsTest, HandleSendMessageReplyToUnknownTargetRejected) {
  asio::io_context io;
  auto router = std::make_shared<chirp::network::MessageRouter>(io, "127.0.0.1", 1);
  auto sender = std::make_shared<MockSession>();
  auto receiver = std::make_shared<MockSession>();
  state_->AddSession("bob", receiver);

  chirp::chat::SendMessageRequest req;
  req.set_sender_id("alice");
  req.set_receiver_id("bob");
  req.set_channel_type(chirp::chat::PRIVATE);
  req.set_content("a dangling reply");
  // store_ has no Redis wired (redis is null) -> HasMessage is always false
  // -> the reference dangles.
  req.set_reply_to_message_id("m-missing");

  HandleSendMessage(req, sender, state_, store_, router, push_, nullptr, /*seq=*/5);

  ASSERT_EQ(sender->sent.size(), 1u);
  Packet pkt;
  ASSERT_TRUE(DecodeFramed(sender->sent[0], &pkt));
  chirp::chat::SendMessageResponse resp;
  ASSERT_TRUE(resp.ParseFromString(pkt.body()));
  EXPECT_EQ(resp.code(), chirp::common::INVALID_PARAM);
  // Rejection happens before delivery: the receiver must receive nothing.
  EXPECT_TRUE(receiver->sent.empty());
}

TEST_F(DistributedInternalsTest, HandleSendMessageReplyToKnownTargetKeepsReference) {
  asio::io_context io;
  auto router = std::make_shared<chirp::network::MessageRouter>(io, "127.0.0.1", 1);
  auto sender = std::make_shared<MockSession>();
  auto receiver = std::make_shared<MockSession>();
  state_->AddSession("bob", receiver);

  chirp::chat::ChatMessage target;
  target.set_message_id("m1");
  target.set_sender_id("bob");
  target.set_content("original");
  chirp_test::FakeRedisServer fake([&](const std::vector<std::string>& args) {
    if (!args.empty() && args[0] == "LRANGE") {
      return chirp_test::Array({target.SerializeAsString()});
    }
    return chirp_test::Simple("OK");
  });
  store_->redis = std::make_shared<chirp::network::RedisClient>("127.0.0.1", fake.port());

  chirp::chat::SendMessageRequest req;
  req.set_sender_id("alice");
  req.set_receiver_id("bob");
  req.set_channel_type(chirp::chat::PRIVATE);
  req.set_content("a reply");
  req.set_reply_to_message_id("m1");

  HandleSendMessage(req, sender, state_, store_, router, push_, nullptr, /*seq=*/6);

  Packet pkt;
  ASSERT_TRUE(DecodeFramed(sender->sent[0], &pkt));
  chirp::chat::SendMessageResponse resp;
  ASSERT_TRUE(resp.ParseFromString(pkt.body()));
  EXPECT_EQ(resp.code(), chirp::common::OK);

  // The message in the receiver's notify carries the reply ID back so the
  // client can render a snippet of the referenced message.
  Packet notify;
  ASSERT_TRUE(DecodeFramed(receiver->sent[0], &notify));
  EXPECT_EQ(notify.msg_id(), chirp::gateway::CHAT_MESSAGE_NOTIFY);
  chirp::chat::ChatMessage delivered;
  ASSERT_TRUE(delivered.ParseFromString(notify.body()));
  EXPECT_EQ(delivered.reply_to_message_id(), "m1");
}

TEST_F(DistributedInternalsTest, HandleSendMessageGroupUsesChannelAndBroadcast) {
  asio::io_context io;
  auto router = std::make_shared<chirp::network::MessageRouter>(io, "127.0.0.1", 1);
  auto sender = std::make_shared<MockSession>();

  chirp::chat::SendMessageRequest req;
  req.set_sender_id("alice");
  req.set_channel_type(chirp::chat::TEAM);
  req.set_channel_id("team-9");
  req.set_content("hello team");

  HandleSendMessage(req, sender, state_, store_, router, push_, nullptr, 1);

  Packet pkt;
  ASSERT_TRUE(DecodeFramed(sender->sent[0], &pkt));
  chirp::chat::SendMessageResponse resp;
  ASSERT_TRUE(resp.ParseFromString(pkt.body()));
  EXPECT_EQ(resp.code(), chirp::common::OK);
}

TEST_F(DistributedInternalsTest, MessageStoreCallsRedis) {
  std::vector<std::vector<std::string>> cmds;
  std::mutex mu;
  chirp_test::FakeRedisServer fake([&](const std::vector<std::string>& args) {
    std::lock_guard<std::mutex> lock(mu);
    cmds.push_back(args);
    if (!args.empty() && args[0] == "LRANGE") {
      return chirp_test::Array({"m1", "m2"});
    }
    return chirp_test::Simple("OK");
  });

  store_->redis = std::make_shared<chirp::network::RedisClient>("127.0.0.1", fake.port());
  store_->offline_ttl_seconds = 99;

  store_->AddOffline("bob", chirp::chat::kDefaultOfflineSlot, "msg1");
  store_->AddToHistory("chan", "h1");

  auto popped = store_->PopOffline("bob", chirp::chat::kDefaultOfflineSlot);
  ASSERT_EQ(popped.size(), 2u);
  EXPECT_EQ(popped[0], "m1");

  auto hist = store_->GetHistory("chan", 0);  // limit<=0 -> default 50
  ASSERT_EQ(hist.size(), 2u);

  // Verify the commands seen by the fake (2 per RedisClient call: value op + expire)
  std::vector<std::string> firsts;
  {
    std::lock_guard<std::mutex> lock(mu);
    for (auto& c : cmds) {
      if (!c.empty()) firsts.push_back(c[0] + " " + (c.size() > 1 ? c[1] : ""));
    }
  }
  EXPECT_NE(std::find(firsts.begin(), firsts.end(), "RPUSH chirp:chat:offline:bob"), firsts.end());
  EXPECT_NE(std::find(firsts.begin(), firsts.end(), "EXPIRE chirp:chat:offline:bob"), firsts.end());
  EXPECT_NE(std::find(firsts.begin(), firsts.end(), "LRANGE chirp:chat:offline:bob"), firsts.end());
  EXPECT_NE(std::find(firsts.begin(), firsts.end(), "DEL chirp:chat:offline:bob"), firsts.end());
  EXPECT_NE(std::find(firsts.begin(), firsts.end(), "RPUSH chirp:chat:history:chan"), firsts.end());
  EXPECT_NE(std::find(firsts.begin(), firsts.end(), "LRANGE chirp:chat:history:chan"), firsts.end());
}

TEST_F(DistributedInternalsTest, OfflineQueueSplitsByDeviceSlot) {
  // P1-5 remainder, part 2 (per-device split, distributed variant): the
  // default shared bucket keeps the legacy key shape (zero migration);
  // device bucket = legacy key + ":slot"; replay pops the local bucket union
  // default.
  chirp_test::InMemoryRedis redis;
  chirp_test::FakeRedisServer fake([&](const std::vector<std::string>& args) {
    return redis.Handle(args);
  });
  store_->redis = std::make_shared<chirp::network::RedisClient>("127.0.0.1", fake.port());

  store_->AddOffline("bob", chirp::chat::kDefaultOfflineSlot, "shared");
  store_->AddOffline("bob", "ios", "ios-only");

  // iOS login replay: both the local bucket and the shared default bucket
  // are popped empty.
  auto ios_popped = store_->PopOffline("bob", "ios");
  ASSERT_EQ(ios_popped.size(), 2u);

  // Device bucket key shape: a web-side replay cannot touch a requeued
  // copy newly landed in the iOS bucket.
  store_->AddOffline("bob", "web", "web-requeue");
  EXPECT_TRUE(store_->PopOffline("bob", "ios").empty());
  auto web_popped = store_->PopOffline("bob", "web");
  ASSERT_EQ(web_popped.size(), 1u);
  EXPECT_EQ(web_popped[0], "web-requeue");
}

TEST_F(DistributedInternalsTest, HandleLoginDeliversOfflineMessages) {
  chirp::chat::ChatMessage offline_msg;
  offline_msg.set_message_id("m1");
  offline_msg.set_sender_id("carol");
  offline_msg.set_content("offline hello");

  chirp_test::FakeRedisServer fake([&](const std::vector<std::string>& args) {
    if (!args.empty() && args[0] == "LRANGE") {
      return chirp_test::Array({offline_msg.SerializeAsString()});
    }
    return chirp_test::Simple("OK");
  });

  asio::io_context io;
  auto router = std::make_shared<chirp::network::MessageRouter>(io, "127.0.0.1", 1);
  store_->redis = std::make_shared<chirp::network::RedisClient>("127.0.0.1", fake.port());
  state_->instance_id = "inst";

  auto session = std::make_shared<MockSession>();
  chirp::auth::LoginRequest req;
  req.set_token("alice");
  HandleLogin(req, session, state_, store_, router, &verifier_, nullptr, 1);

  // LOGIN_RESP goes out first (clients read exactly one frame as "the login
  // response"), then the offline refill notifys.
  ASSERT_EQ(session->sent.size(), 2u);
  Packet resp_pkt;
  ASSERT_TRUE(DecodeFramed(session->sent[0], &resp_pkt));
  EXPECT_EQ(resp_pkt.msg_id(), chirp::gateway::LOGIN_RESP);

  Packet notify;
  ASSERT_TRUE(DecodeFramed(session->sent[1], &notify));
  EXPECT_EQ(notify.msg_id(), chirp::gateway::CHAT_MESSAGE_NOTIFY);
  chirp::chat::ChatMessage got;
  ASSERT_TRUE(got.ParseFromString(notify.body()));
  EXPECT_EQ(got.content(), "offline hello");
}

TEST_F(DistributedInternalsTest, HandleSendMessageOfflineReceiverStored) {
  chirp_test::FakeRedisServer fake([&](const std::vector<std::string>&) {
    return chirp_test::Simple("OK");
  });
  asio::io_context io;
  auto router = std::make_shared<chirp::network::MessageRouter>(io, "127.0.0.1", 1);
  store_->redis = std::make_shared<chirp::network::RedisClient>("127.0.0.1", fake.port());

  auto sender = std::make_shared<MockSession>();
  chirp::chat::SendMessageRequest req;
  req.set_sender_id("alice");
  req.set_receiver_id("ghost");  // not logged in anywhere locally
  req.set_channel_type(chirp::chat::PRIVATE);
  req.set_content("store me");

  HandleSendMessage(req, sender, state_, store_, router, push_, nullptr, 5);

  ASSERT_EQ(sender->sent.size(), 1u);  // OK response only
  Packet pkt;
  ASSERT_TRUE(DecodeFramed(sender->sent[0], &pkt));
  EXPECT_EQ(pkt.msg_id(), chirp::gateway::SEND_MESSAGE_RESP);
}

TEST_F(DistributedInternalsTest, HandleGetHistoryFiltersBadEntries) {
  chirp::chat::ChatMessage good;
  good.set_message_id("g1");
  good.set_content("valid");

  chirp_test::FakeRedisServer fake([&](const std::vector<std::string>& args) {
    if (!args.empty() && args[0] == "LRANGE") {
      // Fill constructor: the literal "\xff\xff" is only 3 bytes (NUL
      // included), so string(ptr, 4) would read one byte out of bounds —
      // an ASLR-dependent segfault that CI hit in Release builds.
      return chirp_test::Array({good.SerializeAsString(), std::string(4, '\xff')});
    }
    return chirp_test::Simple("OK");
  });
  store_->redis = std::make_shared<chirp::network::RedisClient>("127.0.0.1", fake.port());

  auto session = std::make_shared<MockSession>();
  chirp::chat::GetHistoryRequest req;
  req.set_channel_type(chirp::chat::TEAM);
  req.set_channel_id("c1");
  req.set_user_id("alice");
  req.set_limit(10);
  HandleGetHistory(req, session, store_, /*supports_gzip=*/false, 2, "alice");

  Packet pkt;
  ASSERT_TRUE(DecodeFramed(session->sent[0], &pkt));
  EXPECT_EQ(pkt.msg_id(), chirp::gateway::GET_HISTORY_RESP);
  chirp::chat::GetHistoryResponse resp;
  ASSERT_TRUE(resp.ParseFromString(pkt.body()));
  EXPECT_EQ(resp.messages_size(), 1);  // invalid entry dropped
  EXPECT_EQ(resp.messages(0).content(), "valid");
}

TEST_F(DistributedInternalsTest, HandleGetHistoryGzipForCapableSession) {
  // Message compression (game_chat_features P2): sessions that advertise
  // the capability receive the gzip form.
  chirp::chat::ChatMessage good;
  good.set_message_id("g1");
  good.set_content("valid");

  chirp_test::FakeRedisServer fake([&](const std::vector<std::string>& args) {
    if (!args.empty() && args[0] == "LRANGE") {
      return chirp_test::Array({good.SerializeAsString()});
    }
    return chirp_test::Simple("OK");
  });
  store_->redis = std::make_shared<chirp::network::RedisClient>("127.0.0.1", fake.port());

  auto session = std::make_shared<MockSession>();
  state_->SetGzipCapable(session.get(), true);
  chirp::chat::GetHistoryRequest req;
  req.set_channel_type(chirp::chat::TEAM);
  req.set_channel_id("c1");
  req.set_user_id("alice");
  req.set_limit(10);
  HandleGetHistory(req, session, store_, /*supports_gzip=*/true, 2, "alice");

  Packet pkt;
  ASSERT_TRUE(DecodeFramed(session->sent[0], &pkt));
  chirp::chat::GetHistoryResponse resp;
  ASSERT_TRUE(resp.ParseFromString(pkt.body()));
  EXPECT_EQ(resp.messages_size(), 0);
  ASSERT_FALSE(resp.messages_gzip().empty());
  std::string raw;
  ASSERT_TRUE(chirp::common::GzipDecompress(resp.messages_gzip(), &raw));
  chirp::chat::GetHistoryResponse inflated;
  ASSERT_TRUE(inflated.ParseFromString(raw));
  ASSERT_EQ(inflated.messages_size(), 1);
  EXPECT_EQ(inflated.messages(0).content(), "valid");

  // Re-login clears the declaration (pointer reuse does not inherit the
  // old capability), so plaintext form resumes afterward.
  state_->SetGzipCapable(session.get(), false);
  EXPECT_FALSE(state_->IsGzipCapable(session.get()));
}

TEST_F(DistributedInternalsTest, HandleGetHistoryWithoutRedisSucceeds) {
  auto session = std::make_shared<MockSession>();
  chirp::chat::GetHistoryRequest req;
  req.set_channel_type(chirp::chat::TEAM);
  req.set_channel_id("c1");
  req.set_user_id("alice");
  req.set_limit(10);

  HandleGetHistory(req, session, store_, /*supports_gzip=*/false, /*seq=*/7, "alice");

  Packet pkt;
  ASSERT_TRUE(DecodeFramed(session->sent[0], &pkt));
  EXPECT_EQ(pkt.msg_id(), chirp::gateway::GET_HISTORY_RESP);
  chirp::chat::GetHistoryResponse resp;
  ASSERT_TRUE(resp.ParseFromString(pkt.body()));
  EXPECT_EQ(resp.code(), chirp::common::OK);
  EXPECT_EQ(resp.messages_size(), 0);
  EXPECT_FALSE(resp.has_more());
}

TEST_F(DistributedInternalsTest, HandleGetHistoryRejectsUnbackedIdentityAndClampsPage) {
  // Audit follow-up: the same gate as the basic/enhanced builds. Three
  // identities never see a page, and an oversized limit is clamped.
  auto session = std::make_shared<MockSession>();
  chirp::chat::GetHistoryRequest req;
  req.set_channel_type(chirp::chat::TEAM);
  req.set_channel_id("c1");
  req.set_user_id("alice");

  const std::string unauthenticated[] = {"", "mallory"};
  for (const std::string& who : unauthenticated) {
    req.set_limit(10);
    session->sent.clear();
    HandleGetHistory(req, session, store_, /*supports_gzip=*/false, /*seq=*/3, who);
    ASSERT_EQ(session->sent.size(), 1u);
    Packet pkt;
    ASSERT_TRUE(DecodeFramed(session->sent[0], &pkt));
    chirp::chat::GetHistoryResponse resp;
    ASSERT_TRUE(resp.ParseFromString(pkt.body()));
    EXPECT_EQ(resp.code(), chirp::common::AUTH_FAILED);
    EXPECT_EQ(resp.messages_size(), 0);
  }

  // INT32_MAX must not fan out into an unbounded LRANGE.
  chirp::chat::ChatMessage good;
  good.set_message_id("g1");
  good.set_content("valid");
  int32_t seen_limit = 0;
  chirp_test::FakeRedisServer fake([&](const std::vector<std::string>& args) {
    if (!args.empty() && args[0] == "LRANGE") {
      seen_limit = -std::stoi(args[2]);
      return chirp_test::Array({good.SerializeAsString()});
    }
    return chirp_test::Simple("OK");
  });
  store_->redis = std::make_shared<chirp::network::RedisClient>("127.0.0.1", fake.port());

  for (const int32_t limit : {0, -5, std::numeric_limits<int32_t>::max()}) {
    req.set_limit(limit);
    session->sent.clear();
    HandleGetHistory(req, session, store_, /*supports_gzip=*/false, /*seq=*/4, "alice");
    ASSERT_EQ(session->sent.size(), 1u);
    Packet pkt;
    ASSERT_TRUE(DecodeFramed(session->sent[0], &pkt));
    chirp::chat::GetHistoryResponse resp;
    ASSERT_TRUE(resp.ParseFromString(pkt.body()));
    EXPECT_EQ(resp.code(), chirp::common::OK);
    EXPECT_EQ(resp.messages_size(), 1);
    EXPECT_EQ(resp.messages(0).content(), "valid");
  }
  EXPECT_EQ(seen_limit, 200);  // LRANGE saw the clamped window, not INT32_MAX
}

TEST_F(DistributedInternalsTest, HistoryNamespaceIgnoresReportedChannelType) {
  // Audit 2026-11-12: history here is keyed by channel id alone, so the minted
  // pair "alice|bob" is private storage whatever channel_type a request claims.
  // Membership follows the id's shape, and a non-private send may not plant
  // data into that namespace.
  chirp_test::InMemoryRedis redis;
  chirp_test::FakeRedisServer fake([&](const std::vector<std::string>& args) {
    return redis.Handle(args);
  });
  auto client = std::make_shared<chirp::network::RedisClient>("127.0.0.1", fake.port());
  store_->redis = client;

  asio::io_context io;
  auto router = std::make_shared<chirp::network::MessageRouter>(io, "127.0.0.1", 1);
  auto alice = std::make_shared<MockSession>();

  chirp::chat::SendMessageRequest priv;
  priv.set_sender_id("alice");
  priv.set_receiver_id("bob");
  priv.set_channel_type(chirp::chat::PRIVATE);
  priv.set_content("between alice and bob");
  HandleSendMessage(priv, alice, state_, store_, router, push_, nullptr, /*seq=*/1);
  ASSERT_EQ(client->LRange(store_->HistoryKey("alice|bob"), 0, -1).size(), 1u);

  // A third party reporting a group type over the private pair: refused before
  // the store is read.
  auto mallory = std::make_shared<MockSession>();
  chirp::chat::GetHistoryRequest req;
  req.set_user_id("carol");
  req.set_channel_type(chirp::chat::TEAM);
  req.set_channel_id("alice|bob");
  req.set_limit(10);
  HandleGetHistory(req, mallory, store_, /*supports_gzip=*/false, /*seq=*/2, "carol");
  ASSERT_EQ(mallory->sent.size(), 1u);
  Packet denied;
  ASSERT_TRUE(DecodeFramed(mallory->sent[0], &denied));
  ASSERT_EQ(denied.msg_id(), chirp::gateway::GET_HISTORY_RESP);
  chirp::chat::GetHistoryResponse denied_resp;
  ASSERT_TRUE(denied_resp.ParseFromString(denied.body()));
  EXPECT_EQ(denied_resp.code(), chirp::common::AUTH_FAILED);
  EXPECT_EQ(denied_resp.messages_size(), 0);

  // A real participant is admitted by the id's shape, wrong type report or not.
  req.set_user_id("alice");
  HandleGetHistory(req, mallory, store_, /*supports_gzip=*/false, /*seq=*/3, "alice");
  ASSERT_EQ(mallory->sent.size(), 2u);
  Packet allowed;
  ASSERT_TRUE(DecodeFramed(mallory->sent[1], &allowed));
  chirp::chat::GetHistoryResponse allowed_resp;
  ASSERT_TRUE(allowed_resp.ParseFromString(allowed.body()));
  EXPECT_EQ(allowed_resp.code(), chirp::common::OK);
  ASSERT_EQ(allowed_resp.messages_size(), 1);
  EXPECT_EQ(allowed_resp.messages(0).content(), "between alice and bob");

  // Send side: a group-typed send may not plant into the private namespace.
  auto carol = std::make_shared<MockSession>();
  chirp::chat::SendMessageRequest plant;
  plant.set_sender_id("carol");
  plant.set_channel_type(chirp::chat::TEAM);
  plant.set_channel_id("alice|bob");
  plant.set_content("planted");
  HandleSendMessage(plant, carol, state_, store_, router, push_, nullptr, /*seq=*/4);
  ASSERT_EQ(carol->sent.size(), 1u);
  Packet plant_resp;
  ASSERT_TRUE(DecodeFramed(carol->sent[0], &plant_resp));
  ASSERT_EQ(plant_resp.msg_id(), chirp::gateway::SEND_MESSAGE_RESP);
  chirp::chat::SendMessageResponse plant_code;
  ASSERT_TRUE(plant_code.ParseFromString(plant_resp.body()));
  EXPECT_EQ(plant_code.code(), chirp::common::INVALID_PARAM);
  // The private conversation is untouched.
  ASSERT_EQ(client->LRange(store_->HistoryKey("alice|bob"), 0, -1).size(), 1u);
}

// ---------------------------------------------------------------------------
// Batch 21: the never-driven arms of the same seam — the delivery-ack requeue
// / late-ack store callbacks, the ack-capable login and tracked local
// delivery, the token-verifier login rejection, the cross-instance
// subscription callback, and the ack-tracked offline refill.
// ---------------------------------------------------------------------------

// A no-op ack callback pair: these tests exercise the bookkeeping paths, not
// the timeout requeue (that is the manager's own suite).
struct NoopAckCallbacks {
  static void Requeue(const std::string&, const std::string&, const std::string&) {}
  static void LateAck(const std::string&, const std::string&, const std::string&) {}
};

// DeliveryAckManager has a deleted copy ctor, so tests build it in place via
// unique_ptr instead of a make-helper that would need to move it.
std::unique_ptr<chirp::chat::DeliveryAckManager> MakeAckManager(asio::io_context& io) {
  chirp::chat::DeliveryAckManager::Config cfg;
  cfg.timeout_ms = 10000;
  return std::unique_ptr<chirp::chat::DeliveryAckManager>(
      new chirp::chat::DeliveryAckManager(
          io, cfg, NoopAckCallbacks::Requeue, NoopAckCallbacks::LateAck));
}

TEST_F(DistributedInternalsTest, OfflineBytesAndLateAckRemoveRoundTrip) {
  chirp_test::InMemoryRedis redis;
  chirp_test::FakeRedisServer fake([&](const std::vector<std::string>& args) {
    return redis.Handle(args);
  });
  auto client = std::make_shared<chirp::network::RedisClient>("127.0.0.1", fake.port());
  store_->redis = client;
  store_->offline_ttl_seconds = 60;

  // Liveness probe (batch 10 lesson): the assertions below only mean
  // anything if the client really talks to the fake server.
  ASSERT_TRUE(client->RPush("probe:ack", "v1"));
  ASSERT_TRUE(client->Del("probe:ack"));

  // Requeue path: the exact tracked bytes land in the offline queue.
  store_->AddOfflineBytes("bob", chirp::chat::kDefaultOfflineSlot, "tracked-bytes");
  ASSERT_EQ(client->LRange(store_->OfflineKey("bob", chirp::chat::kDefaultOfflineSlot), 0, -1),
            (std::vector<std::string>{"tracked-bytes"}));

  // Late-ack cleanup removes the queued copy byte for byte...
  EXPECT_TRUE(store_->RemoveOffline("bob", chirp::chat::kDefaultOfflineSlot, "tracked-bytes"));
  EXPECT_TRUE(client->LRange(store_->OfflineKey("bob", chirp::chat::kDefaultOfflineSlot), 0, -1).empty());
  // ...and a mismatched cleanup is a clean miss (nothing removed).
  store_->AddOfflineBytes("bob", chirp::chat::kDefaultOfflineSlot, "tracked-bytes");
  EXPECT_FALSE(store_->RemoveOffline("bob", chirp::chat::kDefaultOfflineSlot, "other-bytes"));
  ASSERT_EQ(client->LRange(store_->OfflineKey("bob", chirp::chat::kDefaultOfflineSlot), 0, -1).size(), 1u);

  // Guard arms: no redis / empty receiver -> false without touching redis.
  store_->redis = nullptr;
  EXPECT_FALSE(store_->RemoveOffline("bob", chirp::chat::kDefaultOfflineSlot, "tracked-bytes"));
  store_->redis = client;
  EXPECT_FALSE(store_->RemoveOffline("", chirp::chat::kDefaultOfflineSlot, "tracked-bytes"));
}

TEST_F(DistributedInternalsTest, HasMessageMissScansFullHistory) {
  chirp_test::InMemoryRedis redis;
  chirp_test::FakeRedisServer fake([&](const std::vector<std::string>& args) {
    return redis.Handle(args);
  });
  store_->redis = std::make_shared<chirp::network::RedisClient>("127.0.0.1", fake.port());

  chirp::chat::ChatMessage m;
  m.set_message_id("m-live");
  m.set_content("in history");
  store_->AddToHistory("alice|bob", m.SerializeAsString());

  // Hit first: the scan really reads the stored entry.
  ASSERT_TRUE(store_->HasMessage("alice|bob", "m-live"));
  // Miss: the scan walks the whole list and falls out to the final false.
  EXPECT_FALSE(store_->HasMessage("alice|bob", "m-missing"));
  // Guard arm: an empty message_id short-circuits.
  EXPECT_FALSE(store_->HasMessage("alice|bob", ""));
}

TEST_F(DistributedInternalsTest, AckCapableLoginAndLocalDeliveryTracksAck) {
  asio::io_context io;
  auto router = std::make_shared<chirp::network::MessageRouter>(io, "127.0.0.1", 1);
  auto acks = MakeAckManager(io);
  acks->Start();

  auto bob = std::make_shared<MockSession>();
  chirp::auth::LoginRequest lreq;
  lreq.set_token("bob");
  lreq.set_supports_message_ack(true);
  HandleLogin(lreq, bob, state_, store_, router, &verifier_, acks.get(), 1);

  // The capability bit landed for the declaring session.
  EXPECT_TRUE(acks->IsCapable(bob.get()));

  auto alice = std::make_shared<MockSession>();
  chirp::chat::SendMessageRequest req;
  req.set_sender_id("alice");
  req.set_receiver_id("bob");
  req.set_channel_type(chirp::chat::PRIVATE);
  req.set_content("tracked hello");
  HandleSendMessage(req, alice, state_, store_, router, push_, acks.get(), 2);

  // Local delivery to a capable receiver is held pending MESSAGE_ACK.
  ASSERT_EQ(bob->sent.size(), 2u);  // [0] = LOGIN_RESP, [1] = notify
  Packet notify;
  ASSERT_TRUE(DecodeFramed(bob->sent[1], &notify));
  EXPECT_EQ(notify.msg_id(), chirp::gateway::CHAT_MESSAGE_NOTIFY);
  chirp::chat::ChatMessage got;
  ASSERT_TRUE(got.ParseFromString(notify.body()));
  EXPECT_EQ(got.content(), "tracked hello");
  EXPECT_EQ(acks->pending_count(), 1u);

  // The pending delivery acks out (by delivery subject) and the bookkeeping
  // drains.
  EXPECT_TRUE(acks->Acknowledge(got.message_id(), got.delivery_id()));
  EXPECT_EQ(acks->pending_count(), 0u);

  acks->Stop();
}

TEST_F(DistributedInternalsTest, TokenVerifierLoginArms) {
  asio::io_context io;
  auto router = std::make_shared<chirp::network::MessageRouter>(io, "127.0.0.1", 1);
  chirp::common::LoginTokenVerifier verifier("jwt-s3cret");

  // Bad token: the verifier rejects it, the login is denied without binding.
  auto bad = std::make_shared<MockSession>();
  chirp::auth::LoginRequest req;
  req.set_token("not-a-jwt");
  HandleLogin(req, bad, state_, store_, router, &verifier, nullptr, 3);

  Packet pkt;
  ASSERT_TRUE(DecodeFramed(bad->sent[0], &pkt));
  EXPECT_EQ(pkt.msg_id(), chirp::gateway::LOGIN_RESP);
  EXPECT_EQ(pkt.sequence(), 3);
  chirp::auth::LoginResponse deny;
  ASSERT_TRUE(deny.ParseFromString(pkt.body()));
  EXPECT_EQ(deny.code(), chirp::common::AUTH_FAILED);
  EXPECT_TRUE(deny.session_id().empty());
  EXPECT_EQ(bad->sent.size(), 1u);  // denied logins get no offline refill

  // Valid HS256 JWT (sub = the identity) signs in.
  const int64_t now_s = std::chrono::duration_cast<std::chrono::seconds>(
                            std::chrono::system_clock::now().time_since_epoch())
                            .count();
  auto good = std::make_shared<MockSession>();
  chirp::auth::LoginRequest ok_req;
  ok_req.set_token(chirp::common::JwtSignHS256("user_1", now_s - 10, "jwt-s3cret", now_s + 600));
  HandleLogin(ok_req, good, state_, store_, router, &verifier, nullptr, 4);

  ASSERT_TRUE(DecodeFramed(good->sent[0], &pkt));
  chirp::auth::LoginResponse ok_resp;
  ASSERT_TRUE(ok_resp.ParseFromString(pkt.body()));
  EXPECT_EQ(ok_resp.code(), chirp::common::OK);
  EXPECT_EQ(ok_resp.user_id(), "user_1");
  EXPECT_TRUE(state_->IsUserLocal("user_1"));
}

TEST_F(DistributedInternalsTest, CrossInstanceDeliveryTracksAndNotifies) {
  chirp_test::InMemoryRedis redis;
  chirp_test::FakeRedisServer fake([&](const std::vector<std::string>& args) {
    return redis.Handle(args);
  });
  asio::io_context io;
  auto router = std::make_shared<chirp::network::MessageRouter>(io, "127.0.0.1", fake.port());
  ASSERT_TRUE(router->Start());
  auto acks = MakeAckManager(io);

  auto bob = std::make_shared<MockSession>();
  chirp::auth::LoginRequest lreq;
  lreq.set_token("bob");
  lreq.set_supports_message_ack(true);
  HandleLogin(lreq, bob, state_, store_, router, &verifier_, acks.get(), 1);

  chirp::chat::ChatMessage msg;
  msg.set_message_id("m-cross");
  msg.set_sender_id("dave");
  msg.set_receiver_id("bob");
  msg.set_channel_type(chirp::chat::PRIVATE);
  msg.set_channel_id("bob|dave");
  msg.set_content("live from another instance");

  const std::string channel = chirp::network::RouterChannels::UserChat("bob");
  auto notify_count = [&] {
    size_t n = 0;
    for (const auto& framed : bob->sent) {
      Packet p;
      if (DecodeFramed(framed, &p) && p.msg_id() == chirp::gateway::CHAT_MESSAGE_NOTIFY) {
        n++;
      }
    }
    return n;
  };
  // Pump until the subscription callback has run: pushes that race the
  // subscriber connection are lost, so retry (enhanced cross-instance test
  // pattern); io has no resident work — poll drains what the subscriber
  // thread posts, restart un-stops the context.
  for (int i = 0; i < 100 && notify_count() < 1u; ++i) {
    fake.Publish(channel, msg.SerializeAsString());
    for (int j = 0; j < 10; ++j) {
      io.poll();
      io.restart();
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
  }

  ASSERT_EQ(notify_count(), 1u);
  Packet notify;
  ASSERT_TRUE(DecodeFramed(bob->sent[1], &notify));  // [0] = LOGIN_RESP
  chirp::chat::ChatMessage got;
  ASSERT_TRUE(got.ParseFromString(notify.body()));
  EXPECT_EQ(got.content(), "live from another instance");
  // Cross-instance deliveries are tracked like local ones (this instance owns
  // the receiving session, so the ack comes back here).
  EXPECT_EQ(acks->pending_count(), 1u);
  EXPECT_TRUE(acks->Acknowledge("m-cross", ""));

  router->Stop();
}

TEST_F(DistributedInternalsTest, OfflineRefillTracksCapableSession) {
  chirp_test::InMemoryRedis redis;
  chirp_test::FakeRedisServer fake([&](const std::vector<std::string>& args) {
    return redis.Handle(args);
  });
  auto client = std::make_shared<chirp::network::RedisClient>("127.0.0.1", fake.port());
  store_->redis = client;
  state_->instance_id = "inst";

  chirp::chat::ChatMessage queued;
  queued.set_message_id("m-refill");
  queued.set_sender_id("carol");
  queued.set_receiver_id("alice");
  queued.set_channel_type(chirp::chat::PRIVATE);
  queued.set_channel_id("alice|carol");
  queued.set_content("refill me");
  store_->AddOffline("alice", chirp::chat::kDefaultOfflineSlot, queued.SerializeAsString());
  // Liveness: the refill only proves the tracking arm if the queue really
  // holds the bytes in Redis.
  ASSERT_EQ(client->LRange(store_->OfflineKey("alice", chirp::chat::kDefaultOfflineSlot), 0, -1).size(), 1u);

  asio::io_context io;
  auto router = std::make_shared<chirp::network::MessageRouter>(io, "127.0.0.1", 1);
  auto acks = MakeAckManager(io);

  auto alice = std::make_shared<MockSession>();
  chirp::auth::LoginRequest lreq;
  lreq.set_token("alice");
  lreq.set_supports_message_ack(true);
  HandleLogin(lreq, alice, state_, store_, router, &verifier_, acks.get(), 1);

  // [0] = LOGIN_RESP, [1] = refill notify: refills are tracked like live
  // deliveries so a late ack can remove the queued copy cleanly.
  ASSERT_EQ(alice->sent.size(), 2u);
  Packet notify;
  ASSERT_TRUE(DecodeFramed(alice->sent[1], &notify));
  EXPECT_EQ(notify.msg_id(), chirp::gateway::CHAT_MESSAGE_NOTIFY);
  chirp::chat::ChatMessage got;
  ASSERT_TRUE(got.ParseFromString(notify.body()));
  EXPECT_EQ(got.content(), "refill me");
  EXPECT_EQ(acks->pending_count(), 1u);
  EXPECT_TRUE(acks->Acknowledge("m-refill", ""));
  EXPECT_TRUE(store_->PopOffline("alice", chirp::chat::kDefaultOfflineSlot).empty());  // queue consumed
}

// Full round trip against the real distributed chat main(): a TCP client
// logs in, exchanges messages, pulls history, logs out, then SIGTERM stops
// the service. This drives the dispatch lambdas inside main().
//
// Picking a free port with a bind+close probe leaves a small window in which
// the kernel can hand the same port to another process. A lost bind race now
// makes the service exit gracefully (rc == 1), so the test retries on a
// fresh port instead of failing.
TEST(DistributedMainTest, EndToEndClientSession) {
  constexpr int kMaxBindAttempts = 5;
  for (int attempt = 0; attempt < kMaxBindAttempts; ++attempt) {
    // Pick two free ports up front (bind+close), then hand them to the
    // service. They must be probed independently: the kernel hands out
    // ephemeral ports sequentially, so port+1 is exactly what the next
    // outgoing connection (e.g. the dead-Redis reconnect loop) grabs.
    uint16_t port = 0;
    uint16_t ws_port = 0;
    {
      asio::io_context probe_io;
      asio::ip::tcp::acceptor probe(
          probe_io, asio::ip::tcp::endpoint(asio::ip::tcp::v4(), 0));
      port = static_cast<uint16_t>(probe.local_endpoint().port());
      asio::ip::tcp::acceptor ws_probe(
          probe_io, asio::ip::tcp::endpoint(asio::ip::tcp::v4(), 0));
      ws_port = static_cast<uint16_t>(ws_probe.local_endpoint().port());
    }

    const std::string port_str = std::to_string(port);
    const std::string ws_port_str = std::to_string(ws_port);
    std::vector<std::string> args = {
        "chat", "--port", port_str, "--ws_port", ws_port_str,
        "--redis_host", "127.0.0.1", "--redis_port", "1",
        "--instance_id", "e2e-instance"};
    std::vector<std::unique_ptr<char[]>> holds;
    std::vector<char*> argv;
    for (auto& a : args) {
      auto buf = std::make_unique<char[]>(a.size() + 1);
      std::memcpy(buf.get(), a.c_str(), a.size() + 1);
      argv.push_back(buf.get());
      holds.push_back(std::move(buf));
    }

    std::atomic<int> rc{12345};
    std::thread runner([&] {
      rc = chirp_chat_distributed_main(static_cast<int>(argv.size()), argv.data());
    });

    // The service io runs on the runner thread; the client uses its own io.
    asio::io_context client_io;
    chirp::network::TcpClient client(client_io);
    std::vector<Packet> received;
    std::mutex rx_mu;
    client.SetCallbacks(
        [&](std::shared_ptr<chirp::network::Session>, std::string&& payload) {
          Packet pkt;
          if (pkt.ParseFromArray(payload.data(), static_cast<int>(payload.size()))) {
            std::lock_guard<std::mutex> lock(rx_mu);
            received.push_back(pkt);
          }
        },
        [](std::shared_ptr<chirp::network::Session>) {});

    bool connected = false;
    bool service_exited = false;
    for (int i = 0; i < 300 && !connected; ++i) {
      connected = client.Connect("127.0.0.1", port);
      if (!connected) {
        if (rc.load() != 12345) {
          // The service exited before accepting: a lost bind race.
          service_exited = true;
          break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
      }
    }
    if (service_exited) {
      runner.join();
      ASSERT_LT(attempt, kMaxBindAttempts - 1) << "service kept losing the port race";
      continue;
    }
    EXPECT_TRUE(connected);

    auto SendAndWait = [&](chirp::gateway::MsgID id, int64_t seq,
                           const google::protobuf::Message& body, int expect) {
      Packet pkt;
      pkt.set_msg_id(id);
      pkt.set_sequence(seq);
      pkt.set_body(body.SerializeAsString());
      std::string framed(4 + pkt.ByteSizeLong(), '\0');
      const uint32_t len = static_cast<uint32_t>(pkt.ByteSizeLong());
      framed[0] = static_cast<char>((len >> 24) & 0xFF);
      framed[1] = static_cast<char>((len >> 16) & 0xFF);
      framed[2] = static_cast<char>((len >> 8) & 0xFF);
      framed[3] = static_cast<char>(len & 0xFF);
      pkt.SerializeToArray(framed.data() + 4, static_cast<int>(len));
      client.GetSession()->Send(framed);
      for (int i = 0; i < 400; i++) {
        client_io.poll();
        client_io.restart();
        {
          std::lock_guard<std::mutex> lock(rx_mu);
          if (static_cast<int>(received.size()) >= expect) return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
      }
      return false;
    };

    chirp::auth::LoginRequest login;
    login.set_token("e2e-user");
    EXPECT_TRUE(SendAndWait(chirp::gateway::LOGIN_REQ, 1, login, 1));

    chirp::chat::SendMessageRequest send;
    send.set_sender_id("e2e-user");
    send.set_receiver_id("other");
    send.set_channel_type(chirp::chat::PRIVATE);
    send.set_content("hello");
    EXPECT_TRUE(SendAndWait(chirp::gateway::SEND_MESSAGE_REQ, 2, send, 2));

    chirp::chat::GetHistoryRequest hist;
    hist.set_channel_id("e2e-user|other");
    hist.set_limit(10);
    EXPECT_TRUE(SendAndWait(chirp::gateway::GET_HISTORY_REQ, 3, hist, 3));

    chirp::auth::LogoutRequest logout;
    logout.set_user_id("e2e-user");
    EXPECT_TRUE(SendAndWait(chirp::gateway::LOGOUT_REQ, 4, logout, 4));

    {
      std::lock_guard<std::mutex> lock(rx_mu);
      ASSERT_EQ(received.size(), 4u);
      EXPECT_EQ(received[0].msg_id(), chirp::gateway::LOGIN_RESP);
      EXPECT_EQ(received[1].msg_id(), chirp::gateway::SEND_MESSAGE_RESP);
      EXPECT_EQ(received[2].msg_id(), chirp::gateway::GET_HISTORY_RESP);
      EXPECT_EQ(received[3].msg_id(), chirp::gateway::LOGOUT_RESP);
    }
    client.Disconnect();

    raise(SIGTERM);
    for (int i = 0; i < 500 && rc.load() == 12345; ++i) {
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    EXPECT_NE(rc.load(), 12345);
    EXPECT_EQ(rc.load(), 0);
    runner.join();
    return;
  }
}

// A bind loss (port already taken) must make the service exit gracefully
// with a non-zero code instead of letting the system_error abort the whole
// process.
TEST(DistributedMainTest, BindFailureExitsGracefully) {
  // Hold both target ports for the entire call.
  asio::io_context probe_io;
  asio::ip::tcp::acceptor probe(
      probe_io, asio::ip::tcp::endpoint(asio::ip::tcp::v4(), 0));
  const uint16_t port = probe.local_endpoint().port();

  std::vector<std::string> args = {
      "chat", "--port", std::to_string(port), "--ws_port", std::to_string(port + 1),
      "--redis_host", "127.0.0.1", "--redis_port", "1",
      "--instance_id", "bind-fail-instance"};
  std::vector<std::unique_ptr<char[]>> holds;
  std::vector<char*> argv;
  for (auto& a : args) {
    auto buf = std::make_unique<char[]>(a.size() + 1);
    std::memcpy(buf.get(), a.c_str(), a.size() + 1);
    argv.push_back(buf.get());
    holds.push_back(std::move(buf));
  }

  std::atomic<int> rc{12345};
  std::thread runner([&] {
    rc = chirp_chat_distributed_main(static_cast<int>(argv.size()), argv.data());
  });
  for (int i = 0; i < 500 && rc.load() == 12345; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  EXPECT_EQ(rc.load(), 1);
  runner.join();
}

TEST_F(ReadReceiptManagerTest, GetUnreadCountWithCursorsSumsChannels) {
  mgr_.MarkRead("alice", "c1", chirp::chat::PRIVATE, "m1", 1000);
  mgr_.MarkRead("alice", "c2", chirp::chat::TEAM, "m2", 2000);
  // Cursor entries exist for both channels; the sum runs over them.
  EXPECT_EQ(mgr_.GetUnreadCount("alice"), 0);
  EXPECT_EQ(mgr_.GetUnreadCount("nobody"), 0);
}

TEST_F(ReactionManagerTest, GetReactionsForMessagesSortsDifferentCounts) {
  // Two emojis with different counts on the same message exercise the
  // descending-order comparator in the bulk path.
  for (int i = 0; i < 3; ++i) {
    EXPECT_TRUE(mgr_.AddReaction("m1", "u" + std::to_string(i), ":fire:", nullptr));
  }
  EXPECT_TRUE(mgr_.AddReaction("m1", "u0", ":tada:", nullptr));

  auto result = mgr_.GetReactionsForMessages({"m1"});
  ASSERT_EQ(result["m1"].size(), 2u);
  EXPECT_EQ(result["m1"][0].emoji(), ":fire:");
  EXPECT_EQ(result["m1"][0].count(), 3);
  EXPECT_EQ(result["m1"][1].emoji(), ":tada:");
  EXPECT_EQ(result["m1"][1].count(), 1);
}


// ---------------------------------------------------------------------------
// Batch D: parse-fail + empty-handler arms for the six late dispatch cases
// ---------------------------------------------------------------------------

TEST_F(DispatchTest, GarbageBodiesSkipAllLateHandlers) {
  // Each of these six cases uses `handlers.on_X && req.Parse...`; the parse-
  // fail arm needs a non-empty invalid body while the handler is non-null.
  DistributedDispatchHandlers handlers;
  int calls = 0;
  handlers.on_message_ack = [&](auto&&, auto&&, auto&&) { ++calls; };
  handlers.on_set_channel_mute = [&](auto&&, auto&&, auto&&) { ++calls; };
  handlers.on_get_channel_mutes = [&](auto&&, auto&&, auto&&) { ++calls; };
  handlers.on_block_message_sender = [&](auto&&, auto&&, auto&&) { ++calls; };
  handlers.on_unblock_message_sender = [&](auto&&, auto&&, auto&&) { ++calls; };
  handlers.on_get_blocked_senders = [&](auto&&, auto&&, auto&&) { ++calls; };

  const std::string junk("\xff\xff\xff\xff", 4);
  DispatchDistributedPacket(session_, MakePacket(chirp::gateway::MESSAGE_ACK, 1, junk), handlers);
  DispatchDistributedPacket(session_, MakePacket(chirp::gateway::SET_CHANNEL_MUTE_REQ, 2, junk), handlers);
  DispatchDistributedPacket(session_, MakePacket(chirp::gateway::GET_CHANNEL_MUTES_REQ, 3, junk), handlers);
  DispatchDistributedPacket(session_, MakePacket(chirp::gateway::BLOCK_MESSAGE_SENDER_REQ, 4, junk), handlers);
  DispatchDistributedPacket(session_, MakePacket(chirp::gateway::UNBLOCK_MESSAGE_SENDER_REQ, 5, junk), handlers);
  DispatchDistributedPacket(session_, MakePacket(chirp::gateway::GET_BLOCKED_SENDERS_REQ, 6, junk), handlers);
  EXPECT_EQ(calls, 0);
}

TEST_F(DispatchTest, EmptyHandlersSkipLateParseGate) {
  // Same six cases with a null handler: the short-circuit never parses.
  DistributedDispatchHandlers handlers;
  const std::string junk("\xff\xff\xff\xff", 4);
  DispatchDistributedPacket(session_, MakePacket(chirp::gateway::MESSAGE_ACK, 1, junk), handlers);
  DispatchDistributedPacket(session_, MakePacket(chirp::gateway::SET_CHANNEL_MUTE_REQ, 2, junk), handlers);
  DispatchDistributedPacket(session_, MakePacket(chirp::gateway::GET_CHANNEL_MUTES_REQ, 3, junk), handlers);
  DispatchDistributedPacket(session_, MakePacket(chirp::gateway::BLOCK_MESSAGE_SENDER_REQ, 4, junk), handlers);
  DispatchDistributedPacket(session_, MakePacket(chirp::gateway::UNBLOCK_MESSAGE_SENDER_REQ, 5, junk), handlers);
  DispatchDistributedPacket(session_, MakePacket(chirp::gateway::GET_BLOCKED_SENDERS_REQ, 6, junk), handlers);

  // A null handler is a full short-circuit: the junk body must never be
  // parsed into a response, so the session sees neither bytes nor a close.
  EXPECT_TRUE(session_->sent.empty());
  EXPECT_FALSE(session_->close_after_send);
  EXPECT_FALSE(session_->closed);

  // With handlers installed the same junk must be rejected before the
  // handler runs - the parse gate is what the null check mirrors.
  DistributedDispatchHandlers with_handler;
  int ack_calls = 0;
  with_handler.on_message_ack = [&](const std::shared_ptr<chirp::network::Session>&,
                                    const chirp::chat::MessageAck&, int64_t) { ++ack_calls; };
  DispatchDistributedPacket(
      session_, MakePacket(chirp::gateway::MESSAGE_ACK, 7, junk), with_handler);
  EXPECT_EQ(ack_calls, 0);
  EXPECT_TRUE(session_->sent.empty());
}

TEST_F(DistributedRuntimeTest, InstallSignalStopInvokesShutdownOnSigint) {
  // SIGTERM already covered; SIGINT is the other arm of the signal_set.
  asio::io_context io;
  std::promise<void> promise;
  auto fut = promise.get_future();
  InstallSignalStop(io, [&promise] { promise.set_value(); });
  ::raise(SIGINT);
  io.run();
  ASSERT_EQ(fut.wait_for(std::chrono::seconds(2)), std::future_status::ready);
}

TEST_F(ReactionManagerTest, AddReactionOmitsUserIdsWhenCrossingTen) {
  // AddReaction appends user_ids without clearing: reuse a fresh out each
  // call. size<=10 includes ids; the 11th skips the <=10 loop arm.
  MessageReaction small;
  for (int i = 0; i < 10; ++i) {
    small.Clear();
    ASSERT_TRUE(mgr_.AddReaction("m1", "u" + std::to_string(i), "👍", &small));
  }
  EXPECT_EQ(small.user_ids_size(), 10);
  EXPECT_EQ(small.count(), 10);

  MessageReaction big;
  ASSERT_TRUE(mgr_.AddReaction("m1", "u10", "👍", &big));
  EXPECT_EQ(big.count(), 11);
  EXPECT_EQ(big.user_ids_size(), 0);
}

TEST_F(ReactionManagerTest, GetReactionsForMessagesOmitsUserIdsWhenCrossingTen) {
  // Same >10 arm on the bulk path (line 267).
  for (int i = 0; i < 11; ++i) {
    ASSERT_TRUE(mgr_.AddReaction("m_bulk", "u" + std::to_string(i), "👍", nullptr));
  }
  auto result = mgr_.GetReactionsForMessages({"m_bulk"});
  ASSERT_EQ(result["m_bulk"].size(), 1u);
  EXPECT_EQ(result["m_bulk"][0].count(), 11);
  EXPECT_EQ(result["m_bulk"][0].user_ids_size(), 0);
}

// ---------------------------------------------------------------------------
// Batch 23: the remaining main_distributed arms driven process-level. This
// run deliberately omits --instance_id (random-id default arm) and points
// --notification_host at a refused port (the wire-up block), then walks the
// ack lifecycle end to end: unacked delivery -> timeout requeue (the
// AddOfflineBytes callback installed in main) -> late MESSAGE_ACK while
// still connected (on_late_ack / RemoveOffline + the acked log) -> reconnect
// sees no refill. The ack guard arms (empty id / unauthenticated / foreign
// user id) ride along, and both disconnects happen without LOGOUT so the
// tcp_disconnect lambda takes its logged path.
// ---------------------------------------------------------------------------
TEST(DistributedMainTest, AckTimeoutLateAckGuardsAndDisconnectArms) {
  constexpr int kMaxBindAttempts = 5;
  for (int attempt = 0; attempt < kMaxBindAttempts; ++attempt) {
    // The distributed variant's offline queue lives only in Redis
    // (PopOffline has no in-memory backstop): the positive replay arm needs
    // a live Redis, so use the in-process fake (same as the internals suite).
    chirp_test::InMemoryRedis redis;
    chirp_test::FakeRedisServer fake([&](const std::vector<std::string>& args) {
      return redis.Handle(args);
    });
    const uint16_t port = FreeTcpPort();
    const uint16_t ws_port = FreeTcpPort();
    std::vector<std::string> args = {
        "chat", "--port", std::to_string(port), "--ws_port", std::to_string(ws_port),
        "--redis_host", "127.0.0.1", "--redis_port", std::to_string(fake.port()),
        "--notification_host", "127.0.0.1", "--notification_port", "1",
        "--ack_timeout_ms", "400"};
    std::vector<std::unique_ptr<char[]>> holds;
    std::vector<char*> argv;
    for (auto& a : args) {
      auto buf = std::make_unique<char[]>(a.size() + 1);
      std::memcpy(buf.get(), a.c_str(), a.size() + 1);
      argv.push_back(buf.get());
      holds.push_back(std::move(buf));
    }

    std::atomic<int> rc{12345};
    std::thread runner([&] {
      rc = chirp_chat_distributed_main(static_cast<int>(argv.size()), argv.data());
    });

    auto pump = [](asio::io_context& io) {
      io.poll();
      io.restart();
    };

    // alice: ack-capable receiver; bob: sender; charlie: never logs in.
    asio::io_context alice_io, bob_io, charlie_io;
    chirp::network::TcpClient alice(alice_io), bob(bob_io), charlie(charlie_io);
    auto make_rx = [](std::vector<Packet>& store, std::mutex& mu) {
      return [&store, &mu](std::shared_ptr<chirp::network::Session>, std::string&& payload) {
        Packet pkt;
        if (pkt.ParseFromArray(payload.data(), static_cast<int>(payload.size()))) {
          std::lock_guard<std::mutex> lock(mu);
          store.push_back(pkt);
        }
      };
    };
    std::vector<Packet> alice_rx, bob_rx, charlie_rx;
    std::mutex alice_mu, bob_mu, charlie_mu;
    alice.SetCallbacks(make_rx(alice_rx, alice_mu), {});
    bob.SetCallbacks(make_rx(bob_rx, bob_mu), {});
    charlie.SetCallbacks(make_rx(charlie_rx, charlie_mu), {});

    bool ok = false;
    for (int i = 0; i < 300 && !ok; ++i) {
      ok = alice.Connect("127.0.0.1", port) && bob.Connect("127.0.0.1", port) &&
           charlie.Connect("127.0.0.1", port);
      if (!ok) {
        if (rc.load() != 12345) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
      }
    }
    if (!ok) {
      runner.join();
      ASSERT_LT(attempt, kMaxBindAttempts - 1) << "service kept losing the port race";
      continue;
    }

    auto send_frame = [](chirp::network::TcpClient& c, chirp::gateway::MsgID id,
                         int64_t seq, const google::protobuf::Message& body) {
      Packet pkt;
      pkt.set_msg_id(id);
      pkt.set_sequence(seq);
      pkt.set_body(body.SerializeAsString());
      std::string framed(4 + pkt.ByteSizeLong(), '\0');
      const uint32_t len = static_cast<uint32_t>(pkt.ByteSizeLong());
      framed[0] = static_cast<char>((len >> 24) & 0xFF);
      framed[1] = static_cast<char>((len >> 16) & 0xFF);
      framed[2] = static_cast<char>((len >> 8) & 0xFF);
      framed[3] = static_cast<char>(len & 0xFF);
      pkt.SerializeToArray(framed.data() + 4, static_cast<int>(len));
      c.GetSession()->Send(framed);
    };
    auto count_of = [](std::vector<Packet>& store, std::mutex& mu,
                       chirp::gateway::MsgID id) {
      std::lock_guard<std::mutex> lock(mu);
      return static_cast<size_t>(std::count_if(store.begin(), store.end(),
                                               [id](const Packet& p) {
                                                 return p.msg_id() == id;
                                               }));
    };
    auto wait_for = [&](asio::io_context& io, const std::function<bool()>& pred,
                        int budget_ms) {
      const auto deadline = std::chrono::steady_clock::now() +
                            std::chrono::milliseconds(budget_ms);
      while (std::chrono::steady_clock::now() < deadline) {
        pump(io);
        if (pred()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
      }
      pump(io);
      return pred();
    };

    chirp::auth::LoginRequest alice_login;
    alice_login.set_token("alice");
    alice_login.set_supports_message_ack(true);
    send_frame(alice, chirp::gateway::LOGIN_REQ, 1, alice_login);
    ASSERT_TRUE(wait_for(alice_io, [&] { return count_of(alice_rx, alice_mu, chirp::gateway::LOGIN_RESP) >= 1; }, 4000));

    chirp::auth::LoginRequest bob_login;
    bob_login.set_token("bob");
    send_frame(bob, chirp::gateway::LOGIN_REQ, 1, bob_login);
    ASSERT_TRUE(wait_for(bob_io, [&] { return count_of(bob_rx, bob_mu, chirp::gateway::LOGIN_RESP) >= 1; }, 4000));

    // Tracked, unacked delivery.
    chirp::chat::SendMessageRequest send;
    send.set_sender_id("bob");
    send.set_receiver_id("alice");
    send.set_channel_type(chirp::chat::PRIVATE);
    send.set_content("ack me late");
    send_frame(bob, chirp::gateway::SEND_MESSAGE_REQ, 2, send);
    // Session::Send only posts to the strand: bob's frame reaches the wire
    // only when bob_io polls, so both io contexts must be pumped while
    // waiting.
    ASSERT_TRUE(wait_for(alice_io, [&] {
      pump(bob_io);
      return count_of(alice_rx, alice_mu, chirp::gateway::CHAT_MESSAGE_NOTIFY) >= 1;
    }, 4000));
    std::string msg_id;
    {
      std::lock_guard<std::mutex> lock(alice_mu);
      chirp::chat::ChatMessage msg;
      ASSERT_TRUE(msg.ParseFromString(alice_rx.back().body()));
      msg_id = msg.message_id();
      ASSERT_FALSE(msg_id.empty());
    }

    // Guard arms of on_message_ack: empty id (alice), foreign user id
    // (alice claims bob), unauthenticated session (charlie).
    chirp::chat::MessageAck empty_ack;
    send_frame(alice, chirp::gateway::MESSAGE_ACK, 2, empty_ack);
    chirp::chat::MessageAck foreign_ack;
    foreign_ack.set_message_id(msg_id);
    foreign_ack.set_user_id("bob");
    send_frame(alice, chirp::gateway::MESSAGE_ACK, 3, foreign_ack);
    chirp::chat::MessageAck anon_ack;
    anon_ack.set_message_id(msg_id);
    send_frame(charlie, chirp::gateway::MESSAGE_ACK, 1, anon_ack);
    pump(alice_io); pump(charlie_io);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    pump(alice_io); pump(charlie_io);

    // Let the 400ms timeout requeue the tracked copy (scan 500ms cadence).
    std::this_thread::sleep_for(std::chrono::milliseconds(1300));

    // Late ack while still connected: on_late_ack removes the requeued copy
    // byte-exactly and logs the ack.
    chirp::chat::MessageAck late_ack;
    late_ack.set_message_id(msg_id);
    send_frame(alice, chirp::gateway::MESSAGE_ACK, 4, late_ack);
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    pump(alice_io);

    // Disconnect WITHOUT logout: tcp_disconnect takes its logged path for a
    // logged-in user. EOF settles on the service side.
    alice.Disconnect();
    std::this_thread::sleep_for(std::chrono::milliseconds(250));

    // Reconnect: LOGIN_RESP only - the late ack removed the requeued copy so
    // no refill may arrive.
    asio::io_context alice2_io;
    chirp::network::TcpClient alice2(alice2_io);
    std::vector<Packet> alice2_rx;
    std::mutex alice2_mu;
    alice2.SetCallbacks(make_rx(alice2_rx, alice2_mu), {});
    ASSERT_TRUE(alice2.Connect("127.0.0.1", port));
    send_frame(alice2, chirp::gateway::LOGIN_REQ, 1, alice_login);
    ASSERT_TRUE(wait_for(alice2_io, [&] { return count_of(alice2_rx, alice2_mu, chirp::gateway::LOGIN_RESP) >= 1; }, 4000));
    std::this_thread::sleep_for(std::chrono::milliseconds(800));
    pump(alice2_io);
    EXPECT_EQ(count_of(alice2_rx, alice2_mu, chirp::gateway::CHAT_MESSAGE_NOTIFY), 0u)
        << "late ack should have removed the requeued copy";

    // Positive refill arm: second unacked delivery requeues, then the
    // reconnect refills it.
    chirp::chat::SendMessageRequest send2 = send;
    send2.set_content("requeue me");
    send_frame(bob, chirp::gateway::SEND_MESSAGE_REQ, 3, send2);
    // Same as above: bob's send needs bob_io to be pumped out.
    ASSERT_TRUE(wait_for(alice2_io, [&] {
      pump(bob_io);
      return count_of(alice2_rx, alice2_mu, chirp::gateway::CHAT_MESSAGE_NOTIFY) >= 1;
    }, 4000));
    std::string msg2_id;
    {
      std::lock_guard<std::mutex> lock(alice2_mu);
      chirp::chat::ChatMessage msg;
      ASSERT_TRUE(msg.ParseFromString(alice2_rx.back().body()));
      msg2_id = msg.message_id();
      ASSERT_FALSE(msg2_id.empty());
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1300));  // timeout requeue
    alice2.Disconnect();
    std::this_thread::sleep_for(std::chrono::milliseconds(250));

    asio::io_context alice3_io;
    chirp::network::TcpClient alice3(alice3_io);
    std::vector<Packet> alice3_rx;
    std::mutex alice3_mu;
    alice3.SetCallbacks(make_rx(alice3_rx, alice3_mu), {});
    ASSERT_TRUE(alice3.Connect("127.0.0.1", port));
    send_frame(alice3, chirp::gateway::LOGIN_REQ, 1, alice_login);
    ASSERT_TRUE(wait_for(alice3_io, [&] {
      return count_of(alice3_rx, alice3_mu, chirp::gateway::LOGIN_RESP) >= 1 &&
             count_of(alice3_rx, alice3_mu, chirp::gateway::CHAT_MESSAGE_NOTIFY) >= 1;
    }, 4000));
    {
      std::lock_guard<std::mutex> lock(alice3_mu);
      const Packet* notify_pkt = nullptr;
      for (const auto& p : alice3_rx) {
        if (p.msg_id() == chirp::gateway::CHAT_MESSAGE_NOTIFY) {
          notify_pkt = &p;
        }
      }
      ASSERT_NE(notify_pkt, nullptr);
      chirp::chat::ChatMessage refill;
      ASSERT_TRUE(refill.ParseFromString(notify_pkt->body()));
      EXPECT_EQ(refill.message_id(), msg2_id);
      EXPECT_EQ(refill.content(), "requeue me");
    }

    alice3.Disconnect();
    bob.Disconnect();
    charlie.Disconnect();
    raise(SIGTERM);
    for (int i = 0; i < 500 && rc.load() == 12345; ++i) {
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    EXPECT_NE(rc.load(), 12345);
    EXPECT_EQ(rc.load(), 0);
    runner.join();
    return;
  }
}

// The WS plane of main_distributed shares the dispatch lambdas through
// MakeDistributedWsServer; a WebSocket login round trip plus the WS-side
// disconnect cleanup (ws_disconnect lambda) are the two arms only a real
// WS client reaches.
TEST(DistributedMainTest, WebSocketPlaneLoginAndDisconnect) {
  constexpr int kMaxBindAttempts = 5;
  for (int attempt = 0; attempt < kMaxBindAttempts; ++attempt) {
    const uint16_t port = FreeTcpPort();
    const uint16_t ws_port = FreeTcpPort();
    std::vector<std::string> args = {
        "chat", "--port", std::to_string(port), "--ws_port", std::to_string(ws_port),
        "--redis_host", "127.0.0.1", "--redis_port", "1",
        "--instance_id", "ws-e2e", "--ack_timeout_ms", "60000"};
    std::vector<std::unique_ptr<char[]>> holds;
    std::vector<char*> argv;
    for (auto& a : args) {
      auto buf = std::make_unique<char[]>(a.size() + 1);
      std::memcpy(buf.get(), a.c_str(), a.size() + 1);
      argv.push_back(buf.get());
      holds.push_back(std::move(buf));
    }

    std::atomic<int> rc{12345};
    std::thread runner([&] {
      rc = chirp_chat_distributed_main(static_cast<int>(argv.size()), argv.data());
    });

    asio::io_context io;
    chirp::network::WebSocketClient ws(io);
    std::vector<Packet> received;
    std::mutex rx_mu;
    ws.SetCallbacks(
        [&](std::shared_ptr<chirp::network::Session>, std::string&& payload) {
          Packet pkt;
          // Server frames may carry the u32-BE length prefix inside the WS
          // message; accept both shapes.
          if (!pkt.ParseFromArray(payload.data(), static_cast<int>(payload.size())) &&
              payload.size() > 4) {
            pkt.ParseFromArray(payload.data() + 4,
                               static_cast<int>(payload.size()) - 4);
          }
          std::lock_guard<std::mutex> lock(rx_mu);
          received.push_back(pkt);
        },
        [](std::shared_ptr<chirp::network::Session>) {});

    bool connected = false;
    for (int i = 0; i < 300 && !connected; ++i) {
      connected = ws.Connect("127.0.0.1", ws_port, "/ws");
      if (!connected) {
        if (rc.load() != 12345) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
      }
    }
    if (!connected) {
      runner.join();
      ASSERT_LT(attempt, kMaxBindAttempts - 1) << "service kept losing the port race";
      continue;
    }

    chirp::auth::LoginRequest login;
    login.set_token("ws-user");
    login.set_supports_message_ack(true);
    {
      Packet pkt;
      pkt.set_msg_id(chirp::gateway::LOGIN_REQ);
      pkt.set_sequence(1);
      pkt.set_body(login.SerializeAsString());
      ws.GetSession()->Send(LpWrapRaw(pkt.SerializeAsString()));
    }
    bool got_login = false;
    for (int i = 0; i < 400 && !got_login; ++i) {
      io.poll();
      io.restart();
      std::lock_guard<std::mutex> lock(rx_mu);
      got_login = std::any_of(received.begin(), received.end(), [](const Packet& p) {
        return p.msg_id() == chirp::gateway::LOGIN_RESP;
      });
      if (!got_login) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
      }
    }
    EXPECT_TRUE(got_login);
    {
      std::lock_guard<std::mutex> lock(rx_mu);
      const auto& it = *std::find_if(received.begin(), received.end(),
                                     [](const Packet& p) {
                                       return p.msg_id() == chirp::gateway::LOGIN_RESP;
                                     });
      chirp::auth::LoginResponse resp;
      ASSERT_TRUE(resp.ParseFromString(it.body()));
      EXPECT_EQ(resp.code(), chirp::common::OK);
      EXPECT_EQ(resp.user_id(), "ws-user");
    }

    ws.Disconnect();
    // Let the service side run the WS disconnect lambda before shutdown.
    std::this_thread::sleep_for(std::chrono::milliseconds(250));

    raise(SIGTERM);
    for (int i = 0; i < 500 && rc.load() == 12345; ++i) {
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    EXPECT_NE(rc.load(), 12345);
    EXPECT_EQ(rc.load(), 0);
    runner.join();
    return;
  }
}

}  // namespace
