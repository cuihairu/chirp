#pragma once

#include <cstdint>
#include <string>

#include "proto/chat.pb.h"

namespace chirp {
namespace sdk {

// Online presence
enum class PresenceStatus {
  Online = 0,
  Busy = 1,
  Away = 2,
  Invisible = 3,
  Offline = 4,
};

// Event listener: the SDK notifies the game at key lifecycle points.
// Games implement this interface for UI updates, sound effects, telemetry,
// error handling, and so on.
class ChatEventListener {
 public:
  virtual ~ChatEventListener() = default;

  // Connection state changed
  virtual void OnConnectionStateChanged(int /*ConnectionState*/ /*state*/) {}

  // Login result
  virtual void OnLoginResult(int /*code*/, const std::string& /*user_id*/) {}

  // Kicked offline (terminal state; requires a fresh Connect + Login)
  virtual void OnKicked(const std::string& /*reason*/) {}

  // Reconnecting (attempt starts at 1; delay_ms is the wait before the next retry)
  virtual void OnReconnecting(int /*attempt*/, int /*delay_ms*/) {}

  // Reconnect succeeded
  virtual void OnReconnected() {}

  // New message received (already filtered through MessageInterceptor.OnBeforeReceive)
  virtual void OnMessageReceived(const chirp::chat::ChatMessage& /*msg*/) {}

  // Channel unread count changed
  virtual void OnUnreadChanged(chirp::chat::ChannelType /*type*/,
                               const std::string& /*channel_id*/,
                               int /*count*/) {}

  // Friend/guild member presence changed
  virtual void OnPresenceChanged(const std::string& /*user_id*/,
                                 PresenceStatus /*status*/) {}

  // Typing indicator
  virtual void OnTypingIndicator(const std::string& /*user_id*/,
                                 const std::string& /*channel_id*/,
                                 bool /*is_typing*/) {}

  // Marquee message (the client should show it scrolling at the top of the screen)
  virtual void OnMarqueeMessage(const chirp::chat::ChatMessage& /*msg*/,
                                int /*ttl_seconds*/) {}

  // System announcement (the client should show it as a popup or highlight it)
  virtual void OnSystemAnnouncement(const chirp::chat::ChatMessage& /*msg*/) {}
};

}  // namespace sdk
}  // namespace chirp
