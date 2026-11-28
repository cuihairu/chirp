/**
 * Chat view-mapping layer: translates wire forms (proto messages / metadata /
 * reactions) into view objects for the UI store. Pure functions, no framework,
 * no side effects; connection and store orchestration stay in chat_api.ts and
 * only parsing happens here.
 */
import {
  AchievementMetadata,
  ChatMessage,
  CoordMetadata,
  GuildRecruitMetadata,
  ItemMetadata,
  MessageReaction,
  MsgType,
  PartyRecruitMetadata,
  Priority,
  SkillMetadata,
  TradeMetadata,
} from '@chirp/proto/chat';
import {
  conversationOf,
  type AchievementView,
  type ChatMessageView,
  type CoordView,
  type GuildRecruitView,
  type ItemView,
  type MessageReactionView,
  type PartyRecruitView,
  type SkillView,
  type TradeView,
} from '../state/models';

export interface ChannelRef {
  key: string;
  kind: 'private' | 'group';
  channelId: string;
  peerId: string;
}

export const decodeText = (bytes: Uint8Array): string => new TextDecoder().decode(bytes);

/**
 * System-level message surface (P0 message display): marquee = PRIORITY_URGENT
 * plus ttl_seconds > 0 (scrolls at the top of the screen, new replaces old);
 * system announce popup = PRIORITY_HIGH (maintenance notices, server-wide
 * rewards). Other priorities render as normal bubbles and produce no
 * system-surface events.
 */
export interface SystemSurface {
  type: 'marquee' | 'announce';
  content: string;
  /** Marquee display duration (seconds); announce has no duration semantics and is always 0. */
  ttlSeconds: number;
  messageId: string;
}

export const systemSurfaceOf = (msg: ChatMessage): SystemSurface | null => {
  if (msg.priority === Priority.PRIORITY_HIGH) {
    return { type: 'announce', content: decodeText(msg.content), ttlSeconds: 0, messageId: msg.messageId };
  }
  if (msg.priority === Priority.PRIORITY_URGENT && msg.ttlSeconds > 0) {
    return {
      type: 'marquee',
      content: decodeText(msg.content),
      ttlSeconds: msg.ttlSeconds,
      messageId: msg.messageId,
    };
  }
  return null;
};

// Coordinate-card parsing: non-COORD_LINK, or metadata that fails to parse / lacks map_id, is always undefined
// (the bubble renders plain text), matching the server's ValidateCoordMetadata rejection contract.
const coordViewOf = (msg: ChatMessage): CoordView | undefined => {
  if (msg.msgType !== MsgType.COORD_LINK || msg.metadata.length === 0) return undefined;
  let coord: CoordMetadata;
  try {
    coord = CoordMetadata.decode(msg.metadata);
  } catch {
    return undefined;
  }
  if (!coord.mapId) return undefined;
  return { mapId: coord.mapId, x: coord.x, y: coord.y, z: coord.z, label: coord.label };
};

// Item-card parsing: non-ITEM_LINK, or metadata that fails to parse / lacks item_id, is always undefined
// (the bubble renders plain text), matching the server's ValidateItemMetadata rejection contract.
const itemViewOf = (msg: ChatMessage): ItemView | undefined => {
  if (msg.msgType !== MsgType.ITEM_LINK || msg.metadata.length === 0) return undefined;
  let item: ItemMetadata;
  try {
    item = ItemMetadata.decode(msg.metadata);
  } catch {
    return undefined;
  }
  if (!item.itemId) return undefined;
  return {
    itemId: item.itemId,
    itemName: item.itemName,
    quality: item.quality,
    iconUrl: item.iconUrl,
    count: item.count,
    attrs: item.attrs,
  };
};

// Achievement-card parsing: non-ACHIEVEMENT, or metadata that fails to parse / lacks achievement_id, is
// undefined (the bubble renders plain text), matching the server's ValidateAchievementMetadata rejection contract.
const achievementViewOf = (msg: ChatMessage): AchievementView | undefined => {
  if (msg.msgType !== MsgType.ACHIEVEMENT || msg.metadata.length === 0) return undefined;
  let achievement: AchievementMetadata;
  try {
    achievement = AchievementMetadata.decode(msg.metadata);
  } catch {
    return undefined;
  }
  if (!achievement.achievementId) return undefined;
  return {
    achievementId: achievement.achievementId,
    achievementName: achievement.achievementName,
    description: achievement.description,
    iconUrl: achievement.iconUrl,
    rarity: achievement.rarity,
  };
};

