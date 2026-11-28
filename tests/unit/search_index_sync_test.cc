// MessageIndexSync unit tests (message_search batch): full backfill, tail
// incremental pump, and query cross-checks on a fake MySQL (FetchMessageFacts).
#include <gtest/gtest.h>

#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <unistd.h>

#include <asio.hpp>

#include "fake_mysql.h"
#include "index_sync.h"
#include "message_search_index.h"
#include "mysql_message_store.h"

namespace {

using chirp::search::MessageIndexSync;
using chirp::search::MessageSearchIndex;
using chirp::chat::MySQLConnectionPool;
namespace fake_mysql = chirp_test::fake_mysql;

class SearchIndexSyncTest : public ::testing::Test {
 protected:
  void SetUp() override {
    fake_mysql::Reset();
    path_ = "/tmp/chirp_search_sync_test_" +
            std::to_string(static_cast<long>(::getpid())) + ".db";
    std::remove(path_.c_str());
    std::remove((path_ + "-wal").c_str());
    std::remove((path_ + "-shm").c_str());
    ASSERT_TRUE(index_.Open(path_, &err_)) << err_;
    pool_ = std::make_unique<MySQLConnectionPool>(1, "h", 3306, "db", "u", "p");
    sync_ = std::make_unique<MessageIndexSync>(index_, *pool_);
  }

  void TearDown() override {
    sync_.reset();
    pool_.reset();
    std::remove(path_.c_str());
    std::remove((path_ + "-wal").c_str());
    std::remove((path_ + "-shm").c_str());
  }

  // One row of the messages table (column order: id, message_id, channel_id,
  // channel_type, msg_type, timestamp, content — aligned with IngestBatch's
  // SELECT). The fake does not parse WHERE, so scripted rows are the result
  // "after WHERE filtering".
  std::vector<std::optional<std::string>> Row(const char* id, const char* message_id,
                                              const char* content, const char* ts) {
    return {std::optional<std::string>(id), std::optional<std::string>(message_id),
            std::optional<std::string>("world"), std::optional<std::string>("1"),
            std::optional<std::string>("1"), std::optional<std::string>(ts),
            std::optional<std::string>(content)};
  }

