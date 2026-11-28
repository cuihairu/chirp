using System;
using System.Collections.Generic;
using System.Threading.Tasks;
using System.Text;
using Chirp.Gateway;

namespace Chirp.Sdk
{
    /// <summary>Chat feature surface of <see cref="ChirpClient"/> (partial): login, send, history reads and moderation. Pure code motion from ChirpClient.cs; all state stays on the core partial.</summary>
    public sealed partial class ChirpClient
    {
        /// <summary>Recent messages from the local archive, newest first;
        /// empty without a store.</summary>
        public List<Chirp.Chat.ChatMessage> LoadHistory(Chirp.Chat.ChannelType type,
            string channelId, int limit, long beforeTimestamp = 0)
        {
            var store = SnapshotStore();
            return store == null
                ? new List<Chirp.Chat.ChatMessage>()
                : store.Load(type, channelId, limit, beforeTimestamp);
        }

        /// <summary>Advance the read cursor on the local archive; no-op
        /// without a store (the memory store does not track read state).</summary>
        public void MarkRead(Chirp.Chat.ChannelType type, string channelId, string messageId)
        {
            SnapshotStore()?.MarkRead(type, channelId, messageId);
        }

        /// <summary>Unread count from the local archive; 0 without a store.</summary>
        public int GetUnreadCount(Chirp.Chat.ChannelType type, string channelId)
        {
            return SnapshotStore()?.GetUnreadCount(type, channelId) ?? 0;
        }

        /// <summary>Drop archived messages older than the cutoff; no-op
        /// without a store.</summary>
        public void CleanupMessages(long olderThanTimestamp)
        {
            SnapshotStore()?.Cleanup(olderThanTimestamp);
        }

        /// <summary>LOGIN round-trip (protocol-level convenience method). Token resolution:
        /// explicit <paramref name="token"/> → AuthProvider.GetToken() →
        /// userId (scaffold gateways take the userId as the token). On
        /// AUTH_FAILED with a provider registered, RenewTokenAsync gets
        /// exactly one shot and the login is retried once with the fresh
        /// token. Terminal outcomes fire listener.OnLoginResult and
        /// provider.OnAuthResult; transport errors (RequestError
        /// Closed/Timeout) surface directly and are not auth results.
        /// Throws RequestError(Server) on a non-OK code; resets the
        /// reconnect backoff on success. <paramref name="level"/> is the
        /// client-declared game level for the world-channel gate
        /// (game_chat_features P1); 0 = undeclared.</summary>
        public async Task<Chirp.Auth.LoginResponse> LoginAsync(string userId, string deviceId,
            string? token = null, int? timeoutMs = null, int level = 0)
        {
            var provider = SnapshotProvider();
            var issued = !string.IsNullOrEmpty(token) ? token
                : provider != null ? provider.GetToken()
                : userId;
            var resp = await PostLoginAsync(issued, deviceId, timeoutMs, level).ConfigureAwait(false);
            if (resp.Code == Chirp.Common.ErrorCode.AuthFailed && provider != null)
            {
                string? renewed = null;
                try
                {
                    renewed = await provider.RenewTokenAsync().ConfigureAwait(false);
                }
                catch (Exception)
                {
                    renewed = null; // a throwing provider means "no renewal"
                }
                if (!string.IsNullOrEmpty(renewed))
                {
                    resp = await PostLoginAsync(renewed!, deviceId, timeoutMs, level).ConfigureAwait(false);
                }
            }
            NotifyEventListeners(l => l.OnLoginResult(resp.Code, userId));
            try
            {
                provider?.OnAuthResult(resp.Code, userId);
            }
            catch (Exception)
            {
                // One bad hook must not mask the login outcome.
            }
            if (resp.Code != Chirp.Common.ErrorCode.Ok)
            {
                throw new RequestError(RequestErrorKind.Server, resp.Code);
            }
            ResetBackoff();
            return resp;
        }

