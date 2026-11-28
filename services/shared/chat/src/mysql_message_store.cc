#include "mysql_message_store.h"

#include <cstring>
#include <utility>

#include "logger.h"

namespace chirp {
namespace chat {

namespace {
using Logger = chirp::common::Logger;

// Link metadata (P1 COORD_LINK = CoordMetadata serialized bytes) uses HEX
// column storage: FetchResults concatenates row values verbatim, so bytes
// containing NUL would be truncated and the readback would always be
// damaged; HEX encoding is pure ASCII — written with UNHEX(), read with
// HEX() — and is binary-safe.
std::string HexEncode(const std::string& bytes) {
  static const char* kHex = "0123456789ABCDEF";
  std::string out;
  out.reserve(bytes.size() * 2);
  for (unsigned char c : bytes) {
    out.push_back(kHex[c >> 4]);
    out.push_back(kHex[c & 0x0F]);
  }
  return out;
}

bool HexDecode(const std::string& hex, std::string* out) {
  if (hex.size() % 2 != 0) {
    return false;
  }
  static const auto kNibble = [](char c) -> int {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
  };
  out->clear();
  out->reserve(hex.size() / 2);
  for (size_t i = 0; i < hex.size(); i += 2) {
    const int hi = kNibble(hex[i]);
    const int lo = kNibble(hex[i + 1]);
    if (hi < 0 || lo < 0) {
      return false;
    }
    out->push_back(static_cast<char>((hi << 4) | lo));
  }
  return true;
}

// The stored value for metadata: empty metadata is written as SQL NULL,
// non-empty goes through the HEX-encoded column (pure ASCII — no escaping
// is needed even if the byte plane carries NUL or quotes).
std::string MetadataValueSql(const std::string& metadata) {
  if (metadata.empty()) {
    return "NULL";
  }
  return "UNHEX('" + HexEncode(metadata) + "')";
}
} // namespace

// MySQLConnection implementation
MySQLConnection::MySQLConnection(const std::string& host, uint16_t port,
                                const std::string& database, const std::string& user,
                                const std::string& password)
    : host_(host), port_(port), database_(database), user_(user), password_(password),
      mysql_(nullptr), result_(nullptr), connected_(false) {
  mysql_ = mysql_init(nullptr);
}

MySQLConnection::~MySQLConnection() {
  Disconnect();
  if (mysql_) {
    mysql_close(mysql_);
  }
}

bool MySQLConnection::Connect() {
  if (connected_) {
    return true;
  }

  if (!mysql_) {
    return false;
  }

  const bool reconnect = true;
  mysql_options(mysql_, MYSQL_OPT_RECONNECT, &reconnect);

  if (!mysql_real_connect(mysql_, host_.c_str(), user_.c_str(), password_.c_str(),
                         database_.c_str(), port_, nullptr, CLIENT_MULTI_STATEMENTS)) {
    return false;
  }

  connected_ = true;
  return true;
}

void MySQLConnection::Disconnect() {
  if (result_) {
    mysql_free_result(result_);
    result_ = nullptr;
  }
  connected_ = false;
}

bool MySQLConnection::Query(const std::string& query) {
  if (!connected_) {
    return false;
  }

  if (result_) {
    mysql_free_result(result_);
    result_ = nullptr;
  }

  if (mysql_query(mysql_, query.c_str()) != 0) {
    return false;
  }

  result_ = mysql_store_result(mysql_);
  return true;
}

bool MySQLConnection::Execute(const std::string& query) {
  if (!connected_) {
    return false;
  }

  return mysql_query(mysql_, query.c_str()) == 0;
}

std::vector<std::vector<std::string>> MySQLConnection::FetchResults() {
  std::vector<std::vector<std::string>> rows;

  if (!result_) {
    return rows;
  }

  MYSQL_ROW row;
  while ((row = mysql_fetch_row(result_))) {
    std::vector<std::string> cols;
    unsigned int num_fields = mysql_num_fields(result_);
    for (unsigned int i = 0; i < num_fields; i++) {
      cols.push_back(row[i] ? row[i] : "NULL");
    }
    rows.push_back(std::move(cols));
  }

  return rows;
// GCOVR_EXCL_LINE -- unreachable exit-block line (gcc/NRVO artifact); body is covered
}

uint64_t MySQLConnection::LastInsertId() {
  return mysql_insert_id(mysql_);
}

uint64_t MySQLConnection::AffectedRows() {
  return mysql_affected_rows(mysql_);
}

std::string MySQLConnection::Escape(const std::string& str) {
  std::vector<char> escaped(str.size() * 2 + 1);
  mysql_real_escape_string(mysql_, escaped.data(), str.c_str(), str.size());
  return std::string(escaped.data());
}

// MySQLConnectionPool implementation
MySQLConnectionPool::MySQLConnectionPool(size_t pool_size,
                                        const std::string& host, uint16_t port,
                                        const std::string& database, const std::string& user,
                                        const std::string& password)
    : pool_size_(pool_size), host_(host), port_(port), database_(database),
      user_(user), password_(password) {
  for (size_t i = 0; i < pool_size_; ++i) {
    auto conn = std::make_unique<MySQLConnection>(host_, port_, database_, user_, password_);
    if (conn->Connect()) {
      connections_.push_back(std::move(conn));
    }
  }
}

MySQLConnectionPool::~MySQLConnectionPool() = default;

std::unique_ptr<MySQLConnection> MySQLConnectionPool::GetConnection() {
  std::lock_guard<std::mutex> lock(mu_);
  if (connections_.empty()) {
    // Create new connection on demand
    auto conn = std::make_unique<MySQLConnection>(host_, port_, database_, user_, password_);
    if (conn->Connect()) {
      return conn;
    }
    return nullptr;
  }

  auto conn = std::move(connections_.back());
  connections_.pop_back();
  return conn;
}

void MySQLConnectionPool::ReturnConnection(std::unique_ptr<MySQLConnection> conn) {
  std::lock_guard<std::mutex> lock(mu_);
  if (connections_.size() < pool_size_) {
    connections_.push_back(std::move(conn));
  }
}

size_t MySQLConnectionPool::GetAvailableCount() const {
  return connections_.size();
}

// MySQLMessageStore implementation
MySQLMessageStore::MySQLMessageStore(std::shared_ptr<MySQLConnectionPool> pool)
    : pool_(pool) {}

bool MySQLMessageStore::Initialize() {
  auto conn = pool_->GetConnection();
  if (!conn) {
    return false;
  }

  // Create messages table
  const char* create_messages_table = R"(
    CREATE TABLE IF NOT EXISTS messages (
      id BIGINT AUTO_INCREMENT PRIMARY KEY,
      message_id VARCHAR(255) NOT NULL UNIQUE,
      sender_id VARCHAR(255) NOT NULL,
      receiver_id VARCHAR(255),
      channel_id VARCHAR(255) NOT NULL,
      channel_type INT NOT NULL,
      msg_type INT NOT NULL,
      content TEXT,
      timestamp BIGINT NOT NULL,
      created_at BIGINT NOT NULL,
      reply_to VARCHAR(255),
      is_recalled TINYINT NOT NULL DEFAULT 0,
      sender_kind INT NOT NULL DEFAULT 0,
      metadata BLOB,
      INDEX idx_channel (channel_id, channel_type, timestamp),
      INDEX idx_receiver (receiver_id, timestamp),
      INDEX idx_timestamp (timestamp)
    ) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4
  )";

