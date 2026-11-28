import LogoutIcon from '@mui/icons-material/Logout';
import {
  Box,
  Button,
  Snackbar,
  Stack,
  Toolbar,
  Tooltip,
  Typography,
} from '@mui/material';
import { useEffect, useMemo, useState } from 'react';
import { PresenceStatus } from '@chirp/proto/social';
import type { ChannelRef } from '../api/chat_api';
import type { SystemSurface } from '../api/chat_api';
import { conversationOf, groupKey, privateKey, type Conversation } from '../state/models';
import { clearUnread, upsertConversation } from '../state/conversation_store';
import { useStoreValue } from '../state/store';
import type { Services } from '../api/services';
import ChatPanel from './ChatPanel';
import Rail from './Rail';
import SearchDialog from './SearchDialog';
import MarqueeStrip from './MarqueeStrip';
import SystemAnnounceDialog from './SystemAnnounceDialog';
import {
  CreateGroupDialog,
  DevicesDialog,
  GroupManageDialog,
  PartyDialog,
  VoiceDialog,
} from './Dialogs';
import { ensureNotifyPermission, fireNotify, shouldNotifyFor } from './notify';

/**
 * Main window: left rail (conversations/friends/entries) + chat panel on the
 * right + feature dialogs. After login, the three experimental planes
 * social/party/voice each best-effort log in (silent degrade when down, same
 * contract as web_companion).
 */