        /// <summary>Chat send through the full pipeline (aligned with the C++ reference implementation's
        /// SendMessage):validation → '/'-command routing → OnBeforeSend
        /// (rewrite or block) → local archive → wire → OnAfterSend. Private
        /// sends normalize channel_id to the sorted "a|b" pair; every other
        /// channel type needs an explicit ChannelId. Messages that never go
        /// on the wire throw RequestError(Blocked) (command handled, unknown
        /// command, interceptor drop); invalid arguments throw
        /// ArgumentException; transport errors surface as
        /// RequestError(Closed/Timeout). A returned response may still carry
        /// a non-OK Code (rate limit, invalid param…) — read resp.Code.</summary>
        public async Task<Chirp.Chat.SendMessageResponse> SendMessageAsync(SendOptions options,
            string content, string senderId, int? timeoutMs = null)
        {
            if (options == null)
            {
                throw new ArgumentNullException(nameof(options));
            }
            if (Status != ConnStatus.Connected)
            {
                // State check precedes argument validation (C++ reference implementation order).
                throw new RequestError(RequestErrorKind.Closed);
            }
            if (string.IsNullOrEmpty(content))
            {
                throw new ArgumentException("content is empty", nameof(content));
            }
            if (senderId == null)
            {
                throw new ArgumentException("senderId is required", nameof(senderId));
            }
            if (options.ChannelType == Chirp.Chat.ChannelType.Private)
            {
                if (string.IsNullOrEmpty(options.ReceiverId))
                {
                    throw new ArgumentException("private send needs ReceiverId", nameof(options));
                }
            }
            else if (string.IsNullOrEmpty(options.ChannelId))
            {
                throw new ArgumentException(
                    options.ChannelType + " send needs an explicit ChannelId", nameof(options));
            }

            if (content.StartsWith("/", StringComparison.Ordinal) &&
                TryRouteCommand(content, senderId, out var handled))
            {
                throw new RequestError(RequestErrorKind.Blocked, message: handled
                    ? "command handled locally"
                    : "unknown command, dropped locally: " + content);
            }

            var request = BuildSendRequest(options, content, senderId);
            var interceptor = SnapshotInterceptor();
            if (interceptor != null)
            {
                bool allowed;
                try
                {
                    allowed = interceptor.OnBeforeSend(request);
                }
                catch (Exception)
                {
                    allowed = false; // a throwing interceptor is a blocking one
                }
                if (!allowed)
                {
                    throw new RequestError(RequestErrorKind.Blocked,
                        message: "message blocked by interceptor");
                }
            }
            var store = SnapshotStore();
            if (store != null)
            {
                try
                {
                    store.Save(StoredCopyOf(request));
                }
                catch (Exception)
                {
                    // A failing store must not take the send down with it.
                }
            }
            var resp = await RequestAsync(Specs.SendMessage, request, timeoutMs).ConfigureAwait(false);
            if (interceptor != null)
            {
                try
                {
                    interceptor.OnAfterSend(request);
                }
                catch (Exception)
                {
                    // One bad hook must not mask the response.
                }
            }
            return resp;
        }

        /// <summary>Message search (SEARCH_MESSAGE_REQ/RESP 2248/2249): keyword is required,
        /// everything else optional. Returns SearchMessageResponse{Code, Matches[], HasMore}.
        /// aligned with the C++ reference implementation: the connection-state check precedes argument validation; an empty keyword throws
        /// ArgumentException; a non-connected state throws RequestError(Closed).</summary>
        public async Task<Chirp.Chat.SearchMessageResponse> SearchMessagesAsync(string keyword,
            string channelId = "", int[]? contentTypes = null, long beforeTimestamp = 0,
            string beforeMessageId = "", int limit = 20, int? timeoutMs = null)
        {
            if (Status != ConnStatus.Connected)
            {
                throw new RequestError(RequestErrorKind.Closed);
            }
            if (string.IsNullOrEmpty(keyword))
            {
                throw new ArgumentException("keyword is required", nameof(keyword));
            }
            var request = new Chirp.Chat.SearchMessageRequest
            {
                Keyword = keyword,
                ChannelId = channelId ?? "",
                BeforeTimestamp = beforeTimestamp,
                BeforeMessageId = beforeMessageId ?? "",
                Limit = limit > 0 ? limit : 20,
            };
            if (contentTypes != null && contentTypes.Length > 0)
            {
                request.ContentTypes.Add(contentTypes);
            }
            return await RequestAsync(Specs.SearchMessage, request, timeoutMs).ConfigureAwait(false);
        }

