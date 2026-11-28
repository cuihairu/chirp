import {
  ChannelType,
  ChatMessage,
  CoordMetadata,
  ItemMetadata,
  AchievementMetadata,
  TradeMetadata,
  GuildRecruitMetadata,
  PartyRecruitMetadata,
  SkillMetadata,
  GroupInfo,
  GroupMemberAliasUpdatedNotify,
  GroupMemberKickedNotify,
  GroupMemberMutedNotify,
  ReportMessageResponse,
  MessageAck,
  MessageDeletedNotify,
  MessageEditedNotify,
  MessageReadNotify,
  MsgType,
  ReactionAddedNotify,
  ReactionRemovedNotify,
  SearchMessageResponse,
  SetGroupMuteResponse,
  SetMemberAliasResponse,
  type SendMessageRequest,
  TypingIndicator,
} from '@chirp/proto/chat';
import { ErrorCode } from '@chirp/proto/common';
import { MsgID } from '@chirp/proto/gateway';
import { DevicesPresenceNotify } from '@chirp/proto/auth';
import type { ConnStatus } from '@chirp/app-protocol/chirp_client';
import type { PipelineConnection } from '@chirp/app-protocol/chat_pipeline';
import { RequestError } from '@chirp/app-protocol/errors';
import { WordFilterSync } from '@chirp/app-protocol/word_filter_sync';
import {
  ADD_REACTION,
  CREATE_GROUP,
  DELETE_MESSAGE,
  EDIT_MESSAGE,
  GET_DM_RESTRICTION,
  GET_GROUP_MEMBERS,
  GET_HISTORY,
  GET_USER_GROUPS,
  INVITE_TO_GROUP,
  KICK_MEMBER,
  LEAVE_GROUP,
  LOGIN,
  LOGOUT,
  MARK_READ,
  REPORT_MESSAGE,
  REMOVE_REACTION,
  SEARCH_MESSAGE,
  SEND_MESSAGE,
  SET_DM_RESTRICTION,
  SET_GROUP_MUTE,
  SET_MEMBER_ALIAS,
  type MessageSpec,
} from '@chirp/app-protocol/msg_map';
import {
  channelTypeOf,
  groupKey,
  privateKey,
  type ChatMessageView,
  type Conversation,
} from '../state/models';
import {
  addPendingMessage,
  appendMessage,
  applyDeleteById,
  applyEditById,
  applyReaction,
  clearChannel,
  failPendingMessage,
  prependHistory,
  setReadCursor,
  setLoadingHistory,
  setHasMore,
  setReaction,
  type MessageState,
} from '../state/message_store';
import type { Store } from '../state/store';
import { patch } from '../state/store';
import { bumpUnread, removeConversation, touchConversation, upsertConversation, type ConversationState } from '../state/conversation_store';
import { clearTyping, setTyping, type TypingState } from '../state/typing_store';
import {
  applyPresenceList,
  resetOnlineDevices,
  type OnlineDevicesState,
} from '../state/online_devices_store';
import type { AuthState } from '../state/auth_store';

/**
 * Structural subset of ChirpClient so tests can inject a fake; the real
 * client satisfies it as-is.
 */
export interface ChatConnection {
  connect(): Promise<void>;
  disconnect(): void;
  resetBackoff(): void;
  request<Req, Resp>(
    spec: MessageSpec<Req, Resp>,
    req: Partial<Req>,
    timeoutMs?: number,
  ): Promise<Resp>;
  send(msgId: MsgID, body: Uint8Array): void;
  onNotify(msgId: MsgID, handler: (body: Uint8Array) => void): () => void;
  onStatus(listener: (status: ConnStatus) => void): () => void;
  heartbeatNow(): void;
  readonly status: ConnStatus;
  readonly kicked: boolean;
}

export interface ChatApiDeps {
  conn: ChatConnection;
  auth: Store<AuthState>;
  conversations: Store<ConversationState>;
  messages: Store<MessageState>;
  typing: Store<TypingState>;
  /** Multi-device presence (P0); optional so older constructions stay source-compatible. */
  onlineDevices?: Store<OnlineDevicesState>;
}

// ChatApi only wires the connection and stores internally; wire-to-view parsing lives in chat_views.ts.
// Re-exported here along the original path so existing `from './chat_api'` imports keep working.
import {
  decodeText,
  systemSurfaceOf,
  toReactionView,
  toView,
  type ChannelRef,
  type SystemSurface,
} from './chat_views';
export { channelRefOf, privatePeerId } from './chat_views';
export type { ChannelRef, SystemSurface } from './chat_views';

let pendingCounter = 0;

/**
 * Chat feature API: owns the notify→store wiring and turns request/response
 * pairs into UI mutations. Deliberately framework-free.
 */
