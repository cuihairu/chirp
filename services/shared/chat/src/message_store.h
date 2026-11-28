#ifndef CHIRP_CHAT_MESSAGE_STORE_H_
#define CHIRP_CHAT_MESSAGE_STORE_H_

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace chirp {
namespace chat {

// Message data for archive storage (backend-neutral; the concrete backend —
// MySQL today, PostgreSQL later — is picked by message_store_factory.cc)
struct StoredMessage {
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
  bool is_recalled{false};          // Recall tombstone (P0): set on sender
                                    // recall/moderator soft delete
  int sender_kind{0};               // Sender kind (chat::SenderKind numeric
                                    // value): round-trips with the archive row
  std::string metadata;             // Link metadata bytes (P1 COORD_LINK =
                                    // CoordMetadata): round-trip with the
                                    // archive row
};

// Read receipt data
struct ReadReceiptData {
  std::string message_id;
  std::string user_id;
  int64_t read_at{0};
};

// Backend-neutral message archive interface. SQL dialects stay inside the
// implementations; consumers only ever see this header.
class MessageStore {
public:
  virtual ~MessageStore() = default;

  // Initialize database schema
  virtual bool Initialize() = 0;

  // Store message
  virtual bool StoreMessage(const StoredMessage& message) = 0;

  // Get message history
  virtual std::vector<StoredMessage> GetHistory(const std::string& channel_id,
                                                int channel_type,
                                                int64_t before_timestamp,
                                                int32_t limit) = 0;

  // Message reply (P1): whether the message exists in this session (judged
  // by message_id + channel_id, without distinguishing channel_type — the
  // private-channel key already carries both parties' identities, so it is
  // naturally isolated)
  virtual bool MessageExists(const std::string& channel_id,
                             const std::string& message_id) = 0;

  // Recall tombstone (P0): mark this message in the session as recalled AND
  // erase the body — GetHistory readbacks then carry is_recalled with an
  // empty content, which the client renders as a recalled message. Setting
  // the flag without erasing leaves the original text searchable in the
  // archive; the tombstone must take effect in storage, not rely on the
  // client merely not rendering it. Offline-queue copies are reclaimed
  // separately by the recall batch's OfflineMessagePurger — no overlap.
  virtual bool MarkMessageRecalled(const std::string& channel_id,
                                   const std::string& message_id) = 0;

  // Message expiry (P2): delete rows with private (channel_type = 0)
  // timestamp < private_cutoff_ms and all other channels' timestamp <
  // other_cutoff_ms, returning the number of rows deleted. Epoch-ms values
  // are always positive, so a cutoff <= 0 clause naturally matches no rows
  // (that class is not cleaned; the retention-window flag default 0 = off).
  // A default return of 0 = backend not implemented (callers treat it as
  // best effort; a failed cleanup does not take the service down).
  virtual uint64_t ExpireBefore(int64_t private_cutoff_ms, int64_t other_cutoff_ms) {
    (void)private_cutoff_ms;  // NOLINT(readability-named-parameter) — default has no implementation
    (void)other_cutoff_ms;
    return 0;
  }

  // Get offline messages for a user
  virtual std::vector<StoredMessage> GetOfflineMessages(const std::string& user_id) = 0;

  // Delete offline messages for a user
  virtual bool ClearOfflineMessages(const std::string& user_id) = 0;

  // Store read receipt
  virtual bool StoreReadReceipt(const std::string& message_id, const std::string& user_id,
                                int64_t read_at) = 0;

  // Get read receipts for a message
  virtual std::vector<ReadReceiptData> GetReadReceipts(const std::string& message_id) = 0;

  // Mark messages as read
  virtual bool MarkAsRead(const std::string& user_id, const std::string& channel_id,
                          int channel_type, const std::string& message_id, int64_t read_at) = 0;

  // Get unread count
  virtual int32_t GetUnreadCount(const std::string& user_id) = 0;

  // Get all unread counts per channel
  virtual std::vector<std::pair<std::string, int32_t>> GetAllUnread(const std::string& user_id) = 0;
};

} // namespace chat
} // namespace chirp

#endif // CHIRP_CHAT_MESSAGE_STORE_H_
