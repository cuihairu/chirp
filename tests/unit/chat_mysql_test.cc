// Unit tests for the MySQL-backed chat storage stack: MySQLConnection /
// MySQLConnectionPool / MySQLMessageStore (fake MySQL C API), the hybrid
// Redis+MySQL store, the migration worker, the delivery tracker and the
// paginated history retriever (fake Redis + fake MySQL).

#include <gtest/gtest.h>

#include <memory>

#include <asio.hpp>

#include "delivery_ack_manager.h"
#include "fake_mysql.h"
#include "fake_servers.h"
#include "history_retention_sweeper.h"
#include "hybrid_message_store.h"
#include "in_memory_redis.h"
#include "message_delivery_tracker.h"
#include "message_migration_worker.h"
#include "message_store_config.h"
#include "mysql_message_store.h"
#include "paginated_history_retriever.h"

namespace {

using chirp::chat::HybridMessageStore;
using chirp::chat::MessageData;
using chirp::chat::MessageDeliveryTracker;
using chirp::chat::MessageStore;
using chirp::chat::ReadReceiptData;
using chirp::chat::MessageMigrationWorker;
using chirp::chat::MessageStoreConfig;
using chirp::chat::MySQLConnection;
using chirp::chat::MySQLConnectionPool;
using chirp::chat::MySQLMessageStore;
using chirp::chat::StoredMessage;
using chirp::chat::PaginatedHistoryRetriever;
namespace fake_mysql = chirp_test::fake_mysql;

MessageData MakeMessage(const std::string& id,
                        const std::string& channel = "ch1",
                        int64_t ts = 1000,
                        const std::string& receiver = "") {
  MessageData msg;
  msg.message_id = id;
  msg.sender_id = "sender";
  msg.receiver_id = receiver;
  msg.channel_id = channel;
  msg.channel_type = 0;
  msg.msg_type = 0;
  msg.content = "hello " + id;
  msg.timestamp = ts;
  msg.created_at = ts;
  return msg;
}

StoredMessage ToMySql(const MessageData& msg) {
  StoredMessage out;
  out.message_id = msg.message_id;
  out.sender_id = msg.sender_id;
  out.receiver_id = msg.receiver_id;
  out.channel_id = msg.channel_id;
  out.channel_type = msg.channel_type;
  out.msg_type = msg.msg_type;
  out.content = msg.content;
  out.timestamp = msg.timestamp;
  out.created_at = msg.created_at;
  out.sender_kind = msg.sender_kind;
  return out;
}

// Minimal MessageStore implementation: does not override ExpireBefore — falls
// through to the base default (returns 0 rows when the backend is unimplemented,
// and callers treat that as best-effort).
class NoExpireStore : public MessageStore {
 public:
  bool Initialize() override { return true; }
  bool StoreMessage(const StoredMessage&) override { return true; }
  std::vector<StoredMessage> GetHistory(const std::string&, int, int64_t, int32_t) override {
    return {};
  }
  bool MessageExists(const std::string&, const std::string&) override { return false; }
  bool MarkMessageRecalled(const std::string&, const std::string&) override { return true; }
  std::vector<StoredMessage> GetOfflineMessages(const std::string&) override { return {}; }
  bool ClearOfflineMessages(const std::string&) override { return true; }
  bool StoreReadReceipt(const std::string&, const std::string&, int64_t) override { return true; }
  std::vector<ReadReceiptData> GetReadReceipts(const std::string&) override { return {}; }
  bool MarkAsRead(const std::string&, const std::string&, int, const std::string&, int64_t) override {
    return true;
  }
  int32_t GetUnreadCount(const std::string&) override { return 0; }
  std::vector<std::pair<std::string, int32_t>> GetAllUnread(const std::string&) override {
    return {};
  }
};

TEST(NoExpireStoreTest, BaseExpireBeforeDefaultReturnsZeroRows) {
  NoExpireStore store;
  EXPECT_EQ(store.ExpireBefore(5000, 2000), 0u);
  EXPECT_EQ(store.ExpireBefore(0, 0), 0u);
}

// ---------------------------------------------------------------------------
// MySQLConnection / pool / store
// ---------------------------------------------------------------------------

class MySqlStoreTest : public ::testing::Test {
 protected:
  void SetUp() override { fake_mysql::Reset(); }
};

TEST_F(MySqlStoreTest, ConnectionLifecycle) {
  MySQLConnection conn("h", 3306, "db", "u", "p");
  EXPECT_TRUE(conn.Connect());
  EXPECT_TRUE(conn.IsConnected());
  EXPECT_TRUE(conn.Connect());  // idempotent when already connected
  conn.Disconnect();
  EXPECT_FALSE(conn.IsConnected());
}

TEST_F(MySqlStoreTest, ConnectionConnectFails) {
  fake_mysql::SetConnectShouldFail(true);
  MySQLConnection conn("h", 3306, "db", "u", "p");
  EXPECT_FALSE(conn.Connect());
}

TEST_F(MySqlStoreTest, QueryAndExecuteGuards) {
  MySQLConnection conn("h", 3306, "db", "u", "p");
  // Query/Execute before connecting fail.
  EXPECT_FALSE(conn.Query("SELECT 1"));
  EXPECT_FALSE(conn.Execute("SELECT 1"));

  ASSERT_TRUE(conn.Connect());
  fake_mysql::PushRows({{"1", "a"}});
  EXPECT_TRUE(conn.Query("SELECT 1"));
  auto rows = conn.FetchResults();
  ASSERT_EQ(rows.size(), 1u);
  EXPECT_EQ(rows[0][0], "1");
  EXPECT_EQ(rows[0][1], "a");

  // A second query frees the previous result.
  fake_mysql::PushRows({});
  EXPECT_TRUE(conn.Query("SELECT 2"));
  EXPECT_TRUE(conn.FetchResults().empty());

  EXPECT_TRUE(conn.Execute("UPDATE t SET x = 1"));
  fake_mysql::PushQueryError("bad");
  EXPECT_FALSE(conn.Query("SELECT 3"));
  fake_mysql::PushQueryError("bad");
  EXPECT_FALSE(conn.Execute("UPDATE t SET x = 2"));

  EXPECT_EQ(conn.LastInsertId(), 0u);
  EXPECT_EQ(conn.AffectedRows(), 0u);
  EXPECT_EQ(conn.Escape("a'b"), "a\\'b");
}

TEST_F(MySqlStoreTest, FetchResultsTranslatesNullCells) {
  MySQLConnection conn("h", 3306, "db", "u", "p");
  ASSERT_TRUE(conn.Connect());
  fake_mysql::PushRows({{std::nullopt, "x"}});
  ASSERT_TRUE(conn.Query("SELECT"));
  auto rows = conn.FetchResults();
  ASSERT_EQ(rows.size(), 1u);
  EXPECT_EQ(rows[0][0], "NULL");
}

TEST_F(MySqlStoreTest, PoolGrowsOnDemandAndReusesConnections) {
  MySQLConnectionPool pool(2, "h", 3306, "db", "u", "p");
  EXPECT_EQ(pool.GetPoolSize(), 2u);

  auto a = pool.GetConnection();
  ASSERT_TRUE(a != nullptr);
  auto b = pool.GetConnection();
  ASSERT_TRUE(b != nullptr);

  // Returning under the cap keeps them available for reuse.
  pool.ReturnConnection(std::move(a));
  EXPECT_EQ(pool.GetAvailableCount(), 1u);
  auto c = pool.GetConnection();
  ASSERT_TRUE(c != nullptr);
  EXPECT_EQ(pool.GetAvailableCount(), 0u);
}

TEST_F(MySqlStoreTest, DrainedPoolCreatesConnectionOnDemand) {
  MySQLConnectionPool pool(1, "h", 3306, "db", "u", "p");
  auto first = pool.GetConnection();  // pops the pre-created connection
  ASSERT_TRUE(first != nullptr);
  EXPECT_EQ(pool.GetAvailableCount(), 0u);

  // The pool is empty now: the next checkout creates a fresh connection.
  auto second = pool.GetConnection();
  ASSERT_TRUE(second != nullptr);
  EXPECT_TRUE(second->IsConnected());
  EXPECT_EQ(fake_mysql::LiveHandles(), 2);
}

TEST_F(MySqlStoreTest, PoolWithFailingConnectionsReturnsNull) {
  fake_mysql::SetConnectShouldFail(true);
  MySQLConnectionPool pool(1, "h", 3306, "db", "u", "p");
  EXPECT_EQ(pool.GetAvailableCount(), 0u);
  EXPECT_EQ(pool.GetConnection(), nullptr);
}

TEST_F(MySqlStoreTest, InitFailureMakesConnectFail) {
  // mysql_init returning nullptr leaves no handle for Connect to use.
  fake_mysql::SetInitShouldFail(true);
  MySQLConnection conn("h", 3306, "db", "u", "p");
  EXPECT_FALSE(conn.Connect());
  EXPECT_FALSE(conn.IsConnected());
}

TEST_F(MySqlStoreTest, FetchResultsWithoutQueryIsEmpty) {
  MySQLConnection conn("h", 3306, "db", "u", "p");
  ASSERT_TRUE(conn.Connect());
  // No Query ran, so there is no result set to fetch.
  EXPECT_TRUE(conn.FetchResults().empty());
}

TEST_F(MySqlStoreTest, DeadPoolMakesStoreReadsReturnEmpty) {
  fake_mysql::SetConnectShouldFail(true);
  auto pool = std::make_shared<MySQLConnectionPool>(1, "h", 3306, "db", "u", "p");
  MySQLMessageStore store(pool);
  // Both readers fail closed when the pool cannot produce a connection.
  EXPECT_TRUE(store.GetHistory("ch", 0, 1000, 10).empty());
  EXPECT_TRUE(store.GetOfflineMessages("u9").empty());
}

TEST_F(MySqlStoreTest, InitializeFailsWhenReceiptTableCreateFails) {
  auto pool = std::make_shared<MySQLConnectionPool>(1, "h", 3306, "db", "u", "p");
  MySQLMessageStore store(pool);
  // The first two CREATE TABLE statements still succeed; only the
  // read_receipts one fails.
  fake_mysql::FailQueriesMatching(
      std::string("\n    CREATE TABLE IF NOT EXISTS read_receipts"));
  EXPECT_FALSE(store.Initialize());
}

TEST_F(MySqlStoreTest, StoreInitializeAndFailures) {
  auto pool = std::make_shared<MySQLConnectionPool>(1, "h", 3306, "db", "u", "p");
  MySQLMessageStore store(pool);
  EXPECT_TRUE(store.Initialize());  // three CREATE TABLE statements

  fake_mysql::PushQueryError("dd1");
  EXPECT_FALSE(store.Initialize());
  fake_mysql::PushQueryError("dd2");
  fake_mysql::PushQueryError("dd3");
  EXPECT_FALSE(store.Initialize());

  fake_mysql::SetConnectShouldFail(true);
  EXPECT_FALSE(store.Initialize());
}

TEST_F(MySqlStoreTest, StoreMessageRoundTrip) {
  auto pool = std::make_shared<MySQLConnectionPool>(1, "h", 3306, "db", "u", "p");
  MySQLMessageStore store(pool);

  StoredMessage msg;
  msg.message_id = "m1";
  msg.sender_id = "s";
  msg.receiver_id = "r";
  msg.channel_id = "ch";
  msg.channel_type = 0;
  msg.msg_type = 1;
  msg.content = "it's \"quoted\"";
  msg.timestamp = 1000;
  msg.created_at = 1000;
  EXPECT_TRUE(store.StoreMessage(msg));

  auto queries = fake_mysql::TakeQueries();
  ASSERT_FALSE(queries.empty());
  EXPECT_NE(queries.back().find("INSERT INTO messages"), std::string::npos);
  EXPECT_NE(queries.back().find("it\\'s \\\"quoted\\\""), std::string::npos);

  fake_mysql::SetConnectShouldFail(true);
  MySQLMessageStore dead_store(std::make_shared<MySQLConnectionPool>(1, "h", 3306, "db", "u", "p"));
  EXPECT_FALSE(dead_store.StoreMessage(msg));
}

TEST_F(MySqlStoreTest, HistoryQueriesAndParsing) {
  auto pool = std::make_shared<MySQLConnectionPool>(1, "h", 3306, "db", "u", "p");
  MySQLMessageStore store(pool);

  fake_mysql::PushRows({{"m2", "s", "r", "ch", "0", "1", "c2", "2000"},
                        {"m1", "s", "r", "ch", "0", "1", "c1", "1000"}});
  auto history = store.GetHistory("ch", 0, 0, 10);
  ASSERT_EQ(history.size(), 2u);
  // Reversed into chronological order.
  EXPECT_EQ(history[0].message_id, "m1");
  EXPECT_EQ(history[1].message_id, "m2");
  EXPECT_EQ(history[0].timestamp, 1000);

  fake_mysql::PushRows({{"m1", "s", "r", "ch", "0", "1", "c1", "1000"}});
  auto offline = store.GetOfflineMessages("r");
  ASSERT_EQ(offline.size(), 1u);
  EXPECT_EQ(offline[0].message_id, "m1");

  fake_mysql::PushQueryError("x");
  EXPECT_TRUE(store.GetHistory("ch", 0, 0, 10).empty());
  fake_mysql::PushQueryError("x");
  EXPECT_TRUE(store.GetOfflineMessages("r").empty());
  fake_mysql::SetConnectShouldFail(true);
  EXPECT_TRUE(store.GetHistory("ch", 0, 0, 10).empty());
  EXPECT_TRUE(store.GetOfflineMessages("r").empty());
}

TEST_F(MySqlStoreTest, StoreMessageWritesMetadataAsHexColumn) {
  auto pool = std::make_shared<MySQLConnectionPool>(1, "h", 3306, "db", "u", "p");
  MySQLMessageStore store(pool);

  StoredMessage msg;
  msg.message_id = "m1";
  msg.sender_id = "s";
  msg.channel_id = "ch";
  msg.channel_type = 0;
  msg.msg_type = 15;  // COORD_LINK
  msg.timestamp = 1000;
  msg.created_at = 1000;
  // Metadata containing NUL and high bytes: written via HEX (FetchResults
  // truncates at NUL, so a raw bytes column would be lossy on read-back; a
  // HEX column is pure ASCII and round-trips losslessly).
  msg.metadata = std::string("\x0A" "\x03" "m-1" "\x10" "\x05" "\x00" "\xC3", 9);
  EXPECT_TRUE(store.StoreMessage(msg));

  auto queries = fake_mysql::TakeQueries();
  ASSERT_FALSE(queries.empty());
  EXPECT_NE(queries.back().find("INSERT INTO messages"), std::string::npos);
  EXPECT_NE(queries.back().find(", metadata)"), std::string::npos);
  EXPECT_NE(queries.back().find("UNHEX('0A036D2D31100500C3')"), std::string::npos);

  // Empty metadata is written as NULL (no UNHEX('') is produced).
  msg.metadata.clear();
  EXPECT_TRUE(store.StoreMessage(msg));
  queries = fake_mysql::TakeQueries();
  EXPECT_NE(queries.back().find("NULL)"), std::string::npos);
  EXPECT_EQ(queries.back().find("UNHEX"), std::string::npos);
}

TEST_F(MySqlStoreTest, HistoryParsesMetadataHexColumnAndToleratesLegacyRows) {
  auto pool = std::make_shared<MySQLConnectionPool>(1, "h", 3306, "db", "u", "p");
  MySQLMessageStore store(pool);

  // New schema: column 12 is HEX(metadata) — "0A036D2D31" decodes back to "\x0A\x03m-1".
  fake_mysql::PushRows({{"m1", "s", "r", "ch", "0", "15", "c1", "1000", "", "0", "0",
                         "0A036D2D31"}});
  auto history = store.GetHistory("ch", 0, 0, 10);
  ASSERT_EQ(history.size(), 1u);
  EXPECT_EQ(history[0].metadata, std::string("\x0A" "\x03" "m-1", 5));

  // NULL cell (empty metadata) → empty string.
  fake_mysql::PushRows({{"m2", "s", "r", "ch", "0", "15", "c2", "2000", "", "0", "0",
                         std::nullopt}});
  auto null_rows = store.GetHistory("ch", 0, 0, 10);
  ASSERT_EQ(null_rows.size(), 1u);
  EXPECT_TRUE(null_rows[0].metadata.empty());

  // Legacy DB missing the column (11-column row) → tolerated as empty string.
  fake_mysql::PushRows({{"m3", "s", "r", "ch", "0", "15", "c3", "3000", "", "0", "0"}});
  auto legacy_rows = store.GetHistory("ch", 0, 0, 10);
  ASSERT_EQ(legacy_rows.size(), 1u);
  EXPECT_TRUE(legacy_rows[0].metadata.empty());
}

TEST_F(MySqlStoreTest, HistoryToleratesMalformedMetadataHex) {
  auto pool = std::make_shared<MySQLConnectionPool>(1, "h", 3306, "db", "u", "p");
  MySQLMessageStore store(pool);

  // Lowercase HEX is equivalent to uppercase: the same byte string, neither rejected nor lossy.
  fake_mysql::PushRows({{"m1", "s", "r", "ch", "0", "15", "c1", "1000", "", "0", "0",
                         "0a036d2d31"}});
  auto lowercase = store.GetHistory("ch", 0, 0, 10);
  ASSERT_EQ(lowercase.size(), 1u);
  EXPECT_EQ(lowercase[0].metadata, std::string("\x0A" "\x03" "m-1", 5));

  // Odd length cannot be paired: that cell is discarded, metadata is left empty, and the row is still accepted.
  fake_mysql::PushRows({{"m2", "s", "r", "ch", "0", "15", "c2", "2000", "", "0", "0", "ABC"}});
  auto odd = store.GetHistory("ch", 0, 0, 10);
  ASSERT_EQ(odd.size(), 1u);
  EXPECT_TRUE(odd[0].metadata.empty());

  // Non-HEX characters are discarded the same way, without breaking the whole page: valid rows on the same page still decode back.
  fake_mysql::PushRows({{"m3", "s", "r", "ch", "0", "15", "c3", "3000", "", "0", "0", "ZZ"},
                        {"m4", "s", "r", "ch", "0", "15", "c4", "4000", "", "0", "0",
                         "0A036D2D32"}});
  auto mixed = store.GetHistory("ch", 0, 0, 10);
  ASSERT_EQ(mixed.size(), 2u);
  // GetHistory returns rows in ascending timestamp order (reversed internally), so m4 comes first.
  EXPECT_EQ(mixed[0].metadata, std::string("\x0A" "\x03" "m-2", 5));
  EXPECT_TRUE(mixed[1].metadata.empty());
}

TEST_F(MySqlStoreTest, StoreMessageWritesReplyColumn) {
  auto pool = std::make_shared<MySQLConnectionPool>(1, "h", 3306, "db", "u", "p");
  MySQLMessageStore store(pool);

  StoredMessage msg;
  msg.message_id = "m1";
  msg.sender_id = "s";
  msg.channel_id = "ch";
  msg.msg_type = 0;
  msg.channel_type = 0;
  msg.timestamp = 1000;
  msg.created_at = 1000;
  msg.reply_to_message_id = "m0";  // message reference (P1)
  EXPECT_TRUE(store.StoreMessage(msg));

  auto queries = fake_mysql::TakeQueries();
  ASSERT_FALSE(queries.empty());
  EXPECT_NE(queries.back().find("INSERT INTO messages"), std::string::npos);
  EXPECT_NE(queries.back().find("reply_to"), std::string::npos);
  EXPECT_NE(queries.back().find("'m0'"), std::string::npos);
}

TEST_F(MySqlStoreTest, HistoryParsesReplyColumnAndToleratesLegacyRows) {
  auto pool = std::make_shared<MySQLConnectionPool>(1, "h", 3306, "db", "u", "p");
  MySQLMessageStore store(pool);

  // New schema: column 9 is reply_to.
  fake_mysql::PushRows({{"m1", "s", "r", "ch", "0", "1", "c1", "1000", "m0"}});
  auto history = store.GetHistory("ch", 0, 0, 10);
  ASSERT_EQ(history.size(), 1u);
  EXPECT_EQ(history[0].reply_to_message_id, "m0");

  // Legacy schema rows (reply_to column not backfilled) are treated as an empty reference.
  fake_mysql::PushRows({{"m2", "s", "r", "ch", "0", "1", "c2", "2000"}});
  auto legacy = store.GetHistory("ch", 0, 0, 10);
  ASSERT_EQ(legacy.size(), 1u);
  EXPECT_EQ(legacy[0].reply_to_message_id, "");
}

TEST_F(MySqlStoreTest, StoreMessageWritesRecalledColumn) {
  auto pool = std::make_shared<MySQLConnectionPool>(1, "h", 3306, "db", "u", "p");
  MySQLMessageStore store(pool);

  StoredMessage recalled = ToMySql(MakeMessage("m1"));
  recalled.is_recalled = true;
  EXPECT_TRUE(store.StoreMessage(recalled));
  auto queries = fake_mysql::TakeQueries();
  ASSERT_FALSE(queries.empty());
  EXPECT_NE(queries.back().find("INSERT INTO messages"), std::string::npos);
  EXPECT_NE(queries.back().find("is_recalled"), std::string::npos);
  // The last three columns = is_recalled, sender_kind, metadata (after the
  // coord-link batch, INSERT always carries 12 columns; this case has no
  // metadata, so the last column is NULL).
  EXPECT_NE(queries.back().find(", 1, 0, NULL)"), std::string::npos);

  // When unset, it is stored as 0 (default: not recalled, default player).
  EXPECT_TRUE(store.StoreMessage(ToMySql(MakeMessage("m2"))));
  queries = fake_mysql::TakeQueries();
  ASSERT_FALSE(queries.empty());
  EXPECT_NE(queries.back().find(", 0, 0, NULL)"), std::string::npos);
}

TEST_F(MySqlStoreTest, StoreMessageWritesSenderKindColumn) {
  auto pool = std::make_shared<MySQLConnectionPool>(1, "h", 3306, "db", "u", "p");
  MySQLMessageStore store(pool);

  // ActorKind convergence: injected NPC messages are archived with sender_kind=2.
  StoredMessage npc = ToMySql(MakeMessage("m1"));
  npc.sender_kind = 2;
  EXPECT_TRUE(store.StoreMessage(npc));
  auto queries = fake_mysql::TakeQueries();
  ASSERT_FALSE(queries.empty());
  EXPECT_NE(queries.back().find("INSERT INTO messages"), std::string::npos);
  EXPECT_NE(queries.back().find("sender_kind"), std::string::npos);
  // After metadata became the last column, sender_kind is no longer the last one: empty metadata is written as NULL.
  EXPECT_NE(queries.back().find(", 0, 2, NULL)"), std::string::npos);
}

TEST_F(MySqlStoreTest, HistoryParsesSenderKindColumnAndToleratesLegacyRows) {
  auto pool = std::make_shared<MySQLConnectionPool>(1, "h", 3306, "db", "u", "p");
  MySQLMessageStore store(pool);

  // New schema: column 11 is sender_kind.
  fake_mysql::PushRows({{"m1", "s", "r", "ch", "0", "1", "c1", "1000", "", "0", "2"}});
  auto history = store.GetHistory("ch", 0, 0, 10);
  ASSERT_EQ(history.size(), 1u);
  EXPECT_EQ(history[0].sender_kind, 2);

  // Legacy schema rows (sender_kind column not backfilled) are treated as an ordinary player.
  fake_mysql::PushRows({{"m2", "s", "r", "ch", "0", "1", "c2", "2000"}});
  auto legacy = store.GetHistory("ch", 0, 0, 10);
  ASSERT_EQ(legacy.size(), 1u);
  EXPECT_EQ(legacy[0].sender_kind, 0);
}

TEST_F(MySqlStoreTest, HistoryParsesRecalledColumnAndToleratesLegacyRows) {
  auto pool = std::make_shared<MySQLConnectionPool>(1, "h", 3306, "db", "u", "p");
  MySQLMessageStore store(pool);

  // New schema: column 10 is is_recalled; both "1"/"true" read back as recalled.
  fake_mysql::PushRows({{"m1", "s", "r", "ch", "0", "1", "c1", "1000", "", "1"}});
  auto history = store.GetHistory("ch", 0, 0, 10);
  ASSERT_EQ(history.size(), 1u);
  EXPECT_TRUE(history[0].is_recalled);

  fake_mysql::PushRows({{"m2", "s", "r", "ch", "0", "1", "c2", "2000", "", "0"}});
  auto fresh = store.GetHistory("ch", 0, 0, 10);
  ASSERT_EQ(fresh.size(), 1u);
  EXPECT_FALSE(fresh[0].is_recalled);

  // The "true" literal is equivalent to "1" and likewise reads back as recalled.
  fake_mysql::PushRows({{"m4", "s", "r", "ch", "0", "1", "c4", "4000", "", "true"}});
  auto textual = store.GetHistory("ch", 0, 0, 10);
  ASSERT_EQ(textual.size(), 1u);
  EXPECT_TRUE(textual[0].is_recalled);

  // Legacy schema rows (is_recalled column not backfilled) are treated as not recalled.
  fake_mysql::PushRows({{"m3", "s", "r", "ch", "0", "1", "c3", "3000"}});
  auto legacy = store.GetHistory("ch", 0, 0, 10);
  ASSERT_EQ(legacy.size(), 1u);
  EXPECT_FALSE(legacy[0].is_recalled);
}

TEST_F(MySqlStoreTest, MarkMessageRecalledWritesScopedUpdate) {
  auto pool = std::make_shared<MySQLConnectionPool>(1, "h", 3306, "db", "u", "p");
  MySQLMessageStore store(pool);

  EXPECT_TRUE(store.MarkMessageRecalled("ch1", "m1"));
  auto queries = fake_mysql::TakeQueries();
  ASSERT_FALSE(queries.empty());
  EXPECT_NE(queries.back().find("UPDATE messages SET is_recalled = 1"),
            std::string::npos);
  // The tombstone must wipe the body as well: setting only the flag would leave the original text in history read-back.
  EXPECT_NE(queries.back().find("content = ''"), std::string::npos);
  // The two-condition predicate pins the row: channel_id is defensive (message_id is unique across the table) and prevents marking the wrong conversation.
  EXPECT_NE(queries.back().find("channel_id = 'ch1'"), std::string::npos);
  EXPECT_NE(queries.back().find("message_id = 'm1'"), std::string::npos);

  fake_mysql::PushQueryError("update failed");
  EXPECT_FALSE(store.MarkMessageRecalled("ch1", "m1"));

  // With a ready connection in the pool, GetConnection reuses it and
  // SetConnectShouldFail cannot block that; a fresh pool makes both pool
  // construction and on-demand connect fail, so it returns false as unavailable.
  fake_mysql::SetConnectShouldFail(true);
  MySQLMessageStore dead_store(std::make_shared<MySQLConnectionPool>(1, "h", 3306, "db", "u", "p"));
  EXPECT_FALSE(dead_store.MarkMessageRecalled("ch1", "m1"));
}

TEST_F(MySqlStoreTest, InitializeToleratesAlterFailure) {
  auto pool = std::make_shared<MySQLConnectionPool>(1, "h", 3306, "db", "u", "p");
  MySQLMessageStore store(pool);
  // Idempotent column backfill for old DBs: an ALTER failure (most often the
  // column already exists) is only logged, not treated as an init failure —
  // all three CREATE TABLE statements still succeed.
  fake_mysql::FailQueriesMatching("ALTER TABLE messages");
  EXPECT_TRUE(store.Initialize());
}

TEST_F(MySqlStoreTest, MessageExistsChecksChannelAndMessage) {
  auto pool = std::make_shared<MySQLConnectionPool>(1, "h", 3306, "db", "u", "p");
  MySQLMessageStore store(pool);

  fake_mysql::PushRows({{"1"}});
  EXPECT_TRUE(store.MessageExists("ch1", "m1"));
  auto queries = fake_mysql::TakeQueries();
  ASSERT_FALSE(queries.empty());
  EXPECT_NE(queries.back().find("SELECT 1 FROM messages"), std::string::npos);
  EXPECT_NE(queries.back().find("channel_id = 'ch1'"), std::string::npos);
  EXPECT_NE(queries.back().find("message_id = 'm1'"), std::string::npos);

  fake_mysql::PushRows({});
  EXPECT_FALSE(store.MessageExists("ch1", "m1"));

  fake_mysql::PushQueryError("select failed");
  EXPECT_FALSE(store.MessageExists("ch1", "m1"));

  // With a ready connection in the pool, GetConnection reuses it without
  // calling Connect, so SetConnectShouldFail has no effect on the old pool;
  // a fresh pool makes both pool construction and on-demand connect fail,
  // GetConnection returns null, and MessageExists returns false as unavailable.
  fake_mysql::SetConnectShouldFail(true);
  MySQLMessageStore dead_store(std::make_shared<MySQLConnectionPool>(1, "h", 3306, "db", "u", "p"));
  EXPECT_FALSE(dead_store.MessageExists("ch1", "m1"));
}

TEST_F(MySqlStoreTest, ReceiptsUnreadAndMutations) {
  auto pool = std::make_shared<MySQLConnectionPool>(1, "h", 3306, "db", "u", "p");
  MySQLMessageStore store(pool);

  EXPECT_TRUE(store.StoreMessage(ToMySql(MakeMessage("m1"))));
  fake_mysql::PushQueryError("x");
  EXPECT_FALSE(store.StoreMessage(ToMySql(MakeMessage("m2"))));

  EXPECT_TRUE(store.ClearOfflineMessages("r"));
  fake_mysql::PushQueryError("x");
  EXPECT_FALSE(store.ClearOfflineMessages("r"));

  EXPECT_TRUE(store.StoreReadReceipt("m1", "u1", 5));
  fake_mysql::PushQueryError("x");
  EXPECT_FALSE(store.StoreReadReceipt("m1", "u1", 5));

  fake_mysql::PushRows({{"m1", "u1", "5"}});
  auto receipts = store.GetReadReceipts("m1");
  ASSERT_EQ(receipts.size(), 1u);
  EXPECT_EQ(receipts[0].user_id, "u1");
  fake_mysql::PushQueryError("x");
  EXPECT_TRUE(store.GetReadReceipts("m1").empty());

  EXPECT_TRUE(store.MarkAsRead("u1", "ch", 0, "m1", 5));
  fake_mysql::PushQueryError("x");
  EXPECT_FALSE(store.MarkAsRead("u1", "ch", 0, "m1", 5));

  fake_mysql::PushRows({{"7"}});
  EXPECT_EQ(store.GetUnreadCount("u1"), 7);
  fake_mysql::PushRows({{std::nullopt}});
  EXPECT_EQ(store.GetUnreadCount("u1"), 0);  // SUM() of nothing
  fake_mysql::PushRows({});
  EXPECT_EQ(store.GetUnreadCount("u1"), 0);
  fake_mysql::PushQueryError("x");
  EXPECT_EQ(store.GetUnreadCount("u1"), 0);

  fake_mysql::PushRows({{"ch1", "3"}, {"ch2", "4"}});
  auto unread = store.GetAllUnread("u1");
  ASSERT_EQ(unread.size(), 2u);
  EXPECT_EQ(unread[0].first, "ch1");
  fake_mysql::PushQueryError("x");
  EXPECT_TRUE(store.GetAllUnread("u1").empty());

  fake_mysql::SetConnectShouldFail(true);
  MySQLMessageStore dead_store(std::make_shared<MySQLConnectionPool>(1, "h", 3306, "db", "u", "p"));
  EXPECT_FALSE(dead_store.ClearOfflineMessages("r"));
  EXPECT_FALSE(dead_store.StoreReadReceipt("m", "u", 1));
  EXPECT_TRUE(dead_store.GetReadReceipts("m").empty());
  EXPECT_FALSE(dead_store.MarkAsRead("u", "c", 0, "m", 1));
  EXPECT_EQ(dead_store.GetUnreadCount("u"), 0);
  EXPECT_TRUE(dead_store.GetAllUnread("u").empty());
}

// ---------------------------------------------------------------------------
// HybridMessageStore (fake Redis for the hot path, fake MySQL for cold)
// ---------------------------------------------------------------------------

class HybridStoreTest : public ::testing::Test {
 protected:
  void SetUp() override {
    fake_mysql::Reset();
    redis_ = std::make_unique<chirp_test::InMemoryRedis>();
    fake_ = std::make_unique<chirp_test::FakeRedisServer>(
        [this](const std::vector<std::string>& args) { return redis_->Handle(args); });

    MessageStoreConfig cfg;
    cfg.redis_port = fake_->port();
    cfg.mysql_pool_size = 1;
    store_ = std::make_unique<HybridMessageStore>(io_, cfg);
  }