export class ChatApi {
  private readonly conn: ChatConnection;
  private readonly auth: Store<AuthState>;
  private readonly conversations: Store<ConversationState>;
  private readonly messages: Store<MessageState>;
  private readonly typing: Store<TypingState>;
  private readonly onlineDevices: Store<OnlineDevicesState> | null;
  /** Lexicon-distribution sync (MsgID 2245-2247): the send-side pre-check follows the server lexicon. */
  private readonly wordFilter: WordFilterSync;
  /** The channel currently open on screen; it never accumulates local unread. */
  private activeChannelKey: string | null = null;
  private unsubs: Array<() => void> = [];
  /** UI hooks for live incoming messages (desktop notifications). */
  private messageListeners = new Set<
    (message: { channel: ChannelRef; fromUserId: string; content: string; messageId: string }) => void
  >();
  /** UI hooks for the system display surfaces (marquee / announce popup). */
  private systemSurfaceListeners = new Set<(surface: SystemSurface) => void>();
  // ---- Group nickname snapshots (consumed in two rendering spots: member-list rows + group-chat sender names) ----
  // groupId -> userId -> alias; a missing key means unset or cleared. Maintained by both the roster fetch
  // and the 2124 notification; subscribers (group-message sender-name mapping) re-render after changes.
  // ChatMessageView has no alias field, so the mapping goes through this local snapshot instead of changing the protocol.
  private aliasByGroup = new Map<string, Map<string, string>>();
  private aliasListeners = new Set<() => void>();

  constructor(deps: ChatApiDeps) {
    this.conn = deps.conn;
    this.auth = deps.auth;
    this.conversations = deps.conversations;
    this.messages = deps.messages;
    this.typing = deps.typing;
    this.onlineDevices = deps.onlineDevices ?? null;
    // WordFilterSync uses only request/onNotify; ChatConnection does not declare
    // onReconnecting/onReconnected (both exist on the real ChirpClient but not on test
    // stubs, where they are unused), so a narrowing cast through unknown is used.
    this.wordFilter = new WordFilterSync(deps.conn as unknown as PipelineConnection);
  }

  /** Subscribe to server pushes. Idempotent; call again after stop(). */
  start(): void {
    if (this.unsubs.length > 0) return;
    this.unsubs = [
      this.conn.onNotify(MsgID.CHAT_MESSAGE_NOTIFY, (body) => this.onChatMessage(body)),
      this.conn.onNotify(MsgID.GROUP_MEMBER_JOINED_NOTIFY, () => void this.refreshGroups()),
      this.conn.onNotify(MsgID.GROUP_MEMBER_LEFT_NOTIFY, () => void this.refreshGroups()),
      this.conn.onNotify(MsgID.GROUP_MEMBER_KICKED_NOTIFY, (body) => this.onKickedNotify(body)),
      this.conn.onNotify(MsgID.GROUP_UPDATED_NOTIFY, () => void this.refreshGroups()),
      this.conn.onNotify(MsgID.MESSAGE_READ_NOTIFY, (body) => this.onReadNotify(body)),
      this.conn.onNotify(MsgID.TYPING_INDICATOR_NOTIFY, (body) => this.onTypingNotify(body)),
      this.conn.onNotify(MsgID.REACTION_ADDED_NOTIFY, (body) => this.onReactionNotify(body, true)),
      this.conn.onNotify(MsgID.REACTION_REMOVED_NOTIFY, (body) => this.onReactionNotify(body, false)),
      this.conn.onNotify(MsgID.MESSAGE_EDITED_NOTIFY, (body) => this.onEditedNotify(body)),
      this.conn.onNotify(MsgID.MESSAGE_DELETED_NOTIFY, (body) => this.onDeletedNotify(body)),
      // Group nickname alias change notification (GROUP_MEMBER_ALIAS_UPDATED_NOTIFY 2124): consumed in two
      // rendering spots — member-list rows + group-chat message sender names.
      this.conn.onNotify(MsgID.GROUP_MEMBER_ALIAS_UPDATED_NOTIFY, (body) =>
        this.onGroupMemberAliasUpdated(body)),
      // Group mute-state change notification (GROUP_MEMBER_MUTED_NOTIFY 2252): refresh the group list,
      // so member rows can render the mute badge (GroupMember.mutedUntilTs arrives with the roster).
      this.conn.onNotify(MsgID.GROUP_MEMBER_MUTED_NOTIFY, (body) =>
        this.onGroupMemberMutedUpdated(body)),
      // Multi-device presence (P0): online/offline list changes for other sessions under the same account.
      ...(this.onlineDevices
        ? [
            this.conn.onNotify(MsgID.DEVICES_PRESENCE_NOTIFY, (body) =>
              this.onDevicesPresence(body),
            ),
          ]
        : []),
    ];
  }

  stop(): void {
    for (const off of this.unsubs) off();
    this.unsubs = [];
  }

  /**
   * Fires for every live CHAT_MESSAGE_NOTIFY after it lands in the stores —
   * used by the desktop-notification surface. Returns the unsubscribe fn.
   */
  onMessage(
    listener: (message: {
      channel: ChannelRef;
      fromUserId: string;
      content: string;
      messageId: string;
    }) => void,
  ): () => void {
    this.messageListeners.add(listener);
    return () => this.messageListeners.delete(listener);
  }

  /**
   * Fires for messages that own a system display surface (P0 message display):
   * marquee (PRIORITY_URGENT + ttl) or the announce popup (PRIORITY_HIGH).
   * Returns the unsubscribe fn.
   */
  onSystemSurface(listener: (surface: SystemSurface) => void): () => void {
    this.systemSurfaceListeners.add(listener);
    return () => this.systemSurfaceListeners.delete(listener);
  }

  setActiveChannel(key: string | null): void {
    this.activeChannelKey = key;
  }

