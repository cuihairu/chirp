// MessageSearchIndex unit tests (message_search batch): real SQLite (a /tmp temp
// DB) covering indexing, retrieval, filtering, cursor paging, idempotent
// overwrite, and delete self-healing.
#include <gtest/gtest.h>

#include <cstdio>
#include <string>
#include <unistd.h>

#include <sqlite3.h>

#include "message_search_index.h"
#include "text_segmenter.h"

namespace {

using chirp::search::MessageSearchIndex;

std::string TmpIndexPath(const std::string& tag) {
  return "/tmp/chirp_search_index_test_" + tag + "_" +
         std::to_string(static_cast<long>(::getpid())) + ".db";
}

MessageSearchIndex::Input MakeInput(const std::string& id, const std::string& channel,
                                    int channel_type, int64_t ts,
                                    const std::string& content, int msg_type = 1) {
  MessageSearchIndex::Input in;
  in.message_id = id;
  in.channel_id = channel;
  in.channel_type = channel_type;
  in.msg_type = msg_type;
  in.timestamp = ts;
  in.content = content;
  return in;
}

class SearchIndexTest : public ::testing::Test {
 protected:
  void SetUp() override {
    path_ = TmpIndexPath("main");
    std::remove(path_.c_str());
    std::remove((path_ + "-wal").c_str());
    std::remove((path_ + "-shm").c_str());
    ASSERT_TRUE(index_.Open(path_, &err_)) << err_;
  }

  void TearDown() override {
    std::remove(path_.c_str());
    std::remove((path_ + "-wal").c_str());
    std::remove((path_ + "-shm").c_str());
  }

  // Runs raw SQL against the DB file behind the index (via a second connection)
  // to simulate external modification/corruption — the index connection relies
  // on SQLite's schema-version detection to recompile before the next statement.
  void RawExec(const std::string& sql) {
    sqlite3* raw = nullptr;
    ASSERT_EQ(sqlite3_open(path_.c_str(), &raw), SQLITE_OK);
    char* msg = nullptr;
    const int rc = sqlite3_exec(raw, sql.c_str(), nullptr, nullptr, &msg);
    const std::string msg_text = msg != nullptr ? msg : "";
    sqlite3_free(msg);
    ASSERT_EQ(rc, SQLITE_OK) << msg_text;
    ASSERT_EQ(sqlite3_close(raw), SQLITE_OK);
  }

