#include "chirp/sdk_client.h"

#include <array>
#include <chrono>
#include <cstdlib>
#include <deque>
#include <functional>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "common/logger.h"
#include "common/gzip.h"
#include "network/length_prefixed_framer.h"
#include "network/protobuf_framing.h"
#include "proto/auth.pb.h"
#include "proto/chat.pb.h"
#include "proto/common.pb.h"
#include "proto/gateway.pb.h"

#include "chirp/auth_provider.h"
#include "chirp/chat_event_listener.h"
#include "chirp/command_handler.h"
#include "chirp/message_interceptor.h"
#include "chirp/message_store.h"

#include "backoff.h"

namespace chirp {
namespace sdk {

namespace {

using chirp::gateway::MsgID;

int64_t NowMs() {
  using namespace std::chrono;
  return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

std::error_code MakeEc(ChatError e) { return make_error_code(e); }
// Unwraps gzip-form history responses (message compression, game_chat_features
// P2): after login declares supports_gzip, the server packs the message list
// into a same-typed GetHistoryResponse, compresses it, and puts it in
// messages_gzip. We decompress it back into plaintext messages and clear the
// compressed field so upper-layer callbacks see only the uniform form; bad
// containers/payloads report BadResponse rather than being swallowed.
bool InflateGzipHistory(chirp::chat::GetHistoryResponse* resp) {
  if (resp->messages_gzip().empty()) {
    return true;
  }
  std::string inflated;
  if (!common::GzipDecompress(resp->messages_gzip(), &inflated)) {
    return false;
  }
  chirp::chat::GetHistoryResponse inner;
  if (!inner.ParseFromString(inflated)) {
    return false;
  }
  resp->mutable_messages()->Swap(inner.mutable_messages());
  resp->clear_messages_gzip();
  return true;
}

// A pending request associated with one sequence.
struct PendingRequest {
  uint32_t resp_msg_id;
  ResponseCallback cb;
  std::shared_ptr<asio::steady_timer> timer;
};

} // namespace

// ChatClient implementation class (Pimpl pattern). Public methods may be
// called from any thread; connecting, state transitions, frame parsing, and
// the pending table are all pinned to the internal io thread and need no
// locks among themselves; user callback tables (on_*, notify subs) may be
// written from external threads and are protected by callbacks_mutex_.
class ChatClient::Impl {
public:
  explicit Impl(const ChatConfig& config)
      : config_(config),
        state_(ConnectionState::Disconnected),
        work_(asio::make_work_guard(io_context_)),
        heartbeat_timer_(io_context_),
        reconnect_timer_(io_context_),
        renew_timer_(io_context_),
        thread_([this] { io_context_.run(); }) {
    std::srand(static_cast<unsigned>(NowMs()));
  }

  ~Impl() {
    Disconnect();
    work_.reset();
    io_context_.stop();
    if (thread_.joinable()) {
      thread_.join();
    }
  }

  ConnectionState GetState() const {
    return state_.load();
  }

  void Connect() {
    asio::post(io_context_, [this] {
      // Kicked is terminal, but the player may reset by calling Connect()
      // again; an explicit Connect() also cancels any pending auto-reconnect
      // and clears the backoff counter.
      user_disconnect_ = false;
      reconnect_timer_.cancel();
      reconnect_attempts_ = 0;
      kicked_ = false;
      if (state_ == ConnectionState::Connected ||
          state_ == ConnectionState::LoggedIn ||
          state_ == ConnectionState::Connecting) {
        return;
      }
      StartConnect();
    });
  }

  void Disconnect() {
    asio::post(io_context_, [this] {
      user_disconnect_ = true;
      reconnect_timer_.cancel();
      DoClose(/*notify=*/false, std::error_code{});
      SetState(ConnectionState::Disconnected);
    });
  }

  void Login(const std::string& token, LoginCallback cb, int32_t level) {
    asio::post(io_context_, [this, token, cb = std::move(cb), level]() mutable {
      // With an AuthProvider registered, an empty token is issued by the
      // provider; an explicit token takes precedence.
      std::string effective = token;
      if (effective.empty()) {
        if (auto provider = SnapshotAuthProvider()) {
          effective = provider->GetToken();
        }
      }
      // Kept in an io-thread member so renewal re-login (reusing IssueLogin)
      // carries the same declared level.
      login_level_ = level;
      if (effective.empty()) {
        cb(MakeEc(ChatError::InvalidParam), "");
        return;
      }
      if (state_ != ConnectionState::Connected && state_ != ConnectionState::LoggedIn) {
        cb(MakeEc(ChatError::NotConnected), "");
        return;
      }
      // New login chain: drop a dangling renewal callback and allow token
      // renewal once again.
      if (auth_renewing_) {
        auth_renewing_ = false;
        auto stale = std::move(pending_renew_cb_);
        pending_renew_cb_ = nullptr;
        if (stale) {
          stale(MakeEc(ChatError::LoginFailed), "");
        }
      }
      renewal_used_ = false;
      renew_timer_.cancel();
      IssueLogin(effective, std::move(cb));
    });
  }

  // Sends LOGIN_REQ and handles the response; shared by first login and
  // renewal re-login. Called on the io thread.
  void IssueLogin(const std::string& token, LoginCallback cb) {
    chirp::auth::LoginRequest req;
    req.set_token(token);
    req.set_device_id("sdk_device");
    req.set_platform("pc");
    req.set_level(login_level_);
    // Message compression consumer side (game_chat_features P2): the SDK has
    // its own decompression path and declares it at login, so the server may
    // send gzip-form history reads for this session.
    req.set_supports_gzip(true);
    SendRequest(MsgID::LOGIN_REQ, MsgID::LOGIN_RESP, req.SerializeAsString(),
        [this, cb = std::move(cb)](const std::error_code& ec, const std::string& body) mutable {
          if (ec) {
            cb(ec, "");
            return;
          }
          chirp::auth::LoginResponse resp;
          const bool parsed = resp.ParseFromString(body);
          if (!parsed || resp.code() != chirp::common::OK) {
            // A parse failure has no trustworthy code; report -1.
            HandleLoginFailure(parsed ? static_cast<int>(resp.code()) : -1,
                               std::move(cb));
            return;
          }
          user_id_ = resp.user_id();
          session_id_ = resp.session_id();
          auth_renewing_ = false;
          renew_timer_.cancel();
          SetState(ConnectionState::LoggedIn);
          reconnect_attempts_ = 0;
          NotifyAuthOutcome(static_cast<int>(chirp::common::OK), user_id_);
          cb(std::error_code{}, user_id_);
        });
  }

  // Login failure wrap-up: on AUTH_FAILED with a provider registered and no
  // renewal yet in this login chain, grant one token renewal chance
  // (OnTokenExpired -> renew -> IssueLogin); if it still fails after renewal,
  // do not renew again and fail outright.
  void HandleLoginFailure(int code, LoginCallback cb) {
    if (code == static_cast<int>(chirp::common::AUTH_FAILED) && !renewal_used_) {
      if (auto provider = SnapshotAuthProvider()) {
        renewal_used_ = true;
        auth_renewing_ = true;
        pending_renew_cb_ = std::move(cb);
        NotifyAuthOutcome(code, "");
        // If the game never calls renew, enter Disconnected and report
        // failure as specified in the design doc.
        renew_timer_.expires_after(
            std::chrono::milliseconds(config_.request_timeout_ms));
        renew_timer_.async_wait([this](const std::error_code& timer_ec) {
          if (timer_ec || !auth_renewing_) {
            return;  // Already renewed or connection closed; cb handled by renewal/DoClose path
          }
          auth_renewing_ = false;
          auto cb = std::move(pending_renew_cb_);
          pending_renew_cb_ = nullptr;
          // Renewal timeout = authentication failure for this session: do not
          // enter auto-reconnect (the pending read will complete as aborted
          // due to the close; pre-marking avoids it calling
          // ScheduleReconnect again).
          user_disconnect_ = true;
          DoClose(/*notify=*/false, std::error_code{});
          SetState(ConnectionState::Disconnected);
          if (cb) {
            cb(MakeEc(ChatError::LoginFailed), "");
          }
        });
        // renew may be called asynchronously on the game thread; post back to
        // the io thread for re-login. As with other public methods, calling
        // after the client is destroyed is a caller-side contract violation.
        provider->OnTokenExpired([this](const std::string& new_token) {
          asio::post(io_context_, [this, new_token] {
            if (!auth_renewing_) {
              return;  // Timed out / closed / superseded by a new login chain
            }
            auth_renewing_ = false;  // At most one renewal per login chain
            auto cb = std::move(pending_renew_cb_);
            pending_renew_cb_ = nullptr;
            renew_timer_.cancel();
            if (new_token.empty() || state_ != ConnectionState::Connected) {
              if (cb) {
                cb(MakeEc(ChatError::LoginFailed), "");
              }
              return;
            }
            IssueLogin(new_token, std::move(cb));
          });
        });
        return;
      }
    }
    NotifyAuthOutcome(code, "");
    if (cb) {
      cb(MakeEc(ChatError::LoginFailed), "");
    }
  }