        /// <summary>Set group nickname (SET_MEMBER_ALIAS_REQ/RESP 2122/2123): operator
        /// sets target's display alias within group. An empty alias string = clear. Returns
        /// SetMemberAliasResponse. The connection-state check precedes argument validation; a non-connected state throws
        /// RequestError(Closed)。</summary>
        public async Task<Chirp.Chat.SetMemberAliasResponse> SetMemberAliasAsync(string groupId,
            string targetUserId, string alias, int? timeoutMs = null)
        {
            if (Status != ConnStatus.Connected)
            {
                throw new RequestError(RequestErrorKind.Closed);
            }
            var request = new Chirp.Chat.SetMemberAliasRequest
            {
                GroupId = groupId ?? "",
                TargetUserId = targetUserId ?? "",
                Alias = alias ?? "",
            };
            return await RequestAsync(Specs.SetMemberAlias, request, timeoutMs).ConfigureAwait(false);
        }

        /// <summary>Admin group mute (SET_GROUP_MUTE_REQ/RESP 2250/2251): a MODERATOR+
        /// mutes/unmutes target. durationSec=0 unmutes; cap of 30 days. Returns
        /// SetGroupMuteResponse. The connection-state check precedes argument validation; a non-connected state throws
        /// RequestError(Closed)。</summary>
        public async Task<Chirp.Chat.SetGroupMuteResponse> SetGroupMuteAsync(string groupId,
            string targetUserId, long durationSec, int? timeoutMs = null)
        {
            if (Status != ConnStatus.Connected)
            {
                throw new RequestError(RequestErrorKind.Closed);
            }
            var request = new Chirp.Chat.SetGroupMuteRequest
            {
                GroupId = groupId ?? "",
                TargetUserId = targetUserId ?? "",
                DurationSec = durationSec,
            };
            return await RequestAsync(Specs.SetGroupMute, request, timeoutMs).ConfigureAwait(false);
        }

        /// <summary>Report a message (REPORT_MESSAGE_REQ/RESP 2253/2254): the server's in-memory ledger
        /// deduplicates by (message_id, reporter_id) for idempotence; the response echoes the cumulative report count. reason is optional
        /// (cap of 500 code points, server-validated). Returns ReportMessageResponse. The connection-state check precedes
        /// argument validation; a non-connected state throws RequestError(Closed).</summary>
        public async Task<Chirp.Chat.ReportMessageResponse> ReportMessageAsync(string messageId,
            string reason = "", int? timeoutMs = null)
        {
            if (Status != ConnStatus.Connected)
            {
                throw new RequestError(RequestErrorKind.Closed);
            }
            var request = new Chirp.Chat.ReportMessageRequest
            {
                MessageId = messageId ?? "",
                Reason = reason ?? "",
            };
            return await RequestAsync(Specs.ReportMessage, request, timeoutMs).ConfigureAwait(false);
        }

        /// <summary>Anti-harassment DM restriction (SET_DM_RESTRICTION_REQ/RESP 2255/2256):
        /// a receiver-side switch, off by default. When enabled, strangers' direct messages are rejected with DM_RESTRICTED (the message is not
        /// persisted anywhere). The switch is in-memory server io-thread state and resets on process restart. The connection-state check
        /// precedes argument validation; a non-connected state throws RequestError(Closed).</summary>
        public async Task<Chirp.Chat.SetDmRestrictionResponse> SetDmRestrictionAsync(bool enabled,
            int? timeoutMs = null)
        {
            if (Status != ConnStatus.Connected)
            {
                throw new RequestError(RequestErrorKind.Closed);
            }
            var request = new Chirp.Chat.SetDmRestrictionRequest
            {
                Enabled = enabled,
            };
            return await RequestAsync(Specs.SetDmRestriction, request, timeoutMs).ConfigureAwait(false);
        }

