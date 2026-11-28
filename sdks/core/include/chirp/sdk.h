#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <system_error>
#include <type_traits>

namespace chirp {
namespace sdk {

// SDK callback types
using LoginCallback = std::function<void(const std::error_code& ec, const std::string& user_id)>;
using MessageCallback = std::function<void(const std::string& sender, const std::string& content)>;
using DisconnectCallback = std::function<void(const std::error_code& ec)>;
using KickCallback = std::function<void(const std::string& reason)>;

// Generic request callback: resp is the full response Packet (the caller
// Parses the body according to resp_msg_id); when ec is not OK, resp is
// meaningless. All callbacks fire on the SDK's internal io thread; the engine
// adapter layer (Unreal/desktop) is responsible for dispatching back to the
// game thread.
using ResponseCallback = std::function<void(const std::error_code& ec, const std::string& body)>;
using NotifyCallback = std::function<void(const std::string& body)>;

// Subscription handle returned by OnNotify; 0 means invalid (subscribing while
// disconnected still returns a handle, which takes effect once connected).
using NotifyHandle = uint64_t;

// SDK configuration
struct ChatConfig {
  std::string gateway_host = "localhost";
  uint16_t gateway_port = 5000;
  uint16_t gateway_ws_port = 5001;

  // Only persistent TCP connections are supported (length-prefixed Packet
  // frames, matching the frame protocol inside WebSocket messages). The WS
  // shell and other app_gateway aggregation edges will be aligned once a
  // decision is made; setting true still fast-fails (Disconnect is invoked
  // before connecting).
  bool enable_websocket = false;
  int heartbeat_interval_seconds = 25;
  // N consecutive heartbeats without receiving a pong echo means the
  // connection is considered dead and automatic reconnection begins.
  int max_missed_pongs = 2;
  // Automatic reconnection after a mid-session disconnect: exponential
  // backoff starting at 500ms, doubling each time, capped at 15s, with ±20%
  // jitter; KICK is terminal and does not reconnect automatically.
  int max_reconnect_attempts = -1;  // -1 means unlimited reconnects
  // Response timeout for a single request; on timeout the Timeout callback
  // fires and a late response is discarded harmlessly.
  int request_timeout_ms = 10000;

  // Deprecated: reconnect pacing is governed by the fixed backoff policy
  // above; this field is no longer read.
  int reconnect_interval_seconds = 5;
};

// SDK state
enum class ConnectionState {
  Disconnected,
  Connecting,
  Connected,
  LoggedIn,
  // Waiting for a backoff-driven reconnect after a mid-session disconnect;
  // Disconnect() or a new Connect() leaves this state.
  WaitingReconnect,
  // KICK_NOTIFY received: terminal state, no automatic reconnect; requires
  // Connect+Login again.
  Kicked,
};

// Simple string error codes
enum class ChatError {
  OK = 0,
  NotConnected = 1,
  AlreadyConnected = 2,
  LoginFailed = 3,
  SendFailed = 4,
  InvalidParam = 5,
  Timeout = 6,
  // Connection dropped, requests flushed (automatic reconnect may follow).
  Closed = 7,
  // Session taken over by another login (KICK_NOTIFY); requests flushed and
  // no further reconnection.
  Kicked = 8,
  // Response frame could not be parsed as the expected message type
  // (protocol-layer anomaly; a well-behaved server never triggers this).
  BadResponse = 9,
};

std::error_code make_error_code(ChatError e);

} // namespace sdk
} // namespace chirp

namespace std {
  template<> struct is_error_code_enum<chirp::sdk::ChatError> : true_type {};
}