  void Logout() {
    asio::post(io_context_, [this] {
      if (state_ != ConnectionState::LoggedIn) {
        return;
      }

      chirp::auth::LogoutRequest req;
      req.set_user_id(user_id_);
      req.set_session_id(session_id_);
      SendPacket(MakePacket(MsgID::LOGOUT_REQ, req.SerializeAsString()));

      // Explicit logout differs from a disconnect: it must not trigger
      // auto-reconnect.
      user_disconnect_ = true;
      reconnect_timer_.cancel();
      DoClose(/*notify=*/false, std::error_code{});
      SetState(ConnectionState::Disconnected);
    });
  }

  void SendMessage(const std::string& receiver, const std::string& content) {
    asio::post(io_context_, [this, receiver, content] {
      if (state_ != ConnectionState::LoggedIn) {
        return;
      }
      if (receiver.empty()) {
        return;
      }
      // With commands registered, messages of the form '/xxx' go through
      // local command routing and do not enter the chat channel. With none
      // registered, the old behavior is kept: '/' messages are sent as plain
      // text (backward compatibility).
      if (!content.empty() && content.front() == '/' && HasCommands()) {
        if (!DispatchCommand(content)) {
          // No handler claimed it: drop locally; the engine layer handles
          // the unknown-command message.
          common::Logger::Instance().Warn("sdk: unknown command: " + content);
        }
        return;
      }

      chirp::chat::SendMessageRequest req;
      req.set_sender_id(user_id_);
      req.set_receiver_id(receiver);
      req.set_channel_type(chirp::chat::PRIVATE);
      req.set_channel_id(user_id_ <= receiver ? (user_id_ + "|" + receiver) : (receiver + "|" + user_id_));
      req.set_msg_type(chirp::chat::TEXT);
      req.set_content(content);
      req.set_client_timestamp(NowMs());

      auto interceptor = SnapshotInterceptor();
      if (interceptor && !interceptor->OnBeforeSend(req)) {
        common::Logger::Instance().Warn("sdk: send blocked by interceptor");
        return;
      }
      if (auto store = SnapshotStore()) {
        store->Save(MakeStoredSentMessage(req));
      }
      // fire-and-forget: if SEND_MESSAGE_RESP arrives late and finds no
      // pending entry, it takes the generic stray-response discard path. Use
      // Request() when delivery confirmation is needed.
      SendRequest(MsgID::SEND_MESSAGE_REQ, MsgID::SEND_MESSAGE_RESP, req.SerializeAsString(), nullptr);
      if (interceptor) {
        interceptor->OnAfterSend(req);
      }
    });
  }

  void Request(uint32_t msg_id_req, uint32_t msg_id_resp, const std::string& body,
               ResponseCallback cb) {
    asio::post(io_context_, [this, msg_id_req, msg_id_resp, body, cb = std::move(cb)]() mutable {
      if (state_ != ConnectionState::Connected && state_ != ConnectionState::LoggedIn) {
        if (cb) {
          cb(MakeEc(ChatError::NotConnected), "");
        }
        return;
      }
      // State confirmed, so SendRequest is guaranteed to send.
      SendRequest(msg_id_req, msg_id_resp, body, std::move(cb));
    });
  }

  NotifyHandle OnNotify(uint32_t msg_id, NotifyCallback cb) {
    std::lock_guard<std::mutex> lock(callbacks_mutex_);
    const auto handle = next_notify_handle_++;
    notify_subs_[msg_id][handle] = std::move(cb);
    return handle;
  }

  void OffNotify(NotifyHandle handle) {
    std::lock_guard<std::mutex> lock(callbacks_mutex_);
    for (auto& [msg_id, subs] : notify_subs_) {
      (void)msg_id;
      if (subs.erase(handle) > 0) {
        return;
      }
    }
  }

  void SetMessageCallback(MessageCallback cb) {
    std::lock_guard<std::mutex> lock(callbacks_mutex_);
    on_message_ = std::move(cb);
  }

  void SetDisconnectCallback(DisconnectCallback cb) {
    std::lock_guard<std::mutex> lock(callbacks_mutex_);
    on_disconnect_ = std::move(cb);
  }

  void SetKickCallback(KickCallback cb) {
    std::lock_guard<std::mutex> lock(callbacks_mutex_);
    on_kick_ = std::move(cb);
  }

  // ---- Hook registration (docs/design-notes/sdk_hooks.md): callable from
  // any thread, must complete before Connect(). Callbacks all fire on the io
  // thread; snapshots are copied under the lock and invoked outside it.
  void SetMessageInterceptor(std::shared_ptr<MessageInterceptor> interceptor) {
    std::lock_guard<std::mutex> lock(callbacks_mutex_);
    interceptor_ = std::move(interceptor);
  }

  void SetAuthProvider(std::shared_ptr<AuthProvider> provider) {
    std::lock_guard<std::mutex> lock(callbacks_mutex_);
    auth_provider_ = std::move(provider);
  }

  void SetMessageStore(std::unique_ptr<MessageStore> store) {
    std::lock_guard<std::mutex> lock(callbacks_mutex_);
    message_store_ = std::move(store);
  }

  void AddListener(std::shared_ptr<ChatEventListener> listener) {
    std::lock_guard<std::mutex> lock(callbacks_mutex_);
    listeners_.push_back(std::move(listener));
  }

  void RegisterCommand(std::unique_ptr<CommandHandler> handler) {
    std::lock_guard<std::mutex> lock(callbacks_mutex_);
    commands_.push_back(std::move(handler));
  }

  // MessageStore forwarding queries: the store can be accessed directly from
  // the game thread (thread safety of a custom store is the implementer's
  // responsibility; MemoryMessageStore has a built-in mutex). No-op if unset.
  std::vector<chirp::chat::ChatMessage> LoadHistory(
      chirp::chat::ChannelType type, const std::string& channel_id,
      int limit, int64_t before_timestamp) {
    auto store = SnapshotStore();
    if (!store) {
      return {};
    }
    return store->Load(type, channel_id, limit, before_timestamp);
  }

  void MarkRead(chirp::chat::ChannelType type, const std::string& channel_id,
                const std::string& message_id) {
    if (auto store = SnapshotStore()) {
      store->MarkRead(type, channel_id, message_id);
    }
  }

  int GetUnreadCount(chirp::chat::ChannelType type,
                     const std::string& channel_id) {
    if (auto store = SnapshotStore()) {
      return store->GetUnreadCount(type, channel_id);
    }
    return 0;
  }

  void CleanupMessages(int64_t older_than) {
    if (auto store = SnapshotStore()) {
      store->Cleanup(older_than);
    }
  }

private:
  chirp::gateway::Packet MakePacket(MsgID msg_id, const std::string& body) {
    chirp::gateway::Packet pkt;
    pkt.set_msg_id(msg_id);
    // request_id: generated on the SDK side (monotonic on the io thread, not
    // reset on reconnect); the server forwarding chain can use it for
    // cross-service log correlation. An explicit override interface can be
    // added later if needed.
    pkt.set_request_id(next_request_id_++);
    pkt.set_body(body);
    return pkt;
  }

  bool HasCommands() {
    std::lock_guard<std::mutex> lock(callbacks_mutex_);
    return !commands_.empty();
  }

  // Local command routing: parses "/cmd args" (first token is the command
  // name, the rest keeps its spaces), finds a handler whose GetName() matches
  // in registration order, and executes it; if Execute returns false, keep
  // looking. Returns whether the command was claimed (false = all missed).
  bool DispatchCommand(const std::string& content) {
    const std::string body = content.substr(1);
    const auto space = body.find(' ');
    const std::string name =
        body.substr(0, space == std::string::npos ? body.size() : space);
    const std::string args =
        space == std::string::npos ? "" : body.substr(space + 1);

    std::vector<std::shared_ptr<CommandHandler>> snapshot;
    {
      std::lock_guard<std::mutex> lock(callbacks_mutex_);
      snapshot = commands_;
    }
    for (auto& handler : snapshot) {
      if (handler && handler->GetName() == name) {
        return handler->Execute(args, user_id_);
      }
    }
    return false;
  }

  // Send-side local archive: builds a ChatMessage with fields equivalent to
  // the request (message_id is issued by the server and unavailable with
  // fire-and-forget, so it is left empty).
  chirp::chat::ChatMessage MakeStoredSentMessage(
      const chirp::chat::SendMessageRequest& req) {
    chirp::chat::ChatMessage msg;
    msg.set_sender_id(req.sender_id());
    msg.set_receiver_id(req.receiver_id());
    msg.set_channel_type(req.channel_type());
    msg.set_channel_id(req.channel_id());
    msg.set_msg_type(req.msg_type());
    msg.set_content(req.content());
    msg.set_metadata(req.metadata());
    msg.set_timestamp(req.client_timestamp());
    if (!req.reply_to_message_id().empty()) {
      msg.set_reply_to_message_id(req.reply_to_message_id());
    }
    return msg;
  }