  if (!conn->Execute(create_messages_table)) {
    pool_->ReturnConnection(std::move(conn));
    return false;
  }

  // Existing-table upgrade: CREATE TABLE IF NOT EXISTS does not add columns
  // to a pre-existing table. The previous statement already carries
  // reply_to for fresh installs; legacy databases use this ALTER, and the
  // duplicate-column error (code 1060) is tolerated idempotently.
  if (!conn->Execute("ALTER TABLE messages ADD COLUMN reply_to VARCHAR(255)")) {
    Logger::Instance().Info("messages.reply_to column already present (or ALTER unsupported); keeping schema as-is");
  }

  // Recall tombstone (P0): the same idempotent column-top-up pattern as
  // reply_to.
  if (!conn->Execute(
          "ALTER TABLE messages ADD COLUMN is_recalled TINYINT NOT NULL DEFAULT 0")) {
    Logger::Instance().Info("messages.is_recalled column already present (or ALTER unsupported); keeping schema as-is");
  }

  // Sender kind (ActorKind convergence, 0 = player): the same idempotent
  // column-top-up pattern. Without this column the INSERT in StoreMessage
  // fails with Unknown column 'sender_kind' and messages are never persisted
  // (proven by CI run 37999931716: the --smoke-chat job that ran first in the
  // same job used a table created by this EnsureSchema that lacked the
  // column, while --smoke-search's init_db.sql was a no-op due to IF NOT
  // EXISTS).
  if (!conn->Execute(
          "ALTER TABLE messages ADD COLUMN sender_kind INT NOT NULL DEFAULT 0")) {
    Logger::Instance().Info("messages.sender_kind column already present (or ALTER unsupported); keeping schema as-is");
  }

