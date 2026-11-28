import { useEffect, useState } from 'react';
import {
  Badge,
  Box,
  Button,
  Dialog,
  DialogActions,
  DialogContent,
  DialogTitle,
  List,
  ListItem,
  ListItemButton,
  ListItemText,
  Switch,
  TextField,
  Typography,
} from '@mui/material';
import { useServices } from '../api/services';
import { useStoreValue } from '../state/store';
import { presenceFresh, presenceOf } from '../state/presence_store';
import { useNow } from '../state/useNow';
import { privateKey } from '../state/models';
import { upsertConversation } from '../state/conversation_store';
import { PresenceStatus } from '@chirp/proto/social';
import { zh } from '../i18n/zh';

/**
 * Friends panel: roster with live presence dots, incoming pending requests,
 * outgoing pending markers, and the add-by-user-id entry. Rendered only when
 * the social plane is configured; everything degrades to a plain close
 * button when the social socket is down.
 */
export default function FriendsDialog({
  open,
  onClose,
  onOpenChannel,
}: {
  open: boolean;
  onClose: () => void;
  onOpenChannel: (key: string) => void;
}) {
  const { socialApi, api: chatApi, friends, presence, conversations, auth } =
    useServices();
  const selfId = useStoreValue(auth).userId ?? '';
  const friendState = useStoreValue(friends);
  const presenceState = useStoreValue(presence);
  // Online freshness judges TTL expiry by wall clock; the clock goes through
  // state (Date.now() is forbidden during render).
  const now = useNow(15_000);
  const [addId, setAddId] = useState('');
  const [error, setError] = useState<string | null>(null);
  // Friend-online notify switch (3025/3027): pull the current pref when the
  // panel opens; toggling issues SET. When the social plane is unavailable,
  // getNotifyPrefs returns null, so we render the default (all on) and keep it
  // switchable (SET fails silently; re-pulled next open).
  const [notifyOn, setNotifyOn] = useState(true);
  useEffect(() => {
    if (!open || !socialApi) return;
    void socialApi.getNotifyPrefs().then((value) => {
      if (value !== null) setNotifyOn(value);
    });
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [open]);

  // Anti-harassment DM restriction switch (2255-2257): same panel shape, pull the
  // current value on open (unavailable returns null, render the default off),
  // toggling issues SET (fails silently, re-pulled next open).
  const [dmRestricted, setDmRestricted] = useState(false);
  useEffect(() => {
    if (!open || !chatApi) return;
    void chatApi.getDmRestriction().then((value) => {
      if (value !== null) setDmRestricted(value);
    });
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [open]);

  // Refresh presence for the whole roster whenever the panel opens.
  useEffect(() => {
    if (open && socialApi) void socialApi.pullPresence(friendState.friends);
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [open]);

  const messageFriend = (peer: string): void => {
    const key = privateKey(selfId, peer);
    upsertConversation(conversations, {
      kind: 'private',
      key,
      channelId: [selfId, peer].sort().join('|'),
      peerId: peer,
      title: peer,
      unreadLocal: 0,
    });
    onClose();
    onOpenChannel(key);
  };

  const toggleNotify = (checked: boolean): void => {
    setNotifyOn(checked);
    void socialApi?.setNotifyPrefs(checked);
  };

  const toggleDmRestriction = (checked: boolean): void => {
    setDmRestricted(checked);
    void chatApi?.setDmRestriction(checked);
  };

  const add = async (): Promise<void> => {
    const target = addId.trim();
    if (!target || !socialApi) return;
    if (target === selfId) {
      setError(zh.social.addSelf);
      return;
    }
    const code = await socialApi.addFriend(target);
    if (code !== 0) {
      setError(zh.social.addFailed);
      return;
    }
    setAddId('');
    setError(null);
  };

  return (
    <Dialog open={open} onClose={onClose} maxWidth="xs" fullWidth>
      <DialogTitle>{zh.social.title}</DialogTitle>
      <DialogContent>
        <Box sx={{ display: 'flex', gap: 1, mb: 1 }}>
          <TextField
            size="small"
            fullWidth
            label={zh.social.addLabel}
            value={addId}
            onChange={(e) => {
              setAddId(e.target.value);
              setError(null);
            }}
            onKeyDown={(e) => e.key === 'Enter' && void add()}
            error={error !== null}
            helperText={error ?? undefined}
            data-testid="friend-add-input"
          />
          <Button variant="contained" onClick={() => void add()} disabled={addId.trim() === ''}>
            {zh.social.add}
          </Button>
        </Box>

        <Box sx={{ display: 'flex', alignItems: 'center', justifyContent: 'space-between', mb: 1 }}>
          <Typography variant="body2">{zh.social.friendOnlineNotify}</Typography>
          <Switch
            size="small"
            checked={notifyOn}
            onChange={(e) => toggleNotify(e.target.checked)}
            data-testid="friend-online-notify-switch"
          />
        </Box>

        <Box sx={{ display: 'flex', alignItems: 'center', justifyContent: 'space-between', mb: 1 }}>
          <Typography variant="body2">{zh.social.dmRestriction}</Typography>
          <Switch
            size="small"
            checked={dmRestricted}
            onChange={(e) => toggleDmRestriction(e.target.checked)}
            data-testid="dm-restriction-switch"
          />
        </Box>

        <List dense data-testid="friend-requests">
          {friendState.pendingIn.map((request) => (
            <ListItem
              key={request.requestId}
              secondaryAction={
                <Box sx={{ display: 'flex', gap: 0.5 }}>
                  <Button
                    size="small"
                    variant="contained"
                    data-testid={`accept-${request.fromUserId}`}
                    onClick={() => void socialApi?.respondRequest(request.requestId, true)}
                  >
                    {zh.social.accept}
                  </Button>
                  <Button
                    size="small"
                    data-testid={`decline-${request.fromUserId}`}
                    onClick={() => void socialApi?.respondRequest(request.requestId, false)}
                  >
                    {zh.social.decline}
                  </Button>
                </Box>
              }
            >
              <ListItemText
                primary={zh.social.requestFrom(request.fromUserId)}
                slotProps={{ primary: { variant: 'body2' } }}
              />
            </ListItem>
          ))}
        </List>

        <List dense data-testid="friend-list">
          {friendState.friends.map((friend) => {
            const entry = presenceOf(presenceState, friend);
            // A stale snapshot (missed disconnect notify) renders offline.
            const online =
              presenceFresh(presenceState, friend, now) &&
              entry?.status === PresenceStatus.ONLINE;
            return (
              <ListItem
                key={friend}
                disablePadding
                secondaryAction={
                  <Button size="small" onClick={() => messageFriend(friend)}>
                    {zh.social.message}
                  </Button>
                }
              >
                <ListItemButton onClick={() => messageFriend(friend)}>
                  <Badge
                    variant="dot"
                    color="success"
                    sx={{ mr: 1 }}
                    data-testid={`presence-${friend}`}
                    invisible={!online}
                  >
                    <ListItemText
                      primary={friend}
                      slotProps={{ primary: { variant: 'body2' } }}
                      secondary={online ? zh.social.online : undefined}
                    />
                  </Badge>
                </ListItemButton>
              </ListItem>
            );
          })}
          {friendState.friends.length === 0 && friendState.pendingIn.length === 0 && (
            <Typography variant="caption" color="textSecondary">
              {zh.social.empty}
            </Typography>
          )}
        </List>

        {friendState.pendingOut.length > 0 && (
          <Typography variant="caption" color="textSecondary">
            {zh.social.pendingOut(friendState.pendingOut.join(', '))}
          </Typography>
        )}
      </DialogContent>
      <DialogActions>
        <Button onClick={onClose}>{zh.chat.cancel}</Button>
      </DialogActions>
    </Dialog>
  );
}
