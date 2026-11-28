#pragma once

#include "sdk.h"
#include "proto/chat.pb.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <asio.hpp>

namespace chirp {
namespace sdk {

// Hook interfaces (held inside sdk_client.cc; callers include the matching
// header and implement the subclass).
class MessageInterceptor;
class AuthProvider;
class MessageStore;
class ChatEventListener;
class CommandHandler;

// ---- Typed callbacks for the convenience APIs: ec only covers the transport
// layer (NotConnected/Timeout/Closed/Kicked) and protocol anomalies
// (BadResponse); server-side business results (auth failure, invalid params,
// rate limiting, dedicated codes, etc.) must always be read from resp.code();
// ec == OK does not mean business success.
using SendResponseCallback =
    std::function<void(const std::error_code& ec, const chirp::chat::SendMessageResponse&)>;
using HistoryCallback =
    std::function<void(const std::error_code& ec, const chirp::chat::GetHistoryResponse&)>;
using MarkReadCallback =
    std::function<void(const std::error_code& ec, const chirp::chat::MarkReadResponse&)>;
using UnreadCountCallback =
    std::function<void(const std::error_code& ec, const chirp::chat::GetUnreadCountResponse&)>;
using BlockSenderCallback =
    std::function<void(const std::error_code& ec, const chirp::chat::BlockMessageSenderResponse&)>;
using UnblockSenderCallback =
    std::function<void(const std::error_code& ec, const chirp::chat::UnblockMessageSenderResponse&)>;
using BlockedSendersCallback =
    std::function<void(const std::error_code& ec, const chirp::chat::GetBlockedSendersResponse&)>;
using SetMuteCallback =
    std::function<void(const std::error_code& ec, const chirp::chat::SetChannelMuteResponse&)>;
using ChannelMutesCallback =
    std::function<void(const std::error_code& ec, const chirp::chat::GetChannelMutesResponse&)>;
using TypingUsersCallback =
    std::function<void(const std::error_code& ec, const chirp::chat::GetTypingUsersResponse&)>;
using EditMessageCallback =
    std::function<void(const std::error_code& ec, const chirp::chat::EditMessageResponse&)>;
using DeleteMessageCallback =
    std::function<void(const std::error_code& ec, const chirp::chat::DeleteMessageResponse&)>;
using AddReactionCallback =
    std::function<void(const std::error_code& ec, const chirp::chat::AddReactionResponse&)>;
using RemoveReactionCallback =
    std::function<void(const std::error_code& ec, const chirp::chat::RemoveReactionResponse&)>;
using ReactionsCallback =
    std::function<void(const std::error_code& ec, const chirp::chat::GetReactionsResponse&)>;
using ReadReceiptsCallback =
    std::function<void(const std::error_code& ec, const chirp::chat::GetReadReceiptsResponse&)>;
using CreateGroupCallback =
    std::function<void(const std::error_code& ec, const chirp::chat::CreateGroupResponse&)>;
using JoinGroupCallback =
    std::function<void(const std::error_code& ec, const chirp::chat::JoinGroupResponse&)>;
using LeaveGroupCallback =
    std::function<void(const std::error_code& ec, const chirp::chat::LeaveGroupResponse&)>;
using InviteToGroupCallback =
    std::function<void(const std::error_code& ec, const chirp::chat::InviteToGroupResponse&)>;
using KickMemberCallback =
    std::function<void(const std::error_code& ec, const chirp::chat::KickMemberResponse&)>;
using GroupInfoCallback =
    std::function<void(const std::error_code& ec, const chirp::chat::GetGroupInfoResponse&)>;
using GroupMembersCallback =
    std::function<void(const std::error_code& ec, const chirp::chat::GetGroupMembersResponse&)>;
using UserGroupsCallback =
    std::function<void(const std::error_code& ec, const chirp::chat::GetUserGroupsResponse&)>;
using MentionSuggestionsCallback =
    std::function<void(const std::error_code& ec, const chirp::chat::GetMentionSuggestionsResponse&)>;
using BulkDeleteCallback =
    std::function<void(const std::error_code& ec, const chirp::chat::BulkDeleteResponse&)>;
using SearchMessagesCallback =
    std::function<void(const std::error_code& ec, const chirp::chat::SearchMessageResponse&)>;
using SetMemberAliasCallback =
    std::function<void(const std::error_code& ec, const chirp::chat::SetMemberAliasResponse&)>;
using SetGroupMuteCallback =
    std::function<void(const std::error_code& ec, const chirp::chat::SetGroupMuteResponse&)>;
using ReportMessageCallback =
    std::function<void(const std::error_code& ec, const chirp::chat::ReportMessageResponse&)>;
using SetDmRestrictionCallback =
    std::function<void(const std::error_code& ec, const chirp::chat::SetDmRestrictionResponse&)>;
using GetDmRestrictionCallback =
    std::function<void(const std::error_code& ec, const chirp::chat::GetDmRestrictionResponse&)>;

// Chat client SDK: persistent TCP connection straight to the chat gateway,
// with [u32_be len][Packet protobuf] frames. sequence correlates requests with
// responses, 25s heartbeat (pong echo verification; consecutive loss means
// dead), exponential backoff auto-reconnect on disconnect (KICK is terminal),
// per-request timeout. Same connection semantics as the web/mobile/unity
// ChirpClient.
class ChatClient {
public:
  explicit ChatClient(const ChatConfig& config);
  ~ChatClient();

