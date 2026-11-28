import { useState } from 'react';
import {
  Box,
  Button,
  Dialog,
  DialogActions,
  DialogContent,
  DialogTitle,
  List,
  ListItemButton,
  ListItemText,
  TextField,
  Typography,
} from '@mui/material';
import { ChannelType, type SearchMessageMatch } from '@chirp/proto/chat';
import { ErrorCode } from '@chirp/proto/common';
import type { ChatApi } from '../api/chat_api';
import { privateKey, type Conversation } from '../state/models';
import { upsertConversation, type ConversationState } from '../state/conversation_store';
import { useStoreValue, type Store } from '../state/store';

/** Message search (SEARCH_MESSAGE_REQ/RESP 2248/2249): server-side FTS lookup,
 *  keyword required; the pagination cursor (last item's timestamp+message_id on
 *  the page) is carried by "load more". Private results upsert the conversation
 *  and navigate; group results navigate only if the group conversation exists
 *  locally; channels with no conversation surface on desktop (world/system etc.)
 *  are read-only. Same interaction contract as web_companion SearchDialog
 *  (highlighting is client-side, kept simple in the first version). */
export default function SearchDialog({
  api,
  conversations,
  selfId,
  open,
  onClose,
  onOpenChannel,
}: {
  api: ChatApi;
  conversations: Store<ConversationState>;
  selfId: string;
  open: boolean;
  onClose: () => void;
  onOpenChannel: (key: string) => void;
}) {
  const local = useStoreValue(conversations);
  const [keyword, setKeyword] = useState('');
  const [matches, setMatches] = useState<SearchMessageMatch[]>([]);
  const [hasMore, setHasMore] = useState(false);
  const [error, setError] = useState<string | null>(null);
  const [searched, setSearched] = useState(false);

  const canSearch = keyword.trim() !== '';

  const runSearch = async (page: boolean): Promise<void> => {
    if (!canSearch) return;
    const last = matches[matches.length - 1];
    const resp = await api.searchMessages(keyword.trim(), page && last
      ? { beforeTimestamp: last.timestamp, beforeMessageId: last.messageId }
      : {});
    if (resp.code !== ErrorCode.OK) {
      setError(resp.code === ErrorCode.SERVER_UNAVAILABLE ? '搜索服务未连接' : '搜索失败');
      setHasMore(false);
      return;
    }
    setError(null);
    setSearched(true);
    setMatches(page ? [...matches, ...resp.matches] : resp.matches);
    setHasMore(resp.hasMore);
  };

  /** Private hit → upsert the conversation locally and navigate; group hit → navigate only if a local conversation exists; others don't navigate. */
  const openMatch = (match: SearchMessageMatch): void => {
    if (match.channelType === ChannelType.PRIVATE && selfId !== '') {
      const peer = match.channelId.split('|').find((id) => id !== selfId);
      if (!peer) return;
      upsertConversation(conversations, {
        kind: 'private',
        key: privateKey(selfId, peer),
        channelId: match.channelId,
        peerId: peer,
        title: peer,
        unreadLocal: 0,
      });
      onOpenChannel(privateKey(selfId, peer));
      onClose();
    }
  };

  const channelLabel = (match: SearchMessageMatch): string => {
    if (match.channelType === ChannelType.PRIVATE) {
      const peer = match.channelId.split('|').find((id) => id !== selfId) ?? match.channelId;
      return `私聊 · ${peer}`;
    }
    if (match.channelType === ChannelType.GUILD) return `群聊 · ${match.channelId}`;
    return `频道 · ${match.channelId}`;
  };

  return (
    <Dialog open={open} onClose={onClose} maxWidth="sm" fullWidth>
      <DialogTitle>消息搜索</DialogTitle>
      <DialogContent>
        <Box sx={{ display: 'flex', gap: 1, alignItems: 'center' }}>
          <TextField
            autoFocus
            fullWidth
            size="small"
            margin="dense"
            label="关键词"
            value={keyword}
            onChange={(e) => setKeyword(e.target.value)}
            onKeyDown={(e) => e.key === 'Enter' && void runSearch(false)}
            data-testid="search-input"
          />
          <Button
            variant="contained"
            onClick={() => void runSearch(false)}
            disabled={!canSearch}
            data-testid="search-run"
          >
            搜索
          </Button>
        </Box>
        {error !== null && (
          <Typography variant="caption" color="error" data-testid="search-error">
            {error}
          </Typography>
        )}
        {!searched && error === null && (
          <Typography variant="body2" color="textSecondary" data-testid="search-prompt">
            输入关键词检索历史消息。
          </Typography>
        )}
        {searched && matches.length === 0 && error === null && (
          <Typography variant="body2" color="textSecondary" data-testid="search-empty">
            没有匹配的消息。
          </Typography>
        )}
        {matches.length > 0 && (
          <List dense data-testid="search-results">
            {matches.map((match) => {
              const openable =
                match.channelType === ChannelType.PRIVATE ||
                local.conversations.some((c: Conversation) => c.channelId === match.channelId);
              return (
                <ListItemButton
                  key={match.messageId}
                  disabled={!openable}
                  onClick={() => openMatch(match)}
                  data-testid={`search-match-${match.messageId}`}
                >
                  <ListItemText
                    primary={match.content}
                    secondary={`${channelLabel(match)} · ${match.senderId} · ${new Date(match.timestamp).toLocaleString()}`}
                  />
                </ListItemButton>
              );
            })}
          </List>
        )}
      </DialogContent>
      <DialogActions>
        {hasMore && (
          <Button onClick={() => void runSearch(true)} data-testid="search-more">
            加载更多
          </Button>
        )}
        <Button onClick={onClose}>关闭</Button>
      </DialogActions>
    </Dialog>
  );
}
