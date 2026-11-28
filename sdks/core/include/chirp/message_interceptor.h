#pragma once

#include <cstdint>
#include <string>

#include "proto/chat.pb.h"

namespace chirp {
namespace sdk {

// Message interceptor: insert custom logic before a message is sent or after
// it is received. Games implement this for profanity filtering, message
// formatting, VIP effects, sound triggering, and so on. All callbacks fire on
// the SDK's internal io thread; the engine adapter is responsible for
// dispatching back to the game thread.
class MessageInterceptor {
 public:
  virtual ~MessageInterceptor() = default;

  // Intercept before send. May modify msg content / add metadata.
  // Returning false blocks the send (the message never reaches the server).
  virtual bool OnBeforeSend(chirp::chat::SendMessageRequest& /*msg*/) {
    return true;
  }

  // After-send callback. The message has reached the server (or entered the
  // send queue). Used for telemetry, logging, and send effects.
  virtual void OnAfterSend(const chirp::chat::SendMessageRequest& /*msg*/) {}

  // Intercept before receive. May modify msg content or drop the message.
  // Returning false drops it (OnAfterReceive is not fired, and it is not shown
  // to the player).
  virtual bool OnBeforeReceive(chirp::chat::ChatMessage& /*msg*/) {
    return true;
  }

  // After-receive callback. The message is about to be shown to the player.
  // Used for sound effects, vibration, desktop notifications, and unread counts.
  virtual void OnAfterReceive(const chirp::chat::ChatMessage& /*msg*/) {}
};

}  // namespace sdk
}  // namespace chirp
