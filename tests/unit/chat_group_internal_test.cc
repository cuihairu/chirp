// Internal tests for GroupManager: private members are reached through the
// befriended access tag declared in the header; the implementation is
// linked in (no second compilation context).
#include <gtest/gtest.h>

#include <asio.hpp>

#include <chrono>
#include <memory>
#include <mutex>
#include <string>

#include "group_expiry_sweeper.h"
#include "group_manager.h"

#include "runtime_utils.h"

namespace chirp {
namespace chat {

// Befriended in group_manager.h: provides test-only accessors.
struct GroupManagerInternalAccess {
  static std::mutex& mutex(GroupManager& mgr) { return mgr.mu_; }
  static std::unordered_map<std::string, std::unordered_set<std::string>>&
  user_to_groups(GroupManager& mgr) {
    return mgr.user_to_groups_;
  }
  // Pin the wall clock behind NowMs() for deterministic expiry verdicts in
  // unit tests; 0 restores the wall clock.
  static void set_now_override(GroupManager& mgr, int64_t now_ms) {
    mgr.now_override_ms_.store(now_ms);
  }
};

}  // namespace chat
}  // namespace chirp

namespace {

TEST(GroupManagerInternalTest, GetUserGroupsSkipsGhostMembership) {
  chirp::chat::GroupManager mgr;
  const std::string gid = mgr.CreateGroup("alice", "g", "", "", 0, {});

  // Register a membership for a group id that is not present in groups_
  // (the defensive lookup-miss branch must skip it silently).
  {
    auto& mgr_ref = mgr;
    std::lock_guard<std::mutex> lock(chirp::chat::GroupManagerInternalAccess::mutex(mgr_ref));
    chirp::chat::GroupManagerInternalAccess::user_to_groups(mgr_ref)["bob"].insert("ghost-group");
  }

  EXPECT_TRUE(mgr.GetUserGroups("bob").empty());

  auto alice_groups = mgr.GetUserGroups("alice");
  ASSERT_EQ(alice_groups.size(), 1u);
  EXPECT_EQ(alice_groups[0].group_id(), gid);
}

TEST(GroupManagerInternalTest, SetMemberAliasRejectsUnknownGroupAndMember) {
  chirp::chat::GroupManager mgr;
  const std::string gid = mgr.CreateGroup("alice", "g", "", "", 0, {});

  // The handler layer rejects nonexistent groups/members first, so these
  // defensive branches are only reachable by calling GroupManager directly.
  EXPECT_FALSE(mgr.SetMemberAlias("ghost-group", "alice", "x"));
  EXPECT_FALSE(mgr.SetMemberAlias(gid, "stranger", "x"));
  EXPECT_TRUE(mgr.SetMemberAlias(gid, "alice", "x"));
  EXPECT_EQ(mgr.GetMemberAlias(gid, "alice"), "x");

  // Read arm for unknown group / unset member: empty string.
  EXPECT_TRUE(mgr.GetMemberAlias("ghost-group", "alice").empty());
  EXPECT_TRUE(mgr.GetMemberAlias(gid, "stranger").empty());
}

TEST(GroupManagerInternalTest, MemberMuteRoundTripAndLazyExpiry) {
  chirp::chat::GroupManager mgr;
  const std::string gid = mgr.CreateGroup("alice", "g", "", "", 0, {"bob"});

  // The handler layer rejects nonexistent groups/members first, so these
  // defensive branches are only reachable by calling GroupManager directly.
  EXPECT_FALSE(mgr.SetMemberMute("ghost-group", "bob", 1000));
  EXPECT_FALSE(mgr.SetMemberMute(gid, "stranger", 1000));

  // Not muted / unknown group / unknown member: 0.
  EXPECT_EQ(mgr.MutedUntil(gid, "bob", 0), 0);
  EXPECT_EQ(mgr.MutedUntil("ghost-group", "bob", 0), 0);
  EXPECT_EQ(mgr.MutedUntil(gid, "stranger", 0), 0);

  // After writing, readable until expiry; at expiry it lazily expires (reads
  // 0 and the entry is cleared, still 0 on another read).
  EXPECT_TRUE(mgr.SetMemberMute(gid, "bob", 5'000));
  EXPECT_EQ(mgr.MutedUntil(gid, "bob", 4'999), 5'000);
  EXPECT_EQ(mgr.MutedUntil(gid, "bob", 5'000), 0);
  EXPECT_EQ(mgr.MutedUntil(gid, "bob", 6'000), 0);

  // Unmute (until_ms <= 0 clears): reads 0 after clearing.
  EXPECT_TRUE(mgr.SetMemberMute(gid, "bob", 9'000));
  EXPECT_TRUE(mgr.SetMemberMute(gid, "bob", 0));
  EXPECT_EQ(mgr.MutedUntil(gid, "bob", 9'000), 0);

  // GetMembers delivers muted_until_ts with the member list; expired entries
  // do not appear (lazy cleanup removed them), still-muted entries carry
  // their original value.
  EXPECT_TRUE(mgr.SetMemberMute(gid, "bob", 20'000));
  bool seen = false;
  for (const auto& member : mgr.GetMembers(gid)) {
    if (member.user_id() == "bob") {
      seen = true;
      EXPECT_EQ(member.muted_until_ts(), 20'000);
    }
  }
  EXPECT_TRUE(seen);
}

// ---- Temporary channels (P1, 2026-10-15): TTL storage, lazy removal, periodic sweep ----

TEST(GroupManagerInternalTest, GroupTtlStoredAndExposed) {
  chirp::chat::GroupManager mgr;
  chirp::chat::GroupManagerInternalAccess::set_now_override(mgr, 10'000);
  const std::string gid = mgr.CreateGroup("alice", "g", "", "", 0, {},
                                           /*expires_at_ms=*/15'000);
  chirp::chat::GroupInfo info;
  ASSERT_TRUE(mgr.GetGroup(gid, &info));
  EXPECT_EQ(info.expires_at(), 15'000);

  auto groups = mgr.GetUserGroups("alice");
  ASSERT_EQ(groups.size(), 1u);
  EXPECT_EQ(groups[0].expires_at(), 15'000);
}

TEST(GroupManagerInternalTest, ExpiredGroupLazilyRemovedOnRead) {
  chirp::chat::GroupManager mgr;
  chirp::chat::GroupManagerInternalAccess::set_now_override(mgr, 10'000);
  const std::string gid =
      mgr.CreateGroup("alice", "g", "", "", 0, {"bob"}, /*expires_at_ms=*/15'000);

  // Not expired: reads normally.
  chirp::chat::GroupInfo info;
  ASSERT_TRUE(mgr.GetGroup(gid, &info));
  EXPECT_EQ(info.expires_at(), 15'000);

  // At expiry (expires_at <= NowMs() means removed): every read path treats
  // the group as nonexistent.
  chirp::chat::GroupManagerInternalAccess::set_now_override(mgr, 15'000);
  EXPECT_FALSE(mgr.GetGroup(gid, &info));
  EXPECT_FALSE(mgr.HasGroup(gid));
  EXPECT_FALSE(mgr.IsMember(gid, "alice"));
  EXPECT_TRUE(mgr.GetUserGroups("alice").empty());
  EXPECT_TRUE(mgr.GetMembers(gid).empty());
  {
    std::lock_guard<std::mutex> lock(chirp::chat::GroupManagerInternalAccess::mutex(mgr));
    // The member mapping is unbound in the same step (lazy removal + unlink
    // done together).
    EXPECT_TRUE(chirp::chat::GroupManagerInternalAccess::user_to_groups(mgr).empty());
  }
}

TEST(GroupManagerInternalTest, ShareAnyGroupBasics) {
  chirp::chat::GroupManager mgr;
  // Same group true; different group false; no group false; self always true
  // (semantically self-consistent).
  mgr.CreateGroup("alice", "g1", "", "", 0, {"alice", "bob"});
  mgr.CreateGroup("carol", "g2", "", "", 0, {"carol"});
  EXPECT_TRUE(mgr.ShareAnyGroup("alice", "bob"));
  EXPECT_TRUE(mgr.ShareAnyGroup("bob", "alice"));
  EXPECT_FALSE(mgr.ShareAnyGroup("alice", "carol"));
  EXPECT_FALSE(mgr.ShareAnyGroup("alice", "nobody"));
  EXPECT_FALSE(mgr.ShareAnyGroup("nobody", "stranger"));
  EXPECT_TRUE(mgr.ShareAnyGroup("alice", "alice"));
}

TEST(GroupManagerInternalTest, ShareAnyGroupIgnoresExpiredGroup) {
  chirp::chat::GroupManager mgr;
  chirp::chat::GroupManagerInternalAccess::set_now_override(mgr, 10'000);
  mgr.CreateGroup("alice", "g", "", "", 0, {"alice", "bob"}, /*expires_at_ms=*/15'000);
  EXPECT_TRUE(mgr.ShareAnyGroup("alice", "bob"));

  // Once the shared group is lazily removed at expiry, the same-group verdict
  // flips to false.
  chirp::chat::GroupManagerInternalAccess::set_now_override(mgr, 15'000);
  EXPECT_FALSE(mgr.ShareAnyGroup("alice", "bob"));
}

TEST(GroupManagerInternalTest, PermanentGroupNeverExpires) {
  chirp::chat::GroupManager mgr;
  const std::string gid = mgr.CreateGroup("alice", "g", "", "", 0, {});
  chirp::chat::GroupManagerInternalAccess::set_now_override(mgr, 1'000'000'000'000LL);
  EXPECT_TRUE(mgr.HasGroup(gid));
  EXPECT_TRUE(mgr.IsMember(gid, "alice"));
  chirp::chat::GroupInfo info;
  ASSERT_TRUE(mgr.GetGroup(gid, &info));
  EXPECT_EQ(info.expires_at(), 0);
}

TEST(GroupManagerInternalTest, SweepExpiredRemovesDueGroupsAndUnlinksUsers) {
  chirp::chat::GroupManager mgr;
  const std::string temp =
      mgr.CreateGroup("alice", "event", "", "", 0, {"bob"}, /*expires_at_ms=*/20'000);
  const std::string perm = mgr.CreateGroup("alice", "perm", "", "", 0, {"bob"});

  EXPECT_TRUE(mgr.SweepExpired(19'999).empty());

  const auto removed = mgr.SweepExpired(20'000);
  ASSERT_EQ(removed.size(), 1u);
  EXPECT_EQ(removed[0], temp);
  EXPECT_FALSE(mgr.HasGroup(temp));
  EXPECT_TRUE(mgr.HasGroup(perm));

  // Member mapping unbound in the same step: bob keeps only the permanent
  // group.
  {
    std::lock_guard<std::mutex> lock(chirp::chat::GroupManagerInternalAccess::mutex(mgr));
    const auto& u2g = chirp::chat::GroupManagerInternalAccess::user_to_groups(mgr);
    ASSERT_EQ(u2g.count("bob"), 1u);
    EXPECT_TRUE(u2g.at("bob").count(perm));
  }
  EXPECT_EQ(mgr.GetUserGroups("bob").size(), 1u);

  // A removed group no longer appears.
  EXPECT_TRUE(mgr.SweepExpired(30'000).empty());
}

TEST(GroupManagerInternalTest, SweepExpiredToleratesMissingUserMapping) {
  chirp::chat::GroupManager mgr;
  const std::string temp =
      mgr.CreateGroup("alice", "event", "", "", 0, {"bob"}, /*expires_at_ms=*/20'000);

  // Defensive branch: the member is still in the group but the reverse entry
  // in user_to_groups_ is gone (unreachable in normal sequencing; same kind
  // of ledger-corruption tolerance as GetUserGroupsSkipsGhostMembership).
  // Removal completes as usual, no throw and no hang.
  {
    std::lock_guard<std::mutex> lock(chirp::chat::GroupManagerInternalAccess::mutex(mgr));
    chirp::chat::GroupManagerInternalAccess::user_to_groups(mgr).erase("bob");
  }
  const auto removed = mgr.SweepExpired(20'000);
  ASSERT_EQ(removed.size(), 1u);
  EXPECT_EQ(removed[0], temp);
  EXPECT_FALSE(mgr.HasGroup(temp));
}

// ---- GroupExpirySweeper (periodic sweep for temporary channels, same test shape as retention sweep) ----

TEST(GroupExpirySweeperTest, SweepOnceRemovesDueGroupsOnly) {
  asio::io_context io;
  chirp::chat::GroupManager mgr;
  const std::string temp =
      mgr.CreateGroup("alice", "event", "", "", 0, {"bob"}, /*expires_at_ms=*/20'000);
  const std::string perm = mgr.CreateGroup("alice", "perm", "", "", 0, {"bob"});

  chirp::chat::GroupExpirySweeper sweeper(io, mgr);
  EXPECT_TRUE(sweeper.SweepOnce(19'999).empty());
  const auto removed = sweeper.SweepOnce(20'000);
  ASSERT_EQ(removed.size(), 1u);
  EXPECT_EQ(removed[0], temp);
  EXPECT_TRUE(mgr.HasGroup(perm));
  EXPECT_FALSE(mgr.HasGroup(temp));
}

TEST(GroupExpirySweeperTest, TimerLoopSweepsAndStops) {
  asio::io_context io;
  chirp::chat::GroupManager mgr;
  // Expiry is at wall clock +60ms (the timer arm passes wall-clock now): a
  // 10ms-per-tick sweep hits around tick 6, and run_for(120ms) leaves ample
  // margin.
  const std::string temp = mgr.CreateGroup(
      "alice", "event", "", "", 0, {},
      /*expires_at_ms=*/chirp::chat::runtime::NowMs() + 60);
  ASSERT_TRUE(mgr.HasGroup(temp));

  chirp::chat::GroupExpirySweeper sweeper(io, mgr, /*interval_ms=*/10);
  sweeper.Start();
  sweeper.Start();  // Idempotent: a repeated Start does not hang a second timer chain.
  (void)io.run_for(std::chrono::milliseconds(120));
  EXPECT_FALSE(mgr.HasGroup(temp));

  sweeper.Stop();
  sweeper.Stop();  // Idempotent: a repeated Stop posts no further cancel.
  io.run();        // Drain pending cancel posts on the strand (the stop arm does not reschedule).
}

// Stop wins before the first expiry handling: Start() posts a ScheduleNextRun
// first, Stop() then clears running_ and queues cancel behind it; when
// io.run() drains, that ScheduleNextRun sees !running_ and exits early, so
// the chain stops (the timer is not even armed at cancel time).
TEST(GroupExpirySweeperTest, StopBeforeFirstTickLeavesChainDead) {
  asio::io_context io;
  chirp::chat::GroupManager mgr;
  // An already-expired temporary group: if the timer arm really ran, this
  // group would have been removed earlier.
  const std::string temp =
      mgr.CreateGroup("alice", "event", "", "", 0, {},
                      /*expires_at_ms=*/1);
  ASSERT_FALSE(temp.empty());

  chirp::chat::GroupExpirySweeper sweeper(io, mgr, /*interval_ms=*/10);
  sweeper.Start();
  sweeper.Stop();
  io.run();  // Drain: ScheduleNextRun sees !running_ and exits early, cancel is a no-op

  // The chain is dead: had that ScheduleNextRun not exited early and
  // rescheduled the timer, the dozen-plus expiry handlings in this virtual
  // time span would have swept the temporary group away.
  io.run_for(std::chrono::milliseconds(200));
  const auto removed = mgr.SweepExpired(1000);
  ASSERT_EQ(removed.size(), 1u);
  EXPECT_EQ(removed[0], temp);
}

}  // namespace
