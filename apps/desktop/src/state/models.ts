import { ChannelType, Priority, SenderKind } from '@chirp/proto/chat';

/**
 * UI-layer models. Channel keys are local-only: the server keys private
 * history by the sorted "a|b" pair and groups by group id, and the app needs
 * one namespace for conversations across both.
 */

export type ConversationKind = 'private' | 'group';

export interface Conversation {
  kind: ConversationKind;
  /** 'p:' + sorted pair for private, 'g:' + group id for groups. */
  key: string;
  /** Server-side channel id ('a|b' or group id). */
  channelId: string;
  /** Peer user id (private) or group id (group). */
  peerId: string;
  title: string;
  /** Group owner (groups only) — gates the kick affordance in the UI. */
  ownerId?: string;
  /** Temp channel expiry instant (epoch ms); absent = permanent group. After it expires the server removes it and it disappears locally on the next roster refresh. */
  expiresAt?: number;
  /** Tail of the conversation, kept in sync by message_store. */
  lastMessagePreview?: string;
  lastMessageAt?: number;
  /** Local unread badge count; bumps on notifies outside the open channel. */
  unreadLocal: number;
}

export interface MessageReactionView {
  /** Unicode emoji. */
  emoji: string;
  count: number;
  /** Whether the logged-in user is among the reactors. */
  mine: boolean;
}

/** Coordinate card (P1 COORD_LINK): tap to copy "x, y[, z]". */
export interface CoordView {
  mapId: string;
  x: number;
  y: number;
  z: number;
  label: string;
}

/** Item link card (P0 ITEM_LINK): tap to open the detail dialog. */
export interface ItemView {
  itemId: string;
  itemName: string;
  /** Quality 0 white / 1 green / 2 blue / 3 purple / 4 orange; unknown out-of-enum values render as white (forward compatible). */
  quality: number;
  iconUrl: string;
  count: number;
  attrs: Record<string, string>;
}

/** Achievement share card (P1 ACHIEVEMENT): icon + name + rarity + description. */
export interface AchievementView {
  achievementId: string;
  achievementName: string;
  description: string;
  iconUrl: string;
  /** Rarity 0 common / 1 uncommon / 2 rare / 3 epic / 4 legendary; unknown out-of-enum values render as common. */
  rarity: number;
}

/** Trade status card (P1 TRADE_STATUS): id + status + amount + item summary. */
export interface TradeView {
  tradeId: string;
  /** Display text (proto convention CREATED/ACCEPTED/COMPLETED/CANCELLED; unknown values render verbatim). */
  status: string;
  amount: number;
  itemName: string;
  itemCount: number;
}

/** Guild recruit card (P1 GUILD_RECRUIT): name + level + headcount + blurb. */
export interface GuildRecruitView {
  guildId: string;
  guildName: string;
  level: number;
  memberCount: number;
  /** Member cap; 0 = do not display. */
  maxMembers: number;
  /** Recruitment blurb (optional). */
  description: string;
}

/** Party recruit card (P1 PARTY_RECRUIT): dungeon + headcount need + leader. */
export interface PartyRecruitView {
  partyId: string;
  dungeonName: string;
  needed: number;
  /** Currently grouped member count; 0 = do not display. */
  current: number;
  leaderName: string;
}

/** Skill link card (P1 SKILL_LINK): icon + name + level + description. */
export interface SkillView {
  skillId: string;
  skillName: string;
  /** Skill level; 0 = do not display. */
  level: number;
  iconUrl: string;
  description: string;
}

export interface ChatMessageView {
  /** Server message id; optimistic sends carry a local id until confirmed. */
  messageId: string;
  /** Present while the message is an optimistic placeholder. */
  clientId?: string;
  senderId: string;
  channelKey: string;
  channelType: ChannelType;
  channelId: string;
  /** Decoded text (phase one is TEXT-only). */
  content: string;
  timestamp: number;
  /** Optimistic, not yet acknowledged by a SEND_MESSAGE_RESP. */
  pending: boolean;
  /** Server rejected the send (RESP code != OK). */
  failed?: boolean;
  /** Rejection reason detail: 'muted'/'dm_restricted' surface their
   *  specific bubble hints. */
  failureReason?: 'muted' | 'dm_restricted';
  /** TARGET_OFFLINE is still a delivery: queued server-side. */
  queuedOffline?: boolean;
  edited?: boolean;
  deleted?: boolean;
  /** Quoted parent message id (P1 reply); absent = not a reply. */
  replyToMessageId?: string;
  /** Coordinate card (P1 COORD_LINK); absent = plain text bubble. */
  coord?: CoordView;
  /** Item link card (P0 ITEM_LINK); absent = plain text bubble. */
  item?: ItemView;
  /** Achievement share card (P1 ACHIEVEMENT); absent = plain text bubble. */
  achievement?: AchievementView;
  /** Skill link card (P1 SKILL_LINK); absent = plain text bubble. */
  skill?: SkillView;
  /** Trade status card (P1 TRADE_STATUS); absent = plain text bubble. */
  trade?: TradeView;
  /** Guild recruit card (P1 GUILD_RECRUIT); absent = plain text bubble. */
  guildRecruit?: GuildRecruitView;
  /** Party recruit card (P1 PARTY_RECRUIT); absent = plain text bubble. */
  partyRecruit?: PartyRecruitView;
  // P0 message display: three wire fields passed through (ChatMessage priority/ttl_seconds/sender_kind).
  // Defaults (proto3 zero values) = ordinary player, ordinary priority, no marquee duration.
  priority?: Priority;
  ttlSeconds?: number;
  senderKind?: SenderKind;
  /** Emoji → aggregate, updated by reaction RESP/notify. */
  reactions?: Record<string, MessageReactionView>;
}

export const PRIVATE_PREFIX = 'p:';
export const GROUP_PREFIX = 'g:';

export const privateKey = (a: string, b: string): string =>
  PRIVATE_PREFIX + [a, b].sort().join('|');

export const groupKey = (groupId: string): string => GROUP_PREFIX + groupId;

export function conversationOf(key: string): { kind: ConversationKind; channelId: string } {
  if (key.startsWith(PRIVATE_PREFIX)) {
    return { kind: 'private', channelId: key.slice(PRIVATE_PREFIX.length) };
  }
  return { kind: 'group', channelId: key.slice(GROUP_PREFIX.length) };
}

export const channelTypeOf = (kind: ConversationKind): ChannelType =>
  kind === 'private' ? ChannelType.PRIVATE : ChannelType.GUILD;
