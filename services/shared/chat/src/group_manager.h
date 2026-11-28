#ifndef CHIRP_CHAT_GROUP_MANAGER_H_
#define CHIRP_CHAT_GROUP_MANAGER_H_

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "proto/chat.pb.h"

namespace chirp {
namespace chat {

// Group information storage
struct GroupData {
  std::string group_id;
  std::string group_name;
  std::string description;
  std::string avatar_url;
  std::string owner_id;
  int32_t max_members;
  int64_t created_at;
  // Temporary channel (P1, 2026-10-15): expiry instant (epoch ms); 0 = a
  // permanent group. After expiry the group is treated as nonexistent —
  // the read path removes it lazily (LookupLocked), and a periodic sweep
  // reclaims expired groups nobody reads (SweepExpired).
  int64_t expires_at_ms = 0;

  std::unordered_set<std::string> members;
  std::unordered_map<std::string, chirp::chat::GroupMemberRole> member_roles;
  // Group nickname (2122-2124, message_search batch): display alias per
  // member; absent = not set, rendering falls back to username. Shares the
  // memory lifetime of the group itself.
  std::unordered_map<std::string, std::string> member_aliases;
  // Group mute (2250-2252, game_chat_features P1): mute deadline per
  // member (epoch ms); absent/0 = not muted. Shares the memory lifetime
  // of the group itself.
  std::unordered_map<std::string, int64_t> member_mutes;
  std::mutex mu;
};

// Group manager for handling group operations
class GroupManager {
public:
  GroupManager() = default;

  // Create a new group. expires_at_ms = 0 creates a permanent group; a
  // positive value is the epoch-ms instant the group stops existing (the
  // ttl → instant conversion and its 30-day cap live in the handler layer).
  std::string CreateGroup(const std::string& creator_id,
                         const std::string& group_name,
                         const std::string& description,
                         const std::string& avatar_url,
                         int32_t max_members,
                         const std::vector<std::string>& initial_members,
                         int64_t expires_at_ms = 0);

  // Temporary channel (P1): remove all groups whose expiry has passed
  // (expires_at_ms > 0 and <= now_ms), returning the ids removed. now_ms is
  // passed explicitly (the timer arm passes the wall clock, tests pass a
  // fixed value to pin the verdict). This reclaims expired groups nobody
  // accesses; the read path's lazy removal only covers groups actually read.
  std::vector<std::string> SweepExpired(int64_t now_ms);

  // Get group info
  bool GetGroup(const std::string& group_id, chirp::chat::GroupInfo* info);

  // Existence probe without materializing group info
  bool HasGroup(const std::string& group_id);

  // Add member to group
  bool AddMember(const std::string& group_id, const std::string& user_id,
                chirp::chat::GroupMemberRole role = chirp::chat::MEMBER);

  // Remove member from group
  bool RemoveMember(const std::string& group_id, const std::string& user_id);

  // Get group members
  std::vector<chirp::chat::GroupMember> GetMembers(const std::string& group_id);

  // Check if user is member
  bool IsMember(const std::string& group_id, const std::string& user_id);

  // Anti-harassment (game_chat_features P2, 2255-2258): whether two users
  // share at least one live group (expired temporary groups do not count
  // after LookupLocked removes them lazily). This is the same-group half of
  // the stranger-DM gate; identical users always return true (the user's
  // own session already bypasses the gate; this only keeps the semantics
  // self-consistent).
  bool ShareAnyGroup(const std::string& user_a, const std::string& user_b);

  // Get user's groups
  std::vector<chirp::chat::GroupInfo> GetUserGroups(const std::string& user_id);

  // Update member role
  bool SetMemberRole(const std::string& group_id, const std::string& user_id,
                    chirp::chat::GroupMemberRole role);

  // Group nickname: set/clear (empty string clears) a member's display
  // alias. Returns false if the group or member does not exist; permission
  // (self or MODERATOR+) is decided in the handler layer — only storage is
  // handled here.
  bool SetMemberAlias(const std::string& group_id, const std::string& user_id,
                      const std::string& alias);

  // Read a member's group nickname; returns an empty string if the group
  // or member does not exist, or if no alias is set.
  std::string GetMemberAlias(const std::string& group_id, const std::string& user_id);

  // Group mute: write/clear (until_ms <= now or <= 0 clears) a member's
  // mute deadline. Returns false if the group or member does not exist;
  // permission (MODERATOR+) is decided in the handler layer — only storage
  // is handled here. The duration cap (30 days) also lives in the handler
  // layer.
  bool SetMemberMute(const std::string& group_id, const std::string& user_id,
                     int64_t until_ms);

  // Read a member's mute deadline; returns 0 when not muted, expired
  // (lazy expiry: reading a stale entry drops it) or the group/member does
  // not exist.
  int64_t MutedUntil(const std::string& group_id, const std::string& user_id,
                     int64_t now_ms);

  // Server-side bound on alias length in code points (same counting
  // contract as chat_validation); the handler layer returns INVALID_PARAM
  // when the bound is exceeded.
  static constexpr size_t kMaxAliasCodePoints = 64;

private:
  // Test access: internal tests befriend this tag to reach private state
  // without changing the compiled token stream.
  friend struct GroupManagerInternalAccess;

  // Wall clock in epoch ms, or the test override when set (0 = wall clock).
  // Temporary-channel expiry semantics need to be deterministic in unit
  // tests; the production path always uses the wall clock.
  int64_t NowMs() const;

  // Ledger lookup plus lazy removal of expired temporary channels: a group
  // past expiry (expires_at_ms > 0 and <= NowMs()) is treated as absent,
  // removed from groups_/user_to_groups_ as a side effect, and nullptr is
  // returned. The caller must hold mu_. The returned shared_ptr is decoupled
  // from the ledger (removal does not affect references other threads still
  // hold).
  std::shared_ptr<GroupData> LookupLocked(const std::string& group_id);

  // Remove a group's reverse references in user_to_groups_ (the caller holds
  // mu_ and group is a shared_ptr copy, so removal does not affect the
  // object's lifetime). Shared by lazy removal and the periodic sweep.
  void UnlinkGroupLocked(const std::string& group_id,
                         const std::shared_ptr<GroupData>& group);

  std::string GenerateGroupId() {
    static std::atomic<uint64_t> counter{1};
    return "group_" + std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count()) +
           "_" + std::to_string(counter.fetch_add(1));
  }

  std::mutex mu_;
  std::unordered_map<std::string, std::shared_ptr<GroupData>> groups_;
  std::unordered_map<std::string, std::unordered_set<std::string>> user_to_groups_;
  // Test seam: when nonzero, NowMs() returns this value directly (unit
  // tests pin the temporary-channel expiry verdict).
  std::atomic<int64_t> now_override_ms_{0};
};

} // namespace chat
} // namespace chirp

#endif // CHIRP_CHAT_GROUP_MANAGER_H_
