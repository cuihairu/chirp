#ifndef CHIRP_SERVICES_SEARCH_INDEX_SYNC_H_
#define CHIRP_SERVICES_SEARCH_INDEX_SYNC_H_

#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "message_search_index.h"

namespace chirp {
namespace chat {
class MySQLConnectionPool;
class MySQLConnection;
}  // namespace chat

namespace search {

// Ingestion and reconciliation from the MySQL messages table into the FTS5
// index (message_search batch).
//
// - Startup full backfill (Backfill): batches in ascending id order, only
//   is_recalled=0 rows enter the index;
// - tail increment (PumpTail): new rows above the id cursor, driven by a
//   100ms timer;
// - query reconciliation (FetchMessageFacts): fetch authoritative facts in a
//   batch by candidate message_id -- the recall bit (a hit is removed from
//   results and its index entry deleted opportunistically, self-healing) and
//   display fields such as sender/body.
//
// All statements go through MySQLConnection's quote-and-escape interfaces
// (the same manipulation surface as mysql_message_store); threading model:
// serial calls on a single io thread.
class MessageIndexSync {
 public:
  // Authoritative facts for query reconciliation (a slice of a messages row).
  struct MessageFact {
    std::string sender_id;
    int sender_kind = 0;
    std::string receiver_id;
    bool recalled = false;
    std::string content;
  };

  MessageIndexSync(MessageSearchIndex& index, chat::MySQLConnectionPool& pool);

  // Full backfill; returns success and records the number of entries actually
  // indexed in *indexed.
  bool Backfill(int64_t* indexed, std::string* err, int64_t batch = 500);

  // One tail pump step: index a batch of new rows above last_id_; returns
  // success.
  bool PumpTail(std::string* err, int64_t batch = 200);

  uint64_t last_id() const { return last_id_; }
  int64_t indexed_total() const { return indexed_total_; }

  // Fetch authoritative facts in a batch by candidate ids; ids not present
  // in the table do not appear in *facts.
  bool FetchMessageFacts(const std::vector<std::string>& message_ids,
                         std::map<std::string, MessageFact>* facts, std::string* err);

 private:
  // Shared row-fetch + index logic (backfill and tail use the same SELECT
  // shape).
  bool IngestBatch(const std::string& sql, int64_t* ingested, std::string* err);

  MessageSearchIndex& index_;
  chat::MySQLConnectionPool& pool_;
  uint64_t last_id_ = 0;
  int64_t indexed_total_ = 0;
};

}  // namespace search
}  // namespace chirp

#endif  // CHIRP_SERVICES_SEARCH_INDEX_SYNC_H_