  async login(userId: string, level = 0): Promise<ErrorCode> {
    // First entry (or a dead socket) must open the connection; already-open
    // sockets are left alone. The fake resolves instantly, the real client
    // goes idle → connecting → connected. level: client-declared game level
    // for the world-channel gate (game_chat_features P1); 0 = undeclared,
    // which is what app/companion faces stay at.
    if (this.conn.status !== 'connected') {
      await this.conn.connect();
    }
    const resp = await this.conn.request(LOGIN, {
      token: userId,
      deviceId: this.auth.get().deviceId,
      platform: 'web',
      supportsMessageAck: true,
      // Message-compression consumption surface: the GET_HISTORY decode side unwraps messages_gzip.
      supportsGzip: true,
      level,
    });
    if (resp.code === 0) {
      patch(this.auth, { userId, loggedIn: true, kicked: false });
      this.conn.resetBackoff();
      // Multi-device presence (P0): the login response carries the initial list of other online devices (self excluded server-side).
      if (this.onlineDevices) {
        resetOnlineDevices(this.onlineDevices);
        applyPresenceList(this.onlineDevices, resp.onlineDevices, Date.now());
      }
      this.start();
      // Lexicon-distribution sync: subscribe to 2247 + a conditional GET (failure is silent — the fallback lexicon keeps working,
      // fetched again at next login/reconnect). Unsubscribe before re-subscribing on re-login to avoid duplicates.
      this.wordFilter.stop();
      this.wordFilter.start();
      void this.wordFilter.fetch();
    }
    return resp.code;
  }

  /** Server-side logout, then a plain disconnect. */
  async logout(): Promise<void> {
    const userId = this.auth.get().userId;
    try {
      if (userId) {
        await this.conn.request(LOGOUT, { userId });
      }
    } catch {
      // The disconnect below is what matters; a failed LOGOUT is harmless.
    }
    this.stop();
    this.wordFilter.stop();
    this.conn.disconnect();
    if (this.onlineDevices) {
      resetOnlineDevices(this.onlineDevices);
    }
    patch(this.auth, { userId: null, loggedIn: false, kicked: false });
  }

