#include "chat_validation.h"

#include <string>
#include <string_view>

namespace chirp::chat {
namespace {

bool IsAuthenticated(std::string_view authenticated_user_id) {
  return !authenticated_user_id.empty();
}

} // namespace

size_t MaxContentChars(ChannelType type) {
  switch (type) {
    case PRIVATE:
      return 200;
    case WORLD:
      return 100;
    case SYSTEM_CHANNEL:
      return 500;
    default:
      // TEAM / GUILD / MARQUEE are coordination surfaces with no cap.
      return 0;
  }
}

chirp::common::ErrorCode ValidateContentLength(const SendMessageRequest& req) {
  const size_t max_chars = MaxContentChars(req.channel_type());
  if (max_chars == 0) {
    return chirp::common::OK;
  }
  // Count code points: every byte that is not a 0b10xxxxxx UTF-8 continuation
  // byte starts a new character.
  size_t chars = 0;
  for (char c : req.content()) {
    if ((static_cast<unsigned char>(c) & 0xC0) != 0x80) {
      ++chars;
    }
  }
  if (chars > max_chars) {
    return chirp::common::CONTENT_TOO_LONG;
  }
  return chirp::common::OK;
}

std::vector<ChannelType> ParseChannelTypeList(std::string_view csv) {
  std::vector<ChannelType> types;
  size_t pos = 0;
  // Bounded by pos < size so a trailing comma terminates the loop through the
  // condition (the in-loop break only fires on the last token).
  while (pos < csv.size()) {
    const size_t comma = csv.find(',', pos);
    const size_t end = comma == std::string_view::npos ? csv.size() : comma;
    const std::string_view token = csv.substr(pos, end - pos);
    std::string normalized(token);
    // Trim surrounding whitespace, then case-fold ASCII so "GUILD" and
    // " guild " behave like "guild".
    const size_t first = normalized.find_first_not_of(" \t\r\n");
    if (first != std::string::npos) {
      const size_t last = normalized.find_last_not_of(" \t\r\n");
      normalized = normalized.substr(first, last - first + 1);
      for (char& c : normalized) {
        if (c >= 'A' && c <= 'Z') {
          c = static_cast<char>(c - 'A' + 'a');
        }
      }
      if (normalized == "private") {
        types.push_back(PRIVATE);
      } else if (normalized == "team") {
        types.push_back(TEAM);
      } else if (normalized == "guild") {
        types.push_back(GUILD);
      } else if (normalized == "world") {
        types.push_back(WORLD);
      } else if (normalized == "system" || normalized == "system_channel") {
        types.push_back(SYSTEM_CHANNEL);
      } else if (normalized == "marquee") {
        types.push_back(MARQUEE);
      }
      // Unknown tokens are dropped: a typo narrows the allowlist rather than
      // widening it.
    }
    if (comma == std::string_view::npos) {
      break;
    }
    pos = comma + 1;
  }
  return types;
}

bool ChannelTypeInList(const std::vector<ChannelType>& list, ChannelType type) {
  for (const ChannelType candidate : list) {
    if (candidate == type) {
      return true;
    }
  }
  return false;
}

bool LooksLikePrivateChannelId(std::string_view channel_id) {
  if (channel_id.empty()) {
    return false;
  }

  const size_t sep = channel_id.find('|');
  if (sep == std::string_view::npos || sep == 0 || sep + 1 >= channel_id.size()) {
    return false;
  }
  // A second separator would make one side a pair, not a user id — the
  // service never mints such an id, so it is not the private shape.
  return channel_id.find('|', sep + 1) == std::string_view::npos;
}

bool PrivateChannelContainsUser(std::string_view channel_id, std::string_view user_id) {
  if (channel_id.empty() || user_id.empty()) {
    return false;
  }

  const size_t sep = channel_id.find('|');
  if (sep == std::string_view::npos || sep == 0 || sep + 1 >= channel_id.size()) {
    return false;
  }

  const std::string_view left = channel_id.substr(0, sep);
  const std::string_view right = channel_id.substr(sep + 1);
  return left == user_id || right == user_id;
}

chirp::common::ErrorCode ValidateCoordMetadata(const SendMessageRequest& req) {
  if (req.msg_type() != COORD_LINK) {
    return chirp::common::OK;
  }
  CoordMetadata coord;
  // ParseFromString returns true for an empty string (an empty message is
  // valid), so the map_id emptiness check covers both "no metadata" and
  // "metadata could not be parsed" inputs.
  if (!coord.ParseFromString(req.metadata()) || coord.map_id().empty()) {
    return chirp::common::INVALID_PARAM;
  }
  return chirp::common::OK;
}

chirp::common::ErrorCode ValidateItemMetadata(const SendMessageRequest& req) {
  if (req.msg_type() != ITEM_LINK) {
    return chirp::common::OK;
  }
  ItemMetadata item;
  // Same for an empty string: the item_id emptiness check covers both "no
  // metadata" and "could not be parsed".
  if (!item.ParseFromString(req.metadata()) || item.item_id().empty()) {
    return chirp::common::INVALID_PARAM;
  }
  return chirp::common::OK;
}

chirp::common::ErrorCode ValidateAchievementMetadata(const SendMessageRequest& req) {
  if (req.msg_type() != ACHIEVEMENT) {
    return chirp::common::OK;
  }
  AchievementMetadata achievement;
  // Same for an empty string: the achievement_id emptiness check covers
  // both "no metadata" and "could not be parsed".
  if (!achievement.ParseFromString(req.metadata()) ||
      achievement.achievement_id().empty()) {
    return chirp::common::INVALID_PARAM;
  }
  return chirp::common::OK;
}

chirp::common::ErrorCode ValidateTradeMetadata(const SendMessageRequest& req) {
  if (req.msg_type() != TRADE_STATUS) {
    return chirp::common::OK;
  }
  TradeMetadata trade;
  // Same for an empty string: the trade_id emptiness check covers both "no
  // metadata" and "could not be parsed". status is display text (the proto
  // comments define CREATED/ACCEPTED/COMPLETED/CANCELLED), and the gate does
  // not lock the enum -- new status values must not be blocked by an older
  // server, matching the same contract as "no overreach validating disabled
  // semantics".
  if (!trade.ParseFromString(req.metadata()) || trade.trade_id().empty()) {
    return chirp::common::INVALID_PARAM;
  }
  return chirp::common::OK;
}

chirp::common::ErrorCode ValidateRecruitMetadata(const SendMessageRequest& req) {
  // Guild/party recruits share the gate: each parses against its own
  // Metadata with a non-empty id (the emptiness check covers both "no
  // metadata" and "could not be parsed"); other msg_type values pass
  // through untouched.
  if (req.msg_type() == GUILD_RECRUIT) {
    GuildRecruitMetadata guild;
    if (!guild.ParseFromString(req.metadata()) || guild.guild_id().empty()) {
      return chirp::common::INVALID_PARAM;
    }
  } else if (req.msg_type() == PARTY_RECRUIT) {
    PartyRecruitMetadata party;
    if (!party.ParseFromString(req.metadata()) || party.party_id().empty()) {
      return chirp::common::INVALID_PARAM;
    }
  }
  return chirp::common::OK;
}

chirp::common::ErrorCode ValidateSkillMetadata(const SendMessageRequest& req) {
  if (req.msg_type() != SKILL_LINK) {
    return chirp::common::OK;
  }
  SkillMetadata skill;
  // Same for an empty string: the skill_id emptiness check covers both "no
  // metadata" and "could not be parsed".
  if (!skill.ParseFromString(req.metadata()) || skill.skill_id().empty()) {
    return chirp::common::INVALID_PARAM;
  }
  return chirp::common::OK;
}

chirp::common::ErrorCode ValidateSendMessageRequest(const SendMessageRequest& req,
                                                    std::string_view authenticated_user_id) {
  if (!IsAuthenticated(authenticated_user_id)) {
    return chirp::common::AUTH_FAILED;
  }
  if (req.sender_id().empty() || req.sender_id() != authenticated_user_id) {
    return chirp::common::AUTH_FAILED;
  }
  if (const chirp::common::ErrorCode length_code = ValidateContentLength(req);
      length_code != chirp::common::OK) {
    return length_code;
  }
  // Coordinate-link payload validation sits at the same layer as body
  // length: garbage metadata or a missing map_id is stopped before anything
  // is stored, leaving no ghost message of "a coordinate card with empty
  // coordinates".
  if (const chirp::common::ErrorCode coord_code = ValidateCoordMetadata(req);
      coord_code != chirp::common::OK) {
    return coord_code;
  }
  // The item link (P0 ITEM_LINK) sits at the same layer as the coordinate
  // link: garbage metadata or a missing item_id is likewise stopped before
  // anything is stored.
  if (const chirp::common::ErrorCode item_code = ValidateItemMetadata(req);
      item_code != chirp::common::OK) {
    return item_code;
  }
  // The achievement share (P1 ACHIEVEMENT) sits at the same layer as the
  // coordinate/item links: garbage metadata or a missing achievement_id is
  // likewise stopped before anything is stored.
  if (const chirp::common::ErrorCode achievement_code = ValidateAchievementMetadata(req);
      achievement_code != chirp::common::OK) {
    return achievement_code;
  }
  // The trade status (P1 TRADE_STATUS) sits at the same layer as the
  // achievement share: garbage metadata or a missing trade_id is likewise
  // stopped before anything is stored.
  if (const chirp::common::ErrorCode trade_code = ValidateTradeMetadata(req);
      trade_code != chirp::common::OK) {
    return trade_code;
  }
  // The recruit cards (P1 GUILD_RECRUIT/PARTY_RECRUIT) sit at the same
  // layer: garbage metadata or a missing id is likewise stopped before
  // anything is stored.
  if (const chirp::common::ErrorCode recruit_code = ValidateRecruitMetadata(req);
      recruit_code != chirp::common::OK) {
    return recruit_code;
  }
  // The skill link (P1 SKILL_LINK) sits at the same layer: garbage metadata
  // or a missing skill_id is likewise stopped before anything is stored.
  if (const chirp::common::ErrorCode skill_code = ValidateSkillMetadata(req);
      skill_code != chirp::common::OK) {
    return skill_code;
  }

  if (req.channel_type() == PRIVATE) {
    if (req.receiver_id().empty() || req.receiver_id() == authenticated_user_id) {
      return chirp::common::INVALID_PARAM;
    }
    // A client-supplied channel_id is tolerated here: the service always
    // derives the canonical private channel from (sender, receiver), so the
    // request field is never trusted. Both the bundled send client and the
    // core SDK fill it in for convenience.
    return chirp::common::OK;
  }

  if (req.channel_id().empty() || !req.receiver_id().empty()) {
    return chirp::common::INVALID_PARAM;
  }
  return chirp::common::OK;
}

chirp::common::ErrorCode ValidateGetHistoryRequest(const GetHistoryRequest& req,
                                                   std::string_view authenticated_user_id) {
  if (!IsAuthenticated(authenticated_user_id) || req.user_id().empty() || req.user_id() != authenticated_user_id) {
    return chirp::common::AUTH_FAILED;
  }

  if (req.channel_id().empty()) {
    return chirp::common::INVALID_PARAM;
  }

  // Audit 2026-11-12: membership is decided by the channel id's canonical
  // shape, not by the client-reported channel_type. The enhanced/distributed
  // stores key Redis history by channel id alone, so a "a|b" id is private
  // storage whatever type the request claims — the pair-membership gate must
  // apply to it on every read, or a non-PRIVATE type report reads a private
  // conversation's history (cross-type escalation).
  if (LooksLikePrivateChannelId(req.channel_id())) {
    if (!PrivateChannelContainsUser(req.channel_id(), authenticated_user_id)) {
      return chirp::common::AUTH_FAILED;
    }
    return chirp::common::OK;
  }

  return chirp::common::OK;
}

chirp::common::ErrorCode ValidateLogoutRequest(const chirp::auth::LogoutRequest& req,
                                               std::string_view authenticated_user_id,
                                               std::string_view authenticated_session_id) {
  if (!IsAuthenticated(authenticated_user_id)) {
    return chirp::common::AUTH_FAILED;
  }
  if (req.user_id().empty() || req.user_id() != authenticated_user_id) {
    return chirp::common::AUTH_FAILED;
  }
  if (!req.session_id().empty() && req.session_id() != authenticated_session_id) {
    return chirp::common::SESSION_EXPIRED;
  }
  return chirp::common::OK;
}

} // namespace chirp::chat