  // Copy and move are forbidden
  ChatClient(const ChatClient&) = delete;
  ChatClient& operator=(const ChatClient&) = delete;
  ChatClient(ChatClient&&) = delete;
  ChatClient& operator=(ChatClient&&) = delete;

  // Connection management. Connect() may be issued again after
  // Kicked/Disconnected; a mid-session disconnect enters WaitingReconnect and
  // reconnects automatically, while Disconnect() cancels all retries.
  void Connect();
  void Disconnect();
  ConnectionState GetState() const;

  // Authentication (convenience wrapper over LOGIN_REQ/LOGIN_RESP). level is
  // the game level declared by the client (game_chat_features P1 world
  // channel level gate): the chat plane has no level data source, so the gate
  // is judged on the declared value, at the same trust level as the login
  // identity; 0 = not declared, and the server-side --world_channel_min_level
  // defaults to off, so not declaring it does not affect existing deployments.
  void Login(const std::string& token, LoginCallback cb, int32_t level = 0);
  void Logout();

  // Messages: convenience wrapper for direct-message text (fire-and-forget;
  // use Request(SendMessageReq/Resp) if you need the server message id)
  void SendMessage(const std::string& receiver, const std::string& content);
  void SetMessageCallback(MessageCallback cb);

  // Generic request-response: sends msg_id_req with body as the request
  // message bytes; responses are correlated to msg_id_resp by sequence
  // (mismatched responses are ignored), timeout fires Timeout, disconnect/kick
  // fire Closed/Kicked. Callable from any thread.
  void Request(uint32_t msg_id_req, uint32_t msg_id_resp, const std::string& body,
               ResponseCallback cb);

  // Subscribe to notifies (server pushes with sequence==0); returns an
  // unsubscribe handle. Callbacks run on the io thread.
  NotifyHandle OnNotify(uint32_t msg_id, NotifyCallback cb);
  void OffNotify(NotifyHandle handle);

  // Event callbacks
  void SetDisconnectCallback(DisconnectCallback cb);
  void SetKickCallback(KickCallback cb);

  // ---- Hook interface registration (contract in
  // docs/design-notes/sdk_hooks.md): callable from any thread, must complete
  // before Connect(); all callbacks fire on the SDK's internal io thread, and
  // the engine adapter layer dispatches back to the game thread.
  // Message interception: rewrite or block before sending (OnBeforeSend),
  // rewrite or drop before receiving (OnBeforeReceive).
  void SetMessageInterceptor(std::shared_ptr<MessageInterceptor> interceptor);
  // Auth provider: when Login("") is called the token is obtained via
  // GetToken(); on login AUTH_FAILED, OnTokenExpired is invoked to allow one
  // token refresh and re-login.
  void SetAuthProvider(std::shared_ptr<AuthProvider> provider);
  // Local message store: both received and sent messages are Saved; if unset,
  // nothing is persisted at all.
  void SetMessageStore(std::unique_ptr<MessageStore> store);
  // Lifecycle listeners; multiple may be registered and fire in registration
  // order.
  void AddListener(std::shared_ptr<ChatEventListener> listener);
  // Chat command handlers ('/trade' etc.). Once at least one is registered,
  // SendMessage calls of the form "/cmd args" no longer go to the server and
  // are routed locally; with none registered, '/' messages are sent as usual.
  void RegisterCommand(std::unique_ptr<CommandHandler> handler);