  /**
   * Optimistic send: the message goes on screen immediately and is replaced
   * (or failed) by the SEND_MESSAGE_RESP. TARGET_OFFLINE is NOT a failure —
   * the server already queued the message for the recipient. A reply carries
   * the quoted parent id (empty = not a reply, field stays off the wire).
   */
  async sendMessage(
    channel: ChannelRef,
    text: string,
    replyToMessageId?: string,
    coord?: { mapId: string; x: number; y: number; z: number; label?: string },
    item?: {
      itemId: string;
      itemName: string;
      quality?: number;
      iconUrl?: string;
      count?: number;
      attrs?: Record<string, string>;
    },
    achievement?: {
      achievementId: string;
      achievementName: string;
      description?: string;
      iconUrl?: string;
      rarity?: number;
    },
    trade?: {
      tradeId: string;
      status?: string;
      amount?: number;
      itemName?: string;
      itemCount?: number;
    },
    guildRecruit?: {
      guildId: string;
      guildName?: string;
      level?: number;
      memberCount?: number;
      maxMembers?: number;
      description?: string;
    },
    partyRecruit?: {
      partyId: string;
      dungeonName?: string;
      needed?: number;
      current?: number;
      leaderName?: string;
    },
    skill?: {
      skillId: string;
      skillName?: string;
      level?: number;
      iconUrl?: string;
      description?: string;
    },
  ): Promise<void> {
    const senderId = this.auth.get().userId;
    if (!senderId) return;
    // Send-side pre-check (lexicon-distribution sync): REPLACE rewrites in place before send, REJECT blocks.
    // The bubble shows the text actually sent — what the user sees locally matches what is live/on the server.
    const contentBytes = new TextEncoder().encode(text);
    // Partial matches the pre-refactor conn.request input surface (unset fields stay unset, are not sent).
    // Coordinate link (P1 COORD_LINK): a coord argument switches to COORD_LINK and puts the coordinates into metadata.
    const wire: Partial<SendMessageRequest> = {
      senderId,
      // Group sends MUST leave receiver empty (chat_validation.cc rejects it).
      receiverId: channel.kind === 'private' ? channel.peerId : '',
      channelType: channelTypeOf(channel.kind),
      channelId: channel.channelId,
      msgType: coord
        ? MsgType.COORD_LINK
        : item
          ? MsgType.ITEM_LINK
          : achievement
            ? MsgType.ACHIEVEMENT
            : trade
              ? MsgType.TRADE_STATUS
              : guildRecruit
                ? MsgType.GUILD_RECRUIT
                : partyRecruit
                  ? MsgType.PARTY_RECRUIT
                  : skill
                    ? MsgType.SKILL_LINK
                    : MsgType.TEXT,
      content: contentBytes,
      clientTimestamp: Date.now(),
    };
    if (replyToMessageId) wire.replyToMessageId = replyToMessageId;
    if (coord) {
      wire.metadata = CoordMetadata.encode(
        CoordMetadata.fromPartial({
          mapId: coord.mapId,
          x: coord.x,
          y: coord.y,
          z: coord.z,
          label: coord.label,
        }),
      ).finish();
    }
    // Item link (P0 ITEM_LINK): an item argument switches to ITEM_LINK and puts the item into metadata
    // (same metadata channel as coordinate links; quality/count default to 0).
    if (item) {
      wire.metadata = ItemMetadata.encode(
        ItemMetadata.fromPartial({
          itemId: item.itemId,
          itemName: item.itemName,
          quality: item.quality ?? 0,
          iconUrl: item.iconUrl,
          count: item.count,
          attrs: item.attrs,
        }),
      ).finish();
    }
    // Achievement share (P1 ACHIEVEMENT): an achievement argument switches to ACHIEVEMENT and puts the
    // achievement into metadata (same metadata channel as coordinate/item links; rarity defaults to 0).
    if (achievement) {
      wire.metadata = AchievementMetadata.encode(
        AchievementMetadata.fromPartial({
          achievementId: achievement.achievementId,
          achievementName: achievement.achievementName,
          description: achievement.description,
          iconUrl: achievement.iconUrl,
          rarity: achievement.rarity ?? 0,
        }),
      ).finish();
    }
    // Trade status (P1 TRADE_STATUS): a trade argument switches to TRADE_STATUS and puts the trade into
    // metadata (same metadata channel as coordinate/item/achievement links; amount/count default to 0).
    if (trade) {
      wire.metadata = TradeMetadata.encode(
        TradeMetadata.fromPartial({
          tradeId: trade.tradeId,
          status: trade.status,
          amount: trade.amount,
          itemName: trade.itemName,
          itemCount: trade.itemCount,
        }),
      ).finish();
    }
    // Recruit card (P1 GUILD_RECRUIT/PARTY_RECRUIT): a recruit argument switches to the corresponding
    // msg_type and puts the recruitment into metadata (same metadata channel; numeric fields default to 0).
    if (guildRecruit) {
      wire.metadata = GuildRecruitMetadata.encode(
        GuildRecruitMetadata.fromPartial({
          guildId: guildRecruit.guildId,
          guildName: guildRecruit.guildName,
          level: guildRecruit.level,
          memberCount: guildRecruit.memberCount,
          maxMembers: guildRecruit.maxMembers,
          description: guildRecruit.description,
        }),
      ).finish();
    }
    if (partyRecruit) {
      wire.metadata = PartyRecruitMetadata.encode(
        PartyRecruitMetadata.fromPartial({
          partyId: partyRecruit.partyId,
          dungeonName: partyRecruit.dungeonName,
          needed: partyRecruit.needed,
          current: partyRecruit.current,
          leaderName: partyRecruit.leaderName,
        }),
      ).finish();
    }
    // Skill link (P1 SKILL_LINK): a skill argument switches to SKILL_LINK and puts the skill into
    // metadata (same metadata channel as coordinate/item/achievement/recruit links; level defaults to 0).
    if (skill) {
      wire.metadata = SkillMetadata.encode(
        SkillMetadata.fromPartial({
          skillId: skill.skillId,
          skillName: skill.skillName,
          level: skill.level,
          iconUrl: skill.iconUrl,
          description: skill.description,
        }),
      ).finish();
    }
    // The pre-check reads/writes only content (both fields are non-default in our hands), asserted as a full message surface.
    const blocked = !this.wordFilter.onBeforeSend(wire as SendMessageRequest);
    const clientId = `pending-${Date.now().toString(36)}-${pendingCounter++}`;
    const optimistic: ChatMessageView = {
      messageId: clientId,
      clientId,
      senderId,
      channelKey: channel.key,
      channelType: channelTypeOf(channel.kind),
      channelId: channel.channelId,
      content: new TextDecoder().decode(wire.content ?? contentBytes),
      timestamp: Date.now(),
      pending: true,
      replyToMessageId: wire.replyToMessageId || undefined,
      coord: coord
        ? { mapId: coord.mapId, x: coord.x, y: coord.y, z: coord.z, label: coord.label ?? '' }
        : undefined,
      item: item
        ? {
            itemId: item.itemId,
            itemName: item.itemName,
            quality: item.quality ?? 0,
            iconUrl: item.iconUrl ?? '',
            count: item.count ?? 0,
            attrs: item.attrs ?? {},
          }
        : undefined,
      achievement: achievement
        ? {
            achievementId: achievement.achievementId,
            achievementName: achievement.achievementName,
            description: achievement.description ?? '',
            iconUrl: achievement.iconUrl ?? '',
            rarity: achievement.rarity ?? 0,
          }
        : undefined,
      trade: trade
        ? {
            tradeId: trade.tradeId,
            status: trade.status ?? '',
            amount: trade.amount ?? 0,
            itemName: trade.itemName ?? '',
            itemCount: trade.itemCount ?? 0,
          }
        : undefined,
      guildRecruit: guildRecruit
        ? {
            guildId: guildRecruit.guildId,
            guildName: guildRecruit.guildName ?? '',
            level: guildRecruit.level ?? 0,
            memberCount: guildRecruit.memberCount ?? 0,
            maxMembers: guildRecruit.maxMembers ?? 0,
            description: guildRecruit.description ?? '',
          }
        : undefined,
      partyRecruit: partyRecruit
        ? {
            partyId: partyRecruit.partyId,
            dungeonName: partyRecruit.dungeonName ?? '',
            needed: partyRecruit.needed ?? 0,
            current: partyRecruit.current ?? 0,
            leaderName: partyRecruit.leaderName ?? '',
          }
        : undefined,
      skill: skill
        ? {
            skillId: skill.skillId,
            skillName: skill.skillName ?? '',
            level: skill.level ?? 0,
            iconUrl: skill.iconUrl ?? '',
            description: skill.description ?? '',
          }
        : undefined,
    };
    addPendingMessage(this.messages, optimistic);

    let resp;
    try {
      if (blocked) {
        throw new RequestError('blocked', undefined, 'message blocked by word filter pre-check');
      }
      resp = await this.conn.request(SEND_MESSAGE, wire);
    } catch (err) {
      if (!(err instanceof RequestError)) throw err;
      failPendingMessage(this.messages, channel.key, clientId);
      return;
    }
    if (resp.code === 0 || resp.code === ErrorCode.TARGET_OFFLINE) {
      const confirmed: ChatMessageView = {
        ...optimistic,
        messageId: resp.messageId || clientId,
        pending: false,
        queuedOffline: resp.code === ErrorCode.TARGET_OFFLINE,
      };
      appendMessage(this.messages, confirmed);
      // First send to a fresh peer/group: the tail shows up in the list here.
      this.ensureConversation(channel, channel.kind === 'private' ? channel.peerId : channel.channelId);
      touchConversation(this.conversations, channel.key, text, confirmed.timestamp);
    } else {
      // Mute rejection (MUTED) and anti-harassment rejection (DM_RESTRICTED) are flagged separately so the bubble shows a
      // specific hint instead of a generic send failure.
      failPendingMessage(
        this.messages,
        channel.key,
        clientId,
        resp.code === ErrorCode.MUTED
          ? 'muted'
          : resp.code === ErrorCode.DM_RESTRICTED
            ? 'dm_restricted'
            : undefined,
      );
    }
  }