  // Link metadata (P1 COORD_LINK = CoordMetadata serialized bytes). The BLOB
  // is nullable: empty metadata lands as NULL; databases without this column
  // treat metadata as empty.
  if (!conn->Execute("ALTER TABLE messages ADD COLUMN metadata BLOB")) {
    Logger::Instance().Info("messages.metadata column already present (or ALTER unsupported); keeping schema as-is");
  }

  // Create read_receipts table
  const char* create_read_receipts_table = R"(
    CREATE TABLE IF NOT EXISTS read_receipts (
      id BIGINT AUTO_INCREMENT PRIMARY KEY,
      message_id VARCHAR(255) NOT NULL,
      user_id VARCHAR(255) NOT NULL,
      read_at BIGINT NOT NULL,
      INDEX idx_message (message_id),
      INDEX idx_user (user_id),
      UNIQUE KEY unique_message_user (message_id, user_id)
    ) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4
  )";

  if (!conn->Execute(create_read_receipts_table)) {
    pool_->ReturnConnection(std::move(conn));
    return false;
  }

  // Create read_cursors table for tracking user's last read position
  const char* create_read_cursors_table = R"(
    CREATE TABLE IF NOT EXISTS read_cursors (
      id BIGINT AUTO_INCREMENT PRIMARY KEY,
      user_id VARCHAR(255) NOT NULL,
      channel_id VARCHAR(255) NOT NULL,
      channel_type INT NOT NULL,
      last_read_message_id VARCHAR(255),
      last_read_timestamp BIGINT NOT NULL,
      unread_count INT DEFAULT 0,
      UNIQUE KEY unique_user_channel (user_id, channel_id, channel_type),
      INDEX idx_user (user_id)
    ) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4
  )";

  bool result = conn->Execute(create_read_cursors_table);
  pool_->ReturnConnection(std::move(conn));
  return result;
}