  // ---- MessageStore forwarding queries: direct access to the registered
  // store, callable from any thread (thread safety of a custom store is the
  // implementer's responsibility). With no store set, LoadHistory returns
  // empty, GetUnreadCount returns 0, and MarkRead/CleanupMessages are no-ops.
  std::vector<chirp::chat::ChatMessage> LoadHistory(
      chirp::chat::ChannelType type, const std::string& channel_id,
      int limit, int64_t before_timestamp = 0);
  void MarkRead(chirp::chat::ChannelType type, const std::string& channel_id,
                const std::string& message_id);
  int GetUnreadCount(chirp::chat::ChannelType type,
                     const std::string& channel_id);
  void CleanupMessages(int64_t older_than);

  // ---- Convenience APIs (server round trips): cover high-frequency areas
  // such as messages/read state/block list/mutes/typing state/reactions/groups.
  // Callback types are in sdk.h -- ec reports only transport and protocol
  // errors; business results come from resp.code(). Difference from the hook
  // forwarding methods (LoadHistory/MarkRead/GetUnreadCount): the hook family
  // reads and writes local storage, while the Fetch* family issues server
  // requests. Callable from any thread. For full fields use the raw
  // Request()/OnNotify() interface.

  // Extended send: group/world/direct/reply in one pass. For direct messages
  // channel_id is normalized from (sender, receiver) (matching the server);
  // channel_id is required for non-PRIVATE channels. Takes a callback -- read
  // the message id from resp.message_id() and rejections from resp.code()
  // (e.g. CONTENT_TOO_LONG/WORD_FILTERED). Also passes through interceptors,
  // command routing, and local storage.
  struct SendOptions {
    chirp::chat::ChannelType channel_type = chirp::chat::PRIVATE;
    std::string channel_id;            // required for non-PRIVATE
    std::string receiver_id;           // required for PRIVATE
    std::string reply_to_message_id;   // id of the message replied to; empty = no reply
    chirp::chat::MsgType msg_type = chirp::chat::TEXT;  // message type, plain text by default
    std::string metadata;              // link metadata bytes (e.g. CoordMetadata for COORD_LINK)
  };
  void SendMessage(const SendOptions& opts, const std::string& content,
                   SendResponseCallback cb);

  // Server history: fetch by channel, returned in authoritative server order
  // (complementary to local LoadHistory).
  void FetchHistory(chirp::chat::ChannelType type, const std::string& channel_id,
                    int limit, int64_t before_timestamp, HistoryCallback cb);

  // Read state: mark a channel read up to message_id (server-side cursor and
  // unread count source).
  void MarkChannelRead(chirp::chat::ChannelType type, const std::string& channel_id,
                       const std::string& message_id, MarkReadCallback cb);
  // All unread counts: total and per-channel breakdown (server-aggregated).
  void FetchUnreadCount(UnreadCountCallback cb);

  // Block list: block/unblock/list; messages from blocked senders are silently
  // filtered by the server.
  void BlockUser(const std::string& user_id, BlockSenderCallback cb);
  void UnblockUser(const std::string& user_id, UnblockSenderCallback cb);
  void FetchBlockedUsers(BlockedSendersCallback cb);

  // Channel mute (direct/guild/world channels can be muted; see server-side
  // IsMuteableChannel).
  void SetChannelMute(chirp::chat::ChannelType type, bool muted, SetMuteCallback cb);
  void FetchChannelMutes(ChannelMutesCallback cb);

  // Typing state: broadcast "typing" (no response, fire-and-forget); query who
  // is currently typing.
  void SendTypingIndicator(chirp::chat::ChannelType type, const std::string& channel_id,
                           bool is_typing);
  void FetchTypingUsers(chirp::chat::ChannelType type, const std::string& channel_id,
                        TypingUsersCallback cb);

  // Message operations: edit (author) / delete (hard_delete is admin-only
  // semantics, passed through) / reaction receipts / read receipt queries.
  void EditMessage(const std::string& message_id, const std::string& content,
                   EditMessageCallback cb);
  void DeleteMessage(const std::string& message_id, bool hard_delete,
                     DeleteMessageCallback cb);
  // Recall (game plane P0): the sender recalls their own message within the
  // server recall window (2 minutes for direct/guild by default, tunable via
  // `--recall_window_sec` / `--recall_channels`). INVALID_PARAM means the
  // window has passed / recall is disabled for the channel / it was already
  // recalled; non-senders receive AUTH_FAILED.
  void RecallMessage(const std::string& message_id, DeleteMessageCallback cb);
  void AddReaction(const std::string& message_id, const std::string& emoji,
                   AddReactionCallback cb);
  void RemoveReaction(const std::string& message_id, const std::string& emoji,
                      RemoveReactionCallback cb);
  void FetchReactions(const std::string& message_id, const std::string& emoji,
                      ReactionsCallback cb);  // empty emoji = all
  void FetchReadReceipts(const std::string& message_id, ReadReceiptsCallback cb);