  /** Load (or page) history; oldest first, newest last. */
  async loadHistory(channel: ChannelRef, beforeTimestamp?: number): Promise<void> {
    const userId = this.auth.get().userId;
    if (!userId) return;
    setLoadingHistory(this.messages, channel.key, true);
    try {
      const resp = await this.conn.request(GET_HISTORY, {
        userId,
        channelType: channelTypeOf(channel.kind),
        channelId: channel.channelId,
        limit: 50,
        beforeTimestamp: beforeTimestamp ?? 0,
      });
      if (resp.code !== 0) return;
      setHasMore(this.messages, channel.key, resp.hasMore);
      prependHistory(
        this.messages,
        channel.key,
        resp.messages.map((m) => toView(m, channel)),
        resp.hasMore,
      );
    } finally {
      setLoadingHistory(this.messages, channel.key, false);
    }
  }

  async markRead(channel: ChannelRef, messageId = ''): Promise<void> {
    const userId = this.auth.get().userId;
    if (!userId) return;
    try {
      await this.conn.request(MARK_READ, {
        userId,
        channelType: channelTypeOf(channel.kind),
        channelId: channel.channelId,
        messageId,
        readTimestamp: Date.now(),
      });
    } catch {
      // Receipts are best-effort; the local unread badge already cleared.
    }
  }

  /** Typing is fire-and-forget (2208, no RESP); the UI does the throttling. */
  sendTyping(channel: ChannelRef, isTyping: boolean): void {
    const userId = this.auth.get().userId;
    if (!userId) return;
    this.conn.send(
      MsgID.TYPING_INDICATOR_NOTIFY,
      TypingIndicator.encode(
        TypingIndicator.fromPartial({
          channelId: channel.channelId,
          channelType: channelTypeOf(channel.kind),
          userId,
          username: userId,
          isTyping,
          timestamp: Date.now(),
        }),
      ).finish(),
    );
  }

  /** Toggle own emoji on a message; the RESP aggregate is the truth. */
  async addReaction(messageId: string, emoji: string): Promise<void> {
    const userId = this.auth.get().userId;
    if (!userId) return;
    const resp = await this.conn.request(ADD_REACTION, { messageId, userId, emoji });
    if (resp.code !== 0 || !resp.reaction) return;
    setReaction(this.messages, messageId, toReactionView(resp.reaction, userId));
  }

  async removeReaction(messageId: string, emoji: string): Promise<void> {
    const userId = this.auth.get().userId;
    if (!userId) return;
    const resp = await this.conn.request(REMOVE_REACTION, { messageId, userId, emoji });
    if (resp.code !== 0) return;
    // REMOVE_REACTION_RESP carries no aggregate; the notify is excluded for
    // the actor, so decrement locally.
    applyReaction(this.messages, messageId, emoji, true, false);
  }

  /** Edits apply locally from the RESP: the notify excludes the editor. */
  async editMessage(messageId: string, text: string): Promise<void> {
    const userId = this.auth.get().userId;
    if (!userId) return;
    const resp = await this.conn.request(EDIT_MESSAGE, {
      messageId,
      userId,
      newContent: new TextEncoder().encode(text),
      editTimestamp: Date.now(),
    });
    if (resp.code !== 0) return;
    applyEditById(this.messages, messageId, text);
  }