// Trade-status card (P1 TRADE_STATUS): parsing contract matches the server validation gate — not
// TRADE_STATUS, or empty/unparseable metadata, or a missing trade_id, does not become a card.
const tradeViewOf = (msg: ChatMessage): TradeView | undefined => {
  if (msg.msgType !== MsgType.TRADE_STATUS || msg.metadata.length === 0) return undefined;
  let trade: TradeMetadata;
  try {
    trade = TradeMetadata.decode(msg.metadata);
  } catch {
    return undefined;
  }
  if (!trade.tradeId) return undefined;
  return {
    tradeId: trade.tradeId,
    status: trade.status,
    amount: trade.amount,
    itemName: trade.itemName,
    itemCount: trade.itemCount,
  };
};

// Recruit-card parsing (P1 GUILD_RECRUIT/PARTY_RECRUIT): parsing contract matches the server validation
// gate — wrong type, or empty/unparseable metadata, or a missing id, does not become a card.
const guildRecruitViewOf = (msg: ChatMessage): GuildRecruitView | undefined => {
  if (msg.msgType !== MsgType.GUILD_RECRUIT || msg.metadata.length === 0) return undefined;
  let guild: GuildRecruitMetadata;
  try {
    guild = GuildRecruitMetadata.decode(msg.metadata);
  } catch {
    return undefined;
  }
  if (!guild.guildId) return undefined;
  return {
    guildId: guild.guildId,
    guildName: guild.guildName,
    level: guild.level,
    memberCount: guild.memberCount,
    maxMembers: guild.maxMembers,
    description: guild.description,
  };
};

const partyRecruitViewOf = (msg: ChatMessage): PartyRecruitView | undefined => {
  if (msg.msgType !== MsgType.PARTY_RECRUIT || msg.metadata.length === 0) return undefined;
  let party: PartyRecruitMetadata;
  try {
    party = PartyRecruitMetadata.decode(msg.metadata);
  } catch {
    return undefined;
  }
  if (!party.partyId) return undefined;
  return {
    partyId: party.partyId,
    dungeonName: party.dungeonName,
    needed: party.needed,
    current: party.current,
    leaderName: party.leaderName,
  };
};

// Skill-card parsing (P1 SKILL_LINK): parsing contract matches the server validation gate — not
// SKILL_LINK, or empty/unparseable metadata, or a missing skill_id, does not become a card.
const skillViewOf = (msg: ChatMessage): SkillView | undefined => {
  if (msg.msgType !== MsgType.SKILL_LINK || msg.metadata.length === 0) return undefined;
  let skill: SkillMetadata;
  try {
    skill = SkillMetadata.decode(msg.metadata);
  } catch {
    return undefined;
  }
  if (!skill.skillId) return undefined;
  return {
    skillId: skill.skillId,
    skillName: skill.skillName,
    level: skill.level,
    iconUrl: skill.iconUrl,
    description: skill.description,
  };
};

export const toView = (msg: ChatMessage, channel: ChannelRef): ChatMessageView => ({
  messageId: msg.messageId,
  senderId: msg.senderId,
  channelKey: channel.key,
  channelType: msg.channelType,
  channelId: msg.channelId,
  content: decodeText(msg.content),
  timestamp: msg.timestamp,
  pending: false,
  replyToMessageId: msg.replyToMessageId || undefined,
  coord: coordViewOf(msg),
  item: itemViewOf(msg),
  achievement: achievementViewOf(msg),
  skill: skillViewOf(msg),
  trade: tradeViewOf(msg),
  guildRecruit: guildRecruitViewOf(msg),
  partyRecruit: partyRecruitViewOf(msg),
  priority: msg.priority,
  ttlSeconds: msg.ttlSeconds,
  senderKind: msg.senderKind,
});

export const toReactionView = (reaction: MessageReaction, selfId: string): MessageReactionView => ({
  emoji: reaction.emoji,
  count: reaction.count,
  mine: reaction.reactedByMe || reaction.userIds.includes(selfId),
});

/** ChannelRef for a stored conversation key; private peers resolve via privatePeerId. */
export const channelRefOf = (key: string, selfId: string): ChannelRef => {
  const { kind, channelId } = conversationOf(key);
  return {
    key,
    kind,
    channelId,
    peerId: kind === 'group' ? channelId : privatePeerId(channelId, selfId),
  };
};

/** Private peer id from a sorted-pair channel id ("a|b" → the other side). */
export const privatePeerId = (channelId: string, selfId: string): string =>
  channelId.split('|').find((id) => id !== selfId) ?? channelId;
