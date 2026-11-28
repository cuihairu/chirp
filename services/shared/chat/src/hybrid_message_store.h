#pragma once

#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include <asio.hpp>

#include "message_store.h"
#include "message_store_config.h"
#include "network/redis_client.h"

namespace chirp::chat {

class MySQLConnectionPool;
class MySQLMessageStore;

/// @brief Message data structure for storage
struct MessageData {
  std::string message_id;
  std::string sender_id;
  std::string receiver_id;
  std::string channel_id;
  int channel_type{0};
  int msg_type{0};
  std::string content;
  int64_t timestamp{0};
  int64_t created_at{0};
  std::string reply_to_message_id;  // Message reply (P1): empty = not a reply
  bool is_recalled{false};          // Recall tombstone (P0): round-trips with
                                    // serialization, surfaced on history readback
  int sender_kind{0};               // Sender kind (chat::SenderKind numeric value):
                                    // round-trips with serialization, surfaced on
                                    // history readback
  std::string metadata;             // Link metadata bytes (P1 COORD_LINK =
                                    // CoordMetadata): round-trip with serialization

  std::string SerializeAsString() const;
  bool ParseFromArray(const void* data, int size);
};

/// @brief Internal delivery state for a tracked message
enum class DeliveryState {
  kPending = 0,
  kDelivered = 1,
  kFailed = 2,
  kAcknowledged = 3
};

/// @brief Delivery tracking info
struct DeliveryInfo {
  std::string message_id;
  std::string receiver_id;
  DeliveryState status{DeliveryState::kPending};
  int64_t created_at{0};
  int64_t delivered_at{0};
  int retry_count{0};
  std::string last_error;
};

/// @brief Hybrid message store combining Redis (hot) and MySQL (cold)
/// Provides fast access to recent messages and persistent long-term storage
class HybridMessageStore {
public:
  using MessageCallback = std::function<void(const MessageData&)>;
  using DeliveryCallback = std::function<void(const std::string& message_id,
                                             const std::string& receiver_id,
                                             DeliveryState status)>;

  explicit HybridMessageStore(asio::io_context& io,
                              const MessageStoreConfig& config);
  ~HybridMessageStore();

  /// @brief Initialize the store
  bool Initialize();

  /// @brief Shutdown the store
  void Shutdown();

  /// @brief Store a message (writes to both Redis and MySQL)
  bool StoreMessage(const MessageData& message);

  /// @brief Store a message asynchronously. The callback (io thread) reports
  /// the cold-tier outcome after the configured retries; OK responses are NOT
  /// gated on it (OK = accepted), so failures are tracked via persist_failures().
  void StoreMessageAsync(const MessageData& message,
                        std::function<void(bool)> callback = nullptr);

  /// Messages whose cold-tier write failed after all retry attempts. The send
  /// handler accepts them regardless, so this counter (plus the Error log) is
  /// what makes "accepted but not persisted" visible.
  int64_t persist_failures() const { return persist_failures_.load(std::memory_order_relaxed); }

  /// @brief Get history with pagination
  std::vector<MessageData> GetHistory(const std::string& channel_id,
                                     int channel_type,
                                     int64_t before_timestamp,
                                     int32_t limit);

  /// @brief Get history with cursor-based pagination
  std::vector<MessageData> GetHistoryV2(const std::string& channel_id,
                                       int channel_type,
                                       const std::string& cursor,
                                       int32_t limit,
                                       std::string* next_cursor);

  /// @brief Message reply (P1): whether the reply target exists — scan the
  /// Redis hot tier first (synchronous write, so a just-sent message is always
  /// visible), then fall back to the MySQL cold tier on a miss. Ownership is
  /// validated only by channel_id.
  bool HasMessage(const std::string& channel_id, const std::string& message_id);

  // Recall tombstone (P0): in-place rewrite in the hot tier (Redis history
  // mirror) plus the cold-tier (MySQL) flag; this is what surfaces
  // is_recalled on GetHistory/GetHistoryV2 readbacks.
  bool MarkMessageRecalled(const std::string& channel_id, const std::string& message_id);

  /// @brief Message expiry (P2): the hot tier (Redis history list) parses
  /// each blob and LRem's entries individually using the cutoff for its
  /// channel type; the cold tier (MySQL archive) issues one DELETE with both
  /// cutoffs. cutoff <= 0 means that class is not cleaned (the same
  /// semantics as the retention-window flag default 0 = off, pushed down
  /// to the storage layer). Returns the total number of entries removed
  /// from both tiers (best effort; failures count as 0 and never throw).
  size_t ExpireBefore(int64_t private_cutoff_ms, int64_t other_cutoff_ms);

