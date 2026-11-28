#ifndef CHIRP_SERVICES_SEARCH_MESSAGE_SEARCH_INDEX_H_
#define CHIRP_SERVICES_SEARCH_MESSAGE_SEARCH_INDEX_H_

#include <cstdint>
#include <string>
#include <vector>

#include <sqlite3.h>

namespace chirp {
namespace search {

// Persistent SQLite FTS5 message index (message_search batch): the retrieval
// structure of chirp_search. It stores only the minimal column set needed for
// search and filtering; display fields such as sender/body in responses are
// always fetched back from MySQL (the source of truth) -- the index columns
// are just a filterable mirror.
//
// Index shape: an FTS5 virtual table (unicode61 tokenizer, the content column
// holds text transformed by SegmentForIndex) plus a message_id -> fts rowid
// mapping table. The mapping table handles idempotent overwrite (a repeated
// IndexMessage for the same message deletes the old rows first) and deletion
// by id (FTS5's UNINDEXED columns are not indexed, so deleting by id directly
// would scan the whole table).
//
// Lifecycle: the caller (tail pump / reconciliation path) guarantees that
// recalled messages never enter the index; this class only stores. Threading
// model: every call happens on the service's single io thread (the tail timer
// shares that thread with the query path); the connection is opened with
// SQLITE_OPEN_FULLMUTEX as a backstop.
class MessageSearchIndex {
 public:
  // One message to index (corresponds to a row of the messages table;
  // content is the raw text, segmentation happens on indexing).
  struct Input {
    std::string message_id;
    std::string channel_id;
    int channel_type = 0;
    int msg_type = 0;
    int64_t timestamp = 0;
    std::string content;
  };

  // One search hit (no display fields; see the class comment).
  struct Hit {
    std::string message_id;
    std::string channel_id;
    int channel_type = 0;
    int msg_type = 0;
    int64_t timestamp = 0;
  };

  struct Query {
    std::string keyword;             // raw keyword; server-side BuildMatchPhrase
    std::string channel_id;          // empty = no channel restriction
    std::vector<int> content_types;  // empty = no type restriction
    int64_t before_timestamp = 0;    // compound cursor (0 = first page)
    std::string before_message_id;
    int32_t limit = 20;              // caller clamps to [1,50]
  };

  struct QueryResult {
    // At most limit+1 rows (timestamp DESC, message_id DESC). When has_more
    // is set, the limit+1-th row is a paging boundary sample: callers paging
    // with a cursor advance the cursor with it, while callers fetching a
    // single page take only the first limit rows.
    std::vector<Hit> hits;
    bool has_more = false;
  };

  // Open (create the db and tables if absent). Returns false and sets *err
  // on failure.
  bool Open(const std::string& db_path, std::string* err);
  ~MessageSearchIndex();

  // Idempotent overwrite: for the same message_id, delete the old rows
  // before inserting.
  bool IndexMessage(const Input& msg, std::string* err);
  // Silently succeeds when absent (the reconciliation self-healing path may
  // delete twice).
  bool DeleteMessage(const std::string& message_id, std::string* err);

  QueryResult Search(const Query& q, std::string* err);

  // Number of indexed messages (mapping table rows; for stats logs and
  // tests).
  int64_t DocumentCount();

 private:
  sqlite3* db_ = nullptr;
};

}  // namespace search
}  // namespace chirp

#endif  // CHIRP_SERVICES_SEARCH_MESSAGE_SEARCH_INDEX_H_