  /** Soft delete (is_hard_delete is admin-only server-side). */
  async deleteMessage(messageId: string): Promise<void> {
    const userId = this.auth.get().userId;
    if (!userId) return;
    const resp = await this.conn.request(DELETE_MESSAGE, {
      messageId,
      userId,
      isHardDelete: false,
    });
    if (resp.code !== 0) return;
    applyDeleteById(this.messages, messageId);
  }

  /** Group roster for the conversation list (title side-info and badges). */
  async refreshGroups(): Promise<Conversation[]> {
    const userId = this.auth.get().userId;
    if (!userId) return [];
    const resp = await this.conn.request(GET_USER_GROUPS, { userId });
    if (resp.code !== 0) return [];
    const existing = this.conversations.get().conversations;
    const rosterIds = new Set((resp.groups ?? []).map((group: GroupInfo) => group.groupId));
    // Prune group conversations against the roster: groups removed locally on leave/kick/temporary-channel expiry
    // (the server drops them lazily and stops returning them). DMs are not subject to roster pruning.
    for (const conversation of existing) {
      if (conversation.kind === 'group' && !rosterIds.has(conversation.channelId)) {
        removeConversation(this.conversations, conversation.key);
      }
    }
    const conversations = (resp.groups ?? []).map((group: GroupInfo) => {
      const key = groupKey(group.groupId);
      const prev = existing.find((c) => c.key === key);
      const expiresAt = group.expiresAt > 0 ? group.expiresAt : undefined;
      return (
        prev ? { ...prev, expiresAt } : {
          kind: 'group' as const,
          key,
          channelId: group.groupId,
          peerId: group.groupId,
          title: group.groupName,
          ownerId: group.ownerId,
          expiresAt,
          unreadLocal: 0,
        }
      );
    });
    for (const conversation of conversations) {
      upsertConversation(this.conversations, conversation);
    }
    return conversations;
  }

  /** Read the in-group nickname; empty string when unset or cleared (sender-name mapping falls back to the real name). */
  groupAliasOf(groupId: string, userId: string): string {
    return this.aliasByGroup.get(groupId)?.get(userId) ?? '';
  }

  /** Subscribe to group-nickname snapshot changes (triggered by a roster refresh or a landed 2124); returns the unsubscribe fn. */
  subscribeGroupAlias(listener: () => void): () => void {
    this.aliasListeners.add(listener);
    return () => this.aliasListeners.delete(listener);
  }

  private bumpAliasListeners(): void {
    for (const fn of this.aliasListeners) fn();
  }

  async loadGroupMembers(groupId: string) {
    const resp = await this.conn.request(GET_GROUP_MEMBERS, { groupId });
    const members = resp.code === 0 ? resp.members ?? [] : [];
    // Rebuild that group's nickname snapshot from the roster and notify group conversations to re-render sender names.
    const aliases = new Map<string, string>();
    for (const m of members) if (m.alias) aliases.set(m.userId, m.alias);
    this.aliasByGroup.set(groupId, aliases);
    this.bumpAliasListeners();
    return members;
  }

  /** INVITE adds directly server-side (no pending state) — "add member". */
  async inviteToGroup(groupId: string, targetUserId: string): Promise<ErrorCode> {
    const userId = this.auth.get().userId;
    if (!userId) return ErrorCode.SESSION_EXPIRED;
    const resp = await this.conn.request(INVITE_TO_GROUP, {
      inviterId: userId,
      groupId,
      targetUserId,
    });
    if (resp.code === 0) await this.refreshGroups();
    return resp.code;
  }

  async kickMember(groupId: string, targetUserId: string): Promise<ErrorCode> {
    const userId = this.auth.get().userId;
    if (!userId) return ErrorCode.SESSION_EXPIRED;
    const resp = await this.conn.request(KICK_MEMBER, {
      requesterId: userId,
      groupId,
      targetUserId,
    });
    if (resp.code === 0) await this.refreshGroups();
    return resp.code;
  }

  /** Leave and drop the local cache: the MEMBER_LEFT notify excludes the actor. */
  async leaveGroup(groupId: string): Promise<ErrorCode> {
    const userId = this.auth.get().userId;
    if (!userId) return ErrorCode.SESSION_EXPIRED;
    const resp = await this.conn.request(LEAVE_GROUP, { userId, groupId });
    if (resp.code === 0) {
      const key = groupKey(groupId);
      removeConversation(this.conversations, key);
      clearChannel(this.messages, key);
      if (this.activeChannelKey === key) this.activeChannelKey = null;
    }
    return resp.code;
  }

  // ---- Message search (SEARCH_MESSAGE_REQ/RESP 2248/2249) ----
  // keyword is required; the rest are optional. Returns SearchMessageResponse{code, matches[], has_more}.
  async searchMessages(
    keyword: string,
    options: {
      channelId?: string;
      contentTypes?: number[];
      beforeTimestamp?: number;
      beforeMessageId?: string;
      limit?: number;
    } = {},
  ): Promise<SearchMessageResponse> {
    const userId = this.auth.get().userId;
    if (!userId) return { code: ErrorCode.SESSION_EXPIRED, matches: [], hasMore: false };
    if (!keyword) return { code: ErrorCode.INVALID_PARAM, matches: [], hasMore: false };
    const resp = await this.conn.request(SEARCH_MESSAGE, {
      keyword,
      channelId: options.channelId ?? '',
      contentTypes: options.contentTypes ?? [],
      beforeTimestamp: options.beforeTimestamp ?? 0,
      beforeMessageId: options.beforeMessageId ?? '',
      limit: options.limit ?? 20,
    });
    return resp;
  }

