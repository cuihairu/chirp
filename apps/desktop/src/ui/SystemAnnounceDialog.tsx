import {
  Button,
  Dialog,
  DialogActions,
  DialogContent,
  DialogContentText,
  DialogTitle,
} from '@mui/material';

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
      <DialogTitle>系统公告</DialogTitle>
      <DialogContent>
        <DialogContentText sx={{ whiteSpace: 'pre-wrap' }}>{content}</DialogContentText>
      </DialogContent>
      <DialogActions>
        <Button onClick={onClose} data-testid="announce-ack" autoFocus>
          知道了
        </Button>
      </DialogActions>
    </Dialog>
  );
}