  // Bulk delete (validates channel_id ownership).
  void BulkDeleteMessages(const std::vector<std::string>& message_ids,
                          const std::string& channel_id, BulkDeleteCallback cb);

  // @mention suggestions (by channel and query prefix).
  void FetchMentionSuggestions(const std::string& channel_id, const std::string& query,
                               MentionSuggestionsCallback cb);

  // Groups: create/join/leave/invite/kick/query. ttl_seconds = temporary
  // channel (P1, 2026-10-15): 0 = permanent group; a positive value is
  // converted by the server into GroupInfo.expires_at and sent down (30-day
  // cap; INVALID_PARAM if exceeded); once expired the group is treated as
  // nonexistent.
  void CreateGroup(const std::string& group_name, const std::string& description,
                   CreateGroupCallback cb);
  void CreateGroup(const std::string& group_name, const std::string& description,
                   int64_t ttl_seconds, CreateGroupCallback cb);
  void JoinGroup(const std::string& group_id, JoinGroupCallback cb);
  void LeaveGroup(const std::string& group_id, LeaveGroupCallback cb);
  void InviteToGroup(const std::string& group_id, const std::string& user_id,
                     InviteToGroupCallback cb);
  void KickMember(const std::string& group_id, const std::string& user_id,
                  KickMemberCallback cb);
  void FetchGroupInfo(const std::string& group_id, GroupInfoCallback cb);
  void FetchGroupMembers(const std::string& group_id, int limit, int offset,
                         GroupMembersCallback cb);
  void FetchUserGroups(int limit, int offset, UserGroupsCallback cb);

  // Message search (SEARCH_MESSAGE_REQ/RESP 2248/2249): keyword is required;
  // all other parameters are optional. Returns
  // SearchMessageResponse{code, matches[], has_more}.
  void SearchMessages(const std::string& keyword, SearchMessagesCallback cb,
                      const std::string& channel_id = "",
                      const std::vector<int32_t>& content_types = {},
                      int64_t before_timestamp = 0,
                      const std::string& before_message_id = "",
                      int32_t limit = 20);

  // Set group nickname (SET_MEMBER_ALIAS_REQ/RESP 2122/2123): operator sets
  // the display alias of target within the group. An empty alias clears it.
  // Returns SetMemberAliasResponse.
  void SetMemberAlias(const std::string& group_id, const std::string& target_user_id,
                      const std::string& alias, SetMemberAliasCallback cb);

  // Group admin mute (SET_GROUP_MUTE_REQ/RESP 2250/2251): when operator is a
  // MODERATOR+ of the group, mute/unmute target (duration_sec=0 unmutes;
  // 30-day cap). Returns
  // SetGroupMuteResponse{code, group_id, user_id, muted_until_ts}.
  void SetGroupMute(const std::string& group_id, const std::string& target_user_id,
                    int64_t duration_sec, SetGroupMuteCallback cb);

  // Report a message (REPORT_MESSAGE_REQ/RESP 2253/2254): the server's
  // in-memory ledger deduplicates on (message_id, reporter_id) for
  // idempotence, and the response echoes the deduplicated cumulative report
  // count. The reason is optional (500-code-point cap, validated server-side).
  // Returns ReportMessageResponse{code, message_id, report_count}.
  void ReportMessage(const std::string& message_id, const std::string& reason,
                     ReportMessageCallback cb);

  // Anti-harassment direct-message restriction
  // (SET/GET_DM_RESTRICTION_REQ/RESP 2255-2258, 2026-10-15): receiver toggle
  // (off by default); when enabled, DMs from strangers are rejected with
  // DM_RESTRICTED (the message is not persisted anywhere). Stranger = not a
  // friend on the social plane and shares no group; friends, group mates,
  // self, and NPCs are exempt. The toggle is io-thread in-memory state and
  // resets on process restart.
  void SetDmRestriction(bool enabled, SetDmRestrictionCallback cb);
  void FetchDmRestriction(GetDmRestrictionCallback cb);

private:
  class Impl;
  std::unique_ptr<Impl> impl_;
};

} // namespace sdk
} // namespace chirp