  // Registers pending and sends. Callers must have already confirmed state
  // Connected/LoggedIn (all three call sites check state first); no repeated
  // check here, keeping the write path free of dead branches.
  void SendRequest(uint32_t msg_id_req, uint32_t msg_id_resp, const std::string& body,
                   ResponseCallback cb) {
    auto pkt = MakePacket(static_cast<MsgID>(msg_id_req), body);
    pkt.set_sequence(next_seq_++);

    auto timer = std::make_shared<asio::steady_timer>(io_context_);
    const auto seq = pkt.sequence();
    timer->expires_after(std::chrono::milliseconds(config_.request_timeout_ms));
    timer->async_wait([this, seq](const std::error_code& timer_ec) {
      if (timer_ec) {
        return; // canceled: response arrived or connection closed
      }
      auto it = pending_.find(seq);
      if (it == pending_.end()) {
        return;
      }
      auto cb = std::move(it->second.cb);
      pending_.erase(it);
      if (cb) {
        cb(MakeEc(ChatError::Timeout), "");
      }
    });

    pending_.emplace(seq, PendingRequest{msg_id_resp, std::move(cb), timer});
    SendPacket(pkt);
  }

  void StartConnect() {
    if (config_.enable_websocket) {
      // TCP-only (see ChatConfig comment): the WS shell awaits a decision on
      // the app_gateway aggregation edge; fast-fail semantics are kept here.
      SetState(ConnectionState::Disconnected);
      NotifyDisconnect(MakeEc(ChatError::InvalidParam));
      return;
    }
    SetState(ConnectionState::Connecting);

    auto resolver = std::make_shared<asio::ip::tcp::resolver>(io_context_);
    auto socket = std::make_shared<asio::ip::tcp::socket>(io_context_);

    resolver->async_resolve(
        config_.gateway_host, std::to_string(config_.gateway_port),
        [this, resolver, socket](const std::error_code& ec, asio::ip::tcp::resolver::results_type results) {
          if (ec) {
            ConnectFailed(ec);
            return;
          }

          asio::async_connect(
              *socket, results,
              [this, socket](const std::error_code& connect_ec, const asio::ip::tcp::endpoint&) {
                if (connect_ec) {
                  ConnectFailed(connect_ec);
                  return;
                }

                // A successful auto-reconnect (not the initial connection)
                // needs a separate notification; determine this before
                // clearing the counter.
                const bool reconnected = reconnect_attempts_ > 0;
                socket_ = socket;
                framer_.Clear();
                write_q_.clear();
                write_in_flight_ = false;
                closed_ = false;
                user_id_.clear();
                session_id_.clear();
                next_seq_ = 1;
                pending_ping_seq_ = 0;
                missed_pongs_ = 0;
                reconnect_attempts_ = 0;
                SetState(ConnectionState::Connected);
                StartHeartbeat();
                DoRead();
                if (reconnected) {
                  NotifyListeners([](ChatEventListener& l) { l.OnReconnected(); });
                }
              });
        });
  }

  // Failure path for the initial Connect() or an auto-reconnect: initial
  // failure only notifies (the caller decides whether to retry), while a
  // runtime auto-reconnect failure keeps retrying per the backoff schedule.
  void ConnectFailed(const std::error_code& ec) {
    const bool reconnecting = reconnect_attempts_ > 0;
    if (reconnecting) {
      SetState(ConnectionState::WaitingReconnect);
      ScheduleReconnect();
      return;
    }
    SetState(ConnectionState::Disconnected);
    NotifyDisconnect(ec);
  }

  void ScheduleReconnect() {
    if (kicked_ || user_disconnect_) {
      return;
    }
    if (config_.max_reconnect_attempts >= 0 &&
        reconnect_attempts_ >= config_.max_reconnect_attempts) {
      SetState(ConnectionState::Disconnected);
      return;
    }
    SetState(ConnectionState::WaitingReconnect);
    const int64_t delay = internal::BackoffDelayMs(reconnect_attempts_);
    ++reconnect_attempts_;
    NotifyListeners([attempt = reconnect_attempts_, delay](ChatEventListener& l) {
      l.OnReconnecting(attempt, static_cast<int>(delay));
    });
    reconnect_timer_.expires_after(std::chrono::milliseconds(delay));
    reconnect_timer_.async_wait([this](const std::error_code& timer_ec) {
      if (timer_ec || kicked_ || user_disconnect_) {
        return;
      }
      StartConnect();
    });
  }

  void DoRead() {
    if (!socket_) {
      return;
    }

    socket_->async_read_some(
        asio::buffer(read_buf_),
        [this](const std::error_code& ec, std::size_t n) {
          if (ec) {
            OnConnectionLost(ec);
            return;
          }
          framer_.Append(read_buf_.data(), n);
          while (true) {
            auto frame = framer_.PopFrame();
            if (!frame) {
              break;
            }
            HandleFrame(*frame);
          }
          if (framer_.overflow()) {
            // A declared length past the cap is a hostile or corrupt stream:
            // same unified lost-connection path as a transport error — flush
            // pending requests, notify listeners, let the auto-reconnect
            // rebuild a fresh framer (Clear() on connect resets the latch).
            OnConnectionLost(MakeEc(ChatError::BadResponse));
            return;
          }
          DoRead();
        });
  }

  void HandleFrame(const std::string& payload) {
    chirp::gateway::Packet pkt;
    if (!chirp::network::ProtobufFraming::Decode(payload, &pkt)) {
      return;
    }

    if (pkt.sequence() != 0) {
      // Heartbeat echo: a pong counts as answered only if it echoes back the
      // ping's nonzero sequence; unmatched (or already answered) pongs are
      // discarded harmlessly.
      if (pkt.msg_id() == MsgID::HEARTBEAT_PONG) {
        if (pending_ping_seq_ != 0 && pending_ping_seq_ == pkt.sequence()) {
          pending_ping_seq_ = 0;
        }
        return;
      }
      // Response packet: correlated to pending by sequence; unmatched strays
      // (late responses after timeout, fire-and-forget SEND_MESSAGE_RESP) are
      // discarded harmlessly.
      auto it = pending_.find(pkt.sequence());
      if (it == pending_.end()) {
        return;
      }
      if (static_cast<uint32_t>(pkt.msg_id()) != it->second.resp_msg_id) {
        common::Logger::Instance().Warn("sdk: response msg_id mismatch seq=" +
                                std::to_string(pkt.sequence()));
        return;
      }
      auto cb = std::move(it->second.cb);
      it->second.timer->cancel();
      pending_.erase(it);
      if (cb) {
        cb(std::error_code{}, pkt.body());
      }
      return;
    }

    // Notify packet (sequence==0).
    switch (pkt.msg_id()) {
    case MsgID::KICK_NOTIFY:
      HandleKick(pkt);
      break;
    case MsgID::CHAT_MESSAGE_NOTIFY:
      HandleChatNotify(pkt);
      break;
    case MsgID::HEARTBEAT_PONG:
      // The server replies to pings with nonzero sequence via pong (see
      // above); this only backstops anomalous pongs with a missing sequence.
      common::Logger::Instance().Warn("sdk: heartbeat pong without sequence");
      break;
    default:
      DispatchNotify(pkt.msg_id(), pkt.body());
      break;
    }
  }

  void HandleKick(const chirp::gateway::Packet& pkt) {
    chirp::auth::KickNotify kick;
    if (!kick.ParseFromArray(pkt.body().data(), static_cast<int>(pkt.body().size()))) {
      return;
    }
    // Kick is terminal: set state before closing the connection so the
    // pending flush sees the Kicked error and reconnect logic never starts.
    kicked_ = true;
    SetState(ConnectionState::Kicked);
    DoClose(/*notify=*/false, std::error_code{});

    // Generic notify subscribers (parallel to the convenience callbacks)
    // must see the KICK as well.
    DispatchNotify(pkt.msg_id(), pkt.body());

    NotifyListeners([&kick](ChatEventListener& l) { l.OnKicked(kick.reason()); });

    KickCallback cb;
    {
      std::lock_guard<std::mutex> lock(callbacks_mutex_);
      cb = on_kick_;
    }
    if (cb) {
      cb(kick.reason());
    }
  }

  void HandleChatNotify(const chirp::gateway::Packet& pkt) {
    chirp::chat::ChatMessage msg;
    if (!msg.ParseFromArray(pkt.body().data(), static_cast<int>(pkt.body().size()))) {
      return;
    }
    auto interceptor = SnapshotInterceptor();
    if (interceptor && !interceptor->OnBeforeReceive(msg)) {
      // Dropped by the interceptor: not stored, no callbacks fired, and no
      // raw dispatch either.
      return;
    }
    if (auto store = SnapshotStore()) {
      store->Save(msg);
    }
    MessageCallback cb;
    {
      std::lock_guard<std::mutex> lock(callbacks_mutex_);
      cb = on_message_;
    }
    if (cb) {
      cb(msg.sender_id(), msg.content());
    }
    if (interceptor) {
      interceptor->OnAfterReceive(msg);
    }
    NotifyListeners([&msg](ChatEventListener& l) { l.OnMessageReceived(msg); });
    DispatchNotify(pkt.msg_id(), pkt.body());
  }

  void DispatchNotify(uint32_t msg_id, const std::string& body) {
    // Copy a snapshot of subscribers before invoking callbacks, so
    // OnNotify/OffNotify from within a callback cannot modify the table
    // during iteration.
    std::vector<NotifyCallback> snapshot;
    {
      std::lock_guard<std::mutex> lock(callbacks_mutex_);
      auto it = notify_subs_.find(msg_id);
      if (it == notify_subs_.end()) {
        return;
      }
      snapshot.reserve(it->second.size());
      for (auto& [handle, cb] : it->second) {
        (void)handle;
        snapshot.push_back(cb);
      }
    }
    for (auto& cb : snapshot) {
      if (cb) {
        cb(body);
      }
    }
  }