  /// @brief Enqueue an offline message for a user (serialized MessageData).
  /// Writes to Redis; when Redis is unavailable the message is kept in an
  /// in-memory fallback so single-node deployments (no Redis) still refill
  /// on login. Returns true only when the message landed in Redis.
  /// slot is the offline bucket (per-device split, second block of P1-5
  /// leftovers): the enqueue arm (no online endpoint, target device unknown)
  /// always lands in the kDefaultOfflineSlot shared bucket (same key shape
  /// as the pre-split user-level queue, zero migration); the ack requeue arm
  /// lands in the device bucket recorded by Track.
  bool AddOfflineMessage(const std::string& user_id, const std::string& slot,
                         const std::string& serialized);

  /// @brief Removes one offline copy by its exact serialized bytes (late-ack
  /// cleanup after a delivery timed out and was requeued). Returns true when
  /// a copy was found and removed.
  bool RemoveOfflineMessage(const std::string& user_id, const std::string& slot,
                            const std::string& serialized);

  /// @brief Reclaim copies from the offline queues after a recall or a
  /// moderator deletion (game_chat_features P0): offline receivers never
  /// receive MESSAGE_DELETED_NOTIFY, so a copy left in the queue would be
  /// replayed with its original text on next login — the recall would be
  /// pointless. The queues have no message_id index, so they are swept and
  /// LRem'd after matching by message_id (each per-user queue has length/TTL
  /// bounds, so the cost is bounded). Both the Redis queue and the
  /// Redis-down in-memory fallback are swept. After the per-device split a
  /// copy may land in any device bucket: the default bucket exactly plus a
  /// KEYS-prefix scan of all device buckets together (message_id is globally
  /// unique, so a cross-bucket deletion cannot hit the wrong copy). Returns
  /// the number of copies removed.
  size_t PurgeOfflineByMessageId(const std::string& user_id,
                                 const std::string& message_id);

  /// @brief Get offline messages for a user (Redis queue + in-memory fallback)
  /// — that user's slot bucket union the default shared bucket (same contract
  /// as the replay arm).
  std::vector<MessageData> GetOfflineMessages(const std::string& user_id,
                                              const std::string& slot);

  /// @brief Pop offline messages (retrieve and delete) — same as above, and
  /// both buckets are emptied.
  std::vector<MessageData> PopOfflineMessages(const std::string& user_id,
                                              const std::string& slot);

  /// @brief Clear offline messages for a user — the same bucket scope
  /// (slot union default).
  bool ClearOfflineMessages(const std::string& user_id, const std::string& slot);

  /// @brief Track message delivery
  std::string TrackMessage(const std::string& message_id,
                          const std::string& receiver_id,
                          int64_t expires_at);

  /// @brief Acknowledge message delivery
  bool AcknowledgeMessage(const std::string& message_id, const std::string& user_id);

  /// @brief Mark message as failed
  bool FailMessage(const std::string& message_id,
                  const std::string& user_id,
                  const std::string& error);

  /// @brief Get delivery status
  std::optional<DeliveryInfo> GetDeliveryStatus(const std::string& message_id,
                                               const std::string& receiver_id);

  /// @brief Get pending delivery attempts
  std::vector<DeliveryInfo> GetPendingDeliveries(int64_t before_timestamp);

  /// @brief Get Redis client (for migration worker)
  std::shared_ptr<network::RedisClient> GetRedisClient() { return redis_; }

  /// @brief Get the archive store (for migration worker)
  std::shared_ptr<MessageStore> GetMySQLStore() { return mysql_store_; }

  /// @brief Get configuration
  const MessageStoreConfig& GetConfig() const { return config_; }

  /// @brief Get private channel ID for 1v1 chat
  static std::string PrivateChannelId(const std::string& a, const std::string& b);

private:
  std::string OfflineKey(const std::string& user_id, const std::string& slot);
  std::string HistoryKey(const std::string& channel_id);
  std::string DeliveryKey(const std::string& message_id, const std::string& receiver_id);
  std::string PendingDeliveryKey();
  // Read one offline bucket only (Redis + in-memory fallback, no
  // deletion) — the bucket-union primitive behind Get/Pop.
  std::vector<MessageData> ReadBucket(const std::string& user_id, const std::string& slot);

  asio::io_context& io_;
  MessageStoreConfig config_;

  // In-memory fallback for the offline queue when Redis is down. Keyed by the
  // same key string the Redis bucket uses (the default bucket = the legacy
  // user-level key shape, device buckets add one ":slot" segment), holds
  // serialized MessageData payloads; drained together with the Redis queue
  // by Get/Pop/Clear.
  std::mutex offline_fallback_mutex_;
  std::map<std::string, std::deque<std::string>> offline_fallback_;
  std::shared_ptr<network::RedisClient> redis_;
  std::shared_ptr<MySQLConnectionPool> mysql_pool_;
  std::shared_ptr<MessageStore> mysql_store_;
  // Cold-tier writes that exhausted mysql_store_attempts (persist_failures()).
  std::atomic<int64_t> persist_failures_{0};
};

} // namespace chirp::chat
