#ifndef CHIRP_SERVICES_CHAT_MESSAGE_EDIT_MANAGER_H_
#define CHIRP_SERVICES_CHAT_MESSAGE_EDIT_MANAGER_H_

#include <chrono>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "proto/chat.pb.h"

namespace chirp {
namespace chat {

// Configuration for message editing
struct EditConfig {
  int64_t edit_time_window_ms = 15 * 60 * 1000;  // 15 minutes default
  int32_t max_edit_count = 100;                   // Max edits per message
  int64_t max_edit_history_size = 10240;          // 10KB of edit history
  bool allow_mod_edit = true;                     // Mods can edit any message
  int32_t soft_delete_retention_days = 30;        // Keep deleted messages
  // Recall window (game_chat_features P0 "message recall"): a sender can only
  // recall their own message within this window; 0 = unlimited. Moderator
  // deletion (the DeleteMessage governance path) is not constrained by it.
  int64_t recall_time_window_ms = 2 * 60 * 1000;  // 2 minutes default
  // Recallable channels (private + guild by default, i.e. the P0 contract).
  // An empty list means no channel is recallable (fail-closed); operations
  // must add a channel explicitly to open it up.
  std::vector<chirp::chat::ChannelType> recall_channel_types = {chirp::chat::PRIVATE,
                                                                 chirp::chat::GUILD};
};

// Recall result (the non-moderator DELETE_MESSAGE path). Moderator deletion
// uses DeleteMessage's bool contract; recall needs to tell the caller "why
// it cannot proceed", so it gets a dedicated status enum.
enum class RecallStatus {
  kRecalled = 0,             // Recalled (soft delete + broadcast MESSAGE_DELETED_NOTIFY)
  kNotFound,                 // Message is not in this process's edit ledger
  kNotSender,                // Not the original sender (moderators use the governance path)
  kNotRecallableChannel,     // The channel is not in recall_channel_types
  kWindowExpired,            // Past the recall window
  kAlreadyRecalled,          // Already recalled; no duplicate broadcast
};

// Message edit data
struct MessageEditData {
  std::string message_id;
  std::string sender_id;
  std::string current_content;
  int64_t created_at = 0;
  int64_t edited_at = 0;
  int32_t edit_count = 0;
  bool is_deleted = false;
  int64_t deleted_at = 0;
  std::string deleted_by;

  std::vector<MessageEdit> edit_history;

  mutable std::mutex mu;
};

// Manages message editing and deletion
class MessageEditManager {
public:
  explicit MessageEditManager(const EditConfig& config = EditConfig());
  ~MessageEditManager() = default;

  // Register a message for edit tracking
  void RegisterMessage(const std::string& message_id,
                     const std::string& sender_id,
                     const std::string& content);

  // Edit a message (sender or, when allowed, a moderator)
  bool EditMessage(const std::string& message_id,
                   const std::string& user_id,
                   const std::string& new_content,
                   ChatMessageFull* out_message = nullptr,
                   bool is_moderator = false);

  // Delete a message (soft delete)
  bool DeleteMessage(const std::string& message_id,
                    const std::string& user_id,
                    bool is_hard_delete,
                    bool is_moderator = false);

  // Recall (game_chat_features P0 "message recall"): a sender recalls their
  // own message within the recall window. Moderator deletion is not bound by
  // window/channel constraints and uses DeleteMessage. The handler looks up
  // the channel type from message_id and passes it in.
  RecallStatus RecallMessage(const std::string& message_id,
                             const std::string& user_id,
                             chirp::chat::ChannelType channel_type);

  // Recall precheck (the same rule set the client uses to decide whether to
  // show the "recall" button).
  bool CanRecall(const std::string& message_id,
                 const std::string& user_id,
                 chirp::chat::ChannelType channel_type);

  // Bulk delete messages
  std::vector<std::string> BulkDelete(
      const std::vector<std::string>& message_ids,
      const std::string& channel_id,
      const std::string& requester_id,
      bool is_moderator);

  // Get full message data
  bool GetFullMessage(const std::string& message_id,
                     ChatMessageFull* out_message);

  // Check if message can be edited
  bool CanEdit(const std::string& message_id,
              const std::string& user_id,
              bool is_moderator = false);

  // Check if message can be deleted
  bool CanDelete(const std::string& message_id,
                const std::string& user_id,
                bool is_moderator = false);

  // Get edit history
  std::vector<MessageEdit> GetEditHistory(const std::string& message_id);

  // Clear old deleted messages
  void CleanupOldDeletedMessages();

  // Get statistics
  size_t GetTrackedMessageCount() const;
  size_t GetDeletedMessageCount() const;

private:
  bool IsEditWindowExpired(const MessageEditData& data) const;
  bool HasReachedEditLimit(const MessageEditData& data) const;
  bool IsRecallWindowExpired(const MessageEditData& data) const;
  bool IsRecallableChannel(chirp::chat::ChannelType channel_type) const;
  int64_t GetCurrentTimeMs() const;

  EditConfig config_;
  mutable std::mutex mu_;

  // Message storage
  std::unordered_map<std::string, std::shared_ptr<MessageEditData>> messages_;

  // Index by sender for quick lookup
  std::unordered_map<std::string, std::unordered_set<std::string>> sender_to_messages_;

  // Deleted messages for retention
  std::unordered_map<std::string, std::shared_ptr<MessageEditData>> deleted_messages_;
};

} // namespace chat
} // namespace chirp

#endif // CHIRP_SERVICES_CHAT_MESSAGE_EDIT_MANAGER_H_