  std::string path_;
  std::string err_;
  MessageSearchIndex index_;
};

TEST_F(SearchIndexTest, OpenIsIdempotentGuarded) {
  MessageSearchIndex second;
  ASSERT_TRUE(second.Open(TmpIndexPath("second"), &err_)) << err_;
  // Repeated Open on the same instance is refused (connection already exists).
  std::string again_err;
  EXPECT_FALSE(index_.Open(path_, &again_err));
  EXPECT_EQ(index_.DocumentCount(), 0);
}

TEST_F(SearchIndexTest, IndexAndSearchChineseSubstring) {
  ASSERT_TRUE(index_.IndexMessage(
      MakeInput("m1", "world", 1, 100, "今天天气不错"), &err_)) << err_;
  ASSERT_TRUE(index_.IndexMessage(
      MakeInput("m2", "world", 1, 110, "明天会更好"), &err_)) << err_;

  MessageSearchIndex::Query q;
  q.keyword = "天气";
  q.limit = 10;
  const MessageSearchIndex::QueryResult r = index_.Search(q, &err_);
  EXPECT_TRUE(err_.empty()) << err_;
  ASSERT_EQ(r.hits.size(), 1u);
  EXPECT_EQ(r.hits[0].message_id, "m1");
  EXPECT_EQ(r.hits[0].channel_id, "world");
  EXPECT_EQ(r.hits[0].timestamp, 100);
  EXPECT_FALSE(r.has_more);
}

TEST(SearchIndexStandalone, LatinSearchIsCaseFoldedWordMatch) {
  MessageSearchIndex index;
  std::string err;
  const std::string path = TmpIndexPath("latin");
  std::remove(path.c_str());
  ASSERT_TRUE(index.Open(path, &err)) << err;
  ASSERT_TRUE(index.IndexMessage(MakeInput("m1", "world", 1, 1, "Hello World"), &err));
  ASSERT_TRUE(index.IndexMessage(MakeInput("m2", "world", 1, 2, "yellow journalism"), &err));
  MessageSearchIndex::Query q;
  q.keyword = "hello";
  q.limit = 10;
  const auto r = index.Search(q, &err);
  EXPECT_EQ(r.hits.size(), 1u);
  EXPECT_EQ(r.hits[0].message_id, "m1");
  std::remove(path.c_str());
}

TEST_F(SearchIndexTest, ChannelScopeAndTypeFilter) {
  ASSERT_TRUE(index_.IndexMessage(MakeInput("m1", "c1", 1, 100, "alpha"), &err_));
  ASSERT_TRUE(index_.IndexMessage(MakeInput("m2", "c2", 1, 101, "alpha"), &err_));
  // m3 is in the same channel as m1 (c1) but has msg_type=2: the discriminating sample for type filtering.
  ASSERT_TRUE(index_.IndexMessage(MakeInput("m3", "c1", 1, 102, "alpha", 2), &err_));

  MessageSearchIndex::Query q;
  q.keyword = "alpha";
  q.channel_id = "c1";
  q.limit = 10;
  auto r = index_.Search(q, &err_);
  ASSERT_EQ(r.hits.size(), 2u);
  EXPECT_EQ(r.hits[0].message_id, "m3");  // descending timestamp
  EXPECT_EQ(r.hits[1].message_id, "m1");

  MessageSearchIndex::Query typed;
  typed.keyword = "alpha";
  typed.channel_id = "c1";
  typed.content_types = {2};
  typed.limit = 10;
  r = index_.Search(typed, &err_);
  ASSERT_EQ(r.hits.size(), 1u);
  EXPECT_EQ(r.hits[0].message_id, "m3");
}

TEST_F(SearchIndexTest, CursorPaginationAndHasMore) {
  for (int i = 0; i < 5; ++i) {
    ASSERT_TRUE(index_.IndexMessage(
        MakeInput("m" + std::to_string(i), "c", 1, 100 + i, "hit"), &err_));
  }
  MessageSearchIndex::Query q;
  q.keyword = "hit";
  q.limit = 2;
  auto page1 = index_.Search(q, &err_);
  // When has_more is set, the limit+1-th row (boundary sample) is included:
  // the paging cursor must advance from it, otherwise the next page overlaps this one.
  ASSERT_EQ(page1.hits.size(), 3u);
  EXPECT_EQ(page1.hits[0].message_id, "m4");
  EXPECT_EQ(page1.hits[1].message_id, "m3");
  EXPECT_EQ(page1.hits[2].message_id, "m2");
  EXPECT_TRUE(page1.has_more);

  MessageSearchIndex::Query page2q;
  page2q.keyword = "hit";
  page2q.limit = 2;
  page2q.before_timestamp = page1.hits.back().timestamp;
  page2q.before_message_id = page1.hits.back().message_id;
  const auto page2 = index_.Search(page2q, &err_);
  // Remainder under limit+1: hits are exactly the remainder (2), has_more=false.
  ASSERT_EQ(page2.hits.size(), 2u);
  EXPECT_EQ(page2.hits[0].message_id, "m1");
  EXPECT_EQ(page2.hits[1].message_id, "m0");
  EXPECT_FALSE(page2.has_more);

  // A fully consumed page has no boundary sample: hits are exactly the remainder.
  MessageSearchIndex::Query page3q;
  page3q.keyword = "hit";
  page3q.limit = 2;
  page3q.before_timestamp = page2.hits[0].timestamp;
  page3q.before_message_id = page2.hits[0].message_id;
  const auto page3 = index_.Search(page3q, &err_);
  ASSERT_EQ(page3.hits.size(), 1u);
  EXPECT_EQ(page3.hits[0].message_id, "m0");
  EXPECT_FALSE(page3.has_more);
}

TEST_F(SearchIndexTest, ReindexIsIdempotentOverwrite) {
  ASSERT_TRUE(index_.IndexMessage(MakeInput("m1", "c", 1, 100, "old text"), &err_));
  // A re-delivered same id (the tail pump may feed it twice): after updating
  // the content the old word no longer matches and the new word does, and
  // DocumentCount does not grow.
  ASSERT_TRUE(index_.IndexMessage(MakeInput("m1", "c", 1, 100, "new text"), &err_));
  EXPECT_EQ(index_.DocumentCount(), 1);

  MessageSearchIndex::Query old_q;
  old_q.keyword = "old";
  old_q.limit = 10;
  EXPECT_EQ(index_.Search(old_q, &err_).hits.size(), 0u);

  MessageSearchIndex::Query new_q;
  new_q.keyword = "new";
  new_q.limit = 10;
  const auto r = index_.Search(new_q, &err_);
  ASSERT_EQ(r.hits.size(), 1u);
  EXPECT_EQ(r.hits[0].message_id, "m1");
}

TEST_F(SearchIndexTest, DeleteRemovesAndToleratesRepeat) {
  ASSERT_TRUE(index_.IndexMessage(MakeInput("m1", "c", 1, 100, "gone"), &err_));
  EXPECT_EQ(index_.DocumentCount(), 1);
  ASSERT_TRUE(index_.DeleteMessage("m1", &err_));
  // The self-healing path allows repeated deletes: silently succeeds when absent.
  ASSERT_TRUE(index_.DeleteMessage("m1", &err_));
  EXPECT_EQ(index_.DocumentCount(), 0);

  MessageSearchIndex::Query q;
  q.keyword = "gone";
  q.limit = 10;
  EXPECT_EQ(index_.Search(q, &err_).hits.size(), 0u);
}

TEST_F(SearchIndexTest, OversizedContentSkipsWithoutBreakingTail) {
  // A >4MiB body is not indexed but is treated as success (the tail pump must not be wedged by one malformed row).
  MessageSearchIndex::Input big = MakeInput("big", "c", 1, 1, "");
  big.content.assign(4 * 1024 * 1024 + 1, 'x');
  EXPECT_TRUE(index_.IndexMessage(big, &err_));
  EXPECT_EQ(index_.DocumentCount(), 0);
}

TEST_F(SearchIndexTest, EmptyKeywordFailsQuery) {
  MessageSearchIndex::Query q;
  q.keyword = "。。。";
  q.limit = 10;
  const auto r = index_.Search(q, &err_);
  EXPECT_FALSE(err_.empty());
  EXPECT_TRUE(r.hits.empty());
}

TEST_F(SearchIndexTest, PersistsAcrossReopen) {
  ASSERT_TRUE(index_.IndexMessage(MakeInput("m1", "c", 1, 100, "persist 你"), &err_));
  MessageSearchIndex reopened;
  ASSERT_TRUE(reopened.Open(path_, &err_)) << err_;
  MessageSearchIndex::Query q;
  q.keyword = "persist";
  q.limit = 10;
  const auto r = reopened.Search(q, &err_);
  ASSERT_EQ(r.hits.size(), 1u);
  EXPECT_EQ(r.hits[0].message_id, "m1");
}

TEST(SearchIndexClosed, OperationsOnUnopenedIndexFailSoft) {
  MessageSearchIndex index;
  std::string err;
  EXPECT_FALSE(index.IndexMessage(MakeInput("m", "c", 1, 1, "x"), &err));
  EXPECT_FALSE(index.DeleteMessage("m", &err));
  const auto r = index.Search(MessageSearchIndex::Query{}, &err);
  EXPECT_TRUE(r.hits.empty());
  EXPECT_EQ(index.DocumentCount(), 0);
}

TEST(SearchIndexOpenFailure, DirectoryPathFailsOpen) {
  MessageSearchIndex index;
  std::string err;
  EXPECT_FALSE(index.Open("/tmp", &err));
  EXPECT_FALSE(err.empty());
}

TEST(SearchIndexOpenFailure, CorruptDatabaseFailsOpen) {
  // Non-SQLite garbage bytes: open succeeds lazily and the schema statement
  // reports "file is not a database" at prepare/step — covering Open's failure
  // path and Stmt::Run's error branch.
  const std::string path = TmpIndexPath("corrupt");
  {
    std::FILE* f = std::fopen(path.c_str(), "wb");
    ASSERT_NE(f, nullptr);
    for (int i = 0; i < 512; ++i) {
      std::fputc('A' + (i % 26), f);
    }
    std::fclose(f);
  }
  MessageSearchIndex index;
  std::string err;
  EXPECT_FALSE(index.Open(path, &err));
  EXPECT_FALSE(err.empty());
  std::remove(path.c_str());
  std::remove((path + "-wal").c_str());
  std::remove((path + "-shm").c_str());
}

// ---- External tampering defense (a second connection changes the schema /
// drops shadow tables): the DB file is not touched only by this process, so
// every prepare/step failure arm of the statement family must "report the
// error and roll back, leaving no half-written document". ----

TEST_F(SearchIndexTest, IndexMessageStepFailureRollsBack) {
  // With a seed: the in-connection schema cache is stale, so the del statement
  // prepares and only hits the truly missing table at step — the error comes
  // out of Run, the transaction rolls back, and no half-written new document
  // remains in the map table.
  ASSERT_TRUE(index_.IndexMessage(MakeInput("m1", "c", 1, 100, "seed"), &err_));
  RawExec("DROP TABLE message_fts");
  std::string tamper_err;
  EXPECT_FALSE(index_.IndexMessage(MakeInput("m2", "c", 1, 101, "x"), &tamper_err));
  EXPECT_NE(tamper_err.find("sqlite step"), std::string::npos) << tamper_err;
  EXPECT_EQ(index_.DocumentCount(), 1);
}

TEST_F(SearchIndexTest, IndexMessageFailsWhenFtsLosesColumns) {
  RawExec("DROP TABLE message_fts");
  RawExec("CREATE VIRTUAL TABLE message_fts USING fts5(content)");
  // The del stage deletes by rowid alone (still valid on the new table), but the mirrored columns named by INSERT no longer exist.
  std::string tamper_err;
  EXPECT_FALSE(index_.IndexMessage(MakeInput("m1", "c", 1, 100, "x"), &tamper_err));
  EXPECT_NE(tamper_err.find("sqlite prepare insert fts"), std::string::npos) << tamper_err;
}

TEST_F(SearchIndexTest, IndexMessageFailsWhenMapLosesColumn) {
  RawExec("DROP TABLE message_map");
  RawExec("CREATE TABLE message_map(message_id TEXT PRIMARY KEY)");
  // del_map still compiles as a delete by PK, but the fts_row column named by ins_map no longer exists.
  std::string tamper_err;
  EXPECT_FALSE(index_.IndexMessage(MakeInput("m1", "c", 1, 100, "x"), &tamper_err));
  // The in-connection schema cache still holds the old table at the del stage:
  // ins_map prepares and only hits "no such column: fts_row" at step.
  EXPECT_NE(tamper_err.find("sqlite step"), std::string::npos) << tamper_err;
  EXPECT_NE(tamper_err.find("no such column"), std::string::npos) << tamper_err;
}

TEST_F(SearchIndexTest, IndexMessageFailsOnMapConstraint) {
  RawExec("DROP TABLE message_map");
  RawExec("CREATE TABLE message_map(message_id TEXT PRIMARY KEY,"
          " fts_row INTEGER NOT NULL, extra TEXT NOT NULL)");
  // All statements compile; ins_map hits the NOT NULL constraint at step (Stmt::Run error arm).
  std::string tamper_err;
  EXPECT_FALSE(index_.IndexMessage(MakeInput("m1", "c", 1, 100, "x"), &tamper_err));
  EXPECT_NE(tamper_err.find("sqlite step"), std::string::npos) << tamper_err;
}

TEST_F(SearchIndexTest, IndexMessageFailsWhenFtsDataShadowDropped) {
  ASSERT_TRUE(index_.IndexMessage(MakeInput("m1", "c", 1, 100, "seed"), &err_));
  RawExec("DROP TABLE message_fts_data");
  // The del statement compiles; at step the missing FTS5 shadow data reports malformed.
  std::string tamper_err;
  EXPECT_FALSE(index_.IndexMessage(MakeInput("m2", "c", 1, 101, "x"), &tamper_err));
  EXPECT_NE(tamper_err.find("sqlite step"), std::string::npos) << tamper_err;
}

TEST_F(SearchIndexTest, IndexMessageFailsWhenFtsInsertSteps) {
  // The step-failure arm of ins_fts: replace message_fts with an ordinary table
  // that has all the columns but a CHECK constraint (all INSERT-named columns
  // exist, so prepare passes) and bs=101 hits the CHECK — the same pattern as
  // the NOT NULL injection for ins_map (IndexMessageFailsOnMapConstraint).
  // With a seed: del by rowid succeeds, the error lands in ins_fts.step, and
  // the transaction rolls back without leaving a half-written row.
  ASSERT_TRUE(index_.IndexMessage(MakeInput("m1", "c", 1, 100, "seed"), &err_));
  RawExec("DROP TABLE message_fts");
  RawExec("CREATE TABLE message_fts(content TEXT, message_id TEXT,"
          " channel_id TEXT, channel_type INTEGER, msg_type INTEGER,"
          " timestamp INTEGER, CHECK(timestamp > 1000))");
  std::string tamper_err;
  EXPECT_FALSE(index_.IndexMessage(MakeInput("m2", "c", 1, 101, "x"), &tamper_err));
  EXPECT_NE(tamper_err.find("sqlite step"), std::string::npos) << tamper_err;
  EXPECT_EQ(index_.DocumentCount(), 1);
}

TEST_F(SearchIndexTest, DeleteMessageFailsWhenMapDropped) {
  // del_fts's subquery references message_map; the in-connection schema cache
  // makes the error land at step (the observed behavior of linked sqlite), and
  // the delete fails closed.
  RawExec("DROP TABLE message_map");
  std::string tamper_err;
  EXPECT_FALSE(index_.DeleteMessage("m1", &tamper_err));
  EXPECT_NE(tamper_err.find("sqlite step"), std::string::npos) << tamper_err;
  EXPECT_NE(tamper_err.find("no such table"), std::string::npos) << tamper_err;
}

TEST_F(SearchIndexTest, SearchFailsOnTamperedFts) {
  ASSERT_TRUE(index_.IndexMessage(MakeInput("m1", "c", 1, 100, "needle"), &err_));
  RawExec("DROP TABLE message_fts_data");
  MessageSearchIndex::Query q;
  q.keyword = "needle";
  q.limit = 10;
  std::string search_err;
  const auto r = index_.Search(q, &search_err);
  EXPECT_TRUE(r.hits.empty());
  EXPECT_FALSE(search_err.empty()) << search_err;
}

TEST_F(SearchIndexTest, SearchFailsWhenFtsDropped) {
  // The virtual table itself is dropped: retrieval reports no such table at
  // step (in-connection schema cache behavior), so the result is cleared with
  // an error rather than a partial answer.
  RawExec("DROP TABLE message_fts");
  MessageSearchIndex::Query q;
  q.keyword = "needle";
  q.limit = 10;
  std::string search_err;
  const auto r = index_.Search(q, &search_err);
  EXPECT_TRUE(r.hits.empty());
  EXPECT_NE(search_err.find("sqlite search step"), std::string::npos) << search_err;
  EXPECT_NE(search_err.find("no such table"), std::string::npos) << search_err;
}

TEST_F(SearchIndexTest, SearchFailsWhenFtsLosesColumns) {
  // The virtual table is rebuilt with only content left: the mirrored columns
  // resolve at the search's step stage (the observed in-connection schema
  // cache behavior — unlike INSERT's prepare-stage column parsing), reporting
  // no such column with the result cleared plus an error, never a partial answer.
  RawExec("DROP TABLE message_fts");
  RawExec("CREATE VIRTUAL TABLE message_fts USING fts5(content)");
  MessageSearchIndex::Query q;
  q.keyword = "needle";
  q.limit = 10;
  std::string search_err;
  const auto r = index_.Search(q, &search_err);
  EXPECT_TRUE(r.hits.empty());
  EXPECT_NE(search_err.find("sqlite search step"), std::string::npos) << search_err;
  EXPECT_NE(search_err.find("no such column"), std::string::npos) << search_err;
}

TEST_F(SearchIndexTest, DocumentCountFailsSoftWhenMapDropped) {
  ASSERT_TRUE(index_.IndexMessage(MakeInput("m1", "c", 1, 100, "seed"), &err_));
  RawExec("DROP TABLE message_map");
  // A compile failure of the stats statement is treated as 0 (used for stats logging, no throw).
  EXPECT_EQ(index_.DocumentCount(), 0);
}

}  // namespace
