#pragma once

#include <array>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "proto/chat.pb.h"

namespace chirp::chat {

// Channel types a player may mute (game_chat_features P0 channel block): world,
// guild and team. Marquee and SYSTEM_CHANNEL are service broadcasts — the
// player cannot opt out of those; "never hear from this person" on private
// chat belongs to the block-list feature, not here. Order is the stable
// reporting order of GetChannelMutes/GetChannelMutesResponse.
constexpr ChannelType kMuteableChannels[] = {WORLD, GUILD, TEAM};

bool IsMuteableChannel(ChannelType type);

// Per-user push filters. Handlers run on the connection's io thread, so the
// state is touched from that thread only — no lock (same contract as
// ChannelPacer / RepeatGuard; multi-instance deployments keep per-instance
// state). A mute is a push filter: history stays browsable, and messages
// queued before the mute still refill on login.
class DeliveryPrefs {
 public:
  // Applies only to muteable channel types (IsMuteableChannel); anything
  // else returns false without touching state. Returns the resulting state.
  bool SetChannelMuted(const std::string& user_id, ChannelType type, bool muted);

  bool IsChannelMuted(const std::string& user_id, ChannelType type) const;

  // One entry per muteable channel, in kMuteableChannels order, including
  // unmuted ones.
  std::vector<std::pair<ChannelType, bool>> GetChannelMutes(
      const std::string& user_id) const;

  // Blocklist dimension (game_chat_features P0): after blocking, the other
  // party's channel messages are filtered by member, DMs are silently
  // dropped and never enter the offline queue. BlockUser refuses an empty
  // target and self-blocks (the handler turns false into INVALID_PARAM);
  // UnblockUser is idempotent — unblocking someone never blocked still
  // reports true, only an empty target is refused. IsUserBlocked is the
  // hot path (one lookup per group member per broadcast), so it stays a
  // hash lookup.
  bool BlockUser(const std::string& user_id, const std::string& target_id);
  bool UnblockUser(const std::string& user_id, const std::string& target_id);
  bool IsUserBlocked(const std::string& user_id, const std::string& target_id) const;

  // Insertion order is not tracked (an unordered set serves IsUserBlocked);
  // callers that show a list sort for themselves.
  std::vector<std::string> GetBlockedUsers(const std::string& user_id) const;

  // Anti-harassment dimension (game_chat_features P2, 2255-2258): the
  // receiver's DM-restriction switch, off by default. When on, DMs from
  // strangers (not friends and no shared group) are rejected at the send
  // gate (DM_RESTRICTED). Set echoes the effective state; IsDmRestricted
  // defaults to false.
  void SetDmRestricted(const std::string& user_id, bool enabled);
  bool IsDmRestricted(const std::string& user_id) const;

 private:
  static int SlotFor(ChannelType type);

  // Per user, one bool per entry of kMuteableChannels.
  std::unordered_map<std::string, std::array<bool, 3>> mutes_;

  // Per user, the set of senders they refuse delivery from.
  std::unordered_map<std::string, std::unordered_set<std::string>> blocked_;

  // Per user, the stranger-DM switch (default off).
  std::unordered_map<std::string, bool> dm_restricted_;
};

} // namespace chirp::chat