  void StartHeartbeat() {
    const int interval = config_.heartbeat_interval_seconds;
    if (interval <= 0) {
      return;
    }

    heartbeat_timer_.expires_after(std::chrono::seconds(interval));
    heartbeat_timer_.async_wait([this](const std::error_code& timer_ec) {
      if (timer_ec || !socket_) {
        return;
      }

      // If the previous ping still has no echo, count a miss; after
      // max_missed_pongs consecutive misses, the connection is considered
      // dead (dead gateway / half-open connection) and disconnect-reconnect
      // kicks in.
      if (pending_ping_seq_ != 0) {
        ++missed_pongs_;
        if (missed_pongs_ >= config_.max_missed_pongs) {
          OnConnectionLost(MakeEc(ChatError::Timeout));
          return;
        }
      } else {
        missed_pongs_ = 0;
      }

      chirp::gateway::HeartbeatPing ping;
      ping.set_timestamp(NowMs());
      auto pkt = MakePacket(MsgID::HEARTBEAT_PING, ping.SerializeAsString());
      pkt.set_sequence(next_seq_++);
      pending_ping_seq_ = pkt.sequence();
      SendPacket(pkt);

      StartHeartbeat();
    });
  }

  void SendPacket(const chirp::gateway::Packet& pkt) {
    if (!socket_) {
      return;
    }
    auto framed = chirp::network::ProtobufFraming::Encode(pkt);
    std::string bytes(reinterpret_cast<const char*>(framed.data()), framed.size());
    write_q_.push_back(std::move(bytes));
    if (!write_in_flight_) {
      write_in_flight_ = true;
      DoWrite();
    }
  }

  void DoWrite() {
    if (!socket_) {
      write_q_.clear();
      write_in_flight_ = false;
      return;
    }
    if (write_q_.empty()) {
      write_in_flight_ = false;
      return;
    }

    socket_->async_write_some(
        asio::buffer(write_q_.front()),
        [this](const std::error_code& ec, std::size_t n) {
          if (ec) {
            OnConnectionLost(ec);
            return;
          }
          auto& front = write_q_.front();
          front.erase(0, n);
          if (front.empty()) {
            write_q_.pop_front();
          }
          DoWrite();
        });
  }

  // Mid-session disconnect (read/write error, heartbeat timeout): flush,
  // notify, and enter auto-reconnect.
  void OnConnectionLost(const std::error_code& ec) {
    DoClose(/*notify=*/true, ec);
    if (!kicked_) {
      ScheduleReconnect();
    }
  }

  void DoClose(bool notify, const std::error_code& ec) {
    if (closed_) {
      return;
    }
    closed_ = true;
    heartbeat_timer_.cancel();
    renew_timer_.cancel();
    pending_ping_seq_ = 0;
    missed_pongs_ = 0;

    // Disconnect error code: Closed for an explicit disconnect, Kicked for a
    // kick, and the underlying error passed through otherwise.
    std::error_code flush_ec = ec;
    if (!flush_ec) {
      flush_ec = MakeEc(kicked_ ? ChatError::Kicked : ChatError::Closed);
    }

    auto pending = std::move(pending_);
    pending_.clear();
    for (auto& [seq, req] : pending) {
      (void)seq;
      req.timer->cancel();
      if (req.cb) {
        req.cb(flush_ec, "");
      }
    }

    // Connection closed while a login renewal is pending: flush the dangling
    // Login callback too so the game is not left waiting.
    if (auth_renewing_) {
      auth_renewing_ = false;
      auto renew_cb = std::move(pending_renew_cb_);
      pending_renew_cb_ = nullptr;
      if (renew_cb) {
        renew_cb(flush_ec, "");
      }
    }

    if (socket_) {
      std::error_code ignore;
      socket_->shutdown(asio::ip::tcp::socket::shutdown_both, ignore);
      socket_->close(ignore);
      socket_.reset();
    }

    if (notify) {
      NotifyDisconnect(ec);
    }
  }

  void NotifyDisconnect(std::error_code ec) {
    DisconnectCallback cb;
    {
      std::lock_guard<std::mutex> lock(callbacks_mutex_);
      cb = on_disconnect_;
    }
    if (cb) {
      cb(ec);
    }
  }

  // ---- Hook snapshot helpers: copy shared_ptr under the lock and invoke
  // outside it, the same pattern used for existing callback copies.
  std::shared_ptr<MessageInterceptor> SnapshotInterceptor() {
    std::lock_guard<std::mutex> lock(callbacks_mutex_);
    return interceptor_;
  }

  std::shared_ptr<AuthProvider> SnapshotAuthProvider() {
    std::lock_guard<std::mutex> lock(callbacks_mutex_);
    return auth_provider_;
  }

  std::shared_ptr<MessageStore> SnapshotStore() {
    std::lock_guard<std::mutex> lock(callbacks_mutex_);
    return message_store_;
  }

  // Copy a snapshot of listeners before fanning out; calling AddListener
  // from within a callback will not deadlock.
  void NotifyListeners(const std::function<void(ChatEventListener&)>& fn) {
    std::vector<std::shared_ptr<ChatEventListener>> snapshot;
    {
      std::lock_guard<std::mutex> lock(callbacks_mutex_);
      snapshot = listeners_;
    }
    for (auto& listener : snapshot) {
      if (listener) {
        fn(*listener);
      }
    }
  }

  // All state transitions converge here: after assignment, notify listeners
  // synchronously (io thread).
  void SetState(ConnectionState state) {
    state_ = state;
    NotifyListeners([state](ChatEventListener& l) {
      l.OnConnectionStateChanged(static_cast<int>(state));
    });
  }

  // Single exit for server login verdicts: notify both listeners
  // (OnLoginResult) and the auth provider (OnAuthResult). Local parameter
  // validation (InvalidParam/NotConnected) is not included.
  void NotifyAuthOutcome(int code, const std::string& user_id) {
    NotifyListeners([&](ChatEventListener& l) { l.OnLoginResult(code, user_id); });
    if (auto provider = SnapshotAuthProvider()) {
      provider->OnAuthResult(code, user_id);
    }
  }

public:
  // ---- Convenience APIs (server round trips). Impl methods run on the io
  // thread; public forwarding uniformly uses asio::post. ec only covers the
  // transport layer (NotConnected/Timeout/Closed/Kicked) and protocol
  // anomalies (BadResponse); business results are in resp.code() and must be
  // read by the caller.

  bool ReadyForRequests() const {
    const auto s = state_.load();
    return s == ConnectionState::Connected || s == ConnectionState::LoggedIn;
  }

  // Typed request: sends req and parses the response per the template
  // parameter; parse failure reports BadResponse.
  template <typename Resp>
  void TypedRequest(MsgID req_id, MsgID resp_id, const google::protobuf::Message& req,
                    std::function<void(const std::error_code&, const Resp&)> cb) {
    SendRequest(req_id, resp_id, req.SerializeAsString(),
        [cb = std::move(cb)](const std::error_code& ec, const std::string& body) mutable {
          if (ec) {
            cb(ec, Resp{});
            return;
          }
          Resp resp;
          if (!resp.ParseFromString(body)) {
            cb(MakeEc(ChatError::BadResponse), Resp{});
            return;
          }
          cb(std::error_code{}, resp);
        });
  }

  // Extended send: group/world/direct/reply in one pass. Unlike the
  // fire-and-forget version, no command routing happens here (the caller
  // explicitly specified the full semantics); interceptor and local storage
  // behavior are the same.
  void SendMessage(const SendOptions& opts, const std::string& content,
                   SendResponseCallback cb) {
    asio::post(io_context_, [this, opts, content, cb = std::move(cb)] {
      if (!ReadyForRequests()) {
        cb(MakeEc(ChatError::NotConnected), {});
        return;
      }
      if (content.empty() ||
          (opts.channel_type == chirp::chat::PRIVATE && opts.receiver_id.empty())) {
        cb(MakeEc(ChatError::InvalidParam), {});
        return;
      }

      chirp::chat::SendMessageRequest req;
      req.set_sender_id(user_id_);
      req.set_channel_type(opts.channel_type);
      if (opts.channel_type == chirp::chat::PRIVATE) {
        req.set_receiver_id(opts.receiver_id);
        req.set_channel_id(user_id_ <= opts.receiver_id
                               ? (user_id_ + "|" + opts.receiver_id)
                               : (opts.receiver_id + "|" + user_id_));
      } else {
        if (opts.channel_id.empty()) {
          cb(MakeEc(ChatError::InvalidParam), {});
          return;
        }
        req.set_channel_id(opts.channel_id);
      }
      req.set_msg_type(opts.msg_type);
      req.set_content(content);
      if (!opts.metadata.empty()) {
        req.set_metadata(opts.metadata);
      }
      req.set_client_timestamp(NowMs());
      if (!opts.reply_to_message_id.empty()) {
        req.set_reply_to_message_id(opts.reply_to_message_id);
      }

      auto interceptor = SnapshotInterceptor();
      if (interceptor && !interceptor->OnBeforeSend(req)) {
        common::Logger::Instance().Warn("sdk: send blocked by interceptor");
        cb(MakeEc(ChatError::SendFailed), {});
        return;
      }
      if (auto store = SnapshotStore()) {
        store->Save(MakeStoredSentMessage(req));
      }
      TypedRequest(MsgID::SEND_MESSAGE_REQ, MsgID::SEND_MESSAGE_RESP, req, std::move(cb));
      if (interceptor) {
        interceptor->OnAfterSend(req);
      }
    });
  }