        /// <summary>Read the anti-harassment DM restriction switch state (GET_DM_RESTRICTION_REQ/RESP
        /// 2257/2258). Returns GetDmRestrictionResponse{code, enabled}.</summary>
        public async Task<Chirp.Chat.GetDmRestrictionResponse> GetDmRestrictionAsync(
            int? timeoutMs = null)
        {
            if (Status != ConnStatus.Connected)
            {
                throw new RequestError(RequestErrorKind.Closed);
            }
            return await RequestAsync(Specs.GetDmRestriction,
                new Chirp.Chat.GetDmRestrictionRequest(), timeoutMs).ConfigureAwait(false);
        }

        // ----- hook internals -----

        // level: client-declared game level (world-channel level gate,
        // game_chat_features P1). Same trust class as the login token; 0 =
        // undeclared (server gate defaults off).
        private Task<Chirp.Auth.LoginResponse> PostLoginAsync(string token, string deviceId,
            int? timeoutMs, int level)
        {
            return RequestAsync(Specs.Login, new Chirp.Auth.LoginRequest
            {
                Token = token,
                DeviceId = deviceId,
                Platform = "unity",
                SupportsMessageAck = true,
                // Message compression consumer surface: the GET_HISTORY decode side unwraps messages_gzip.
                SupportsGzip = true,
                Level = level,
            }, timeoutMs);
        }

        private static Chirp.Chat.SendMessageRequest BuildSendRequest(SendOptions options,
            string content, string senderId)
        {
            string channelId;
            if (options.ChannelType == Chirp.Chat.ChannelType.Private)
            {
                // DM normalization: the lexicographically smaller of the two ids goes first (same as the server).
                channelId = string.CompareOrdinal(senderId, options.ReceiverId) <= 0
                    ? senderId + "|" + options.ReceiverId
                    : options.ReceiverId + "|" + senderId;
            }
            else
            {
                channelId = options.ChannelId;
            }
            return new Chirp.Chat.SendMessageRequest
            {
                SenderId = senderId,
                ReceiverId = options.ReceiverId,
                ChannelType = options.ChannelType,
                ChannelId = channelId,
                MsgType = options.MsgType,
                ReplyToMessageId = options.ReplyToMessageId,
                Metadata = options.Metadata,
                Content = Google.Protobuf.ByteString.CopyFrom(
                    Encoding.UTF8.GetBytes(content)),
                ClientTimestamp = DateTimeOffset.UtcNow.ToUnixTimeMilliseconds(),
            };
        }

        /// <summary>Send-side archive: fields equivalent to the wire request, MessageId left empty (fire-and-
        /// forget never receives the server id; read resp.MessageId when the id is needed—C++ reference implementation behavior).</summary>
        private static Chirp.Chat.ChatMessage StoredCopyOf(Chirp.Chat.SendMessageRequest request)
        {
            return new Chirp.Chat.ChatMessage
            {
                SenderId = request.SenderId,
                ReceiverId = request.ReceiverId,
                ChannelType = request.ChannelType,
                ChannelId = request.ChannelId,
                MsgType = request.MsgType,
                Content = request.Content,
                Timestamp = request.ClientTimestamp,
                ReplyToMessageId = request.ReplyToMessageId,
                Metadata = request.Metadata,
            };
        }

        /// <summary>'/'-command routing (C++ contract): zero handlers → pass
        /// through (returns false). With any handler registered the message
        /// is consumed locally either way — returns true with
        /// <paramref name="handled"/> telling hit from miss.</summary>
        private bool TryRouteCommand(string content, string senderId, out bool handled)
        {
            handled = false;
            ICommandHandler[] commands;
            lock (_gate)
            {
                commands = _commands.ToArray();
            }
            if (commands.Length == 0)
            {
                return false;
            }
            var name = content.Substring(1);
            var args = "";
            var space = name.IndexOf(' ');
            if (space >= 0)
            {
                args = name.Substring(space + 1);
                name = name.Substring(0, space);
            }
            foreach (var command in commands)
            {
                if (command.Name != name) continue;
                try
                {
                    handled = command.Execute(args, senderId);
                }
                catch (Exception)
                {
                    handled = false; // a throwing handler declines
                }
                if (handled) return true;
            }
            return true;
        }
    }
}