  void TearDown() override {
    store_.reset();
    fake_.reset();
  }

  asio::io_context io_;
  std::unique_ptr<chirp_test::InMemoryRedis> redis_;
  std::unique_ptr<chirp_test::FakeRedisServer> fake_;
  std::unique_ptr<HybridMessageStore> store_;
};

TEST_F(HybridStoreTest, MessageDataSerializationRoundTrip) {
  MessageData msg = MakeMessage("m1");
  msg.reply_to_message_id = "m0";
  const std::string blob = msg.SerializeAsString();
  MessageData parsed;
  ASSERT_TRUE(parsed.ParseFromArray(blob.data(), static_cast<int>(blob.size())));
  EXPECT_EQ(parsed.message_id, "m1");
  EXPECT_EQ(parsed.channel_id, "ch1");
  EXPECT_EQ(parsed.content, "hello m1");
  // Message reference (P1): the reference ID survives serialization and is not lost when persisted.
  EXPECT_EQ(parsed.reply_to_message_id, "m0");
  // Recall tombstone (P0): not recalled by default; when set it survives
  // serialization, and history read-back uses it to render the tombstone.
  EXPECT_FALSE(parsed.is_recalled);
  // Sender kind (ActorKind convergence): injected NPC/SERVICE values survive
  // serialization, and neither the Redis mirror nor the MySQL archive read-back
  // degrades them to player.
  EXPECT_EQ(parsed.sender_kind, 0);
  msg.is_recalled = true;
  msg.sender_kind = 2;  // SENDER_NPC
  ASSERT_TRUE(parsed.ParseFromArray(msg.SerializeAsString().data(),
                                    static_cast<int>(msg.SerializeAsString().size())));
  EXPECT_TRUE(parsed.is_recalled);
  EXPECT_EQ(parsed.sender_kind, 2);

  EXPECT_FALSE(parsed.ParseFromArray("garbage", 7));
}

TEST_F(HybridStoreTest, InitializeToleratesDeadRedisAndMysqlFailures) {
  EXPECT_TRUE(store_->Initialize());
  store_->Shutdown();

  fake_mysql::PushQueryError("create table failed");
  EXPECT_FALSE(store_->Initialize());

  fake_mysql::SetConnectShouldFail(true);
  HybridMessageStore dead_redis(io_, [] {
    MessageStoreConfig cfg;
    cfg.redis_port = 1;  // nothing listening
    return cfg;
    }());
  EXPECT_FALSE(dead_redis.Initialize());

  // MySQL-only degraded path of the real PING probe (after bounded retries):
  // mysql connects (the fake is back to normal) + redis dead port → all 3
  // retries fail, Initialize still returns true and only emits one Warn line.
  // The old probe Get("ping") was a GET on a key that is always empty, which
  // hit the Warn path regardless of whether redis was alive; that line was
  // once overwritten by accident. Now that the probe is fixed, this case pins
  // the behavior deterministically (no dependency on a real redis being present).
  fake_mysql::SetConnectShouldFail(false);
  HybridMessageStore redis_dead_mysql_ok(io_, [] {
    MessageStoreConfig cfg;
    cfg.redis_port = 1;  // nothing listening
    return cfg;
    }());
  EXPECT_TRUE(redis_dead_mysql_ok.Initialize());
}

TEST_F(HybridStoreTest, StoreMessageWritesHistoryTiersOnly) {
  ASSERT_TRUE(store_->Initialize());

  EXPECT_TRUE(store_->StoreMessage(MakeMessage("m1", "ch1", 1000, "r1")));
  // StoreMessage persists history only: whether the receiver needs an
  // offline copy is decided by the send handler from the router's
  // delivery count, so the offline queue must stay untouched here.
  EXPECT_EQ(redis_->ListDirect("chirp:chat:history:ch1").size(), 1u);
  EXPECT_TRUE(redis_->ListDirect("chirp:chat:offline:*").empty());

  // Group channel messages land in their own history list.
  MessageData group = MakeMessage("m2", "ch2", 2000);
  group.channel_type = 1;
  EXPECT_TRUE(store_->StoreMessage(group));
  EXPECT_EQ(redis_->ListDirect("chirp:chat:history:ch2").size(), 1u);
  EXPECT_TRUE(redis_->ListDirect("chirp:chat:offline:*").empty());

  fake_mysql::PushQueryError("insert failed");
  EXPECT_FALSE(store_->StoreMessage(MakeMessage("m3")));
}

TEST_F(HybridStoreTest, MessageDataSerializationCarriesMetadata) {
  MessageData msg = MakeMessage("m1");
  // Coord link (P1): the serialized bytes of COORD_LINK + CoordMetadata (map_id="m-1", x=5)
  // survive the storage round-trip.
  msg.msg_type = 15;  // COORD_LINK
  msg.metadata = std::string("\x0A" "\x03" "m-1" "\x10" "\x05", 7);
  const std::string blob = msg.SerializeAsString();
  MessageData parsed;
  ASSERT_TRUE(parsed.ParseFromArray(blob.data(), static_cast<int>(blob.size())));
  EXPECT_EQ(parsed.msg_type, 15);
  EXPECT_EQ(parsed.metadata, msg.metadata);
  // Empty metadata: still empty after the round-trip.
  MessageData plain = MakeMessage("m2");
  ASSERT_TRUE(parsed.ParseFromArray(plain.SerializeAsString().data(),
                                    static_cast<int>(plain.SerializeAsString().size())));
  EXPECT_TRUE(parsed.metadata.empty());
}

TEST_F(HybridStoreTest, StoreMessageAsyncDeliversCallback) {
  ASSERT_TRUE(store_->Initialize());

  std::promise<bool> done;
  auto future = done.get_future();
  store_->StoreMessageAsync(MakeMessage("m1", "ch1", 1000, "r1"),
                            [&](bool ok) { done.set_value(ok); });
  io_.run();
  ASSERT_EQ(future.wait_for(std::chrono::seconds(2)), std::future_status::ready);
  EXPECT_TRUE(future.get());
  EXPECT_EQ(redis_->ListDirect("chirp:chat:history:ch1").size(), 1u);
}

TEST_F(HybridStoreTest, StoreMessageAsyncRetriesTransientMysqlFailure) {
  ASSERT_TRUE(store_->Initialize());
  fake_mysql::TakeQueries();  // drain the init DDL log

  // First INSERT fails, retry persists (review P1-3 "provide retries for
  // persistence failures"): the callback must not report ok until the retry
  // succeeds, and the failure trace (retry count) shows up in the query log.
  fake_mysql::PushQueryError("transient insert failure");
  std::promise<bool> done;
  auto future = done.get_future();
  store_->StoreMessageAsync(MakeMessage("m1", "ch1", 1000, "r1"),
                            [&](bool ok) { done.set_value(ok); });
  io_.run();
  ASSERT_EQ(future.wait_for(std::chrono::seconds(2)), std::future_status::ready);
  EXPECT_TRUE(future.get());
  EXPECT_EQ(store_->persist_failures(), 0);

  int inserts = 0;
  for (const auto& query : fake_mysql::TakeQueries()) {
    if (query.find("INSERT INTO messages") != std::string::npos) {
      ++inserts;
    }
  }
  EXPECT_EQ(inserts, 2);  // first attempt + one retry
}

TEST_F(HybridStoreTest, StoreMessageAsyncReportsFailureAfterRetriesExhausted) {
  ASSERT_TRUE(store_->Initialize());
  fake_mysql::TakeQueries();  // drain the init DDL log

  // Cold-tier write fails outright (review P1-3 "distinguish accepted from
  // persisted"): the callback must faithfully report false, the failure
  // counter must be visible, and the retry count must equal the configured
  // attempts (default 3).
  fake_mysql::FailQueriesMatching("INSERT INTO messages");
  std::promise<bool> done;
  auto future = done.get_future();
  store_->StoreMessageAsync(MakeMessage("m1", "ch1", 1000, "r1"),
                            [&](bool ok) { done.set_value(ok); });
  io_.run();
  ASSERT_EQ(future.wait_for(std::chrono::seconds(5)), std::future_status::ready);
  EXPECT_FALSE(future.get());
  EXPECT_EQ(store_->persist_failures(), 1);

  int inserts = 0;
  for (const auto& query : fake_mysql::TakeQueries()) {
    if (query.find("INSERT INTO messages") != std::string::npos) {
      ++inserts;
    }
  }
  EXPECT_EQ(inserts, 3);  // default attempts
}

TEST_F(HybridStoreTest, StoreMessageAsyncReportsDeadRedisHotTierMiss) {
  // Hot-tier write failures were once silently ignored (review P1-3): when
  // Redis refuses the write, the callback still faithfully reports the cold
  // tier's result (the truth), but the failure must have a visible surface
  // beyond logs and counters — this pins the contract that the callback is
  // not tainted by hot-tier failure (same contract as synchronous
  // StoreMessage: the cold tier is the truth).
  fake_mysql::TakeQueries();  // drain the init DDL log
  MessageStoreConfig cfg;
  cfg.redis_port = 1;  // nothing listens on tcpmux
  cfg.mysql_pool_size = 1;
  HybridMessageStore dead_redis_store(io_, cfg);
  ASSERT_TRUE(dead_redis_store.Initialize());

  std::promise<bool> done;
  auto future = done.get_future();
  dead_redis_store.StoreMessageAsync(MakeMessage("m1", "ch1", 1000, "r1"),
                                     [&](bool ok) { done.set_value(ok); });
  io_.run();
  ASSERT_EQ(future.wait_for(std::chrono::seconds(2)), std::future_status::ready);
  EXPECT_TRUE(future.get());
  EXPECT_EQ(dead_redis_store.persist_failures(), 0);
}

TEST_F(HybridStoreTest, StoreMessageAsyncCarriesSenderKindToColdTier) {
  ASSERT_TRUE(store_->Initialize());

  // The async path once forgot sender_kind when assembling StoredMessage:
  // when an NPC injection was persisted via StoreMessageAsync, that column
  // stayed at the default 0 and the cold-tier read-back lost the kind.
  MessageData npc = MakeMessage("m1", "ch1", 1000, "r1");
  npc.sender_kind = 2;

  std::promise<bool> done;
  auto future = done.get_future();
  store_->StoreMessageAsync(npc, [&](bool ok) { done.set_value(ok); });
  io_.run();
  ASSERT_EQ(future.wait_for(std::chrono::seconds(2)), std::future_status::ready);
  EXPECT_TRUE(future.get());

  auto queries = fake_mysql::TakeQueries();
  ASSERT_FALSE(queries.empty());
  EXPECT_NE(queries.back().find("INSERT INTO messages"), std::string::npos);
  // The metadata column trails sender_kind as the last column: empty metadata is written as NULL.
  EXPECT_NE(queries.back().find(", 0, 2, NULL)"), std::string::npos);
}

TEST_F(HybridStoreTest, StoreMessageAsyncCarriesMetadataToColdTier) {
  ASSERT_TRUE(store_->Initialize());

  // The async path carries the same field set as the sync path: dropping the
  // metadata copy would let a COORD_LINK message's coordinates live only in
  // the Redis hot tier, degrading the cold-tier (MySQL archive) read-back to
  // empty coordinates.
  MessageData coord = MakeMessage("m1", "ch1", 1000, "r1");
  coord.msg_type = 15;  // COORD_LINK
  coord.metadata = std::string("\x0A" "\x03" "m-1" "\x10" "\x05", 7);

  std::promise<bool> done;
  auto future = done.get_future();
  store_->StoreMessageAsync(coord, [&](bool ok) { done.set_value(ok); });
  io_.run();
  ASSERT_EQ(future.wait_for(std::chrono::seconds(2)), std::future_status::ready);
  EXPECT_TRUE(future.get());

  auto queries = fake_mysql::TakeQueries();
  ASSERT_FALSE(queries.empty());
  EXPECT_NE(queries.back().find("INSERT INTO messages"), std::string::npos);
  EXPECT_NE(queries.back().find(", metadata)"), std::string::npos);
  EXPECT_NE(queries.back().find("UNHEX('0A036D2D311005')"), std::string::npos);
}

TEST_F(HybridStoreTest, GetHistoryMergesRedisAndMysqlWithoutDuplicates) {
  ASSERT_TRUE(store_->Initialize());

  store_->StoreMessage(MakeMessage("m1", "ch", 1000));
  store_->StoreMessage(MakeMessage("m2", "ch", 2000));

  // MySQL returns m2 again (duplicate) plus m3 (new).
  fake_mysql::PushRows({{"m2", "s", "r", "ch", "0", "0", "c2", "2000"},
                        {"m3", "s", "r", "ch", "0", "0", "c3", "3000"}});
  auto history = store_->GetHistory("ch", 0, 0, 10);
  ASSERT_EQ(history.size(), 3u);
  EXPECT_EQ(history[0].message_id, "m1");
  EXPECT_EQ(history[2].message_id, "m3");

  // before_timestamp filtering drops newer messages.
  auto older = store_->GetHistory("ch", 0, 2500, 10);
  EXPECT_EQ(older.size(), 2u);  // m1, m2
}

TEST_F(HybridStoreTest, GetHistoryV2CursorPagination) {
  ASSERT_TRUE(store_->Initialize());

  store_->StoreMessage(MakeMessage("m1", "ch", 1000));
  store_->StoreMessage(MakeMessage("m2", "ch", 2000));
  store_->StoreMessage(MakeMessage("m3", "ch", 3000));

  std::string next;
  // The Redis hot path only returns the newest `limit` messages.
  auto page = store_->GetHistoryV2("ch", 0, "", 2, &next);
  ASSERT_EQ(page.size(), 2u);  // m2, m3
  EXPECT_FALSE(next.empty());  // full page -> cursor emitted
  EXPECT_EQ(next, "2000:0");

  // A large limit pulls everything back.
  page = store_->GetHistoryV2("ch", 0, "not-a-cursor", 10, &next);
  EXPECT_EQ(page.size(), 3u);

  page = store_->GetHistoryV2("ch", 0, "2500:0", 10, &next);
  EXPECT_EQ(page.size(), 2u);  // m1, m2

  // Less than a full page -> no next cursor.
  std::string none;
  store_->GetHistoryV2("ch", 0, "", 100, &none);
  EXPECT_TRUE(none.empty());
}

TEST_F(HybridStoreTest, HasMessageResolvesHotTierThenMysqlColdTier) {
  ASSERT_TRUE(store_->Initialize());

  // Hot-tier hit: StoreMessage writes Redis synchronously, so a just-sent message is immediately usable as a reference target.
  MessageData hot = MakeMessage("m1", "ch1", 1000);
  hot.reply_to_message_id = "m0";
  ASSERT_TRUE(store_->StoreMessage(hot));
  EXPECT_TRUE(store_->HasMessage("ch1", "m1"));

  // Hot-tier miss (another channel) → falls through to the MySQL cold tier: no row → does not exist.
  fake_mysql::PushRows({});
  EXPECT_FALSE(store_->HasMessage("ch2", "m1"));

  // Hot-tier miss, cold-tier hit (a message already aged out of the Redis list can still be referenced).
  fake_mysql::PushRows({{"1"}});
  EXPECT_TRUE(store_->HasMessage("ch3", "m-aged"));

  // Empty-argument guard.
  EXPECT_FALSE(store_->HasMessage("", "m1"));
  EXPECT_FALSE(store_->HasMessage("ch1", ""));
}

TEST_F(HybridStoreTest, GetHistoryMysqlMergeCarriesReply) {
  ASSERT_TRUE(store_->Initialize());

  // The hot tier has only one message; limit asks for two → triggers MySQL fallback merge.
  ASSERT_TRUE(store_->StoreMessage(MakeMessage("m2", "ch", 2000)));
  fake_mysql::PushRows({{"m1", "s", "r", "ch", "0", "0", "hello m1", "1000", "m0"}});
  auto page = store_->GetHistory("ch", 0, 0, 2);
  ASSERT_EQ(page.size(), 2u);
  const MessageData* old = nullptr;
  const MessageData* fresh = nullptr;
  for (const auto& m : page) {
    if (m.message_id == "m1") old = &m;
    if (m.message_id == "m2") fresh = &m;
  }
  ASSERT_NE(old, nullptr);
  ASSERT_NE(fresh, nullptr);
  EXPECT_EQ(old->reply_to_message_id, "m0");
  EXPECT_EQ(fresh->reply_to_message_id, "");
}

TEST_F(HybridStoreTest, GetHistoryMysqlMergeCarriesSenderKind) {
  ASSERT_TRUE(store_->Initialize());

  // One player message in the hot tier (full-field Redis blob round-trip); one
  // NPC injection in the MySQL cold tier (11-column new schema) → sender_kind
  // is preserved on both sides of the merged page.
  ASSERT_TRUE(store_->StoreMessage(MakeMessage("m2", "ch", 2000)));
  fake_mysql::PushRows({{"m1", "s", "r", "ch", "0", "0", "hello m1", "1000",
                         "", "0", "2"}});
  auto page = store_->GetHistory("ch", 0, 0, 2);
  ASSERT_EQ(page.size(), 2u);
  for (const auto& m : page) {
    if (m.message_id == "m1") {
      EXPECT_EQ(m.sender_kind, 2);  // NPC, carried from the cold-tier archive
    } else if (m.message_id == "m2") {
      EXPECT_EQ(m.sender_kind, 0);  // player, carried from the hot-tier mirror
    }
  }
}

TEST_F(HybridStoreTest, GetHistoryMysqlMergeCarriesMetadata) {
  ASSERT_TRUE(store_->Initialize());

  // One plain message in the hot tier (full-field Redis blob round-trip); one
  // COORD_LINK in the MySQL cold tier (12-column new schema, column 12 is
  // HEX(metadata)) → metadata is preserved on both sides of the merged page.
  ASSERT_TRUE(store_->StoreMessage(MakeMessage("m2", "ch", 2000)));
  fake_mysql::PushRows({{"m1", "s", "r", "ch", "0", "15", "hello m1", "1000",
                         "", "0", "0", "0A036D2D31"}});
  auto page = store_->GetHistory("ch", 0, 0, 2);
  ASSERT_EQ(page.size(), 2u);
  for (const auto& m : page) {
    if (m.message_id == "m1") {
      EXPECT_EQ(m.msg_type, 15);
      EXPECT_EQ(m.metadata, std::string("\x0A" "\x03" "m-1", 5));  // coordinate bytes, carried from the cold-tier archive
    } else if (m.message_id == "m2") {
      EXPECT_TRUE(m.metadata.empty());
    }
  }
}

TEST_F(HybridStoreTest, RecallTombstoneRewritesHotTierInPlace) {
  ASSERT_TRUE(store_->Initialize());

  ASSERT_TRUE(store_->StoreMessage(MakeMessage("m1", "ch1", 1000)));
  ASSERT_TRUE(store_->StoreMessage(MakeMessage("m2", "ch1", 2000)));
  // Malformed history entries (e.g. dirty data written by an older version) are skipped by the scan loop, neither rewritten nor fatal.
  redis_->PushDirect("chirp:chat:history:ch1", "garbage-not-proto");

  EXPECT_TRUE(store_->MarkMessageRecalled("ch1", "m1"));

  // Hot-tier rewrite in place: the list still has three entries in the same order, only m1 carries a tombstone.
  const auto blobs = redis_->ListDirect("chirp:chat:history:ch1");
  ASSERT_EQ(blobs.size(), 3u);
  MessageData first;
  ASSERT_TRUE(first.ParseFromArray(blobs[0].data(), static_cast<int>(blobs[0].size())));
  MessageData second;
  ASSERT_TRUE(second.ParseFromArray(blobs[1].data(), static_cast<int>(blobs[1].size())));
  EXPECT_EQ(first.message_id, "m1");
  EXPECT_TRUE(first.is_recalled);
  EXPECT_TRUE(first.content.empty());  // a tombstone = flag + erasure; flag only would leave the original text in the archive
  EXPECT_EQ(second.message_id, "m2");
  EXPECT_FALSE(second.is_recalled);
  EXPECT_EQ(second.content, "hello m2");
  EXPECT_EQ(blobs[2], "garbage-not-proto");

  // Cold tier also flagged and erased: MySQL receives the two-condition UPDATE (including clearing content).
  auto queries = fake_mysql::TakeQueries();
  bool saw_update = false;
  for (const auto& q : queries) {
    if (q.find("UPDATE messages SET is_recalled = 1, content = ''") != std::string::npos &&
        q.find("message_id = 'm1'") != std::string::npos) {
      saw_update = true;
    }
  }
  EXPECT_TRUE(saw_update);

  // Idempotence: a repeated recall does not rewrite the hot tier (LSet is skipped when the flag is already set), and still returns true.
  EXPECT_TRUE(store_->MarkMessageRecalled("ch1", "m1"));
  const auto after = redis_->ListDirect("chirp:chat:history:ch1");
  ASSERT_EQ(after.size(), 3u);
  EXPECT_EQ(after[0], blobs[0]);
}

TEST_F(HybridStoreTest, RecallTombstoneSweepsBodyOutOfHistoryReadback) {
  // Acceptance contract for recall: GET_HISTORY no longer returns the original text, only the fact that the message was recalled.
  ASSERT_TRUE(store_->Initialize());
  ASSERT_TRUE(store_->StoreMessage(MakeMessage("m1", "ch1", 1000)));
  ASSERT_TRUE(store_->StoreMessage(MakeMessage("m2", "ch1", 2000)));
  ASSERT_TRUE(store_->MarkMessageRecalled("ch1", "m1"));

  const auto page = store_->GetHistory("ch1", 0, 0, 10);
  ASSERT_EQ(page.size(), 2u);
  const MessageData* recalled = nullptr;
  const MessageData* intact = nullptr;
  for (const auto& m : page) {
    if (m.message_id == "m1") recalled = &m;
    if (m.message_id == "m2") intact = &m;
  }
  ASSERT_NE(recalled, nullptr);
  ASSERT_NE(intact, nullptr);
  EXPECT_TRUE(recalled->is_recalled);
  EXPECT_TRUE(recalled->content.empty());
  EXPECT_EQ(intact->content, "hello m2");
}

TEST_F(HybridStoreTest, RecallTombstoneReportsHotTierFailure) {
  // The hot tier refuses writes (LSET always returns -ERR), while other
  // commands use the same in-memory state: when false is returned, the cold
  // tier UPDATE has still been issued and the hot-tier entry remains unflagged.
  chirp_test::InMemoryRedis hot;
  chirp_test::FakeRedisServer no_lset(
      [&hot](const std::vector<std::string>& args) {
        if (args[0] == "LSET") { return std::string("-ERR injected\r\n"); }
        return hot.Handle(args);
      });
  MessageStoreConfig cfg;
  cfg.redis_port = no_lset.port();
  cfg.mysql_pool_size = 1;
  HybridMessageStore local(io_, cfg);
  ASSERT_TRUE(local.Initialize());
  ASSERT_TRUE(local.StoreMessage(MakeMessage("m2", "ch2", 2000)));

  EXPECT_FALSE(local.MarkMessageRecalled("ch2", "m2"));
  const auto blobs = hot.ListDirect("chirp:chat:history:ch2");
  ASSERT_EQ(blobs.size(), 1u);
  MessageData parsed;
  ASSERT_TRUE(parsed.ParseFromArray(blobs[0].data(), static_cast<int>(blobs[0].size())));
  EXPECT_FALSE(parsed.is_recalled);
}

TEST_F(HybridStoreTest, RecallTombstoneFailsWhenColdTierFails) {
  ASSERT_TRUE(store_->Initialize());
  ASSERT_TRUE(store_->StoreMessage(MakeMessage("m1", "ch1", 1000)));

  // A cold-tier UPDATE failure must be visible to the caller — a successful hot-tier flag must not swallow the cold-tier fault.
  fake_mysql::PushQueryError("update failed");
  EXPECT_FALSE(store_->MarkMessageRecalled("ch1", "m1"));
  const auto blobs = redis_->ListDirect("chirp:chat:history:ch1");
  ASSERT_EQ(blobs.size(), 1u);
  MessageData parsed;
  ASSERT_TRUE(parsed.ParseFromArray(blobs[0].data(), static_cast<int>(blobs[0].size())));
  EXPECT_TRUE(parsed.is_recalled);
}

TEST_F(HybridStoreTest, RecallTombstoneRejectsEmptyArgs) {
  ASSERT_TRUE(store_->Initialize());

  EXPECT_FALSE(store_->MarkMessageRecalled("", "m1"));
  EXPECT_FALSE(store_->MarkMessageRecalled("ch1", ""));
  EXPECT_TRUE(redis_->ListDirect("chirp:chat:history:ch1").empty());
}

TEST_F(HybridStoreTest, OfflineQueueOperations) {
  ASSERT_TRUE(store_->Initialize());

  EXPECT_TRUE(store_->AddOfflineMessage("r1", chirp::chat::kDefaultOfflineSlot, MakeMessage("m1", "ch", 1000, "r1").SerializeAsString()));
  EXPECT_TRUE(store_->AddOfflineMessage("r1", chirp::chat::kDefaultOfflineSlot, MakeMessage("m2", "ch", 2000, "r1").SerializeAsString()));

  auto messages = store_->GetOfflineMessages("r1", chirp::chat::kDefaultOfflineSlot);
  ASSERT_EQ(messages.size(), 2u);
  EXPECT_EQ(messages[0].message_id, "m1");
  EXPECT_EQ(messages[1].message_id, "m2");

  auto popped = store_->PopOfflineMessages("r1", chirp::chat::kDefaultOfflineSlot);
  EXPECT_EQ(popped.size(), 2u);
  EXPECT_TRUE(store_->GetOfflineMessages("r1", chirp::chat::kDefaultOfflineSlot).empty());

  EXPECT_TRUE(store_->AddOfflineMessage("r1", chirp::chat::kDefaultOfflineSlot, MakeMessage("m3", "ch", 3000, "r1").SerializeAsString()));
  EXPECT_TRUE(store_->ClearOfflineMessages("r1", chirp::chat::kDefaultOfflineSlot));
  EXPECT_TRUE(store_->GetOfflineMessages("r1", chirp::chat::kDefaultOfflineSlot).empty());
}

TEST_F(HybridStoreTest, OfflineQueueSplitsByDeviceSlot) {
  // P1-5 remainder, part two (per-device split, Hybrid form): the default
  // shared bucket keeps the legacy key shape (zero migration); device bucket =
  // legacy key + ":slot"; Get/Pop pop this device's bucket ∪ default;
  // recall cleanup (PurgeOfflineByMessageId) sweeps all device buckets.
  ASSERT_TRUE(store_->Initialize());

  EXPECT_TRUE(store_->AddOfflineMessage("r1", chirp::chat::kDefaultOfflineSlot,
                                        MakeMessage("m-shared", "ch", 1000, "r1").SerializeAsString()));
  EXPECT_TRUE(store_->AddOfflineMessage("r1", "ios",
                                        MakeMessage("m-ios", "ch", 2000, "r1").SerializeAsString()));
  EXPECT_TRUE(store_->AddOfflineMessage("r1", "web",
                                        MakeMessage("m-web", "ch", 3000, "r1").SerializeAsString()));

  // View from the ios side: local bucket + default shared bucket; the web bucket is invisible.
  auto ios_view = store_->GetOfflineMessages("r1", "ios");
  ASSERT_EQ(ios_view.size(), 2u);

  // Pop from the web side: its own device bucket + default shared bucket (Get only reads and does not pop, so default remains).
  auto web_popped = store_->PopOfflineMessages("r1", "web");
  ASSERT_EQ(web_popped.size(), 2u);
  EXPECT_EQ(web_popped[0].message_id, "m-web");
  EXPECT_EQ(web_popped[1].message_id, "m-shared");

  // Recall cleanup sweeps device buckets: message_id is globally unique, so a hit may land in any bucket.
  EXPECT_EQ(store_->PurgeOfflineByMessageId("r1", "m-ios"), 1u);
  EXPECT_TRUE(store_->GetOfflineMessages("r1", "ios").empty());

  // Clear the same single-bucket scope (local bucket ∪ default): clearing ios also clears the default bucket,
  // without touching other users.
  EXPECT_TRUE(store_->AddOfflineMessage("r1", "ios",
                                        MakeMessage("m-ios2", "ch", 4000, "r1").SerializeAsString()));
  EXPECT_TRUE(store_->AddOfflineMessage("r2", chirp::chat::kDefaultOfflineSlot,
                                        MakeMessage("m-r2", "ch", 5000, "r2").SerializeAsString()));
  EXPECT_TRUE(store_->ClearOfflineMessages("r1", "ios"));
  EXPECT_TRUE(store_->GetOfflineMessages("r1", "ios").empty());
  EXPECT_EQ(store_->GetOfflineMessages("r2", chirp::chat::kDefaultOfflineSlot).size(), 1u);
}

TEST_F(HybridStoreTest, OfflineQueueFallsBackToMemoryWhenRedisDown) {
  // Same pattern as InitializeToleratesDeadRedisAndMysqlFailures: port 1
  // refuses every connection, so every Redis command fails.
  MessageStoreConfig cfg;
  cfg.redis_port = 1;
  HybridMessageStore dead_redis(io_, cfg);

  // With Redis unreachable, every RPush fails and the message must land
  // in the in-memory fallback instead of being dropped.
  EXPECT_FALSE(dead_redis.AddOfflineMessage("r1", chirp::chat::kDefaultOfflineSlot, MakeMessage("m1", "ch", 1000, "r1").SerializeAsString()));
  EXPECT_FALSE(dead_redis.AddOfflineMessage("r2", chirp::chat::kDefaultOfflineSlot, MakeMessage("m2", "ch", 2000, "r2").SerializeAsString()));

  auto r1 = dead_redis.GetOfflineMessages("r1", chirp::chat::kDefaultOfflineSlot);
  ASSERT_EQ(r1.size(), 1u);
  EXPECT_EQ(r1[0].message_id, "m1");
  auto r2 = dead_redis.GetOfflineMessages("r2", chirp::chat::kDefaultOfflineSlot);
  ASSERT_EQ(r2.size(), 1u);
  EXPECT_EQ(r2[0].message_id, "m2");

  // Pop drains the fallback queue; other users are unaffected.
  auto popped = dead_redis.PopOfflineMessages("r1", chirp::chat::kDefaultOfflineSlot);
  ASSERT_EQ(popped.size(), 1u);
  EXPECT_EQ(popped[0].message_id, "m1");
  EXPECT_TRUE(dead_redis.GetOfflineMessages("r1", chirp::chat::kDefaultOfflineSlot).empty());
  EXPECT_EQ(dead_redis.GetOfflineMessages("r2", chirp::chat::kDefaultOfflineSlot).size(), 1u);

  // Clear removes the remaining fallback entry without Redis.
  EXPECT_FALSE(dead_redis.ClearOfflineMessages("r2", chirp::chat::kDefaultOfflineSlot));  // Redis Del still fails...
  EXPECT_TRUE(dead_redis.GetOfflineMessages("r2", chirp::chat::kDefaultOfflineSlot).empty());  // ...but fallback is gone.

  // per-device split: the in-memory fallback buckets are keyed by full key
  // (device buckets and default do not interfere); recall cleanup sweeps all
  // device buckets by prefix. An unrelated user's (r0) bucket is untouched.
  EXPECT_FALSE(dead_redis.AddOfflineMessage("r0", chirp::chat::kDefaultOfflineSlot,
                                            MakeMessage("m0", "ch", 9, "r0").SerializeAsString()));
  EXPECT_FALSE(dead_redis.AddOfflineMessage("r3", "ios",
                                            MakeMessage("mi", "ch", 3, "r3").SerializeAsString()));
  EXPECT_FALSE(dead_redis.AddOfflineMessage("r3", "web",
                                            MakeMessage("mw", "ch", 4, "r3").SerializeAsString()));
  EXPECT_TRUE(dead_redis.GetOfflineMessages("r3", chirp::chat::kDefaultOfflineSlot).empty());
  EXPECT_EQ(dead_redis.GetOfflineMessages("r3", "ios").size(), 1u);
  EXPECT_EQ(dead_redis.PurgeOfflineByMessageId("r3", "mw"), 1u);
  EXPECT_TRUE(dead_redis.GetOfflineMessages("r3", "web").empty());
  EXPECT_EQ(dead_redis.GetOfflineMessages("r3", "ios").size(), 1u);  // the iOS bucket is unaffected
  EXPECT_EQ(dead_redis.GetOfflineMessages("r0", chirp::chat::kDefaultOfflineSlot).size(),
            1u);  // a bucket outside the prefix is left as-is
}

TEST_F(HybridStoreTest, OfflineFallbackQueueIsCappedPerUser) {
  // Redis down so every push lands in the in-memory fallback; the queue
  // must cap itself instead of growing without bound.
  MessageStoreConfig cfg;
  cfg.redis_port = 1;
  HybridMessageStore dead_redis(io_, cfg);

  EXPECT_FALSE(dead_redis.AddOfflineMessage("r1", chirp::chat::kDefaultOfflineSlot, MakeMessage("m0", "ch", 0, "r1").SerializeAsString()));
  for (int i = 1; i <= 1024; ++i) {
    dead_redis.AddOfflineMessage(
        "r1", chirp::chat::kDefaultOfflineSlot,
        MakeMessage("m" + std::to_string(i), "ch", i, "r1").SerializeAsString());
  }

  // The oldest entry was evicted; exactly the newest 1024 remain.
  auto remaining = dead_redis.GetOfflineMessages("r1", chirp::chat::kDefaultOfflineSlot);
  ASSERT_EQ(remaining.size(), 1024u);
  EXPECT_EQ(remaining.front().message_id, "m1");
  EXPECT_EQ(remaining.back().message_id, "m1024");
}

TEST_F(HybridStoreTest, RemoveOfflineMessageDropsRedisAndFallbackCopies) {
  ASSERT_TRUE(store_->Initialize());

  // Redis-backed copy: the late-ack cleanup removes it via LREM.
  const std::string blob1 = MakeMessage("m1", "ch", 1000, "r1").SerializeAsString();
  EXPECT_TRUE(store_->AddOfflineMessage("r1", chirp::chat::kDefaultOfflineSlot, blob1));
  EXPECT_TRUE(store_->RemoveOfflineMessage("r1", chirp::chat::kDefaultOfflineSlot, blob1));
  EXPECT_TRUE(store_->GetOfflineMessages("r1", chirp::chat::kDefaultOfflineSlot).empty());

  // An unknown payload has nothing to remove.
  EXPECT_FALSE(store_->RemoveOfflineMessage("r1", chirp::chat::kDefaultOfflineSlot, "not-stored"));

  // Fallback copy (Redis down): the in-memory queue is scanned instead, and
  // the user's fallback entry disappears with its last message.
  MessageStoreConfig cfg;
  cfg.redis_port = 1;
  HybridMessageStore dead_redis(io_, cfg);
  const std::string blob2 = MakeMessage("m2", "ch", 2000, "r2").SerializeAsString();
  EXPECT_FALSE(dead_redis.AddOfflineMessage("r2", chirp::chat::kDefaultOfflineSlot, blob2));
  EXPECT_TRUE(dead_redis.RemoveOfflineMessage("r2", chirp::chat::kDefaultOfflineSlot, blob2));
  EXPECT_TRUE(dead_redis.GetOfflineMessages("r2", chirp::chat::kDefaultOfflineSlot).empty());
  EXPECT_FALSE(dead_redis.RemoveOfflineMessage("r2", chirp::chat::kDefaultOfflineSlot, blob2));  // already gone

  // Two fallback copies: a scan that misses the first element still reaches
  // the second (loop-continue arm), then a non-matching remove walks off the
  // end without erasing (loop-exit-without-match arm).
  const std::string a = MakeMessage("ma", "ch", 1, "r3").SerializeAsString();
  const std::string b = MakeMessage("mb", "ch", 2, "r3").SerializeAsString();
  EXPECT_FALSE(dead_redis.AddOfflineMessage("r3", chirp::chat::kDefaultOfflineSlot, a));
  EXPECT_FALSE(dead_redis.AddOfflineMessage("r3", chirp::chat::kDefaultOfflineSlot, b));
  EXPECT_TRUE(dead_redis.RemoveOfflineMessage("r3", chirp::chat::kDefaultOfflineSlot, b));
  EXPECT_FALSE(dead_redis.RemoveOfflineMessage("r3", chirp::chat::kDefaultOfflineSlot, "not-in-queue"));
  EXPECT_TRUE(dead_redis.RemoveOfflineMessage("r3", chirp::chat::kDefaultOfflineSlot, a));
}

// The offline half of recall: there is only a message_id and no original
// bytes, so reclamation scans the queues by id.
TEST_F(HybridStoreTest, PurgeOfflineByMessageIdSweepsRedisAndFallbackCopies) {
  ASSERT_TRUE(store_->Initialize());

  // Redis queue: a hit reclaims one entry; non-hits are left as-is.
  EXPECT_TRUE(store_->AddOfflineMessage("r1", chirp::chat::kDefaultOfflineSlot, MakeMessage("m1", "ch", 1000, "r1").SerializeAsString()));
  EXPECT_TRUE(store_->AddOfflineMessage("r1", chirp::chat::kDefaultOfflineSlot, MakeMessage("m2", "ch", 2000, "r1").SerializeAsString()));
  EXPECT_EQ(store_->PurgeOfflineByMessageId("r1", "m1"), 1u);
  auto remaining = store_->GetOfflineMessages("r1", chirp::chat::kDefaultOfflineSlot);
  ASSERT_EQ(remaining.size(), 1u);
  EXPECT_EQ(remaining[0].message_id, "m2");

  // A nonexistent id: nothing is deleted.
  EXPECT_EQ(store_->PurgeOfflineByMessageId("r1", "m-gone"), 0u);
  // A user with no queue: nothing changes.
  EXPECT_EQ(store_->PurgeOfflineByMessageId("nobody", "m1"), 0u);

  // Empty-argument early return: a recall request without an id does not scan the queue.
  EXPECT_EQ(store_->PurgeOfflineByMessageId("", "m2"), 0u);
  EXPECT_EQ(store_->PurgeOfflineByMessageId("r1", ""), 0u);

  // Redis-down fallback queue: parse and compare entry by entry; once the last entry is deleted, the user mapping disappears with it.
  MessageStoreConfig cfg;
  cfg.redis_port = 1;
  HybridMessageStore dead_redis(io_, cfg);
  EXPECT_FALSE(dead_redis.AddOfflineMessage("r2", chirp::chat::kDefaultOfflineSlot, MakeMessage("ma", "ch", 1, "r2").SerializeAsString()));
  EXPECT_FALSE(dead_redis.AddOfflineMessage("r2", chirp::chat::kDefaultOfflineSlot, MakeMessage("mb", "ch", 2, "r2").SerializeAsString()));
  EXPECT_EQ(dead_redis.PurgeOfflineByMessageId("r2", "mb"), 1u);
  auto left = dead_redis.GetOfflineMessages("r2", chirp::chat::kDefaultOfflineSlot);
  ASSERT_EQ(left.size(), 1u);
  EXPECT_EQ(left[0].message_id, "ma");
  EXPECT_EQ(dead_redis.PurgeOfflineByMessageId("r2", "ma"), 1u);
  EXPECT_TRUE(dead_redis.GetOfflineMessages("r2", chirp::chat::kDefaultOfflineSlot).empty());
  // The queue is already empty (the mapping was reclaimed): purging the same id again returns 0.
  EXPECT_EQ(dead_redis.PurgeOfflineByMessageId("r2", "ma"), 0u);
}

TEST_F(HybridStoreTest, DeliveryTrackingLifecycle) {
  ASSERT_TRUE(store_->Initialize());

  const std::string tracking = store_->TrackMessage("m1", "r1", INT64_MAX);
  EXPECT_TRUE(tracking.rfind("track_", 0) == 0);

  auto status = store_->GetDeliveryStatus("m1", "r1");
  ASSERT_TRUE(status.has_value());
  EXPECT_EQ(status->status, chirp::chat::DeliveryState::kPending);

  EXPECT_TRUE(store_->AcknowledgeMessage("m1", "r1"));
  status = store_->GetDeliveryStatus("m1", "r1");
  ASSERT_TRUE(status.has_value());
  EXPECT_EQ(status->status, chirp::chat::DeliveryState::kDelivered);

  EXPECT_TRUE(store_->FailMessage("m2", "r1", "boom"));
  status = store_->GetDeliveryStatus("m2", "r1");
  ASSERT_TRUE(status.has_value());
  EXPECT_EQ(status->status, chirp::chat::DeliveryState::kFailed);
  EXPECT_EQ(status->last_error, "boom");

  EXPECT_FALSE(store_->GetDeliveryStatus("ghost", "r1").has_value());
}

TEST_F(HybridStoreTest, PendingDeliveriesFilterByExpiry) {
  ASSERT_TRUE(store_->Initialize());

  store_->TrackMessage("m1", "r1", 500);   // expired long ago
  store_->TrackMessage("m2", "r2", 9999999999999);  // far future

  auto due = store_->GetPendingDeliveries(1000);
  ASSERT_EQ(due.size(), 1u);
  EXPECT_EQ(due[0].message_id, "m1");
}

// Malformed delivery-status values (an older version or dirty data may have
// leaked into the shared Redis) do not fall back to default info, and do not
// blow up stoll on the io thread. The four kinds of bad values cover both of
// ParseI64's failure exits (end==begin, errno==ERANGE) plus the short-circuit
// when colon2 is missing.
TEST_F(HybridStoreTest, MalformedDeliveryStatusValuesFallBackToDefaults) {
  ASSERT_TRUE(store_->Initialize());

  // Non-numeric prefix: ParseI64 end==begin on the status side (&& short-circuits, so the seconds are not parsed).
  redis_->SetDirect("chirp:chat:delivery:m1:r1", "abc:123");
  auto a = store_->GetDeliveryStatus("m1", "r1");
  ASSERT_TRUE(a.has_value());
  EXPECT_EQ(a->status, chirp::chat::DeliveryState::kPending);
  EXPECT_EQ(a->created_at, 0);

  // Non-numeric suffix: ParseI64 end==begin on the created_at side. Both
  // segments must parse successfully before anything is assigned; either
  // failure falls back wholesale to default info (status does not keep the leading 5).
  redis_->SetDirect("chirp:chat:delivery:m2:r1", "5:zzz");
  auto b = store_->GetDeliveryStatus("m2", "r1");
  ASSERT_TRUE(b.has_value());
  EXPECT_EQ(b->status, chirp::chat::DeliveryState::kPending);
  EXPECT_EQ(b->created_at, 0);

  // Numeric overflow: strtoll sets errno==ERANGE.
  redis_->SetDirect("chirp:chat:delivery:m3:r1",
                    "5:99999999999999999999");
  auto c = store_->GetDeliveryStatus("m3", "r1");
  ASSERT_TRUE(c.has_value());
  EXPECT_EQ(c->status, chirp::chat::DeliveryState::kPending);
  EXPECT_EQ(c->created_at, 0);

  // Only two segments, no third colon: both parse successfully and are assigned as usual; last_error short-circuits and is not parsed.
  redis_->SetDirect("chirp:chat:delivery:m4:r1", "5:123");
  auto d = store_->GetDeliveryStatus("m4", "r1");
  ASSERT_TRUE(d.has_value());
  EXPECT_EQ(d->status, static_cast<chirp::chat::DeliveryState>(5));
  EXPECT_EQ(d->created_at, 123);
  EXPECT_TRUE(d->last_error.empty());

  // Empty fields: an empty string on the status side takes ParseI64's empty early exit; likewise for the created_at side.
  redis_->SetDirect("chirp:chat:delivery:m5:r1", ":123");
  auto e = store_->GetDeliveryStatus("m5", "r1");
  ASSERT_TRUE(e.has_value());
  EXPECT_EQ(e->status, chirp::chat::DeliveryState::kPending);
  EXPECT_EQ(e->created_at, 0);

  redis_->SetDirect("chirp:chat:delivery:m6:r1", "5:");
  auto f = store_->GetDeliveryStatus("m6", "r1");
  ASSERT_TRUE(f.has_value());
  EXPECT_EQ(f->status, chirp::chat::DeliveryState::kPending);
  EXPECT_EQ(f->created_at, 0);

  // The third segment exists but is empty: last_error is set to an empty string rather than staying short-circuited.
  redis_->SetDirect("chirp:chat:delivery:m7:r1", "5:123:");
  auto g = store_->GetDeliveryStatus("m7", "r1");
  ASSERT_TRUE(g.has_value());
  EXPECT_EQ(g->status, static_cast<chirp::chat::DeliveryState>(5));
  EXPECT_TRUE(g->last_error.empty());

  // A status field beyond the SSO threshold: the substr temporary goes through the heap-allocation path and still parses normally.
  redis_->SetDirect("chirp:chat:delivery:m8:r1", "12345678901234567:123");
  auto h = store_->GetDeliveryStatus("m8", "r1");
  ASSERT_TRUE(h.has_value());
  EXPECT_EQ(h->status, static_cast<chirp::chat::DeliveryState>(12345678901234567LL));
  EXPECT_EQ(h->created_at, 123);
}

// HasMessage's hot-tier scan is immune to dirty entries in the history list:
// unparseable bytes and valid messages with mismatching ids are both simply
// skipped; only an exact id hit returns true.
TEST_F(HybridStoreTest, HasMessageSkipsCorruptAndMismatchedHistoryEntries) {
  ASSERT_TRUE(store_->Initialize());

  // The queue holds only dirty data (parse failure) and another message (id mismatch): all are skipped → false.
  redis_->PushDirect("chirp:chat:history:ch9", "garbage-not-proto");
  redis_->PushDirect("chirp:chat:history:ch9",
                     MakeMessage("m-other", "ch9", 1000).SerializeAsString());
  fake_mysql::PushRows({});
  EXPECT_FALSE(store_->HasMessage("ch9", "m1"));

  // The target message is also in the queue: finding it returns true (the scan steps over a dirty entry in front).
  redis_->PushDirect("chirp:chat:history:ch9",
                     MakeMessage("m1", "ch9", 2000).SerializeAsString());
  EXPECT_TRUE(store_->HasMessage("ch9", "m1"));
}

// When PurgeOfflineByMessageId sweeps the Redis queue and the Redis-down
// fallback queue, malformed entries (parse failures) are simply skipped —
// reclamation is neither interrupted nor does it delete the wrong entry.
TEST_F(HybridStoreTest, PurgeOfflineByMessageIdSkipsCorruptEntries) {
  ASSERT_TRUE(store_->Initialize());

  // Redis queue: dirty bytes sit in the middle, with a normal message before and after.
  EXPECT_TRUE(store_->AddOfflineMessage("r1", chirp::chat::kDefaultOfflineSlot,
      MakeMessage("m1", "ch", 1000, "r1").SerializeAsString()));
  EXPECT_TRUE(store_->AddOfflineMessage("r1", chirp::chat::kDefaultOfflineSlot, "garbage-not-proto"));
  EXPECT_TRUE(store_->AddOfflineMessage("r1", chirp::chat::kDefaultOfflineSlot,
      MakeMessage("m2", "ch", 2000, "r1").SerializeAsString()));
  EXPECT_EQ(store_->PurgeOfflineByMessageId("r1", "m1"), 1u);
  // The queue keeps the dirty entry and the non-matching m2 as-is
  // (GetOfflineMessages skips dirty bytes, so inspect the raw queue here).
  const auto queue = redis_->ListDirect("chirp:chat:offline:r1");
  ASSERT_EQ(queue.size(), 2u);
  EXPECT_EQ(queue[0], "garbage-not-proto");
  MessageData kept;
  ASSERT_TRUE(kept.ParseFromArray(queue[1].data(), static_cast<int>(queue[1].size())));
  EXPECT_EQ(kept.message_id, "m2");

  // Redis-down fallback queue: likewise skips dirty bytes and only reclaims the matching id.
  MessageStoreConfig cfg;
  cfg.redis_port = 1;
  HybridMessageStore dead_redis(io_, cfg);
  EXPECT_FALSE(dead_redis.AddOfflineMessage("r2", chirp::chat::kDefaultOfflineSlot, "garbage-not-proto"));
  EXPECT_FALSE(dead_redis.AddOfflineMessage("r2", chirp::chat::kDefaultOfflineSlot,
      MakeMessage("mb", "ch", 2, "r2").SerializeAsString()));
  EXPECT_EQ(dead_redis.PurgeOfflineByMessageId("r2", "mb"), 1u);
  EXPECT_TRUE(dead_redis.GetOfflineMessages("r2", chirp::chat::kDefaultOfflineSlot).empty());  // only dirty entries left → cleared wholesale
}

// A large batch of expired entries forces the vector to grow repeatedly
// (1→2→4→…→256→512), covering the push_back reallocation path; all items
// that should be swept are returned in order.
TEST_F(HybridStoreTest, PendingDeliveriesGrowPastInlineCapacity) {
  ASSERT_TRUE(store_->Initialize());

  for (int i = 0; i < 300; ++i) {
    redis_->PushDirect("chirp:chat:pending_delivery",
                       "m" + std::to_string(i) + ":r:500");
  }
  // Boundary and non-numeric: INT64_MAX is legal but does not satisfy <before; an overflow string goes down the ERANGE exit and is skipped.
  redis_->PushDirect("chirp:chat:pending_delivery",
                     "m-big:r:9223372036854775807");
  redis_->PushDirect("chirp:chat:pending_delivery",
                     "m-er:r:99999999999999999999");
  // A 17-digit decimal expiry (< INT64_MAX): the substr temporary exceeds the SSO threshold and takes the heap path.
  redis_->PushDirect("chirp:chat:pending_delivery",
                     "m-long:r:12345678901234567");
  auto due = store_->GetPendingDeliveries(1000);
  ASSERT_EQ(due.size(), 300u);
  // INT64_MAX semantics: the 17-digit valid entry is strictly less than before and gets swept; m-big
  // (9223372036854775807), exactly equal to before, fails the strict comparison and stays in the queue (301 total).
  auto all = store_->GetPendingDeliveries(INT64_MAX);
  ASSERT_EQ(all.size(), 301u);
  EXPECT_EQ(due[0].message_id, "m0");
  EXPECT_EQ(due[299].message_id, "m299");
}

TEST_F(HybridStoreTest, PrivateChannelIdOrderingAndAccessors) {
  EXPECT_EQ(HybridMessageStore::PrivateChannelId("a", "b"), "a|b");
  EXPECT_EQ(HybridMessageStore::PrivateChannelId("b", "a"), "a|b");
  // Both directions above the SSO threshold: the concatenated result takes the heap path and the ordering is unchanged.
  const std::string long_a(24, 'x');
  const std::string long_b(24, 'y');
  EXPECT_EQ(HybridMessageStore::PrivateChannelId(long_a, long_b), long_a + "|" + long_b);
  EXPECT_EQ(HybridMessageStore::PrivateChannelId(long_b, long_a), long_a + "|" + long_b);
  EXPECT_NE(store_->GetRedisClient(), nullptr);
  EXPECT_NE(store_->GetMySQLStore(), nullptr);
  EXPECT_EQ(store_->GetConfig().mysql_pool_size, 1u);
}

// ---------------------------------------------------------------------------
// MessageDeliveryTracker
// ---------------------------------------------------------------------------

class DeliveryTrackerTest : public ::testing::Test {
 protected:
  void SetUp() override {
    fake_mysql::Reset();
    redis_ = std::make_unique<chirp_test::InMemoryRedis>();
    fake_ = std::make_unique<chirp_test::FakeRedisServer>(
        [this](const std::vector<std::string>& args) { return redis_->Handle(args); });

    MessageStoreConfig cfg;
    cfg.redis_port = fake_->port();
    store_ = std::make_shared<HybridMessageStore>(io_, cfg);
    ASSERT_TRUE(store_->Initialize());
  }