  void FetchHistory(chirp::chat::ChannelType type, const std::string& channel_id,
                    int limit, int64_t before_timestamp, HistoryCallback cb) {
    asio::post(io_context_, [this, type, channel_id, limit, before_timestamp,
                             cb = std::move(cb)] {
      if (!ReadyForRequests()) {
        cb(MakeEc(ChatError::NotConnected), {});
        return;
      }
      chirp::chat::GetHistoryRequest req;
      req.set_user_id(user_id_);
      req.set_channel_type(type);
      req.set_channel_id(channel_id);
      req.set_before_timestamp(before_timestamp);
      req.set_limit(limit);
      // Message compression consumer side: first unwrap locally; gzip form
      // (sent only to sessions that declared supports_gzip) decompresses back
      // to plaintext list before the callback, merging with the plaintext
      // form.
      SendRequest(
          MsgID::GET_HISTORY_REQ, MsgID::GET_HISTORY_RESP, req.SerializeAsString(),
          [cb = std::move(cb)](const std::error_code& ec,
                               const std::string& body) mutable {
            if (ec) {
              cb(ec, chirp::chat::GetHistoryResponse{});
              return;
            }
            chirp::chat::GetHistoryResponse resp;
            if (!resp.ParseFromString(body) || !InflateGzipHistory(&resp)) {
              cb(MakeEc(ChatError::BadResponse), chirp::chat::GetHistoryResponse{});
              return;
            }
            cb(std::error_code{}, resp);
          });
    });
  }

  void MarkChannelRead(chirp::chat::ChannelType type, const std::string& channel_id,
                       const std::string& message_id, MarkReadCallback cb) {
    asio::post(io_context_, [this, type, channel_id, message_id, cb = std::move(cb)] {
      if (!ReadyForRequests()) {
        cb(MakeEc(ChatError::NotConnected), {});
        return;
      }
      chirp::chat::MarkReadRequest req;
      req.set_user_id(user_id_);
      req.set_channel_type(type);
      req.set_channel_id(channel_id);
      req.set_message_id(message_id);
      req.set_read_timestamp(NowMs());
      TypedRequest(MsgID::MARK_READ_REQ, MsgID::MARK_READ_RESP, req, std::move(cb));
    });
  }

  void FetchUnreadCount(UnreadCountCallback cb) {
    asio::post(io_context_, [this, cb = std::move(cb)] {
      if (!ReadyForRequests()) {
        cb(MakeEc(ChatError::NotConnected), {});
        return;
      }
      chirp::chat::GetUnreadCountRequest req;
      req.set_user_id(user_id_);
      TypedRequest(MsgID::GET_UNREAD_COUNT_REQ, MsgID::GET_UNREAD_COUNT_RESP, req, std::move(cb));
    });
  }

  void BlockUser(const std::string& user_id, BlockSenderCallback cb) {
    asio::post(io_context_, [this, user_id, cb = std::move(cb)] {
      if (!ReadyForRequests()) {
        cb(MakeEc(ChatError::NotConnected), {});
        return;
      }
      chirp::chat::BlockMessageSenderRequest req;
      req.set_target_user_id(user_id);
      TypedRequest(MsgID::BLOCK_MESSAGE_SENDER_REQ, MsgID::BLOCK_MESSAGE_SENDER_RESP,
                   req, std::move(cb));
    });
  }

  void UnblockUser(const std::string& user_id, UnblockSenderCallback cb) {
    asio::post(io_context_, [this, user_id, cb = std::move(cb)] {
      if (!ReadyForRequests()) {
        cb(MakeEc(ChatError::NotConnected), {});
        return;
      }
      chirp::chat::UnblockMessageSenderRequest req;
      req.set_target_user_id(user_id);
      TypedRequest(MsgID::UNBLOCK_MESSAGE_SENDER_REQ, MsgID::UNBLOCK_MESSAGE_SENDER_RESP,
                   req, std::move(cb));
    });
  }

  void FetchBlockedUsers(BlockedSendersCallback cb) {
    asio::post(io_context_, [this, cb = std::move(cb)] {
      if (!ReadyForRequests()) {
        cb(MakeEc(ChatError::NotConnected), {});
        return;
      }
      TypedRequest(MsgID::GET_BLOCKED_SENDERS_REQ, MsgID::GET_BLOCKED_SENDERS_RESP,
                   chirp::chat::GetBlockedSendersRequest{}, std::move(cb));
    });
  }

  void SetChannelMute(chirp::chat::ChannelType type, bool muted, SetMuteCallback cb) {
    asio::post(io_context_, [this, type, muted, cb = std::move(cb)] {
      if (!ReadyForRequests()) {
        cb(MakeEc(ChatError::NotConnected), {});
        return;
      }
      chirp::chat::SetChannelMuteRequest req;
      req.set_channel_type(type);
      req.set_muted(muted);
      TypedRequest(MsgID::SET_CHANNEL_MUTE_REQ, MsgID::SET_CHANNEL_MUTE_RESP, req, std::move(cb));
    });
  }

  void FetchChannelMutes(ChannelMutesCallback cb) {
    asio::post(io_context_, [this, cb = std::move(cb)] {
      if (!ReadyForRequests()) {
        cb(MakeEc(ChatError::NotConnected), {});
        return;
      }
      TypedRequest(MsgID::GET_CHANNEL_MUTES_REQ, MsgID::GET_CHANNEL_MUTES_RESP,
                   chirp::chat::GetChannelMutesRequest{}, std::move(cb));
    });
  }

  // "Typing" broadcast: NOTIFY has no response frame, sent raw (sequence
  // 0), not in pending.
  void SendTypingIndicator(chirp::chat::ChannelType type, const std::string& channel_id,
                           bool is_typing) {
    asio::post(io_context_, [this, type, channel_id, is_typing] {
      if (!ReadyForRequests()) {
        return;
      }
      chirp::chat::TypingIndicator req;
      req.set_channel_type(type);
      req.set_channel_id(channel_id);
      req.set_user_id(user_id_);
      req.set_is_typing(is_typing);
      req.set_timestamp(NowMs());
      auto pkt = MakePacket(MsgID::TYPING_INDICATOR_NOTIFY, req.SerializeAsString());
      pkt.set_sequence(0);
      SendPacket(pkt);
    });
  }

  void FetchTypingUsers(chirp::chat::ChannelType type, const std::string& channel_id,
                        TypingUsersCallback cb) {
    asio::post(io_context_, [this, type, channel_id, cb = std::move(cb)] {
      if (!ReadyForRequests()) {
        cb(MakeEc(ChatError::NotConnected), {});
        return;
      }
      chirp::chat::GetTypingUsersRequest req;
      req.set_channel_type(type);
      req.set_channel_id(channel_id);
      TypedRequest(MsgID::GET_TYPING_USERS_REQ, MsgID::GET_TYPING_USERS_RESP, req, std::move(cb));
    });
  }

  void EditMessage(const std::string& message_id, const std::string& content,
                   EditMessageCallback cb) {
    asio::post(io_context_, [this, message_id, content, cb = std::move(cb)] {
      if (!ReadyForRequests()) {
        cb(MakeEc(ChatError::NotConnected), {});
        return;
      }
      chirp::chat::EditMessageRequest req;
      req.set_message_id(message_id);
      req.set_user_id(user_id_);
      req.set_new_content(content);
      req.set_edit_timestamp(NowMs());
      TypedRequest(MsgID::EDIT_MESSAGE_REQ, MsgID::EDIT_MESSAGE_RESP, req, std::move(cb));
    });
  }

  void DeleteMessage(const std::string& message_id, bool hard_delete,
                     DeleteMessageCallback cb) {
    asio::post(io_context_, [this, message_id, hard_delete, cb = std::move(cb)] {
      if (!ReadyForRequests()) {
        cb(MakeEc(ChatError::NotConnected), {});
        return;
      }
      chirp::chat::DeleteMessageRequest req;
      req.set_message_id(message_id);
      req.set_user_id(user_id_);
      req.set_is_hard_delete(hard_delete);
      TypedRequest(MsgID::DELETE_MESSAGE_REQ, MsgID::DELETE_MESSAGE_RESP, req, std::move(cb));
    });
  }