  // ---- Set group nickname (SET_MEMBER_ALIAS_REQ/RESP 2122/2123) ----
  // operator sets target's display alias within group. An empty alias clears it.
  async setMemberAlias(
    groupId: string,
    targetUserId: string,
    alias: string,
  ): Promise<SetMemberAliasResponse> {
    const userId = this.auth.get().userId;
    if (!userId) return { code: ErrorCode.SESSION_EXPIRED, groupId, userId: targetUserId, alias };
    const resp = await this.conn.request(SET_MEMBER_ALIAS, {
      groupId,
      targetUserId,
      alias,
    });
    return resp;
  }

  // ---- Group mute (SET_GROUP_MUTE_REQ/RESP 2250/2251) ----
  // MODERATOR+ mutes/unmutes a member of this group. seconds=0 unmutes, cap 30 days (30*24*3600);
  // when the server returns PERMISSION_DENIED there is no second local check — the UI gates entry by role.
  async setGroupMute(
    groupId: string,
    targetUserId: string,
    seconds: number,
  ): Promise<SetGroupMuteResponse> {
    const userId = this.auth.get().userId;
    if (!userId) {
      return { code: ErrorCode.SESSION_EXPIRED, groupId, userId: targetUserId, mutedUntilTs: 0 };
    }
    const resp = await this.conn.request(SET_GROUP_MUTE, {
      groupId,
      targetUserId,
      durationSec: seconds,
    });
    return resp;
  }

  // ---- Report message (REPORT_MESSAGE_REQ/RESP 2253/2254) ----
  // Idempotent dedup by (message_id, reporter_id); reason is optional, capped at 500 code points.
  // The response echoes the message's deduplicated cumulative report count, reportCount.
  async reportMessage(
    messageId: string,
    reason = '',
  ): Promise<ReportMessageResponse> {
    if (!messageId) return { code: ErrorCode.INVALID_PARAM, messageId, reportCount: 0 };
    const resp = await this.conn.request(REPORT_MESSAGE, { messageId, reason });
    return resp;
  }

  // ---- Anti-harassment DM restriction (SET/GET_DM_RESTRICTION 2255-2258) ----
  // Receiver-side switch, off by default. When on, DMs from strangers (non-friends with no shared group) are rejected
  // with DM_RESTRICTED and the message is not persisted anywhere; the switch is server memory state and resets on restart.
  async setDmRestriction(enabled: boolean): Promise<number> {
    const resp = await this.conn.request(SET_DM_RESTRICTION, { enabled });
    return resp.code;
  }

  /** Read the switch (2257/2258): request body has no fields; returns null on unavailability/failure (rendered as default off). */
  async getDmRestriction(): Promise<boolean | null> {
    try {
      const resp = await this.conn.request(GET_DM_RESTRICTION, {});
      return resp.code === 0 ? resp.enabled : null;
    } catch {
      return null;
    }
  }

  /** 2120: someone was kicked. If it was me, forget the group locally. */
  private onKickedNotify(body: Uint8Array): void {
    let notify: GroupMemberKickedNotify;
    try {
      notify = GroupMemberKickedNotify.decode(body);
    } catch {
      return;
    }
    const key = groupKey(notify.groupId);
    if (notify.userId === this.auth.get().userId) {
      removeConversation(this.conversations, key);
      clearChannel(this.messages, key);
      if (this.activeChannelKey === key) this.activeChannelKey = null;
    } else {
      void this.refreshGroups();
    }
  }

  /** 2124: group member alias updated — fold the change into the alias
   *  snapshot (sender-name mapping) and refresh the group list (member rows).
   *  Malformed notify is silently ignored. */
  private onGroupMemberAliasUpdated(body: Uint8Array): void {
    let notify: GroupMemberAliasUpdatedNotify;
    try {
      notify = GroupMemberAliasUpdatedNotify.decode(body);
    } catch {
      return; // malformed notify: ignore
    }
    const aliases = this.aliasByGroup.get(notify.groupId);
    if (aliases) {
      // Empty string = clear: remove from the snapshot and fall back to the real name for group-chat senders. Groups whose roster is not loaded are not snapshotted.
      if (notify.alias) aliases.set(notify.userId, notify.alias);
      else aliases.delete(notify.userId);
      this.bumpAliasListeners();
    }
    void this.refreshGroups();
  }

  /** 2252: a member's mute state changed — refresh the roster so member rows
   *  re-render the muted badge / unmute entry. Malformed notify is silently
   *  ignored (same shape as the 2124 alias notify). */
  private onGroupMemberMutedUpdated(body: Uint8Array): void {
    try {
      GroupMemberMutedNotify.decode(body);
    } catch {
      return; // malformed notify: ignore
    }
    void this.refreshGroups();
  }

  async createGroup(name: string, description = '', ttlSeconds = 0): Promise<string | null> {
    const userId = this.auth.get().userId;
    if (!userId) return null;
    const resp = await this.conn.request(CREATE_GROUP, {
      creatorId: userId,
      groupName: name,
      description,
      // 0 = permanent group (proto3 zero value is not sent); temporary channels are removed by the server at expiry and disappear locally on the next roster refresh.
      ttlSeconds,
    });
    if (resp.code !== 0) return null;
    await this.refreshGroups();
    return resp.groupId;
  }