  std::string path_;
  std::string err_;
  MessageSearchIndex index_;
  std::unique_ptr<MySQLConnectionPool> pool_;
  std::unique_ptr<MessageIndexSync> sync_;
};

TEST_F(SearchIndexSyncTest, BackfillIngestsBatchesUntilDrained) {
  // Two rows per batch: the first batch is full and triggers another tick,
  // the second is short and stops (exactly Backfill's "drained" criterion path).
  fake_mysql::PushRows({Row("1", "m1", "你好世界", "100"), Row("2", "m2", "second", "101")});
  fake_mysql::PushRows({Row("3", "m3", "third", "102")});
  int64_t indexed = 0;
  ASSERT_TRUE(sync_->Backfill(&indexed, &err_, /*batch=*/2)) << err_;
  EXPECT_EQ(indexed, 3);
  EXPECT_EQ(sync_->last_id(), 3u);
  EXPECT_EQ(index_.DocumentCount(), 3);

  // Chinese is ingested "one token per character": substring keywords can hit.
  MessageSearchIndex::Query q;
  q.keyword = "好世";
  q.limit = 10;
  const auto r = index_.Search(q, &err_);
  ASSERT_EQ(r.hits.size(), 1u);
  EXPECT_EQ(r.hits[0].message_id, "m1");
}

TEST_F(SearchIndexSyncTest, BackfillSkipsMalformedRows) {
  // Malformed rows do not stall the tail (all three of IngestBatch's defense
  // lines get exercised). Note the fake's column count = the maximum width of
  // the scripted rows in a batch: a narrow row is padded with NULL (FetchResults
  // turns NULL into the "NULL" string), so the "short row" defense can only be
  // triggered when short rows batch alone.
  // Batch 1: only 2-column short rows → row.size()<7 defense, all skipped and
  // the cursor does not move.
  fake_mysql::PushRows({
      {std::optional<std::string>("1"), std::optional<std::string>("only-two-cols")},
      {std::optional<std::string>("2"), std::optional<std::string>("m-short-but-plausible")},
  });
  int64_t indexed = 0;
  ASSERT_TRUE(sync_->Backfill(&indexed, &err_, /*batch=*/10)) << err_;
  EXPECT_EQ(indexed, 0);
  EXPECT_EQ(sync_->last_id(), 0u);

  // Batch 2: among 7-column rows, an empty message_id and id=0 each skip one
  // row; the good row is indexed as usual.
  fake_mysql::PushRows({
      Row("2", "", "no message id", "100"),
      Row("0", "zero-id", "zero rowid", "101"),
      Row("3", "m3", "good row", "102"),
  });
  ASSERT_TRUE(sync_->Backfill(&indexed, &err_, /*batch=*/10)) << err_;
  EXPECT_EQ(indexed, 1);
  EXPECT_EQ(sync_->last_id(), 3u);  // the cursor is advanced only by good rows
  EXPECT_EQ(index_.DocumentCount(), 1);
}

TEST_F(SearchIndexSyncTest, IngestFailsWhenIndexClosed) {
  // Index not open: IndexMessage fails → ingestion fails with the error carried
  // out (no rows silently swallowed).
  MessageSearchIndex closed_index;
  MessageIndexSync closed_sync(closed_index, *pool_);
  fake_mysql::PushRows({Row("1", "m1", "x", "100")});
  int64_t indexed = 0;
  std::string ingest_err;
  EXPECT_FALSE(closed_sync.Backfill(&indexed, &ingest_err, /*batch=*/10));
  EXPECT_NE(ingest_err.find("index insert failed"), std::string::npos) << ingest_err;
  EXPECT_EQ(indexed, 0);
}

TEST_F(SearchIndexSyncTest, BackfillIngestSqlCarriesRecallFilter) {
  // The fake does not parse WHERE, so the recall filter can only be verified in
  // the SQL text: every ingest statement carries is_recalled=0 (the guarantee
  // point that recalled messages do not enter the index).
  fake_mysql::PushRows({Row("1", "m1", "live", "100")});
  int64_t indexed = 0;
  ASSERT_TRUE(sync_->Backfill(&indexed, &err_, /*batch=*/10)) << err_;
  const auto queries = fake_mysql::TakeQueries();
  ASSERT_FALSE(queries.empty());
  for (const auto& sql : queries) {
    if (sql.find("SELECT id, message_id") == 0) {
      EXPECT_NE(sql.find("is_recalled = 0"), std::string::npos) << sql;
    }
  }
}

TEST_F(SearchIndexSyncTest, PumpTailAdvancesCursorIncrementally) {
  fake_mysql::PushRows({Row("1", "m1", "first", "100")});
  ASSERT_TRUE(sync_->PumpTail(&err_, /*batch=*/10)) << err_;
  EXPECT_EQ(sync_->last_id(), 1u);

  // After new messages are stored, pump once more: only consume the increment above the cursor.
  fake_mysql::PushRows({Row("2", "m2", "second", "101"), Row("3", "m3", "third", "102")});
  ASSERT_TRUE(sync_->PumpTail(&err_, /*batch=*/10)) << err_;
  EXPECT_EQ(sync_->last_id(), 3u);
  EXPECT_EQ(index_.DocumentCount(), 3);
  EXPECT_EQ(sync_->indexed_total(), 3);
}

TEST_F(SearchIndexSyncTest, MysqlFailureFailsAndKeepsCursor) {
  ASSERT_TRUE(sync_->PumpTail(&err_, /*batch=*/10)) << err_;
  fake_mysql::PushQueryError("server gone away");
  std::string pump_err;
  EXPECT_FALSE(sync_->PumpTail(&pump_err, /*batch=*/10));
  EXPECT_FALSE(pump_err.empty());
  // The cursor does not move: the next tick retries the same batch.
  EXPECT_EQ(sync_->last_id(), 0u);
}

TEST_F(SearchIndexSyncTest, IngestFailsWhenMysqlConnectUnavailable) {
  // First drain the connection pre-created by the pool at construction (its
  // connect succeeded before the failure flag was set), so the ingest tick gets
  // no new connection and fails closed (the connection arm, not the query arm).
  pool_->GetConnection();
  fake_mysql::SetConnectShouldFail(true);
  std::string pump_err;
  EXPECT_FALSE(sync_->PumpTail(&pump_err, /*batch=*/10));
  EXPECT_NE(pump_err.find("mysql connection unavailable"), std::string::npos) << pump_err;
  EXPECT_EQ(sync_->last_id(), 0u);
}

TEST_F(SearchIndexSyncTest, FactsQueryErrorFails) {
  fake_mysql::PushQueryError("facts query blew up");
  std::map<std::string, MessageIndexSync::MessageFact> facts;
  std::string facts_err;
  EXPECT_FALSE(sync_->FetchMessageFacts({"m1"}, &facts, &facts_err));
  EXPECT_NE(facts_err.find("mysql facts query failed"), std::string::npos) << facts_err;
  EXPECT_TRUE(facts.empty());
}

TEST_F(SearchIndexSyncTest, FactsShortRowSkipped) {
  // A 2-column scripted row (column count = maximum width within a batch, here
  // 2): the short-row defense skips it and it does not enter the result.
  fake_mysql::PushRows({{std::optional<std::string>("m1"),
                         std::optional<std::string>("alice")}});
  std::map<std::string, MessageIndexSync::MessageFact> facts;
  ASSERT_TRUE(sync_->FetchMessageFacts({"m1"}, &facts, &err_)) << err_;
  EXPECT_TRUE(facts.empty());
}

TEST_F(SearchIndexSyncTest, FetchMessageFactsReturnsRowSlice) {
  fake_mysql::PushRows({{std::optional<std::string>("m1"),
                         std::optional<std::string>("alice"),
                         std::optional<std::string>("0"),
                         std::optional<std::string>("bob"),
                         std::optional<std::string>("0"),
                         std::optional<std::string>("edited content")},
                        {std::optional<std::string>("m2"),
                         std::optional<std::string>("carol"),
                         std::optional<std::string>("2"),
                         std::optional<std::string>(),
                         std::optional<std::string>("1"),
                         std::optional<std::string>("gone")}});
  std::map<std::string, MessageIndexSync::MessageFact> facts;
  ASSERT_TRUE(sync_->FetchMessageFacts({"m1", "m2", "m-missing"}, &facts, &err_)) << err_;
  ASSERT_EQ(facts.size(), 2u);
  EXPECT_EQ(facts["m1"].sender_id, "alice");
  EXPECT_EQ(facts["m1"].sender_kind, 0);
  EXPECT_EQ(facts["m1"].receiver_id, "bob");
  EXPECT_FALSE(facts["m1"].recalled);
  EXPECT_EQ(facts["m1"].content, "edited content");
  EXPECT_TRUE(facts["m2"].recalled);
  EXPECT_EQ(facts["m2"].sender_kind, 2);
  // NULL receiver_id becomes an empty string (FetchResults' NULL translation), no crash.
  EXPECT_EQ(facts["m2"].receiver_id, "NULL");
}

TEST_F(SearchIndexSyncTest, FetchMessageFactsEmptyInputShortCircuits) {
  std::map<std::string, MessageIndexSync::MessageFact> facts;
  ASSERT_TRUE(sync_->FetchMessageFacts({}, &facts, &err_));
  EXPECT_TRUE(facts.empty());
  // Empty input should not touch MySQL: the query log is empty.
  EXPECT_TRUE(fake_mysql::TakeQueries().empty());
}

TEST_F(SearchIndexSyncTest, FetchMessageFactsMysqlDownFails) {
  // First drain the connection pre-created by the pool at construction (its
  // connect succeeded before the failure flag was set), so the next
  // GetConnection takes the create-new path and hits SetConnectShouldFail.
  pool_->GetConnection();
  fake_mysql::SetConnectShouldFail(true);
  std::map<std::string, MessageIndexSync::MessageFact> facts;
  std::string facts_err;
  EXPECT_FALSE(sync_->FetchMessageFacts({"m1"}, &facts, &facts_err));
  EXPECT_FALSE(facts_err.empty());
}

}  // namespace