export default function MainWindow(props: {
  services: Services;
  onSignOut: () => void;
}) {
  const { services, onSignOut } = props;
  const { api, socialApi, partyApi, voiceApi } = services;
  const authState = useStoreValue(services.auth);
  const conversations = useStoreValue(services.conversations);
  const selfId = authState.userId ?? '';
  const [activeKey, setActiveKey] = useState<string | null>(null);
  const [groupDialogOpen, setGroupDialogOpen] = useState(false);
  const [manageGroup, setManageGroup] = useState<{ id: string; name: string } | null>(null);
  const [partyOpen, setPartyOpen] = useState(false);
  const [voiceOpen, setVoiceOpen] = useState(false);
  const [devicesOpen, setDevicesOpen] = useState(false);
  const [searchOpen, setSearchOpen] = useState(false);
  // P0 message display: marquee (URGENT+ttl) and system announce dialog (HIGH),
  // single-slot display — a new event replaces the current slot, no stacking;
  // independent of notification permission and of the currently open conversation.
  const [marquee, setMarquee] = useState<SystemSurface | null>(null);
  const [announce, setAnnounce] = useState<SystemSurface | null>(null);
  useEffect(() => {
    return api.onSystemSurface((surface) => {
      if (surface.type === 'marquee') setMarquee(surface);
      else setAnnounce(surface);
    });
  }, [api]);
  const [planeUp, setPlaneUp] = useState({ social: false, party: false, voice: false });
  const friends = useStoreValue(services.friends);

  // presence broadcasts to friends only: friends met after login missed the
  // earlier broadcasts, so whenever the roster changes, actively pull batch
  // online status to fill the gap.
  useEffect(() => {
    if (!socialApi || friends.friends.length === 0) return;
    void socialApi.pullPresence(friends.friends);
  }, [socialApi, friends.friends]);

  // Login bootstrap: pull the group list once. Group entries in the conversation
  // list can't rely only on create/invite notifications — after a re-login those
  // notifications were missed, so without an active pull groups go missing.
  useEffect(() => {
    void api.refreshGroups();
  }, [api]);

  // Friend-online toast (3029) and toggle (3025/3027): the api layer already
  // de-dupes self/outside-roster cases; single-slot display here — a new event
  // replaces the current toast, no stacking.
  const [friendToast, setFriendToast] = useState<{
    userId: string;
    status: PresenceStatus;
    statusMessage: string;
  } | null>(null);
  useEffect(() => {
    if (!socialApi) return;
    return socialApi.onFriendOnline((userId, status, statusMessage) =>
      setFriendToast({ userId, status, statusMessage }),
    );
  }, [socialApi]);

  const [onlineNotifyOn, setOnlineNotifyOn] = useState<boolean | null>(null);
  useEffect(() => {
    if (!socialApi || !planeUp.social) return;
    void socialApi.getNotifyPrefs().then((value) => {
      if (value !== null) setOnlineNotifyOn(value);
    });
  }, [socialApi, planeUp.social]);

  // Anti-harassment DM restriction (2255-2257): top-bar toggle, same shape as
  // the online-notification toggle — fetch current value on login (unavailable
  // returns null, render as default off with a disabled button), clicking issues
  // SET (silently fails).
  const [dmRestrictionOn, setDmRestrictionOn] = useState<boolean | null>(null);
  useEffect(() => {
    void api.getDmRestriction().then((value) => {
      if (value !== null) setDmRestrictionOn(value);
    });
  }, [api]);

  const toggleDmRestriction = (): void => {
    if (dmRestrictionOn === null) return;
    const next = !dmRestrictionOn;
    setDmRestrictionOn(next);
    void api.setDmRestriction(next);
  };

  // Experimental plane logins: each plane degrades independently (unreachable →
  // hide the corresponding feature surface).
  useEffect(() => {
    const userId = services.auth.get().userId;
    if (!userId) return;
    if (socialApi) {
      socialApi
        .login(userId)
        .then((ok) => setPlaneUp((prev) => ({ ...prev, social: ok })))
        .catch(() => setPlaneUp((prev) => ({ ...prev, social: false })));
    }
    if (partyApi) {
      partyApi
        .login(userId)
        .then((ok) => setPlaneUp((prev) => ({ ...prev, party: ok })))
        .catch(() => setPlaneUp((prev) => ({ ...prev, party: false })));
    }
    if (voiceApi) {
      voiceApi
        .login(userId)
        .then((ok) => setPlaneUp((prev) => ({ ...prev, voice: ok })))
        .catch(() => setPlaneUp((prev) => ({ ...prev, voice: false })));
    }
  }, [socialApi, partyApi, voiceApi]);

  // Desktop notifications: user grants permission once (no auto-prompt); after
  // that, send system notifications for live messages that come in while the
  // window is not on screen.
  const [notifyOn, setNotifyOn] = useState(false);
  useEffect(() => {
    return api.onMessage((message) => {
      if (!notifyOn) return;
      if (!shouldNotifyFor(document.hidden, activeKey ?? undefined, message)) return;
      const title =
        message.channel.kind === 'private'
          ? `私聊 · ${message.fromUserId}`
          : `${conversationsOf(services).find((c) => c.key === message.channel.key)?.title ?? message.channel.peerId} · ${message.fromUserId}`;
      fireNotify(title, message.content, message.channel.key, () => setActiveKey(message.channel.key));
    });
  }, [api, notifyOn, activeKey, services]);

  const toggleOnlineNotify = (): void => {
    if (onlineNotifyOn === null) return;
    const next = !onlineNotifyOn;
    setOnlineNotifyOn(next);
    void socialApi?.setNotifyPrefs(next);
  };

  const toggleNotify = async (): Promise<void> => {
    if (notifyOn) {
      setNotifyOn(false);
      return;
    }
    setNotifyOn(await ensureNotifyPermission());
  };

  const activeConversation = useMemo(
    () => conversations.conversations.find((c) => c.key === activeKey) ?? null,
    [conversations, activeKey],
  );

  const openConversation = (key: string): void => {
    clearUnread(services.conversations, key);
    setActiveKey(key);
  };

  // Clicking a friend / entering a user id opens a DM: local upsert (the server
  // has no DM-list semantics); history is pulled from the server in pages when
  // the channel opens.
  const startPrivate = (peer: string): void => {
    if (!peer || peer === selfId) return;
    upsertConversation(services.conversations, {
      kind: 'private',
      key: privateKey(selfId, peer),
      channelId: [selfId, peer].sort().join('|'),
      peerId: peer,
      title: peer,
      unreadLocal: 0,
    });
    clearUnread(services.conversations, privateKey(selfId, peer));
    setActiveKey(privateKey(selfId, peer));
  };

  const acceptFriend = (requestId: string): void => {
    void socialApi?.respondRequest(requestId, true);
  };

  const addFriend = (userId: string): void => {
    void socialApi?.addFriend(userId);
  };

  const channelOf = (conversation: Conversation): ChannelRef => {
    const { kind, channelId } = conversationOf(conversation.key);
    return {
      key: conversation.key,
      kind,
      channelId,
      peerId: conversation.peerId,
    };
  };

  return (
    <Box sx={{ display: 'flex', flexDirection: 'column', height: '100vh' }}>
      {marquee && (
        <MarqueeStrip
          content={marquee.content}
          ttlSeconds={marquee.ttlSeconds}
          onExpire={() => setMarquee(null)}
        />
      )}
      <Toolbar variant="dense" sx={{ bgcolor: 'background.paper', borderBottom: '1px solid', borderColor: 'divider' }}>
        <Typography variant="h6" sx={{ mr: 2, fontWeight: 700 }}>
          Chirp
        </Typography>
        <Typography variant="body2" color="textSecondary">
          {selfId}
          {authState.kicked ? '（会话已被其他设备接管）' : ''}
        </Typography>
        <Box sx={{ flex: 1 }} />
        <Stack direction="row" spacing={1}>
          <Button size="small" onClick={() => setSearchOpen(true)} data-testid="search-open">
            搜索
          </Button>
          <Tooltip title={notifyOn ? '桌面通知已开启' : '开启桌面通知'}>
            <Button
              size="small"
              variant={notifyOn ? 'contained' : 'outlined'}
              onClick={() => void toggleNotify()}
              data-testid="desktop-notify"
            >
              通知
            </Button>
          </Tooltip>
          <Tooltip title={onlineNotifyOn === false ? '好友上线通知已关闭' : '好友上线通知开启中'}>
            <Button
              size="small"
              variant={onlineNotifyOn === false ? 'outlined' : 'contained'}
              disabled={onlineNotifyOn === null}
              onClick={toggleOnlineNotify}
              data-testid="friend-online-notify"
            >
              上线通知
            </Button>
          </Tooltip>
          <Tooltip title={dmRestrictionOn === true ? '私聊限制开启中' : '开启后仅好友/同群可私信我'}>
            <Button
              size="small"
              variant={dmRestrictionOn === true ? 'contained' : 'outlined'}
              disabled={dmRestrictionOn === null}
              onClick={toggleDmRestriction}
              data-testid="dm-restriction"
            >
              私聊限制
            </Button>
          </Tooltip>
          <Button size="small" startIcon={<LogoutIcon />} onClick={() => void api.logout().then(onSignOut)}>
            退出
          </Button>
        </Stack>
      </Toolbar>

      <Box sx={{ display: 'flex', flex: 1, minHeight: 0 }}>
        <Rail
          conversations={services.conversations}
          friends={services.friends}
          presence={services.presence}
          partyState={services.partyState}
          onlineDevices={services.onlineDevices}
          selfId={selfId}
          activeKey={activeKey}
          planeStatus={planeUp}
          onOpenConversation={openConversation}
          onStartPrivate={startPrivate}
          onAcceptFriend={acceptFriend}
          onAddFriend={addFriend}
          onOpenGroupDialog={() => setGroupDialogOpen(true)}
          onOpenPartyDialog={() => setPartyOpen(true)}
          onOpenVoiceDialog={() => setVoiceOpen(true)}
          onOpenDevicesDialog={() => setDevicesOpen(true)}
        />

        <Box sx={{ flex: 1, minWidth: 0 }}>
          {activeConversation ? (
            <Stack sx={{ height: '100%' }}>
              <Box sx={{ flex: 1, minHeight: 0 }}>
                <ChatPanel
                  api={api}
                  messages={services.messages}
                  typing={services.typing}
                  conversation={activeConversation}
                  selfId={selfId}
                  channel={channelOf(activeConversation)}
                />
              </Box>
              {activeConversation.kind === 'group' ? (
                <Button size="small" onClick={() => setManageGroup({ id: activeConversation.peerId, name: activeConversation.title })}>
                  群管理
                </Button>
              ) : null}
            </Stack>
          ) : (
            <Box sx={{ display: 'flex', alignItems: 'center', justifyContent: 'center', height: '100%' }}>
              <Typography color="textSecondary">从左侧选择一个会话开始聊天</Typography>
            </Box>
          )}
        </Box>
      </Box>

      <CreateGroupDialog
        api={api}
        open={groupDialogOpen}
        onClose={() => setGroupDialogOpen(false)}
        onCreated={(groupId) => setActiveKey(groupKey(groupId))}
      />
      {manageGroup ? (
        <GroupManageDialog
          api={api}
          groupId={manageGroup.id}
          groupName={manageGroup.name}
          selfId={selfId}
          open
          onClose={() => setManageGroup(null)}
          onLeft={() => setActiveKey(null)}
        />
      ) : null}
      <PartyDialog
        api={partyApi}
        state={services.partyState}
        selfId={selfId}
        open={partyOpen}
        onClose={() => setPartyOpen(false)}
      />
      <VoiceDialog
        api={voiceApi}
        state={services.voiceState}
        open={voiceOpen}
        onClose={() => setVoiceOpen(false)}
      />
      <Snackbar
        open={friendToast !== null}
        autoHideDuration={4000}
        onClose={() => setFriendToast(null)}
        message={
          friendToast
            ? friendToast.statusMessage &&
              (friendToast.status === PresenceStatus.IN_GAME ||
                friendToast.status === PresenceStatus.IN_BATTLE)
              ? `${friendToast.userId} 进入了 ${friendToast.statusMessage}`
              : `${friendToast.userId} 上线了`
            : undefined
        }
        data-testid="friend-online-toast"
      />
      <DevicesDialog
        state={services.onlineDevices}
        selfId={selfId}
        open={devicesOpen}
        onClose={() => setDevicesOpen(false)}
      />
      <SearchDialog
        api={api}
        conversations={services.conversations}
        selfId={selfId}
        open={searchOpen}
        onClose={() => setSearchOpen(false)}
        onOpenChannel={(key) => {
          clearUnread(services.conversations, key);
          setActiveKey(key);
        }}
      />
      {announce && <SystemAnnounceDialog content={announce.content} onClose={() => setAnnounce(null)} />}
    </Box>
  );
}

/** The conversations store's current list (used for notification titles). */
function conversationsOf(services: Services): Conversation[] {
  return services.conversations.get().conversations;
}