  void TearDown() override {
    tracker_.reset();
    store_.reset();
    fake_.reset();
  }

  asio::io_context io_;
  std::unique_ptr<chirp_test::InMemoryRedis> redis_;
  std::unique_ptr<chirp_test::FakeRedisServer> fake_;
  std::shared_ptr<HybridMessageStore> store_;
  std::unique_ptr<MessageDeliveryTracker> tracker_;
};

TEST_F(DeliveryTrackerTest, TrackAcknowledgeFailAndStats) {
  chirp::chat::MessageDeliveryTracker::Config cfg;
  cfg.check_interval_seconds = 0;  // fire immediately when started
  tracker_ = std::make_unique<MessageDeliveryTracker>(io_, store_, cfg);

  std::vector<std::string> events;
  tracker_->SetDeliveryCallback(
      [&](const std::string& id, const std::string&, chirp::chat::DeliveryState,
          const std::string&) { events.push_back(id); });

  tracker_->TrackMessage("m1", "r1", INT64_MAX);
  tracker_->Acknowledge("m1", "r1");
  tracker_->Fail("m2", "r1", "boom");
  ASSERT_EQ(events.size(), 2u);

  auto status = tracker_->GetStatus("m1", "r1");
  ASSERT_TRUE(status.has_value());
  EXPECT_EQ(status->status, chirp::chat::DeliveryState::kDelivered);

  auto stats = tracker_->GetStats();
  EXPECT_EQ(stats.successful_deliveries, 1u);
  EXPECT_EQ(stats.failed_deliveries, 1u);
  EXPECT_EQ(stats.total_tracked, 1u);

  tracker_->Stop();
}

TEST_F(DeliveryTrackerTest, StartStopIdempotentAndTimeoutCheckFailsPending) {
  chirp::chat::MessageDeliveryTracker::Config cfg;
  cfg.check_interval_seconds = 0;
  cfg.delivery_timeout_seconds = 0;  // everything is instantly overdue
  tracker_ = std::make_unique<MessageDeliveryTracker>(io_, store_, cfg);

  // Double start/stop are idempotent.
  tracker_->Start();
  tracker_->Start();
  EXPECT_TRUE(tracker_->GetStats().total_tracked == 0u);

  store_->TrackMessage("late", "r1", 1);  // expires in the past
  store_->TrackMessage("doomed", "r1", 1);  // expires in the past, still pending
  // "late" is still listed by GetPendingDeliveries but already delivered:
  // RunCheck must take the `status && status != kPending` short-circuit and
  // leave it delivered; "doomed" stays kPending and is failed on timeout.
  store_->AcknowledgeMessage("late", "r1");

  // A pending-list entry whose delivery status key has expired/removed: the
  // tracker still sees it in GetPendingDeliveries, but GetDeliveryStatus
  // returns nullopt, so RunCheck takes the `status &&` short-circuit false
  // branch (never reaches Fail or the kPending compare).
  store_->TrackMessage("vanish", "r1", 1);
  ASSERT_TRUE(store_->GetRedisClient()->Del("chirp:chat:delivery:vanish:r1"));

  // Run the io loop: the timer fires RunCheck immediately.
  std::thread runner([this] { io_.run(); });
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  tracker_->Stop();
  runner.join();

  EXPECT_FALSE(store_->GetDeliveryStatus("vanish", "r1").has_value());
  EXPECT_EQ(store_->GetDeliveryStatus("late", "r1")->status,
            chirp::chat::DeliveryState::kDelivered);
  EXPECT_EQ(store_->GetDeliveryStatus("doomed", "r1")->status,
            chirp::chat::DeliveryState::kFailed);

  auto status = store_->GetDeliveryStatus("late", "r1");
  ASSERT_TRUE(status.has_value());
  EXPECT_EQ(status->status, chirp::chat::DeliveryState::kDelivered);

  status = store_->GetDeliveryStatus("doomed", "r1");
  ASSERT_TRUE(status.has_value());
  EXPECT_EQ(status->status, chirp::chat::DeliveryState::kFailed);

  // Default-config constructor and Stop without Start.
  MessageDeliveryTracker idle(io_, store_);
  idle.Stop();
}

// ---------------------------------------------------------------------------
// MessageMigrationWorker
// ---------------------------------------------------------------------------

class MigrationWorkerTest : public ::testing::Test {
 protected:
  void SetUp() override {
    fake_mysql::Reset();
    redis_ = std::make_unique<chirp_test::InMemoryRedis>();
    fake_ = std::make_unique<chirp_test::FakeRedisServer>(
        [this](const std::vector<std::string>& args) { return redis_->Handle(args); });

    cfg_.redis_port = fake_->port();
    store_ = std::make_shared<HybridMessageStore>(io_, cfg_);
    ASSERT_TRUE(store_->Initialize());
    worker_ = std::make_unique<MessageMigrationWorker>(io_, store_, cfg_);
  }

