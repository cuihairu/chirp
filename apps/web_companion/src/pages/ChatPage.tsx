import { useCallback, useEffect, useState } from 'react';
import { useNavigate, useParams } from 'react-router-dom';
import { Box, Snackbar, Typography } from '@mui/material';
import { useServices } from '../api/services';
import { useStoreValue } from '../state/store';
import { PresenceStatus } from '@chirp/proto/social';
import { shouldNotifyFor } from '../api/desktop_notify';
import ChatWindow from '../components/ChatWindow';
import ConversationList from '../components/ConversationList';
import MarqueeStrip from '../components/MarqueeStrip';
import SystemAnnounceDialog from '../components/SystemAnnounceDialog';
import type { SystemSurface } from '../api/chat_api';
import { zh } from '../i18n/zh';

/** Two-pane chat shell: conversation list on the left, open channel right. */
export default function ChatPage() {
  const { api, socialApi, partyApi, voiceApi, deviceApi, auth, social, party, voice, device, conversations } =
    useServices();
  const navigate = useNavigate();
  const { channelKey } = useParams();
  const { userId } = useStoreValue(auth);
  const [notifyPerm, setNotifyPerm] = useState<string>(
    typeof Notification !== 'undefined' ? Notification.permission : 'denied',
  );

  // Friend-online toast (3029): the api layer already de-dupes self/outside-roster
  // cases; single-slot display here — a new event replaces the current toast, no stacking.
  const [friendOnlineToast, setFriendOnlineToast] = useState<{
    userId: string;
    status: PresenceStatus;
    statusMessage: string;
  } | null>(null);
  useEffect(() => {
    if (!socialApi) return;
    return socialApi.onFriendOnline((userId, status, statusMessage) =>
      setFriendOnlineToast({ userId, status, statusMessage }),
    );
  }, [socialApi]);

  // P0 message display: marquee (URGENT+ttl) and system announce dialog (HIGH),
  // single-slot display — a new event replaces the current slot, no stacking;
  // independent of notification permission and of the currently open channel.
  const [marquee, setMarquee] = useState<SystemSurface | null>(null);
  const [announce, setAnnounce] = useState<SystemSurface | null>(null);
  useEffect(() => {
    if (!api) return;
    return api.onSystemSurface((surface) => {
      if (surface.type === 'marquee') setMarquee(surface);
      else setAnnounce(surface);
    });
  }, [api]);

  // Group roster bootstrap: conversation-list group entries must not rely
  // solely on create/invite notifies — after a relogin those are all missed
  // and the groups vanish from the list. Pull once on mount.
  useEffect(() => {
    if (!api || !auth.get().userId) return;
    void api.refreshGroups();
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [api]);

  // Social plane login is best-effort: when the service is down the chat
  // keeps working and friend features degrade (the api flags it internally).
  useEffect(() => {
    const id = auth.get().userId;
    if (!socialApi || !id) return;
    let cancelled = false;
    void socialApi.login(id).then((ok) => {
      if (!cancelled && ok) {
        void socialApi.setPresence(PresenceStatus.ONLINE);
      }
    });
    return () => {
      cancelled = true;
    };
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [socialApi]);

  // Party plane login, same degradeable contract as social.
  useEffect(() => {
    const id = auth.get().userId;
    if (!partyApi || !id) return;
    void partyApi.login(id).catch(() => {
      // Party unreachable: chat keeps working, party features hide.
    });
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [partyApi]);

  // Voice plane login, same degradeable contract (roster/state surface only;
  // no media plane — see VoiceApi).
  useEffect(() => {
    const id = auth.get().userId;
    if (!voiceApi || !id) return;
    void voiceApi.login(id).catch(() => {
      // Voice unreachable: chat keeps working, voice features hide.
    });
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [voiceApi]);

  // Device plane login, same degradeable contract; a successful login also
  // registers this browser as a push target (registerSelf inside login).
  useEffect(() => {
    const id = auth.get().userId;
    if (!deviceApi || !id) return;
    void deviceApi.login(id).catch(() => {
      // Edge unreachable: chat keeps working, device features hide.
    });
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [deviceApi]);

  const openChannel = useCallback(
    (key: string) => navigate(`/chat/${encodeURIComponent(key)}`),
    [navigate],
  );

  // Desktop notifications: fire for live messages that are not on screen.
  // The permission is never requested automatically — the header button does.
  useEffect(() => {
    if (!api || notifyPerm !== 'granted') return;
    return api.onMessage((message) => {
      if (!shouldNotifyFor(document.hidden, channelKey, message)) return;
      const groupTitle = conversations
        .get()
        .conversations.find((c) => c.key === message.channel.key)?.title;
      const title =
        message.channel.kind === 'private'
          ? zh.notify.privateTitle(message.fromUserId)
          : zh.notify.groupTitle(groupTitle ?? message.channel.peerId, message.fromUserId);
      const notification = new Notification(title, {
        body: message.content,
        tag: message.channel.key,
      });
      notification.onclick = () => {
        window.focus();
        openChannel(message.channel.key);
        notification.close();
      };
    });
  }, [api, notifyPerm, channelKey, openChannel, conversations]);

  const requestNotify = (): void => {
    if (typeof Notification === 'undefined') return;
    void Notification.requestPermission().then((perm) => setNotifyPerm(perm));
  };

  const signOut = async (): Promise<void> => {
    await api.logout();
    socialApi?.logout();
    partyApi?.logout();
    voiceApi?.logout();
    deviceApi?.logout();
    void social?.disconnect();
    void party?.disconnect();
    void voice?.disconnect();
    void device?.disconnect();
    navigate('/login', { replace: true });
  };

  return (
    <Box sx={{ display: 'flex', flexDirection: 'column', height: '100vh', overflow: 'hidden' }}>
      {marquee && (
        <MarqueeStrip
          content={marquee.content}
          ttlSeconds={marquee.ttlSeconds}
          onExpire={() => setMarquee(null)}
        />
      )}
      <Box sx={{ display: 'flex', flex: 1, minHeight: 0 }}>
        <Box sx={{ width: 260, flexShrink: 0, display: 'flex', flexDirection: 'column' }}>
          <Box sx={{ px: 2, py: 1.5, display: 'flex', alignItems: 'baseline', gap: 1 }}>
            <Typography variant="subtitle1">{zh.appName}</Typography>
            <Typography variant="caption" color="textSecondary">
              {userId}
            </Typography>
          </Box>
          <ConversationList activeKey={channelKey} onOpen={openChannel} />
          <Box sx={{ p: 1.5, display: 'flex', flexDirection: 'column', gap: 0.5 }}>
            {notifyPerm === 'default' && (
              <Typography
                variant="caption"
                color="textSecondary"
                sx={{ cursor: 'pointer', textDecoration: 'underline' }}
                onClick={requestNotify}
                data-testid="notify-enable"
              >
                {zh.notify.enable}
              </Typography>
            )}
            {notifyPerm === 'granted' && (
              <Typography variant="caption" color="textSecondary">
                {zh.notify.enabled}
              </Typography>
            )}
            <Typography
              variant="caption"
              color="textSecondary"
              sx={{ cursor: 'pointer', textDecoration: 'underline' }}
              onClick={() => void signOut()}
            >
              {zh.chat.signOut}
            </Typography>
          </Box>
        </Box>
        {channelKey ? (
          <ChatWindow key={channelKey} channelKey={channelKey} />
        ) : (
          <Box sx={{ flex: 1, display: 'flex', alignItems: 'center', justifyContent: 'center' }}>
            <Typography color="textSecondary">{zh.chat.emptyChannel}</Typography>
          </Box>
        )}
      </Box>
      <Snackbar
        open={friendOnlineToast !== null}
        autoHideDuration={4000}
        onClose={() => setFriendOnlineToast(null)}
        message={
          friendOnlineToast
            ? friendOnlineToast.statusMessage &&
              (friendOnlineToast.status === PresenceStatus.IN_GAME ||
                friendOnlineToast.status === PresenceStatus.IN_BATTLE)
              ? zh.social.friendOnlineGame(friendOnlineToast.userId, friendOnlineToast.statusMessage)
              : zh.social.friendOnlineNow(friendOnlineToast.userId)
            : undefined
        }
        data-testid="friend-online-toast"
      />
      {announce && <SystemAnnounceDialog content={announce.content} onClose={() => setAnnounce(null)} />}
    </Box>
  );
}