bool MySQLMessageStore::StoreMessage(const StoredMessage& message) {
  auto conn = pool_->GetConnection();
  if (!conn) {
    Logger::Instance().Warn("MySQLMessageStore::StoreMessage: no pooled connection");
    return false;
  }

  // metadata (link metadata) goes through the HEX-encoded column: no
  // escaping is needed even when the byte plane carries NUL/quotes, and
  // empty metadata lands as NULL (not UNHEX('')).
  const std::string metadata_value = MetadataValueSql(message.metadata);
  std::string query = "INSERT INTO messages (message_id, sender_id, receiver_id, channel_id, "
                     "channel_type, msg_type, content, timestamp, created_at, reply_to, "
                     "is_recalled, sender_kind, metadata) VALUES ('" +
                     conn->Escape(message.message_id) + "', '" +
                     conn->Escape(message.sender_id) + "', '" +
                     conn->Escape(message.receiver_id) + "', '" +
                     conn->Escape(message.channel_id) + "', " +
                     std::to_string(message.channel_type) + ", " +
                     std::to_string(message.msg_type) + ", '" +
                     conn->Escape(message.content) + "', " +
                     std::to_string(message.timestamp) + ", " +
                     std::to_string(message.created_at) + ", '" +
                     conn->Escape(message.reply_to_message_id) + "', " +
                     (message.is_recalled ? "1" : "0") + ", " +
                     std::to_string(message.sender_kind) + ", " +
                     metadata_value + ")";

  bool result = conn->Execute(query);
  if (!result) {
    Logger::Instance().Warn("MySQLMessageStore::StoreMessage failed: " +
                            std::string(mysql_error(conn->GetMySQL())));
  }
  pool_->ReturnConnection(std::move(conn));
  return result;
}

std::vector<StoredMessage> MySQLMessageStore::GetHistory(const std::string& channel_id,
                                                           int channel_type,
                                                           int64_t before_timestamp,
                                                           int32_t limit) {
  auto conn = pool_->GetConnection();
  if (!conn) {
    return {};
  }

  std::string query = "SELECT message_id, sender_id, receiver_id, channel_id, "
                     "channel_type, msg_type, content, timestamp, reply_to, is_recalled, "
                     "sender_kind, HEX(metadata) FROM messages WHERE "
                     "channel_id = '" + conn->Escape(channel_id) + "' AND "
                     "channel_type = " + std::to_string(channel_type);

  if (before_timestamp > 0) {
    query += " AND timestamp < " + std::to_string(before_timestamp);
  }

  query += " ORDER BY timestamp DESC LIMIT " + std::to_string(limit);

  if (!conn->Query(query)) {
    pool_->ReturnConnection(std::move(conn));
    return {};
  }

  auto rows = conn->FetchResults();
  pool_->ReturnConnection(std::move(conn));

  std::vector<StoredMessage> messages;
  for (auto& row : rows) {
    StoredMessage msg;
    msg.message_id = row[0];
    msg.sender_id = row[1];
    msg.receiver_id = row[2];
    msg.channel_id = row[3];
    msg.channel_type = std::stoi(row[4]);
    msg.msg_type = std::stoi(row[5]);
    msg.content = row[6];
    msg.timestamp = std::stoll(row[7]);
    if (row.size() > 8) {
      msg.reply_to_message_id = row[8];
    }
    // A legacy database lacking the is_recalled column is treated as not
    // recalled (the same legacy-schema tolerance as reply_to).
    if (row.size() > 9) {
      msg.is_recalled = row[9] == "1" || row[9] == "true";
    }
    // A legacy database lacking the sender_kind column is treated as a
    // normal player (same legacy-schema tolerance as above).
    if (row.size() > 10) {
      msg.sender_kind = std::stoi(row[10]);
    }
    // A legacy database lacking the metadata column is treated as having no
    // metadata (same legacy-schema tolerance as above); when the column is
    // empty HEX() returns NULL (rendered here as the literal "NULL").
    if (row.size() > 11 && row[11] != "NULL") {
      std::ignore = HexDecode(row[11], &msg.metadata);  // non-HEX input is discarded, not interrupting the whole page
    }
    messages.push_back(std::move(msg));
  }

  // Reverse to get chronological order
  std::reverse(messages.begin(), messages.end());
  return messages;
}

