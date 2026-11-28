import {
  Button,
  Dialog,
  DialogActions,
  DialogContent,
  DialogContentText,
  DialogTitle,
} from '@mui/material';
import { zh } from '../i18n/zh';

export interface SystemAnnounceDialogProps {
  content: string;
  onClose: () => void;
}

/**
 * System announce dialog (P0 message display): PRIORITY_HIGH system messages
 * (maintenance notices, server-wide rewards) open a dialog and close on
 * confirmation; the message itself still stays in the conversation as a normal
 * bubble.
 */
export default function SystemAnnounceDialog({ content, onClose }: SystemAnnounceDialogProps) {
  return (
    <Dialog open onClose={onClose} data-testid="system-announce-dialog">
      <DialogTitle>{zh.chat.announceTitle}</DialogTitle>
      <DialogContent>
        <DialogContentText sx={{ whiteSpace: 'pre-wrap' }}>{content}</DialogContentText>
      </DialogContent>
      <DialogActions>
        <Button onClick={onClose} data-testid="announce-ack" autoFocus>
          {zh.chat.announceAck}
        </Button>
      </DialogActions>
    </Dialog>
  );
}