  void RecallMessage(const std::string& message_id, DeleteMessageCallback cb) {
    asio::post(io_context_, [this, message_id, cb = std::move(cb)] {
      if (!ReadyForRequests()) {
        cb(MakeEc(ChatError::NotConnected), {});
        return;
      }
      // Recall = soft delete: the server judges based on recall window and
      // recallable channels (default 2 minutes for direct/guild), returning
      // INVALID_PARAM if the window has passed. hard_delete is admin-only
      // semantics, unavailable to regular players.
      chirp::chat::DeleteMessageRequest req;
      req.set_message_id(message_id);
      req.set_user_id(user_id_);
      TypedRequest(MsgID::DELETE_MESSAGE_REQ, MsgID::DELETE_MESSAGE_RESP, req, std::move(cb));
    });
  }

  void AddReaction(const std::string& message_id, const std::string& emoji,
                   AddReactionCallback cb) {
    asio::post(io_context_, [this, message_id, emoji, cb = std::move(cb)] {
      if (!ReadyForRequests()) {
        cb(MakeEc(ChatError::NotConnected), {});
        return;
      }
      chirp::chat::AddReactionRequest req;
      req.set_message_id(message_id);
      req.set_user_id(user_id_);
      req.set_emoji(emoji);
      TypedRequest(MsgID::ADD_REACTION_REQ, MsgID::ADD_REACTION_RESP, req, std::move(cb));
    });
  }

  void RemoveReaction(const std::string& message_id, const std::string& emoji,
                      RemoveReactionCallback cb) {
    asio::post(io_context_, [this, message_id, emoji, cb = std::move(cb)] {
      if (!ReadyForRequests()) {
        cb(MakeEc(ChatError::NotConnected), {});
        return;
      }
      chirp::chat::RemoveReactionRequest req;
      req.set_message_id(message_id);
      req.set_user_id(user_id_);
      req.set_emoji(emoji);
      TypedRequest(MsgID::REMOVE_REACTION_REQ, MsgID::REMOVE_REACTION_RESP, req, std::move(cb));
    });
  }

  void FetchReactions(const std::string& message_id, const std::string& emoji,
                      ReactionsCallback cb) {
    asio::post(io_context_, [this, message_id, emoji, cb = std::move(cb)] {
      if (!ReadyForRequests()) {
        cb(MakeEc(ChatError::NotConnected), {});
        return;
      }
      chirp::chat::GetReactionsRequest req;
      req.set_message_id(message_id);
      req.set_emoji(emoji);
      TypedRequest(MsgID::GET_REACTIONS_REQ, MsgID::GET_REACTIONS_RESP, req, std::move(cb));
    });
  }

  void FetchReadReceipts(const std::string& message_id, ReadReceiptsCallback cb) {
    asio::post(io_context_, [this, message_id, cb = std::move(cb)] {
      if (!ReadyForRequests()) {
        cb(MakeEc(ChatError::NotConnected), {});
        return;
      }
      chirp::chat::GetReadReceiptsRequest req;
      req.set_message_id(message_id);
      TypedRequest(MsgID::GET_READ_RECEIPTS_REQ, MsgID::GET_READ_RECEIPTS_RESP, req, std::move(cb));
    });
  }

  void BulkDeleteMessages(const std::vector<std::string>& message_ids,
                          const std::string& channel_id, BulkDeleteCallback cb) {
    asio::post(io_context_, [this, message_ids, channel_id, cb = std::move(cb)] {
      if (!ReadyForRequests()) {
        cb(MakeEc(ChatError::NotConnected), {});
        return;
      }
      chirp::chat::BulkDeleteRequest req;
      for (const auto& id : message_ids) {
        req.add_message_ids(id);
      }
      req.set_requester_id(user_id_);
      req.set_channel_id(channel_id);
      TypedRequest(MsgID::BULK_DELETE_REQ, MsgID::BULK_DELETE_RESP, req, std::move(cb));
    });
  }

  void FetchMentionSuggestions(const std::string& channel_id, const std::string& query,
                               MentionSuggestionsCallback cb) {
    asio::post(io_context_, [this, channel_id, query, cb = std::move(cb)] {
      if (!ReadyForRequests()) {
        cb(MakeEc(ChatError::NotConnected), {});
        return;
      }
      chirp::chat::GetMentionSuggestionsRequest req;
      req.set_user_id(user_id_);
      req.set_channel_id(channel_id);
      req.set_query(query);
      TypedRequest(MsgID::GET_MENTION_SUGGESTIONS_REQ, MsgID::GET_MENTION_SUGGESTIONS_RESP,
                   req, std::move(cb));
    });
  }

  void CreateGroup(const std::string& group_name, const std::string& description,
                   CreateGroupCallback cb) {
    CreateGroup(group_name, description, /*ttl_seconds=*/0, std::move(cb));
  }

  void CreateGroup(const std::string& group_name, const std::string& description,
                   int64_t ttl_seconds, CreateGroupCallback cb) {
    asio::post(io_context_, [this, group_name, description, ttl_seconds,
                             cb = std::move(cb)] {
      if (!ReadyForRequests()) {
        cb(MakeEc(ChatError::NotConnected), {});
        return;
      }
      chirp::chat::CreateGroupRequest req;
      req.set_creator_id(user_id_);
      req.set_group_name(group_name);
      req.set_description(description);
      req.set_ttl_seconds(ttl_seconds);
      TypedRequest(MsgID::CREATE_GROUP_REQ, MsgID::CREATE_GROUP_RESP, req, std::move(cb));
    });
  }

  void JoinGroup(const std::string& group_id, JoinGroupCallback cb) {
    asio::post(io_context_, [this, group_id, cb = std::move(cb)] {
      if (!ReadyForRequests()) {
        cb(MakeEc(ChatError::NotConnected), {});
        return;
      }
      chirp::chat::JoinGroupRequest req;
      req.set_user_id(user_id_);
      req.set_group_id(group_id);
      TypedRequest(MsgID::JOIN_GROUP_REQ, MsgID::JOIN_GROUP_RESP, req, std::move(cb));
    });
  }

  void LeaveGroup(const std::string& group_id, LeaveGroupCallback cb) {
    asio::post(io_context_, [this, group_id, cb = std::move(cb)] {
      if (!ReadyForRequests()) {
        cb(MakeEc(ChatError::NotConnected), {});
        return;
      }
      chirp::chat::LeaveGroupRequest req;
      req.set_user_id(user_id_);
      req.set_group_id(group_id);
      TypedRequest(MsgID::LEAVE_GROUP_REQ, MsgID::LEAVE_GROUP_RESP, req, std::move(cb));
    });
  }

  void InviteToGroup(const std::string& group_id, const std::string& user_id,
                     InviteToGroupCallback cb) {
    asio::post(io_context_, [this, group_id, user_id, cb = std::move(cb)] {
      if (!ReadyForRequests()) {
        cb(MakeEc(ChatError::NotConnected), {});
        return;
      }
      chirp::chat::InviteToGroupRequest req;
      req.set_inviter_id(user_id_);
      req.set_group_id(group_id);
      req.set_target_user_id(user_id);
      TypedRequest(MsgID::INVITE_TO_GROUP_REQ, MsgID::INVITE_TO_GROUP_RESP, req, std::move(cb));
    });
  }

  void KickMember(const std::string& group_id, const std::string& user_id,
                  KickMemberCallback cb) {
    asio::post(io_context_, [this, group_id, user_id, cb = std::move(cb)] {
      if (!ReadyForRequests()) {
        cb(MakeEc(ChatError::NotConnected), {});
        return;
      }
      chirp::chat::KickMemberRequest req;
      req.set_requester_id(user_id_);
      req.set_group_id(group_id);
      req.set_target_user_id(user_id);
      TypedRequest(MsgID::KICK_MEMBER_REQ, MsgID::KICK_MEMBER_RESP, req, std::move(cb));
    });
  }

  void FetchGroupInfo(const std::string& group_id, GroupInfoCallback cb) {
    asio::post(io_context_, [this, group_id, cb = std::move(cb)] {
      if (!ReadyForRequests()) {
        cb(MakeEc(ChatError::NotConnected), {});
        return;
      }
      chirp::chat::GetGroupInfoRequest req;
      req.set_group_id(group_id);
      TypedRequest(MsgID::GET_GROUP_INFO_REQ, MsgID::GET_GROUP_INFO_RESP, req, std::move(cb));
    });
  }

  void FetchGroupMembers(const std::string& group_id, int limit, int offset,
                         GroupMembersCallback cb) {
    asio::post(io_context_, [this, group_id, limit, offset, cb = std::move(cb)] {
      if (!ReadyForRequests()) {
        cb(MakeEc(ChatError::NotConnected), {});
        return;
      }
      chirp::chat::GetGroupMembersRequest req;
      req.set_group_id(group_id);
      req.set_limit(limit);
      req.set_offset(offset);
      TypedRequest(MsgID::GET_GROUP_MEMBERS_REQ, MsgID::GET_GROUP_MEMBERS_RESP, req, std::move(cb));
    });
  }

  void FetchUserGroups(int limit, int offset, UserGroupsCallback cb) {
    asio::post(io_context_, [this, limit, offset, cb = std::move(cb)] {
      if (!ReadyForRequests()) {
        cb(MakeEc(ChatError::NotConnected), {});
        return;
      }
      chirp::chat::GetUserGroupsRequest req;
      req.set_user_id(user_id_);
      req.set_limit(limit);
      req.set_offset(offset);
      TypedRequest(MsgID::GET_USER_GROUPS_REQ, MsgID::GET_USER_GROUPS_RESP, req, std::move(cb));
    });
  }