bool MySQLMessageStore::MessageExists(const std::string& channel_id,
                                      const std::string& message_id) {
  auto conn = pool_->GetConnection();
  if (!conn) {
    return false;
  }

  std::string query = "SELECT 1 FROM messages WHERE channel_id = '" +
                      conn->Escape(channel_id) + "' AND message_id = '" +
                      conn->Escape(message_id) + "' LIMIT 1";

  if (!conn->Query(query)) {
    pool_->ReturnConnection(std::move(conn));
    return false;
  }

  auto rows = conn->FetchResults();
  pool_->ReturnConnection(std::move(conn));
  return !rows.empty();
}

// Recall tombstone (P0): set precisely by channel_id + message_id AND erase
// the body (message_id is unique across the table; the channel_id predicate
// is defensive, guarding against cross-session mislabeling). Setting the
// flag without erasing leaves the original text in history readbacks, and
// the recall degenerates into "never happened unless the client renders it".
// Idempotent: repeated recalls (repeated flag sets/clears) have no side
// effects.
bool MySQLMessageStore::MarkMessageRecalled(const std::string& channel_id,
                                            const std::string& message_id) {
  auto conn = pool_->GetConnection();
  if (!conn) {
    return false;
  }

  std::string query =
      "UPDATE messages SET is_recalled = 1, content = '' WHERE channel_id = '" +
      conn->Escape(channel_id) + "' AND message_id = '" +
      conn->Escape(message_id) + "'";

  bool result = conn->Execute(query);
  pool_->ReturnConnection(std::move(conn));
  return result;
}

uint64_t MySQLMessageStore::ExpireBefore(int64_t private_cutoff_ms, int64_t other_cutoff_ms) {
  auto conn = pool_->GetConnection();
  if (!conn) {
    return 0;
  }

  // One DELETE with both cutoffs: private chats (channel_type = 0) and the
  // other channels each get their own retention window. Epoch-ms values are
  // always positive, so a cutoff <= 0 clause naturally matches no rows (that
  // class is not cleaned).
  std::string query =
      "DELETE FROM messages WHERE (channel_type = 0 AND timestamp < " +
      std::to_string(private_cutoff_ms) + ") OR (channel_type != 0 AND timestamp < " +
      std::to_string(other_cutoff_ms) + ")";

  const uint64_t removed = conn->Execute(query) ? conn->AffectedRows() : 0;
  pool_->ReturnConnection(std::move(conn));
  return removed;
}

std::vector<StoredMessage> MySQLMessageStore::GetOfflineMessages(const std::string& user_id) {
  auto conn = pool_->GetConnection();
  if (!conn) {
    return {};
  }

  std::string query = "SELECT message_id, sender_id, receiver_id, channel_id, "
                     "channel_type, msg_type, content, timestamp FROM messages WHERE "
                     "receiver_id = '" + conn->Escape(user_id) + "' "
                     "ORDER BY timestamp ASC";

  if (!conn->Query(query)) {
    pool_->ReturnConnection(std::move(conn));
    return {};
  }

  auto rows = conn->FetchResults();
  pool_->ReturnConnection(std::move(conn));

  std::vector<StoredMessage> messages;
  for (auto& row : rows) {
    StoredMessage msg;
    msg.message_id = row[0];
    msg.sender_id = row[1];
    msg.receiver_id = row[2];
    msg.channel_id = row[3];
    msg.channel_type = std::stoi(row[4]);
    msg.msg_type = std::stoi(row[5]);
    msg.content = row[6];
    msg.timestamp = std::stoll(row[7]);
    messages.push_back(std::move(msg));
  }

  return messages;
}

bool MySQLMessageStore::ClearOfflineMessages(const std::string& user_id) {
  auto conn = pool_->GetConnection();
  if (!conn) {
    return false;
  }

  std::string query = "DELETE FROM messages WHERE receiver_id = '" + conn->Escape(user_id) + "'";
  bool result = conn->Execute(query);
  pool_->ReturnConnection(std::move(conn));
  return result;
}

