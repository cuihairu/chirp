#pragma once

#include <cstddef>
#include <string_view>
#include <vector>

#include "proto/auth.pb.h"
#include "proto/chat.pb.h"
#include "proto/common.pb.h"

namespace chirp::chat {

bool PrivateChannelContainsUser(std::string_view channel_id, std::string_view user_id);

// True when channel_id is the canonical private shape the service itself
// mints: exactly one '|', both sides non-empty ("alice|bob"). '|' is the
// reserved private-channel separator, so this shape decides which storage
// namespace a channel id belongs to — reads key permissions off the shape,
// never off the client-reported channel_type.
bool LooksLikePrivateChannelId(std::string_view channel_id);

// Parses a comma-separated channel-type list ("private,guild") for the CLI
// flags that take a channel allowlist. Tokens are trimmed and case-folded;
// unknown tokens are dropped (a typo therefore narrows the list instead of
// silently widening it). An empty list parses to an empty vector, which the
// callers treat as "nothing allowed" (fail-closed).
std::vector<ChannelType> ParseChannelTypeList(std::string_view csv);

// True when `type` is in `list`; an empty list matches nothing.
bool ChannelTypeInList(const std::vector<ChannelType>& list, ChannelType type);

// Per-channel content cap in Unicode code points (what a player perceives as
// "characters"), not UTF-8 bytes: CJK text is 3 bytes per char. 0 = uncapped.
size_t MaxContentChars(ChannelType type);

// Rejects over-long content with CONTENT_TOO_LONG. Called inside
// ValidateSendMessageRequest, so both binary forms enforce it.
chirp::common::ErrorCode ValidateContentLength(const SendMessageRequest& req);

// Coordinate link (P1 COORD_LINK): the metadata must parse as CoordMetadata
// and map_id must be non-empty, else INVALID_PARAM. Applies to COORD_LINK
// only -- other msg_type metadata passes through untouched (the protocol
// layer does not validate payloads of disabled message types).
chirp::common::ErrorCode ValidateCoordMetadata(const SendMessageRequest& req);

// Item link (P0 ITEM_LINK): the metadata must parse as ItemMetadata and
// item_id must be non-empty, else INVALID_PARAM. Same layer and contract as
// the coordinate link -- other msg_type metadata passes through untouched.
chirp::common::ErrorCode ValidateItemMetadata(const SendMessageRequest& req);

// Achievement share (P1 ACHIEVEMENT): the metadata must parse as
// AchievementMetadata and achievement_id must be non-empty, else
// INVALID_PARAM. Same layer and contract as the coordinate/item links.
chirp::common::ErrorCode ValidateAchievementMetadata(const SendMessageRequest& req);

// Trade status (P1 TRADE_STATUS): the metadata must parse as TradeMetadata
// and trade_id must be non-empty, else INVALID_PARAM. Same layer and
// contract as the coordinate/item/achievement links; status is display text
// and its enum is not locked down (new status values must not be blocked by
// an older server).
chirp::common::ErrorCode ValidateTradeMetadata(const SendMessageRequest& req);

// Recruit cards (P1 GUILD_RECRUIT/PARTY_RECRUIT): the metadata must parse
// as the corresponding Metadata and guild_id/party_id must be non-empty,
// else INVALID_PARAM. Same layer and contract as the
// coordinate/item/achievement/trade links.
chirp::common::ErrorCode ValidateRecruitMetadata(const SendMessageRequest& req);

// Skill link (P1 SKILL_LINK): the metadata must parse as SkillMetadata and
// skill_id must be non-empty, else INVALID_PARAM. Same layer and contract as
// the coordinate/item/achievement/trade links and recruit cards.
chirp::common::ErrorCode ValidateSkillMetadata(const SendMessageRequest& req);

chirp::common::ErrorCode ValidateSendMessageRequest(const SendMessageRequest& req,
                                                    std::string_view authenticated_user_id);

chirp::common::ErrorCode ValidateGetHistoryRequest(const GetHistoryRequest& req,
                                                   std::string_view authenticated_user_id);

chirp::common::ErrorCode ValidateLogoutRequest(const chirp::auth::LogoutRequest& req,
                                               std::string_view authenticated_user_id,
                                               std::string_view authenticated_session_id);

} // namespace chirp::chat