  // Message search (SEARCH_MESSAGE_REQ/RESP 2248/2249): keyword is required;
  // all other parameters are optional.
  void SearchMessages(const std::string& keyword, SearchMessagesCallback cb,
                      const std::string& channel_id,
                      const std::vector<int32_t>& content_types,
                      int64_t before_timestamp,
                      const std::string& before_message_id,
                      int32_t limit) {
    asio::post(io_context_, [this, keyword, channel_id, content_types,
                             before_timestamp, before_message_id, limit,
                             cb = std::move(cb)] {
      if (!ReadyForRequests()) {
        cb(MakeEc(ChatError::NotConnected), {});
        return;
      }
      if (keyword.empty()) {
        cb(MakeEc(ChatError::InvalidParam), {});
        return;
      }
      chirp::chat::SearchMessageRequest req;
      req.set_keyword(keyword);
      if (!channel_id.empty()) {
        req.set_channel_id(channel_id);
      }
      for (auto t : content_types) {
        req.add_content_types(t);
      }
      if (before_timestamp > 0) {
        req.set_before_timestamp(before_timestamp);
      }
      if (!before_message_id.empty()) {
        req.set_before_message_id(before_message_id);
      }
      if (limit > 0) {
        req.set_limit(limit);
      }
      TypedRequest(MsgID::SEARCH_MESSAGE_REQ, MsgID::SEARCH_MESSAGE_RESP, req, std::move(cb));
    });
  }

  // Set group nickname (SET_MEMBER_ALIAS_REQ/RESP 2122/2123): operator sets
  // the display alias of target within the group. An empty alias clears it.
  // Returns SetMemberAliasResponse.
  void SetMemberAlias(const std::string& group_id, const std::string& target_user_id,
                      const std::string& alias, SetMemberAliasCallback cb) {
    asio::post(io_context_, [this, group_id, target_user_id, alias, cb = std::move(cb)] {
      if (!ReadyForRequests()) {
        cb(MakeEc(ChatError::NotConnected), {});
        return;
      }
      chirp::chat::SetMemberAliasRequest req;
      req.set_group_id(group_id);
      req.set_target_user_id(target_user_id);
      req.set_alias(alias);
      TypedRequest(MsgID::SET_MEMBER_ALIAS_REQ, MsgID::SET_MEMBER_ALIAS_RESP, req, std::move(cb));
    });
  }

  // Group admin mute (SET_GROUP_MUTE_REQ/RESP 2250/2251): MODERATOR+ mutes or
  // unmutes target. duration_sec=0 unmutes; 30-day cap (validated
  // server-side, INVALID_PARAM if exceeded).
  void SetGroupMute(const std::string& group_id, const std::string& target_user_id,
                    int64_t duration_sec, SetGroupMuteCallback cb) {
    asio::post(io_context_, [this, group_id, target_user_id, duration_sec,
                             cb = std::move(cb)] {
      if (!ReadyForRequests()) {
        cb(MakeEc(ChatError::NotConnected), {});
        return;
      }
      chirp::chat::SetGroupMuteRequest req;
      req.set_group_id(group_id);
      req.set_target_user_id(target_user_id);
      req.set_duration_sec(duration_sec);
      TypedRequest(MsgID::SET_GROUP_MUTE_REQ, MsgID::SET_GROUP_MUTE_RESP, req, std::move(cb));
    });
  }

  // Report a message (REPORT_MESSAGE_REQ/RESP 2253/2254): the in-memory ledger
  // deduplicates on (message_id, reporter_id) for idempotence and returns the
  // deduplicated cumulative report count.
  void ReportMessage(const std::string& message_id, const std::string& reason,
                     ReportMessageCallback cb) {
    asio::post(io_context_, [this, message_id, reason, cb = std::move(cb)] {
      if (!ReadyForRequests()) {
        cb(MakeEc(ChatError::NotConnected), {});
        return;
      }
      chirp::chat::ReportMessageRequest req;
      req.set_message_id(message_id);
      req.set_reason(reason);
      TypedRequest(MsgID::REPORT_MESSAGE_REQ, MsgID::REPORT_MESSAGE_RESP, req, std::move(cb));
    });
  }

  // Anti-harassment direct-message restriction (SET/GET_DM_RESTRICTION
  // 2255-2258): receiver toggle, off by default. When enabled, DMs from
  // strangers are rejected with DM_RESTRICTED (the gate is before storage).
  void SetDmRestriction(bool enabled, SetDmRestrictionCallback cb) {
    asio::post(io_context_, [this, enabled, cb = std::move(cb)] {
      if (!ReadyForRequests()) {
        cb(MakeEc(ChatError::NotConnected), {});
        return;
      }
      chirp::chat::SetDmRestrictionRequest req;
      req.set_enabled(enabled);
      TypedRequest(MsgID::SET_DM_RESTRICTION_REQ, MsgID::SET_DM_RESTRICTION_RESP, req,
                   std::move(cb));
    });
  }

  void FetchDmRestriction(GetDmRestrictionCallback cb) {
    asio::post(io_context_, [this, cb = std::move(cb)] {
      if (!ReadyForRequests()) {
        cb(MakeEc(ChatError::NotConnected), {});
        return;
      }
      chirp::chat::GetDmRestrictionRequest req;
      TypedRequest(MsgID::GET_DM_RESTRICTION_REQ, MsgID::GET_DM_RESTRICTION_RESP, req,
                   std::move(cb));
    });
  }

private:
  ChatConfig config_;
  std::atomic<ConnectionState> state_;
  asio::io_context io_context_;
  asio::executor_work_guard<asio::io_context::executor_type> work_;
  asio::steady_timer heartbeat_timer_;
  asio::steady_timer reconnect_timer_;
  // Login renewal timeout (failure if the game does not call renew in time);
  // also touched only on the io thread.
  asio::steady_timer renew_timer_;
  std::thread thread_;

  std::shared_ptr<asio::ip::tcp::socket> socket_;
  std::array<uint8_t, 4096> read_buf_{};
  chirp::network::LengthPrefixedFramer framer_;
  std::deque<std::string> write_q_;
  bool write_in_flight_{false};
  bool closed_{false};

  std::string user_id_;
  std::string session_id_;
  // Game level declared at login (passed into Login, io-thread member):
  // included whenever IssueLogin builds a LOGIN_REQ and reused by renewal
  // re-login; 0 = not declared.
  int32_t login_level_{0};
  int64_t next_seq_{1};
  // Send-side request_id generator (protocol 4.3 defaulting to generation
  // within a connection; io-thread-only, same contract as next_seq_). Not
  // reset on reconnect: the same correlation key is never reused across
  // connections.
  int64_t next_request_id_{1};

  // All of the following state is touched only on the io thread.
  std::unordered_map<int64_t, PendingRequest> pending_;
  int64_t pending_ping_seq_{0};
  int missed_pongs_{0};
  int reconnect_attempts_{0};
  bool kicked_{false};
  bool user_disconnect_{false};

  // Login renewal (AUTH_FAILED -> OnTokenExpired -> renew): also io-thread
  // only. auth_renewing_ = a renew is in flight; renewal_used_ = this login
  // chain has already used its renewal chance (reset by public Login(); a
  // second AUTH_FAILED after renewal does not renew again).
  bool auth_renewing_{false};
  bool renewal_used_{false};
  LoginCallback pending_renew_cb_;

  std::mutex callbacks_mutex_;
  uint64_t next_notify_handle_{1};
  std::unordered_map<uint32_t, std::unordered_map<uint64_t, NotifyCallback>> notify_subs_;
  MessageCallback on_message_;
  DisconnectCallback on_disconnect_;
  KickCallback on_kick_;

