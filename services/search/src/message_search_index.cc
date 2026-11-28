#include "message_search_index.h"

#include "logger.h"
#include "text_segmenter.h"

namespace chirp {
namespace search {

namespace {

// 4 MiB matches the single-frame cap on the other internal surface; a single
// message body is far smaller, so this only prevents pathological data from
// blowing up statement memory.
constexpr int kMaxContentBytes = 4 * 1024 * 1024;

std::string SqlTextError(sqlite3* db, const char* what) {
  return std::string(what) + ": " + (sqlite3_errmsg(db) ? sqlite3_errmsg(db) : "unknown");
}

// Convenience RAII statement: finalize on destruction; on construction
// failure the caller checks rc.
class Stmt {
 public:
  Stmt(sqlite3* db, const char* sql) {
    rc_ = sqlite3_prepare_v2(db, sql, -1, &stmt_, nullptr);
  }
  ~Stmt() {
    if (stmt_ != nullptr) {
      sqlite3_finalize(stmt_);
    }
  }
  Stmt(const Stmt&) = delete;
  Stmt& operator=(const Stmt&) = delete;

  bool ok() const { return rc_ == SQLITE_OK && stmt_ != nullptr; }
  int prepare_rc() const { return rc_; }
  sqlite3_stmt* get() const { return stmt_; }

  // Step to completion; both SQLITE_DONE and SQLITE_ROW count as success
  // (the caller pulls rows itself for SELECT).
  bool Run(std::string* err) {
    const int rc = sqlite3_step(stmt_);
    if (rc != SQLITE_DONE && rc != SQLITE_ROW) {
      if (err != nullptr) {
        *err = SqlTextError(sqlite3_db_handle(stmt_), "sqlite step") +
               " (rc=" + std::to_string(rc) + ")";
      }
      return false;
    }
    return true;
  }