  void TearDown() override {
    worker_.reset();
    store_.reset();
    fake_.reset();
  }

  MessageStoreConfig cfg_;
  asio::io_context io_;
  std::unique_ptr<chirp_test::InMemoryRedis> redis_;
  std::unique_ptr<chirp_test::FakeRedisServer> fake_;
  std::shared_ptr<HybridMessageStore> store_;
  std::unique_ptr<MessageMigrationWorker> worker_;
};

TEST_F(MigrationWorkerTest, StartStopAndDisabledByConfig) {
  worker_->Start();
  worker_->Start();  // idempotent
  worker_->Stop();
  worker_->Stop();  // idempotent

  MessageStoreConfig disabled = cfg_;
  disabled.enable_migration = false;
  MessageMigrationWorker off(io_, store_, disabled);
  off.Start();  // no-op
  off.Stop();
  EXPECT_EQ(off.GetStats().batches_processed, 0);
}

TEST_F(MigrationWorkerTest, RunMigrationNowMigratesHistoryAndOffline) {
  // Seed one channel history entry and one offline entry whose receiver is
  // empty (the worker fills it from the key).
  const std::string blob = MakeMessage("h1", "chan1", 1000).SerializeAsString();
  redis_->PushDirect("chirp:chat:history:chan1", blob);
  const std::string offline_blob = MakeMessage("o1", "x", 2000).SerializeAsString();
  redis_->PushDirect("chirp:chat:offline:user9", offline_blob);

  worker_->RunMigrationNow();
  io_.run();

  const auto stats = worker_->GetStats();
  EXPECT_EQ(stats.total_migrated, 2);
  EXPECT_EQ(stats.total_failed, 0);
  EXPECT_EQ(stats.batches_processed, 1);
  EXPECT_GE(stats.last_migration_time_ms, 0);

  // The INSERTs went through the fake MySQL driver.
  auto queries = fake_mysql::TakeQueries();
  EXPECT_GE(queries.size(), 2u);
}

TEST_F(MigrationWorkerTest, RunMigrationNowSkipsGarbageAndCountsFailures) {
  redis_->PushDirect("chirp:chat:history:chan1", "not-a-message");
  fake_mysql::PushQueryError("insert failed");
  redis_->PushDirect("chirp:chat:history:chan2",
                     MakeMessage("h2", "chan2", 1).SerializeAsString());

  worker_->RunMigrationNow();
  io_.run();

  const auto stats = worker_->GetStats();
  EXPECT_EQ(stats.total_migrated, 0);
  EXPECT_EQ(stats.total_failed, 1);  // the parseable row failed to store
}

TEST_F(MigrationWorkerTest, RunMigrationNowCountsOfflineFailures) {
  // A parseable offline message whose INSERT fails is counted as failed too.
  redis_->PushDirect("chirp:chat:offline:user9",
                     MakeMessage("o1", "x", 2000).SerializeAsString());
  fake_mysql::PushQueryError("insert failed");

  worker_->RunMigrationNow();
  io_.run();

  const auto stats = worker_->GetStats();
  EXPECT_EQ(stats.total_migrated, 0);
  EXPECT_EQ(stats.total_failed, 1);
}

TEST_F(MigrationWorkerTest, ScheduledRunExecutesViaTimer) {
  cfg_.migration_interval_seconds = 0;  // fire immediately
  worker_ = std::make_unique<MessageMigrationWorker>(io_, store_, cfg_);
  worker_->Start();

  std::thread runner([this] { io_.run(); });
  // Poll until the first batch lands instead of a fixed sleep: under
  // coverage builds / load the io thread can take longer than any fixed nap
  // to arm the zero-interval timer, and a Stop() landing first suppresses
  // the batch entirely (running_ gates ScheduleNextRun).
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (worker_->GetStats().batches_processed < 1 &&
         std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  worker_->Stop();
  runner.join();
  // A zero interval fires the batch repeatedly until stopped.
  EXPECT_GE(worker_->GetStats().batches_processed, 1);
}

// ---------------------------------------------------------------------------
// PaginatedHistoryRetriever
// ---------------------------------------------------------------------------

class PaginatedRetrieverTest : public ::testing::Test {
 protected:
  void SetUp() override {
    fake_mysql::Reset();
    redis_ = std::make_unique<chirp_test::InMemoryRedis>();
    fake_ = std::make_unique<chirp_test::FakeRedisServer>(
        [this](const std::vector<std::string>& args) { return redis_->Handle(args); });

    MessageStoreConfig cfg;
    cfg.redis_port = fake_->port();
    store_ = std::make_shared<HybridMessageStore>(io_, cfg);
    ASSERT_TRUE(store_->Initialize());
  }

  void TearDown() override {
    store_.reset();
    fake_.reset();
  }

  asio::io_context io_;
  std::unique_ptr<chirp_test::InMemoryRedis> redis_;
  std::unique_ptr<chirp_test::FakeRedisServer> fake_;
  std::shared_ptr<HybridMessageStore> store_;
};

TEST_F(PaginatedRetrieverTest, PageTokenSerializeDeserialize) {
  chirp::chat::PaginatedHistoryRetriever::PageToken token;
  token.cursor = "chan";
  token.timestamp = 12345;
  token.page_size = 20;
  const std::string blob = token.Serialize();
  auto parsed = chirp::chat::PaginatedHistoryRetriever::PageToken::Deserialize(blob);
  EXPECT_EQ(parsed.cursor, "chan");
  EXPECT_EQ(parsed.timestamp, 12345);
  EXPECT_EQ(parsed.page_size, 20);
  EXPECT_TRUE(parsed.IsValid());

  auto bad = chirp::chat::PaginatedHistoryRetriever::PageToken::Deserialize("garbage");
  EXPECT_FALSE(bad.IsValid());
}

TEST_F(PaginatedRetrieverTest, FirstNextAndBeforePages) {
  ASSERT_TRUE(store_->Initialize());
  store_->StoreMessage(MakeMessage("m1", "ch", 1000));
  store_->StoreMessage(MakeMessage("m2", "ch", 2000));
  store_->StoreMessage(MakeMessage("m3", "ch", 3000));

  PaginatedHistoryRetriever retriever(store_);

  auto first = retriever.GetFirstPage("ch", 0, 10);
  EXPECT_EQ(first.messages.size(), 3u);
  EXPECT_TRUE(first.has_more);
  EXPECT_EQ(first.next_page.cursor, "ch");
  EXPECT_EQ(first.next_page.timestamp, 1000);

  // Nothing is older than the first page's oldest message.
  auto next = retriever.GetNextPage(first.next_page);
  EXPECT_TRUE(next.messages.empty());
  auto invalid = retriever.GetNextPage(
      chirp::chat::PaginatedHistoryRetriever::PageToken{});
  EXPECT_TRUE(invalid.messages.empty());

  auto before = retriever.GetPageBefore("ch", 0, 2500, 10);
  EXPECT_EQ(before.messages.size(), 2u);

  auto after = retriever.GetPageAfter("ch", 0, 1500, 10);
  ASSERT_EQ(after.messages.size(), 2u);
  EXPECT_EQ(after.messages[0].message_id, "m2");
}

TEST_F(PaginatedRetrieverTest, SearchStubAndTimeRange) {
  ASSERT_TRUE(store_->Initialize());
  store_->StoreMessage(MakeMessage("m1", "ch", 1000));
  store_->StoreMessage(MakeMessage("m2", "ch", 2000));
  store_->StoreMessage(MakeMessage("m3", "ch", 3000));

  PaginatedHistoryRetriever retriever(store_);
  EXPECT_TRUE(retriever.Search("ch", 0, "hello", 10).empty());

  auto ranged = retriever.GetTimeRange("ch", 0, 1500, 2500, 10);
  ASSERT_EQ(ranged.size(), 1u);
  EXPECT_EQ(ranged[0].message_id, "m2");
}

TEST_F(PaginatedRetrieverTest, NextPageFillsTokenWhenOlderMessagesExist) {
  ASSERT_TRUE(store_->Initialize());
  store_->StoreMessage(MakeMessage("m1", "ch", 1000));
  store_->StoreMessage(MakeMessage("m2", "ch", 2000));
  store_->StoreMessage(MakeMessage("m3", "ch", 3000));

  PaginatedHistoryRetriever retriever(store_);

  // A cursor in the middle of the history: the older page is non-empty, so
  // the continuation token must be filled.
  chirp::chat::PaginatedHistoryRetriever::PageToken token;
  token.cursor = "ch";
  token.timestamp = 3000;
  token.page_size = 2;
  ASSERT_TRUE(token.IsValid());

  auto next = retriever.GetNextPage(token);
  // The hot tier serves the newest page_size slice below the cursor, so only
  // m2 (2000 < 3000) comes back -- but the older page is non-empty, which is
  // what fills the continuation token.
  ASSERT_EQ(next.messages.size(), 1u);
  EXPECT_EQ(next.messages[0].message_id, "m2");
  EXPECT_TRUE(next.has_more);
  EXPECT_EQ(next.next_page.cursor, "ch");
  EXPECT_EQ(next.next_page.timestamp, 2000);
  EXPECT_EQ(next.next_page.page_size, 2);
}

TEST_F(PaginatedRetrieverTest, AfterAndTimeRangeStopAtPageSizeCap) {
  ASSERT_TRUE(store_->Initialize());
  store_->StoreMessage(MakeMessage("m1", "ch", 1000));
  store_->StoreMessage(MakeMessage("m2", "ch", 2000));
  store_->StoreMessage(MakeMessage("m3", "ch", 3000));

  PaginatedHistoryRetriever retriever(store_);

  // Three candidates but page_size 2: the filter loop must stop at the cap.
  auto after = retriever.GetPageAfter("ch", 0, 500, 2);
  ASSERT_EQ(after.messages.size(), 2u);
  EXPECT_EQ(after.messages[0].message_id, "m1");
  EXPECT_EQ(after.messages[1].message_id, "m2");

  auto ranged = retriever.GetTimeRange("ch", 0, 1000, 3000, 2);
  ASSERT_EQ(ranged.size(), 2u);
  EXPECT_EQ(ranged[1].message_id, "m2");
}


// ---------------------------------------------------------------------------
// Batch D: hybrid delivery parse arms + paginated token/time + D0
// ---------------------------------------------------------------------------

TEST_F(MySqlStoreTest, GetUnreadCountRejectsEmptyCell) {
  // rows[0].empty() is the third arm of `rows.empty() || rows[0].empty() ||
  // rows[0][0] == "NULL"`.
  auto pool = std::make_shared<MySQLConnectionPool>(1, "h", 3306, "db", "u", "p");
  MySQLMessageStore store(pool);
  fake_mysql::PushRows({{}});
  EXPECT_EQ(store.GetUnreadCount("u1"), 0);
  // And the explicit "NULL" string arm (cell present but nullopt-mapped).
  fake_mysql::PushRows({{"NULL"}});
  EXPECT_EQ(store.GetUnreadCount("u1"), 0);
}

TEST_F(MySqlStoreTest, D0DestroysThroughBasePointer) {
  // `unique_ptr<MessageStore>` reset runs MySQLMessageStore's virtual dtor
  // (D0) — the function-gap arm for mysql_message_store.h:95.
  auto pool = std::make_shared<MySQLConnectionPool>(1, "h", 3306, "db", "u", "p");
  std::unique_ptr<chirp::chat::MessageStore> store =
      std::make_unique<MySQLMessageStore>(pool);
  EXPECT_TRUE(store->Initialize());
  store.reset();
  SUCCEED();
}

TEST_F(HybridStoreTest, GetDeliveryStatusParsesColonlessValue) {
  // A stored value with no ':' skips the whole parse block (arm of
  // colon1 != npos is false) and returns default-typed DeliveryInfo.
  ASSERT_TRUE(store_->Initialize());
  // TrackMessage writes "status:created_at"; overwrite with a raw value via
  // the public path is unavailable, so use a message id that yields a key
  // we can… no: use redis Get path by failing Parse? Instead: TrackMessage
  // then FailMessage with empty error still has colons. Write directly through
  // the store's redis client.
  auto redis = store_->GetRedisClient();
  ASSERT_NE(redis, nullptr);
  const std::string key = "chirp:chat:delivery:colonless:r1";
  ASSERT_TRUE(redis->SetEx(key, "nocolon", 60));
  auto status = store_->GetDeliveryStatus("colonless", "r1");
  ASSERT_TRUE(status.has_value());
  EXPECT_EQ(status->message_id, "colonless");
  EXPECT_EQ(status->receiver_id, "r1");
}

TEST_F(HybridStoreTest, GetPendingDeliveriesSkipsMalformedEntries) {
  // Entries with zero or one colon fail the two-colon parse and are skipped.
  ASSERT_TRUE(store_->Initialize());
  auto redis = store_->GetRedisClient();
  ASSERT_NE(redis, nullptr);
  // Seed pending list with: no colon, one colon, a non-numeric expiry, and
  // a well-formed entry. PendingDeliveryKey is private; TrackMessage always
  // writes well-formed entries. Push malformed ones through the same key the
  // tracker uses by tracking one real message first, then… we need the key.
  // Use RPush on the documented constant from DeliveryKey pattern.
  ASSERT_TRUE(redis->RPush("chirp:chat:pending_delivery", "nocolon"));
  ASSERT_TRUE(redis->RPush("chirp:chat:pending_delivery", "one:colon"));
  ASSERT_TRUE(redis->RPush("chirp:chat:pending_delivery", "m2:r2:not-a-number"));
  // Trailing colon: the expiry slice is empty, exercising ParseI64's
  // empty-string arm (a distinct failure from non-numeric text).
  ASSERT_TRUE(redis->RPush("chirp:chat:pending_delivery", "m3:r3:"));
  ASSERT_TRUE(redis->RPush("chirp:chat:pending_delivery", "m1:r1:100"));
  auto due = store_->GetPendingDeliveries(1000);
  ASSERT_EQ(due.size(), 1u);
  EXPECT_EQ(due[0].message_id, "m1");
  EXPECT_EQ(due[0].receiver_id, "r1");
}

TEST_F(HybridStoreTest, GetPendingDeliveriesParsesNpcReceiverEntries) {
  // Regression: receiver ids may contain colons (NPC receivers are
  // "npc:<name>"), so TrackMessage writes four-segment entries like
  // "m1:npc:blacksmith_01:<expires>". The old first/second-colon split fed
  // "blacksmith_01:<expires>" to std::stoll and the unhandled throw aborted
  // the whole chat process on the delivery-tracker strand.
  ASSERT_TRUE(store_->Initialize());
  auto redis = store_->GetRedisClient();
  ASSERT_NE(redis, nullptr);
  ASSERT_TRUE(redis->RPush("chirp:chat:pending_delivery",
                           "m1:npc:blacksmith_01:100"));
  auto due = store_->GetPendingDeliveries(1000);
  ASSERT_EQ(due.size(), 1u);
  EXPECT_EQ(due[0].message_id, "m1");
  EXPECT_EQ(due[0].receiver_id, "npc:blacksmith_01");
}

TEST_F(HybridStoreTest, FailMessageCarriesLongLastError) {
  // Exercise the third-colon parse (last_error = substr(colon2+1)) with a
  // multi-segment error so colon2 lands after the timestamp.
  ASSERT_TRUE(store_->Initialize());
  const std::string long_err(80, 'e');
  EXPECT_TRUE(store_->FailMessage("mX", "r1", long_err));
  auto status = store_->GetDeliveryStatus("mX", "r1");
  ASSERT_TRUE(status.has_value());
  EXPECT_EQ(status->status, chirp::chat::DeliveryState::kFailed);
  EXPECT_EQ(status->last_error, long_err);
}

// ---------------------------------------------------------------------------
// Message expiry (game_chat_features P2): retention-window cleanup — the hot
// tier (Redis history lists) applies a per-channel-type cutoff blob by blob,
// while the cold tier (MySQL archive) uses one DELETE with both cutoffs.
// ---------------------------------------------------------------------------

TEST_F(MySqlStoreTest, ExpireBeforeDeletesRowsPastChannelTypeCutoffs) {
  auto pool = std::make_shared<MySQLConnectionPool>(1, "h", 3306, "db", "u", "p");
  MySQLMessageStore store(pool);

  fake_mysql::SetAffectedRows(3);
  EXPECT_EQ(store.ExpireBefore(5000, 2000), 3u);
  auto queries = fake_mysql::TakeQueries();
  ASSERT_FALSE(queries.empty());
  // Private chats (channel_type = 0) use the private cutoff; other channels use
  // the normal cutoff. Both clauses are in one DELETE (epoch milliseconds are
  // always positive, so a cutoff <= 0 clause naturally matches no rows).
  EXPECT_NE(queries.back().find("DELETE FROM messages"), std::string::npos);
  EXPECT_NE(queries.back().find("channel_type = 0 AND timestamp < 5000"), std::string::npos);
  EXPECT_NE(queries.back().find("channel_type != 0 AND timestamp < 2000"), std::string::npos);

  // An unusable connection returns 0 (cleanup is best-effort and does not take
  // down the service) — an already-connected pool is not reconnected, so a
  // fresh pool is used to exercise the connect-failure path.
  fake_mysql::SetConnectShouldFail(true);
  MySQLMessageStore dead_store(
      std::make_shared<MySQLConnectionPool>(1, "h", 3306, "db", "u", "p"));
  EXPECT_EQ(dead_store.ExpireBefore(5000, 2000), 0u);
  fake_mysql::SetConnectShouldFail(false);

  // A failed DELETE likewise returns 0 and does not throw.
  fake_mysql::FailQueriesMatching("DELETE FROM messages");
  EXPECT_EQ(store.ExpireBefore(5000, 2000), 0u);
  fake_mysql::Reset();
}

TEST_F(HybridStoreTest, ExpireBeforeSweepsHotAndColdTiersPerChannelType) {
  ASSERT_TRUE(store_->Initialize());

  // The private window is longer (cutoff 1000 < normal cutoff 9000): old
  // private 500 falls inside the private window and is swept, new private 1500
  // is past the private window and kept; old guild 8000 predates the normal
  // cutoff 9000 and is swept.
  MessageData old_private = MakeMessage("m-old-p", "a|b", 500, "b");
  old_private.channel_type = 0;  // PRIVATE
  MessageData new_private = MakeMessage("m-new-p", "a|b", 1500, "b");
  new_private.channel_type = 0;
  MessageData old_guild = MakeMessage("m-old-g", "guild-1", 8000);
  old_guild.channel_type = 2;  // GUILD (non-0 uses the normal window)
  MessageData new_guild = MakeMessage("m-new-g", "guild-1", 9500);
  new_guild.channel_type = 2;
  for (const MessageData* m : {&old_private, &new_private, &old_guild, &new_guild}) {
    ASSERT_TRUE(store_->StoreMessage(*m));
  }

  fake_mysql::SetAffectedRows(2);  // cold-tier script: old private + old guild, two rows.
  // 2 hot-tier blobs + 2 cold-tier rows.
  EXPECT_EQ(store_->ExpireBefore(1000, 9000), 4u);

  EXPECT_EQ(redis_->ListDirect("chirp:chat:history:a|b").size(), 1u);
  EXPECT_EQ(redis_->ListDirect("chirp:chat:history:a|b")[0], new_private.SerializeAsString());
  EXPECT_EQ(redis_->ListDirect("chirp:chat:history:guild-1").size(), 1u);
  EXPECT_EQ(redis_->ListDirect("chirp:chat:history:guild-1")[0], new_guild.SerializeAsString());

  auto queries = fake_mysql::TakeQueries();
  ASSERT_FALSE(queries.empty());
  EXPECT_NE(queries.back().find("DELETE FROM messages"), std::string::npos);

  // Idempotence: sweeping again with the same cutoffs finds nothing to clear in the hot tier, and the cold tier returns 0 per script.
  fake_mysql::SetAffectedRows(0);
  EXPECT_EQ(store_->ExpireBefore(1000, 9000), 0u);
}

TEST_F(HybridStoreTest, ExpireBeforeKeepsEverythingWithZeroCutoffs) {
  ASSERT_TRUE(store_->Initialize());
  ASSERT_TRUE(store_->StoreMessage(MakeMessage("m1", "ch1", 1000)));

  // cutoff <= 0 = no cleanup for that class (the same semantics as the retention-window flag's default 0 = off, pushed down to storage).
  fake_mysql::SetAffectedRows(0);
  EXPECT_EQ(store_->ExpireBefore(0, 0), 0u);
  EXPECT_EQ(redis_->ListDirect("chirp:chat:history:ch1").size(), 1u);
}

TEST_F(HybridStoreTest, ExpireBeforeLeavesGarbageBlobsAlone) {
  ASSERT_TRUE(store_->Initialize());
  // An unparseable blob slipped into the history list (pushed straight into InMemoryRedis, without serialization).
  const std::string key = "chirp:chat:history:ch1";
  ASSERT_TRUE(store_->StoreMessage(MakeMessage("m1", "ch1", 1000)));
  redis_->Handle({"RPUSH", key, "garbage-blob"});
  ASSERT_EQ(redis_->ListDirect(key).size(), 2u);

  // The sweep skips the garbage blob and deletes only parsed expired entries
  // (m1 ts=1000 predates cutoff 1500); the garbage blob stays in place (the
  // retention window does no data cleaning).
  fake_mysql::SetAffectedRows(0);
  EXPECT_EQ(store_->ExpireBefore(1500, 1500), 1u);
  const auto blobs = redis_->ListDirect(key);
  ASSERT_EQ(blobs.size(), 1u);
  EXPECT_EQ(blobs[0], "garbage-blob");
}

TEST_F(HybridStoreTest, RetentionSweeperSweepsOnceWithResolvedRetention) {
  ASSERT_TRUE(store_->Initialize());
  MessageData old_guild = MakeMessage("m-old-g", "guild-1", 8000);
  old_guild.channel_type = 2;
  ASSERT_TRUE(store_->StoreMessage(old_guild));
  ASSERT_TRUE(store_->StoreMessage(MakeMessage("m-new", "guild-1", 9500)));

  // A non-owning shared_ptr (empty deleter; it does not steal ownership from the fixture, TearDown still belongs to the fixture).
  std::shared_ptr<HybridMessageStore> alias(store_.get(), [](HybridMessageStore*) {});
  chirp::chat::HistoryRetentionSweeper sweeper(io_, alias, /*other_retention_ms=*/1000,
                                               /*private_retention_ms=*/9000);
  fake_mysql::SetAffectedRows(1);
  // now = 10000 → normal cutoff 9000, private cutoff 1000 (the same verdict
  // surface as calling SweepOnce directly). Old guild 8000 < 9000 is swept; 9500 is kept.
  EXPECT_EQ(sweeper.SweepOnce(10000), 2u);  // 1 blob + 1 row
  EXPECT_EQ(redis_->ListDirect("chirp:chat:history:guild-1").size(), 1u);
}

TEST_F(HybridStoreTest, RetentionSweeperNoopWhenDisabled) {
  ASSERT_TRUE(store_->Initialize());
  ASSERT_TRUE(store_->StoreMessage(MakeMessage("m1", "ch1", 1000)));

  std::shared_ptr<HybridMessageStore> alias(store_.get(), [](HybridMessageStore*) {});
  chirp::chat::HistoryRetentionSweeper sweeper(io_, alias, /*other_retention_ms=*/0,
                                               /*private_retention_ms=*/0);
  fake_mysql::SetAffectedRows(0);
  EXPECT_EQ(sweeper.SweepOnce(10000), 0u);
  EXPECT_EQ(redis_->ListDirect("chirp:chat:history:ch1").size(), 1u);
  // Both retention windows at 0 → not even a DELETE is sent (zero I/O for the
  // default deployment); Start likewise detects disabled state and installs no
  // timer (io returns when idle, so it never hangs).
  fake_mysql::TakeQueries();  // drop the CREATE TABLE statements from Initialize.
  sweeper.Start();
  (void)io_.run_for(std::chrono::milliseconds(50));
  (void)sweeper.SweepOnce(10000);
  EXPECT_TRUE(fake_mysql::TakeQueries().empty());
}

TEST_F(HybridStoreTest, RetentionSweeperTimerLoopSweepsAndStops) {
  ASSERT_TRUE(store_->Initialize());
  MessageData old_guild = MakeMessage("m-old-g", "guild-1", 8000);
  old_guild.channel_type = 2;
  ASSERT_TRUE(store_->StoreMessage(old_guild));

  std::shared_ptr<HybridMessageStore> alias(store_.get(), [](HybridMessageStore*) {});
  chirp::chat::HistoryRetentionSweeper sweeper(io_, alias, /*other_retention_ms=*/1000,
                                               /*private_retention_ms=*/9000,
                                               /*interval_ms=*/10);
  fake_mysql::SetAffectedRows(1);
  sweeper.Start();
  sweeper.Start();  // idempotent: a repeated Start does not install a second timer chain.
  // The timer ticks every 10ms: the wall-clock cutoffs always hit the 1970
  // test messages (all expired), so the first tick empties the hot tier and
  // sends one DELETE to the cold tier.
  (void)io_.run_for(std::chrono::milliseconds(120));
  EXPECT_TRUE(redis_->ListDirect("chirp:chat:history:guild-1").empty());
  const auto queries = fake_mysql::TakeQueries();
  ASSERT_FALSE(queries.empty());
  EXPECT_NE(queries.back().find("DELETE FROM messages"), std::string::npos);

  sweeper.Stop();
  // Drain the cancellation's strand post: the pending wait takes the stop arm with an ec callback (no rescheduling).
  (void)io_.run_for(std::chrono::milliseconds(50));
}

TEST_F(HybridStoreTest, RetentionSweeperStopBeforeFirstRunCancelsSchedule) {
  ASSERT_TRUE(store_->Initialize());
  ASSERT_TRUE(store_->StoreMessage(MakeMessage("m1", "ch1", 1000)));

  std::shared_ptr<HybridMessageStore> alias(store_.get(), [](HybridMessageStore*) {});
  chirp::chat::HistoryRetentionSweeper sweeper(io_, alias, /*other_retention_ms=*/1000,
                                               /*private_retention_ms=*/1000,
                                               /*interval_ms=*/10);
  fake_mysql::SetAffectedRows(1);
  fake_mysql::TakeQueries();  // drop the CREATE TABLE statements from Initialize.
  // Stop is queued after Start's strand post but before io runs: by the time
  // ScheduleNextRun executes, running_ is already false → early-return arm,
  // no timer installed and zero cleanup (shutdown race).
  sweeper.Start();
  sweeper.Stop();
  (void)io_.run_for(std::chrono::milliseconds(50));
  EXPECT_EQ(redis_->ListDirect("chirp:chat:history:ch1").size(), 1u);
  EXPECT_TRUE(fake_mysql::TakeQueries().empty());
}

TEST_F(HybridStoreTest, RetentionSweeperAsymmetricWindowsUseOwnCutoff) {
  ASSERT_TRUE(store_->Initialize());
  // One window disabled: normal window 0 (off) + private window 9000ms — only the private cutoff takes effect.
  MessageData old_private = MakeMessage("m-old-p", "a|b", 500);
  old_private.channel_type = 0;  // PRIVATE
  MessageData fresh_guild = MakeMessage("m-fresh-g", "guild-1", 9500);
  fresh_guild.channel_type = 2;  // GUILD (non-0 uses the normal window)
  ASSERT_TRUE(store_->StoreMessage(old_private));
  ASSERT_TRUE(store_->StoreMessage(fresh_guild));

  std::shared_ptr<HybridMessageStore> alias(store_.get(), [](HybridMessageStore*) {});
  chirp::chat::HistoryRetentionSweeper sweeper(io_, alias, /*other_retention_ms=*/0,
                                               /*private_retention_ms=*/9000);
  fake_mysql::SetAffectedRows(1);
  // now = 10000 → private cutoff 1000 (old private 500 swept), normal cutoff 0 (9500 kept).
  EXPECT_EQ(sweeper.SweepOnce(10000), 2u);  // 1 blob + 1 cold-tier row
  EXPECT_EQ(redis_->ListDirect("chirp:chat:history:a|b").size(), 0u);
  EXPECT_EQ(redis_->ListDirect("chirp:chat:history:guild-1").size(), 1u);

  // The reverse: normal window 1000ms + private window 0 (off) — no private message is swept, the old guild is.
  MessageData fresh_private = MakeMessage("m-fresh-p", "c|d", 500);
  fresh_private.channel_type = 0;
  MessageData old_guild = MakeMessage("m-old-g", "guild-2", 8000);
  old_guild.channel_type = 2;
  ASSERT_TRUE(store_->StoreMessage(fresh_private));
  ASSERT_TRUE(store_->StoreMessage(old_guild));

  chirp::chat::HistoryRetentionSweeper reverse(io_, alias, /*other_retention_ms=*/1000,
                                               /*private_retention_ms=*/0);
  fake_mysql::SetAffectedRows(1);
  EXPECT_EQ(reverse.SweepOnce(10000), 2u);
  EXPECT_EQ(redis_->ListDirect("chirp:chat:history:c|d").size(), 1u);
  EXPECT_EQ(redis_->ListDirect("chirp:chat:history:guild-2").size(), 0u);
}

TEST_F(PaginatedRetrieverTest, DeserializeSinglePipeYieldsEmptyCursor) {
  // pos2 == npos: the compound `pos1 != npos && pos2 != npos` fails on the
  // second arm; the token stays default (cursor empty → !IsValid).
  auto partial = chirp::chat::PaginatedHistoryRetriever::PageToken::Deserialize("a|b");
  EXPECT_FALSE(partial.IsValid());
  EXPECT_TRUE(partial.cursor.empty());
  // And the no-pipe arm (already covered by "garbage").
}

TEST_F(PaginatedRetrieverTest, GetTimeRangeOutsideAllMessagesIsEmpty) {
  ASSERT_TRUE(store_->Initialize());
  store_->StoreMessage(MakeMessage("m1", "ch", 1000));
  store_->StoreMessage(MakeMessage("m2", "ch", 2000));

  PaginatedHistoryRetriever retriever(store_);
  // Range entirely after every message: both compare arms fail every row.
  EXPECT_TRUE(retriever.GetTimeRange("ch", 0, 5000, 6000, 10).empty());
  // Range entirely before every message.
  EXPECT_TRUE(retriever.GetTimeRange("ch", 0, 1, 10, 10).empty());
}

TEST_F(PaginatedRetrieverTest, GetTimeRangeUsesInclusiveBoundaries) {
  ASSERT_TRUE(store_->Initialize());
  store_->StoreMessage(MakeMessage("m1", "ch", 1000));
  store_->StoreMessage(MakeMessage("m2", "ch", 2000));
  store_->StoreMessage(MakeMessage("m3", "ch", 3000));

  PaginatedHistoryRetriever retriever(store_);
  // Inclusive start: the row exactly at start_timestamp is kept; the row
  // before it is the only miss on `>= start`.
  auto ranged = retriever.GetTimeRange("ch", 0, 2000, 6000, 10);
  ASSERT_EQ(ranged.size(), 2u);
  EXPECT_EQ(ranged[0].message_id, "m2");
  EXPECT_EQ(ranged[1].message_id, "m3");

  // end_timestamp <= 0 disables GetHistory's before_timestamp pre-filter, so
  // every row reaches line 171. Then `ts >= start && ts <= end` takes the
  // true/false arm (row after start but after end=0).
  auto past_end = retriever.GetTimeRange("ch", 0, 1500, 0, 10);
  EXPECT_TRUE(past_end.empty());
}

}  // namespace