  // Hook registry (protected by callbacks_mutex_). unique_ptr parameters are
  // converted internally to shared_ptr for snapshot copies and invocation
  // outside the lock.
  std::shared_ptr<MessageInterceptor> interceptor_;
  std::shared_ptr<AuthProvider> auth_provider_;
  std::shared_ptr<MessageStore> message_store_;
  std::vector<std::shared_ptr<ChatEventListener>> listeners_;
  std::vector<std::shared_ptr<CommandHandler>> commands_;
};

// ChatClient implementation
ChatClient::ChatClient(const ChatConfig& config)
    : impl_(std::make_unique<Impl>(config)) {}

ChatClient::~ChatClient() = default;

void ChatClient::Connect() {
  impl_->Connect();
}

void ChatClient::Disconnect() {
  impl_->Disconnect();
}

ConnectionState ChatClient::GetState() const {
  return impl_->GetState();
}

void ChatClient::Login(const std::string& token, LoginCallback cb, int32_t level) {
  impl_->Login(token, std::move(cb), level);
}

void ChatClient::Logout() {
  impl_->Logout();
}

void ChatClient::SendMessage(const std::string& receiver, const std::string& content) {
  impl_->SendMessage(receiver, content);
}

void ChatClient::Request(uint32_t msg_id_req, uint32_t msg_id_resp, const std::string& body,
                         ResponseCallback cb) {
  impl_->Request(msg_id_req, msg_id_resp, body, std::move(cb));
}

NotifyHandle ChatClient::OnNotify(uint32_t msg_id, NotifyCallback cb) {
  return impl_->OnNotify(msg_id, std::move(cb));
}

void ChatClient::OffNotify(NotifyHandle handle) {
  impl_->OffNotify(handle);
}

void ChatClient::SetMessageCallback(MessageCallback cb) {
  impl_->SetMessageCallback(std::move(cb));
}

void ChatClient::SetDisconnectCallback(DisconnectCallback cb) {
  impl_->SetDisconnectCallback(std::move(cb));
}

void ChatClient::SetKickCallback(KickCallback cb) {
  impl_->SetKickCallback(std::move(cb));
}

void ChatClient::SetMessageInterceptor(std::shared_ptr<MessageInterceptor> interceptor) {
  impl_->SetMessageInterceptor(std::move(interceptor));
}

void ChatClient::SetAuthProvider(std::shared_ptr<AuthProvider> provider) {
  impl_->SetAuthProvider(std::move(provider));
}

void ChatClient::SetMessageStore(std::unique_ptr<MessageStore> store) {
  impl_->SetMessageStore(std::move(store));
}

void ChatClient::AddListener(std::shared_ptr<ChatEventListener> listener) {
  impl_->AddListener(std::move(listener));
}

void ChatClient::RegisterCommand(std::unique_ptr<CommandHandler> handler) {
  impl_->RegisterCommand(std::move(handler));
}

std::vector<chirp::chat::ChatMessage> ChatClient::LoadHistory(
    chirp::chat::ChannelType type, const std::string& channel_id,
    int limit, int64_t before_timestamp) {
  return impl_->LoadHistory(type, channel_id, limit, before_timestamp);
}

void ChatClient::MarkRead(chirp::chat::ChannelType type,
                          const std::string& channel_id,
                          const std::string& message_id) {
  impl_->MarkRead(type, channel_id, message_id);
}

int ChatClient::GetUnreadCount(chirp::chat::ChannelType type,
                               const std::string& channel_id) {
  return impl_->GetUnreadCount(type, channel_id);
}

void ChatClient::CleanupMessages(int64_t older_than) {
  impl_->CleanupMessages(older_than);
}

// ---- Convenience API forwarding: callable from any thread; Impl posts to
// the io thread for execution.

void ChatClient::SendMessage(const SendOptions& opts, const std::string& content,
                             SendResponseCallback cb) {
  impl_->SendMessage(opts, content, std::move(cb));
}

void ChatClient::FetchHistory(chirp::chat::ChannelType type, const std::string& channel_id,
                              int limit, int64_t before_timestamp, HistoryCallback cb) {
  impl_->FetchHistory(type, channel_id, limit, before_timestamp, std::move(cb));
}

void ChatClient::MarkChannelRead(chirp::chat::ChannelType type, const std::string& channel_id,
                                 const std::string& message_id, MarkReadCallback cb) {
  impl_->MarkChannelRead(type, channel_id, message_id, std::move(cb));
}

void ChatClient::FetchUnreadCount(UnreadCountCallback cb) {
  impl_->FetchUnreadCount(std::move(cb));
}

void ChatClient::BlockUser(const std::string& user_id, BlockSenderCallback cb) {
  impl_->BlockUser(user_id, std::move(cb));
}

void ChatClient::UnblockUser(const std::string& user_id, UnblockSenderCallback cb) {
  impl_->UnblockUser(user_id, std::move(cb));
}

void ChatClient::FetchBlockedUsers(BlockedSendersCallback cb) {
  impl_->FetchBlockedUsers(std::move(cb));
}

void ChatClient::SetChannelMute(chirp::chat::ChannelType type, bool muted,
                                SetMuteCallback cb) {
  impl_->SetChannelMute(type, muted, std::move(cb));
}

void ChatClient::FetchChannelMutes(ChannelMutesCallback cb) {
  impl_->FetchChannelMutes(std::move(cb));
}

void ChatClient::SendTypingIndicator(chirp::chat::ChannelType type,
                                     const std::string& channel_id, bool is_typing) {
  impl_->SendTypingIndicator(type, channel_id, is_typing);
}

void ChatClient::FetchTypingUsers(chirp::chat::ChannelType type,
                                  const std::string& channel_id, TypingUsersCallback cb) {
  impl_->FetchTypingUsers(type, channel_id, std::move(cb));
}

void ChatClient::EditMessage(const std::string& message_id, const std::string& content,
                             EditMessageCallback cb) {
  impl_->EditMessage(message_id, content, std::move(cb));
}

void ChatClient::DeleteMessage(const std::string& message_id, bool hard_delete,
                               DeleteMessageCallback cb) {
  impl_->DeleteMessage(message_id, hard_delete, std::move(cb));
}

void ChatClient::RecallMessage(const std::string& message_id, DeleteMessageCallback cb) {
  impl_->RecallMessage(message_id, std::move(cb));
}

void ChatClient::AddReaction(const std::string& message_id, const std::string& emoji,
                             AddReactionCallback cb) {
  impl_->AddReaction(message_id, emoji, std::move(cb));
}

void ChatClient::RemoveReaction(const std::string& message_id, const std::string& emoji,
                                RemoveReactionCallback cb) {
  impl_->RemoveReaction(message_id, emoji, std::move(cb));
}

void ChatClient::FetchReactions(const std::string& message_id, const std::string& emoji,
                                ReactionsCallback cb) {
  impl_->FetchReactions(message_id, emoji, std::move(cb));
}

void ChatClient::FetchReadReceipts(const std::string& message_id, ReadReceiptsCallback cb) {
  impl_->FetchReadReceipts(message_id, std::move(cb));
}

void ChatClient::BulkDeleteMessages(const std::vector<std::string>& message_ids,
                                    const std::string& channel_id, BulkDeleteCallback cb) {
  impl_->BulkDeleteMessages(message_ids, channel_id, std::move(cb));
}

void ChatClient::FetchMentionSuggestions(const std::string& channel_id,
                                         const std::string& query,
                                         MentionSuggestionsCallback cb) {
  impl_->FetchMentionSuggestions(channel_id, query, std::move(cb));
}

void ChatClient::CreateGroup(const std::string& group_name, const std::string& description,
                             CreateGroupCallback cb) {
  impl_->CreateGroup(group_name, description, std::move(cb));
}

void ChatClient::CreateGroup(const std::string& group_name, const std::string& description,
                             int64_t ttl_seconds, CreateGroupCallback cb) {
  impl_->CreateGroup(group_name, description, ttl_seconds, std::move(cb));
}

void ChatClient::JoinGroup(const std::string& group_id, JoinGroupCallback cb) {
  impl_->JoinGroup(group_id, std::move(cb));
}

void ChatClient::LeaveGroup(const std::string& group_id, LeaveGroupCallback cb) {
  impl_->LeaveGroup(group_id, std::move(cb));
}

void ChatClient::InviteToGroup(const std::string& group_id, const std::string& user_id,
                               InviteToGroupCallback cb) {
  impl_->InviteToGroup(group_id, user_id, std::move(cb));
}

void ChatClient::KickMember(const std::string& group_id, const std::string& user_id,
                            KickMemberCallback cb) {
  impl_->KickMember(group_id, user_id, std::move(cb));
}

void ChatClient::FetchGroupInfo(const std::string& group_id, GroupInfoCallback cb) {
  impl_->FetchGroupInfo(group_id, std::move(cb));
}

void ChatClient::FetchGroupMembers(const std::string& group_id, int limit, int offset,
                                   GroupMembersCallback cb) {
  impl_->FetchGroupMembers(group_id, limit, offset, std::move(cb));
}

void ChatClient::FetchUserGroups(int limit, int offset, UserGroupsCallback cb) {
  impl_->FetchUserGroups(limit, offset, std::move(cb));
}

void ChatClient::SearchMessages(const std::string& keyword, SearchMessagesCallback cb,
                                const std::string& channel_id,
                                const std::vector<int32_t>& content_types,
                                int64_t before_timestamp,
                                const std::string& before_message_id,
                                int32_t limit) {
  impl_->SearchMessages(keyword, cb, channel_id, content_types, before_timestamp,
                        before_message_id, limit);
}

void ChatClient::SetMemberAlias(const std::string& group_id, const std::string& target_user_id,
                                const std::string& alias, SetMemberAliasCallback cb) {
  impl_->SetMemberAlias(group_id, target_user_id, alias, std::move(cb));
}

void ChatClient::SetGroupMute(const std::string& group_id, const std::string& target_user_id,
                              int64_t duration_sec, SetGroupMuteCallback cb) {
  impl_->SetGroupMute(group_id, target_user_id, duration_sec, std::move(cb));
}

void ChatClient::ReportMessage(const std::string& message_id, const std::string& reason,
                               ReportMessageCallback cb) {
  impl_->ReportMessage(message_id, reason, std::move(cb));
}

void ChatClient::SetDmRestriction(bool enabled, SetDmRestrictionCallback cb) {
  impl_->SetDmRestriction(enabled, std::move(cb));
}

void ChatClient::FetchDmRestriction(GetDmRestrictionCallback cb) {
  impl_->FetchDmRestriction(std::move(cb));
}

} // namespace sdk
} // namespace chirp