 private:
  int rc_ = SQLITE_OK;
  sqlite3_stmt* stmt_ = nullptr;
};

void BindText(sqlite3_stmt* stmt, int idx, const std::string& value) {
  sqlite3_bind_text(stmt, idx, value.data(), static_cast<int>(value.size()),
                    SQLITE_TRANSIENT);
}

}  // namespace

bool MessageSearchIndex::Open(const std::string& db_path, std::string* err) {
  if (db_ != nullptr) {
    if (err != nullptr) {
      *err = "index already open";
    }
    return false;
  }
  const int flags = SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX;
  if (sqlite3_open_v2(db_path.c_str(), &db_, flags, nullptr) != SQLITE_OK) {
    if (err != nullptr) {
      *err = SqlTextError(db_, "sqlite open");
    }
    if (db_ != nullptr) {
      sqlite3_close(db_);
      db_ = nullptr;
    }
    return false;
  }
  // WAL + NORMAL sync: enough for a single-writer scenario; a crash only
  // loses index writes since the last checkpoint -- the index can be fully
  // rebuilt from MySQL, so it is not worth the fsync overhead.
  Stmt wal(db_, "PRAGMA journal_mode=WAL");
  if (wal.ok()) {
    (void)wal.Run(nullptr);
  }
  Stmt sync(db_, "PRAGMA synchronous=NORMAL");
  if (sync.ok()) {
    (void)sync.Run(nullptr);
  }
  // Prepare the two CREATE statements separately: sqlite3_prepare_v2 only
  // compiles the first statement, so a trailing segment concatenated onto it
  // (the FTS5 virtual table) would never execute.
  const char* kSchemaMap =
      "CREATE TABLE IF NOT EXISTS message_map("
      "  message_id TEXT PRIMARY KEY,"
      "  fts_row INTEGER NOT NULL);";
  const char* kSchemaFts =
      "CREATE VIRTUAL TABLE IF NOT EXISTS message_fts USING fts5("
      "  content,"
      "  message_id UNINDEXED, channel_id UNINDEXED, channel_type UNINDEXED,"
      "  msg_type UNINDEXED, timestamp UNINDEXED,"
      "  tokenize='unicode61');";
  for (const char* sql : {kSchemaMap, kSchemaFts}) {
    Stmt schema(db_, sql);
    if (!schema.ok()) {
      if (err != nullptr) {
        *err = SqlTextError(db_, "sqlite prepare schema") +
               " (rc=" + std::to_string(schema.prepare_rc()) + ")";
      }
      sqlite3_close(db_);
      db_ = nullptr;
      return false;
    }
    if (!schema.Run(err)) {
      sqlite3_close(db_);
      db_ = nullptr;
      return false;
    }
  }
  return true;
}

MessageSearchIndex::~MessageSearchIndex() {
  if (db_ != nullptr) {
    sqlite3_close(db_);
  }
}

bool MessageSearchIndex::IndexMessage(const Input& msg, std::string* err) {
  if (db_ == nullptr) {
    if (err != nullptr) {
      *err = "index not open";
    }
    return false;
  }
  if (msg.content.size() > static_cast<size_t>(kMaxContentBytes)) {
    // Oversized bodies are not indexed (they cannot be sent in the first
    // place, and chat_validation has a smaller length cap); treat it as
    // success so one pathological row cannot stall the tail pump.
    return true;
  }
  // Inside a transaction: delete the old rows (idempotent overwrite) ->
  // insert the FTS row -> record the rowid mapping.
  Stmt begin(db_, "BEGIN");
  if (!begin.Run(err)) {
    return false;
  }
  {
    Stmt del_fts(db_,
                 "DELETE FROM message_fts WHERE rowid="
                 "(SELECT fts_row FROM message_map WHERE message_id=?1)");
    Stmt del_map(db_, "DELETE FROM message_map WHERE message_id=?1");
    if (!del_fts.ok() || !del_map.ok()) {
      if (err != nullptr) {
        *err = SqlTextError(db_, "sqlite prepare delete") +
               " (rc=" + std::to_string(del_fts.prepare_rc()) + "/" +
               std::to_string(del_map.prepare_rc()) + ")";
      }
      (void)Stmt(db_, "ROLLBACK").Run(nullptr);
      return false;
    }
    BindText(del_fts.get(), 1, msg.message_id);
    BindText(del_map.get(), 1, msg.message_id);
    if (!del_fts.Run(err) || !del_map.Run(err)) {
      (void)Stmt(db_, "ROLLBACK").Run(nullptr);
      return false;
    }
  }
  {
    // The content column stores segmented text (under unicode61, one token
    // per character); the other columns are storage-only mirrors for
    // filtering.
    const std::string segmented = SegmentForIndex(msg.content);
    Stmt ins_fts(db_,
                 "INSERT INTO message_fts(content, message_id, channel_id,"
                 " channel_type, msg_type, timestamp) VALUES(?1,?2,?3,?4,?5,?6)");
    if (!ins_fts.ok()) {
      if (err != nullptr) {
        *err = SqlTextError(db_, "sqlite prepare insert fts");
      }
      (void)Stmt(db_, "ROLLBACK").Run(nullptr);
      return false;
    }
    BindText(ins_fts.get(), 1, segmented);
    BindText(ins_fts.get(), 2, msg.message_id);
    BindText(ins_fts.get(), 3, msg.channel_id);
    sqlite3_bind_int(ins_fts.get(), 4, msg.channel_type);
    sqlite3_bind_int(ins_fts.get(), 5, msg.msg_type);
    sqlite3_bind_int64(ins_fts.get(), 6, msg.timestamp);
    if (!ins_fts.Run(err)) {
      (void)Stmt(db_, "ROLLBACK").Run(nullptr);
      return false;
    }
    Stmt ins_map(db_,
                 "INSERT INTO message_map(message_id, fts_row)"
                 " VALUES(?1, last_insert_rowid())");
    if (!ins_map.ok()) {
      if (err != nullptr) {
        *err = SqlTextError(db_, "sqlite prepare insert map");
      }
      (void)Stmt(db_, "ROLLBACK").Run(nullptr);
      return false;
    }
    BindText(ins_map.get(), 1, msg.message_id);
    if (!ins_map.Run(err)) {
      (void)Stmt(db_, "ROLLBACK").Run(nullptr);
      return false;
    }
  }
  Stmt commit(db_, "COMMIT");
  if (!commit.Run(err)) {
    (void)Stmt(db_, "ROLLBACK").Run(nullptr);
    return false;
  }
  return true;
}

bool MessageSearchIndex::DeleteMessage(const std::string& message_id, std::string* err) {
  if (db_ == nullptr) {
    if (err != nullptr) {
      *err = "index not open";
    }
    return false;
  }
  Stmt del_fts(db_,
               "DELETE FROM message_fts WHERE rowid="
               "(SELECT fts_row FROM message_map WHERE message_id=?1)");
  Stmt del_map(db_, "DELETE FROM message_map WHERE message_id=?1");
  if (!del_fts.ok() || !del_map.ok()) {
    if (err != nullptr) {
      *err = SqlTextError(db_, "sqlite prepare delete");
    }
    return false;
  }
  BindText(del_fts.get(), 1, message_id);
  BindText(del_map.get(), 1, message_id);
  // When the subquery finds nothing the DELETE affects 0 rows; treat that
  // as success (a duplicate delete on a self-healing path).
  return del_fts.Run(err) && del_map.Run(err);
}

MessageSearchIndex::QueryResult MessageSearchIndex::Search(const Query& q,
                                                           std::string* err) {
  QueryResult result;
  if (db_ == nullptr) {
    if (err != nullptr) {
      *err = "index not open";
    }
    return result;
  }
  const std::string phrase = BuildMatchPhrase(q.keyword);
  if (phrase.empty()) {
    if (err != nullptr) {
      *err = "empty keyword";
    }
    return result;
  }

  // Optional clauses take parameter slots in the order they appear (MATCH=1
  // is always present); the binding section keeps the same order.
  // The base statement is split into one-line pieces and concatenated
  // (concatenating multiple literals on one line gets merged by gcov into
  // spurious 0-count lines).
  std::string sql = "SELECT message_id, channel_id, channel_type,";
  sql += " msg_type, timestamp";
  sql += " FROM message_fts WHERE message_fts MATCH ?";
  const bool scoped = !q.channel_id.empty();
  if (scoped) {
    sql += " AND channel_id = ?";
  }
  std::vector<int> content_types(q.content_types);
  bool typed = false;
  if (!content_types.empty()) {
    typed = true;
    sql += " AND msg_type IN (";
    for (size_t i = 0; i < content_types.size(); ++i) {
      sql += i == 0 ? "?" : ",?";
    }
    sql += ")";
  }
  const bool cursor = !q.before_message_id.empty() || q.before_timestamp != 0;
  if (cursor) {
    sql += " AND (timestamp < ? OR (timestamp = ? AND message_id < ?))";
  }
  sql += " ORDER BY timestamp DESC, message_id DESC LIMIT ";
  // Fetch one extra row to decide has_more; the extra row is not kept in
  // the results. Concatenate the literal (not a parameter) so a "?" does not
  // combine with the following digits into an explicit parameter number.
  sql += std::to_string(q.limit + 1);

  Stmt stmt(db_, sql.c_str());
  if (!stmt.ok()) {
    if (err != nullptr) {
      *err = SqlTextError(db_, "sqlite prepare search");
    }
    return result;
  }
  int idx = 1;
  sqlite3_bind_text(stmt.get(), idx++, phrase.data(), static_cast<int>(phrase.size()),
                    SQLITE_TRANSIENT);
  if (scoped) {
    BindText(stmt.get(), idx++, q.channel_id);
  }
  if (typed) {
    for (int type : content_types) {
      sqlite3_bind_int(stmt.get(), idx++, type);
    }
  }
  if (cursor) {
    sqlite3_bind_int64(stmt.get(), idx++, q.before_timestamp);
    sqlite3_bind_int64(stmt.get(), idx++, q.before_timestamp);
    BindText(stmt.get(), idx++, q.before_message_id);
  }

  while (true) {
    const int rc = sqlite3_step(stmt.get());
    if (rc == SQLITE_DONE) {
      break;
    }
    if (rc != SQLITE_ROW) {
      if (err != nullptr) {
        *err = SqlTextError(db_, "sqlite search step");
      }
      result.hits.clear();
      result.has_more = false;
      return result;
    }
    Hit hit;
    hit.message_id = reinterpret_cast<const char*>(sqlite3_column_text(stmt.get(), 0));
    hit.channel_id = reinterpret_cast<const char*>(sqlite3_column_text(stmt.get(), 1));
    hit.channel_type = sqlite3_column_int(stmt.get(), 2);
    hit.msg_type = sqlite3_column_int(stmt.get(), 3);
    hit.timestamp = sqlite3_column_int64(stmt.get(), 4);
    result.hits.push_back(std::move(hit));
  }
  // Do not trim when has_more is set: hits may contain the limit+1-th row
  // (a boundary sample). Callers that page with a cursor use it to advance
  // (timestamp, message_id) -- trimming it here would make the server's
  // internal paging use the limit-th row as the cursor, so the next page
  // would overlap this one and duplicate candidates would trigger spurious
  // stale self-healing deletes. Callers fetching a single page simply take
  // the first limit rows themselves.
  if (static_cast<int32_t>(result.hits.size()) > q.limit) {
    result.has_more = true;
  }
  return result;
}

int64_t MessageSearchIndex::DocumentCount() {
  if (db_ == nullptr) {
    return 0;
  }
  Stmt stmt(db_, "SELECT count(*) FROM message_map");
  if (!stmt.ok() || !stmt.Run(nullptr)) {
    return 0;
  }
  return sqlite3_column_int64(stmt.get(), 0);
}

}  // namespace search
}  // namespace chirp