  private onChatMessage(body: Uint8Array): void {
    let msg: ChatMessage;
    try {
      msg = ChatMessage.decode(body);
    } catch {
      return;
    }
    const key =
      msg.channelType === ChannelType.PRIVATE
        ? privateKey(msg.senderId, this.auth.get().userId ?? '')
        : groupKey(msg.channelId);
    // We logged in with supportsMessageAck=true, so every live push must be
    // acked or the server rolls the delivery back into the offline queue
    // after 10s. Fire-and-forget (2209 has no response frame).
    this.conn.send(
      MsgID.MESSAGE_ACK,
      MessageAck.encode(
        MessageAck.fromPartial({
          messageId: msg.messageId,
          userId: this.auth.get().userId ?? '',
          receivedAt: Date.now(),
        }),
      ).finish(),
    );
    const channel: ChannelRef = {
      key,
      kind: msg.channelType === ChannelType.PRIVATE ? 'private' : 'group',
      channelId: msg.channelId,
      peerId: msg.channelType === ChannelType.PRIVATE ? msg.senderId : msg.channelId,
    };
    appendMessage(this.messages, toView(msg, channel));
    this.ensureConversation(
      channel,
      channel.kind === 'private' ? msg.senderId : msg.channelId,
    );
    touchConversation(this.conversations, key, decodeText(msg.content), msg.timestamp);
    if (key !== this.activeChannelKey) {
      bumpUnread(this.conversations, key);
    }
    const content = decodeText(msg.content);
    for (const listener of this.messageListeners) {
      listener({
        channel,
        fromUserId: msg.senderId,
        content,
        messageId: msg.messageId,
      });
    }
    // P0 message display: marquee/announce-popup events are independent of notification permission and the current channel.
    const surface = systemSurfaceOf(msg);
    if (surface) {
      for (const listener of this.systemSurfaceListeners) listener(surface);
    }
  }

  /**
   * A private message from someone we never talked to joins the list here:
   * the server has no private-conversation listing API (P1 aggregation is
   * the authoritative fix), so the client fills the gap locally.
   */
  private ensureConversation(channel: ChannelRef, title: string): void {
    const exists = this.conversations.get().conversations.some((c) => c.key === channel.key);
    if (!exists) {
      upsertConversation(this.conversations, {
        kind: channel.kind,
        key: channel.key,
        channelId: channel.channelId,
        peerId: channel.peerId,
        title,
        unreadLocal: 0,
      });
    }
  }

  private onReadNotify(body: Uint8Array): void {
    let notify: MessageReadNotify;
    try {
      notify = MessageReadNotify.decode(body);
    } catch {
      return;
    }
    const selfId = this.auth.get().userId ?? '';
    if (notify.readerUserId === selfId) return; // own echoes are meaningless
    const key =
      notify.channelType === ChannelType.PRIVATE
        ? privateKey(notify.readerUserId, selfId)
        : groupKey(notify.channelId);
    setReadCursor(this.messages, key, notify.readerUserId, notify.messageId);
  }

  private onTypingNotify(body: Uint8Array): void {
    let indicator: TypingIndicator;
    try {
      indicator = TypingIndicator.decode(body);
    } catch {
      return;
    }
    const selfId = this.auth.get().userId ?? '';
    if (indicator.userId === selfId) return;
    const key =
      indicator.channelType === ChannelType.PRIVATE
        ? privateKey(indicator.userId, selfId)
        : groupKey(indicator.channelId);
    if (indicator.isTyping) setTyping(this.typing, key, indicator.userId, Date.now());
    else clearTyping(this.typing, key, indicator.userId);
  }

  private onReactionNotify(body: Uint8Array, added: boolean): void {
    let notify: ReactionAddedNotify | ReactionRemovedNotify;
    try {
      notify = added
        ? ReactionAddedNotify.decode(body)
        : ReactionRemovedNotify.decode(body);
    } catch {
      return;
    }
    applyReaction(this.messages, notify.messageId, notify.emoji, notify.userId === this.auth.get().userId, added);
  }

  private onEditedNotify(body: Uint8Array): void {
    let notify: MessageEditedNotify;
    try {
      notify = MessageEditedNotify.decode(body);
    } catch {
      return;
    }
    applyEditById(this.messages, notify.messageId, decodeText(notify.newContent));
  }

  private onDeletedNotify(body: Uint8Array): void {
    let notify: MessageDeletedNotify;
    try {
      notify = MessageDeletedNotify.decode(body);
    } catch {
      return;
    }
    applyDeleteById(this.messages, notify.messageId);
  }

  /** Multi-device presence (P0): list-change events -> store (malformed packets are dropped). */
  private onDevicesPresence(body: Uint8Array): void {
    if (!this.onlineDevices) return;
    let notify: DevicesPresenceNotify;
    try {
      notify = DevicesPresenceNotify.decode(body);
    } catch {
      return;
    }
    applyPresenceList(this.onlineDevices, notify.devices, Date.now());
  }
}


/** Build a ChatConnection from a real client (marker for the wiring site). */
export const asConnection = (client: ChatConnection): ChatConnection => client;
