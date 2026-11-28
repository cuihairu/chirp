import { useEffect, useState } from 'react';
import { Badge, Box, Button, Dialog, DialogActions, DialogContent, DialogTitle, Divider, FormControlLabel, List, ListItem, ListItemText, Switch, Typography } from '@mui/material';
import { useServices } from '../api/services';
import { useStoreValue } from '../state/store';
import { onlineDevicesOf } from '../state/online_devices_store';
import { zh } from '../i18n/zh';

/**
 * Multi-device online (P0): minimal read-only view of the account's other
 * currently-online devices. Data comes from the online_devices initial list in
 * the login response and DEVICES_PRESENCE_NOTIFY change events (chat plane,
 * arriving over the main connection — no separate service plane needed).
 *
 * Includes a "game presence" toggle (game presence task): it goes over the same
 * app_gateway socket; when off, friends no longer see "playing X" and friend
 * DMs are no longer delivered into the game.
 */
export default function OnlineDevicesDialog({
  open,
  onClose,
}: {
  open: boolean;
  onClose: () => void;
}) {
  const { onlineDevices, gamePresence, gamePresenceApi } = useServices();
  const devices = onlineDevicesOf(useStoreValue(onlineDevices));
  const presence = useStoreValue(gamePresence);
  const [failed, setFailed] = useState(false);

  // Clear the previous failure banner on reopen: "reset during render keyed by
  // the open change" is the state-adjustment pattern react.dev endorses
  // (synchronous setState inside the effect body is blocked by react-hooks rules).
  const [prevOpen, setPrevOpen] = useState(open);
  if (prevOpen !== open) {
    setPrevOpen(open);
    setFailed(false);
  }

  // Fetch the authoritative snapshot on open: only the server knows the switch's
  // default (never set → true) and the list of active games.
  useEffect(() => {
    if (open && gamePresenceApi) {
      void gamePresenceApi.refresh();
    }
  }, [open, gamePresenceApi]);

  const toggle = async (enabled: boolean): Promise<void> => {
    if (!gamePresenceApi) return;
    setFailed(!(await gamePresenceApi.setEnabled(enabled)));
  };

  return (
    <Dialog open={open} onClose={onClose} maxWidth="xs" fullWidth>
      <DialogTitle>{zh.onlineDevices.title}</DialogTitle>
      <DialogContent>
        <Typography variant="caption" color="textSecondary" sx={{ display: 'block', mb: 1 }}>
          {zh.onlineDevices.note}
        </Typography>
        {devices.length === 0 ? (
          <Typography variant="body2" color="textSecondary" data-testid="online-devices-empty">
            {zh.onlineDevices.empty}
          </Typography>
        ) : (
          <List dense data-testid="online-devices-list">
            {devices.map((device) => (
              <ListItem key={device.platform} data-testid={`online-device-${device.platform}`}>
                <ListItemText
                  primary={`${device.platform} · ${device.deviceId}`}
                  secondary={
                    device.online
                      ? zh.onlineDevices.online
                      : `${zh.onlineDevices.offline} · ${new Date(device.at).toLocaleTimeString()}`
                  }
                />
                <Badge
                  variant="dot"
                  color="success"
                  invisible={!device.online}
                  sx={{ mr: 1 }}
                  data-testid={`online-device-dot-${device.platform}`}
                />
              </ListItem>
            ))}
          </List>
        )}
        {gamePresenceApi && (
          <Box sx={{ mt: 1 }} data-testid="game-presence-section">
            <Divider sx={{ mb: 1 }} />
            <FormControlLabel
              data-testid="game-presence-toggle"
              control={
                <Switch
                  checked={presence.enabled}
                  disabled={!presence.loaded}
                  onChange={(e) => void toggle(e.target.checked)}
                />
              }
              label={zh.gamePresence.title}
            />
            <Typography variant="caption" color="textSecondary" sx={{ display: 'block' }}>
              {zh.gamePresence.note}
            </Typography>
            {presence.loaded && (
              <Typography variant="caption" color="textSecondary" sx={{ display: 'block' }} data-testid="game-presence-state">
                {!presence.enabled
                  ? zh.gamePresence.off
                  : presence.games.length > 0
                    ? zh.gamePresence.games(presence.games)
                    : zh.gamePresence.noGames}
              </Typography>
            )}
            {failed && (
              <Typography variant="caption" color="error" sx={{ display: 'block' }} data-testid="game-presence-failed">
                {zh.gamePresence.failed}
              </Typography>
            )}
          </Box>
        )}
      </DialogContent>
      <DialogActions>
        <Button onClick={onClose}>{zh.chat.cancel}</Button>
      </DialogActions>
    </Dialog>
  );
}

/** Sidebar entry; shows the live count when any other device is online. */
export function OnlineDevicesButton({ onClick }: { onClick: () => void }) {
  const { onlineDevices } = useServices();
  const live = onlineDevicesOf(useStoreValue(onlineDevices)).filter((d) => d.online).length;
  return (
    <Badge
      badgeContent={live > 0 ? live : undefined}
      color="success"
      data-testid="online-devices-entry-badge"
    >
      <Button variant="text" fullWidth onClick={onClick}>
        {zh.onlineDevices.title}
      </Button>
    </Badge>
  );
}
