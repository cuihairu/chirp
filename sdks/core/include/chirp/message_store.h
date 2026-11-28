#pragma once

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "proto/chat.pb.h"

namespace chirp {
namespace sdk {

// Message store interface: games implement this to customize the local
// message caching strategy. The default implementation caches in memory;
// heavier games can swap in a persistent backend such as SQLite.
class MessageStore {
 public:
  virtual ~MessageStore() = default;

  // Store one message (received or sent).
  virtual void Save(const chirp::chat::ChatMessage& msg) = 0;

  // Load history messages in reverse time order (newest first).
  // before_timestamp: load messages before this time (0 = start from the newest).
  // limit: maximum number of messages to return.
  virtual std::vector<chirp::chat::ChatMessage> Load(
      chirp::chat::ChannelType type, const std::string& channel_id,
      int limit, int64_t before_timestamp = 0) = 0;

  // Mark a message as read.
  virtual void MarkRead(chirp::chat::ChannelType /*type*/,
                        const std::string& /*channel_id*/,
                        const std::string& /*message_id*/) {}

  // Get the unread message count.
  virtual int GetUnreadCount(chirp::chat::ChannelType /*type*/,
                             const std::string& /*channel_id*/) {
    return 0;
  }

  // Clean up expired messages. older_than: remove messages older than this timestamp.
  virtual void Cleanup(int64_t /*older_than*/) {}
};

// In-memory message store (the default implementation, for lightweight games).
// Save is called from the SDK io thread; queries such as Load/MarkRead can be
// called directly from the game thread (via ChatClient's forwarding methods),
// protected by an internal mutex.
// Note: read state is not tracked, so GetUnreadCount is always 0; games that
// need unread counts should implement MessageStore themselves and override
// MarkRead/GetUnreadCount.
class MemoryMessageStore : public MessageStore {
 public:
  // max_per_channel: maximum number of entries kept per channel; past the cap the oldest is evicted; 0 means no cap.
  explicit MemoryMessageStore(size_t max_per_channel = 200);

  void Save(const chirp::chat::ChatMessage& msg) override;
  std::vector<chirp::chat::ChatMessage> Load(
      chirp::chat::ChannelType type, const std::string& channel_id,
      int limit, int64_t before_timestamp = 0) override;
  void Cleanup(int64_t older_than) override;

 private:
  size_t max_per_channel_;
  mutable std::mutex mutex_;
  // channel_key -> messages (stored in ascending time order, returned reversed by Load)
  std::unordered_map<std::string, std::vector<chirp::chat::ChatMessage>>
      store_;
};

}  // namespace sdk
}  // namespace chirp