bool MySQLMessageStore::StoreReadReceipt(const std::string& message_id,
                                        const std::string& user_id, int64_t read_at) {
  auto conn = pool_->GetConnection();
  if (!conn) {
    return false;
  }

  std::string query = "INSERT INTO read_receipts (message_id, user_id, read_at) VALUES ('" +
                     conn->Escape(message_id) + "', '" +
                     conn->Escape(user_id) + "', " +
                     std::to_string(read_at) + ") "
                     "ON DUPLICATE KEY UPDATE read_at = " + std::to_string(read_at);

  bool result = conn->Execute(query);
  pool_->ReturnConnection(std::move(conn));
  return result;
}

std::vector<ReadReceiptData> MySQLMessageStore::GetReadReceipts(const std::string& message_id) {
  auto conn = pool_->GetConnection();
  if (!conn) {
    return {};
  }

  std::string query = "SELECT message_id, user_id, read_at FROM read_receipts WHERE "
                     "message_id = '" + conn->Escape(message_id) + "'";

  if (!conn->Query(query)) {
    pool_->ReturnConnection(std::move(conn));
    return {};
  }

  auto rows = conn->FetchResults();
  pool_->ReturnConnection(std::move(conn));

  std::vector<ReadReceiptData> receipts;
  for (auto& row : rows) {
    ReadReceiptData receipt;
    receipt.message_id = row[0];
    receipt.user_id = row[1];
    receipt.read_at = std::stoll(row[2]);
    receipts.push_back(std::move(receipt));
  }

  return receipts;
}

bool MySQLMessageStore::MarkAsRead(const std::string& user_id, const std::string& channel_id,
                                  int channel_type, const std::string& message_id, int64_t read_at) {
  auto conn = pool_->GetConnection();
  if (!conn) {
    return false;
  }

  std::string query = "INSERT INTO read_cursors (user_id, channel_id, channel_type, "
                     "last_read_message_id, last_read_timestamp) VALUES ('" +
                     conn->Escape(user_id) + "', '" +
                     conn->Escape(channel_id) + "', " +
                     std::to_string(channel_type) + ", '" +
                     conn->Escape(message_id) + "', " +
                     std::to_string(read_at) + ") "
                     "ON DUPLICATE KEY UPDATE "
                     "last_read_message_id = '" + conn->Escape(message_id) + "', "
                     "last_read_timestamp = " + std::to_string(read_at);

  bool result = conn->Execute(query);
  pool_->ReturnConnection(std::move(conn));
  return result;
}

int32_t MySQLMessageStore::GetUnreadCount(const std::string& user_id) {
  auto conn = pool_->GetConnection();
  if (!conn) {
    return 0;
  }

  std::string query = "SELECT SUM(unread_count) FROM read_cursors WHERE user_id = '" +
                     conn->Escape(user_id) + "'";

  if (!conn->Query(query)) {
    pool_->ReturnConnection(std::move(conn));
    return 0;
  }

  auto rows = conn->FetchResults();
  pool_->ReturnConnection(std::move(conn));

  if (rows.empty() || rows[0].empty() || rows[0][0] == "NULL") {
    return 0;
  }

  return static_cast<int32_t>(std::stoll(rows[0][0]));
}

std::vector<std::pair<std::string, int32_t>> MySQLMessageStore::GetAllUnread(const std::string& user_id) {
  auto conn = pool_->GetConnection();
  if (!conn) {
    return {};
  }

  std::string query = "SELECT channel_id, unread_count FROM read_cursors WHERE user_id = '" +
                     conn->Escape(user_id) + "'";

  if (!conn->Query(query)) {
    pool_->ReturnConnection(std::move(conn));
    return {};
  }

  auto rows = conn->FetchResults();
  pool_->ReturnConnection(std::move(conn));

  std::vector<std::pair<std::string, int32_t>> result;
  for (auto& row : rows) {
    result.emplace_back(row[0], static_cast<int32_t>(std::stoll(row[1])));
  }

  return result;
}

} // namespace chat
} // namespace chirp
