#ifndef CHIRP_CHAT_RECALL_TOMBSTONE_H_
#define CHIRP_CHAT_RECALL_TOMBSTONE_H_

#include <string>
#include <vector>

#include "proto/chat.pb.h"

namespace chirp {
namespace network {
class RedisClient;
} // namespace network

namespace chat {

// Recall tombstone (closing out the remaining game_chat_features P0 gaps):
// after a recall or a moderator soft delete, that message in the history
// archive must both have is_recalled set and have its body erased — with
// only the flag set, GET_HISTORY would still hand out the original text and
// the recall would be pointless; the tombstone's meaning is precisely that
// the body no longer exists, so read paths (history, migration, archive)
// never have to remember to filter it themselves.
//
// Both forms' archive mirrors use the same proto bytes of ChatMessage (the
// basic form's main.cc history vector/Redis mirror and HybridMessageStore's
// Redis hot tier), so the erasure logic is consolidated here once and shared
// by the three store implementations.

// In-memory history vector: rewrite a matched entry in place (set the flag
// and clear the body); a miss does nothing.
void MarkRecalledInMemory(std::vector<ChatMessage>& history,
                          const std::string& message_id);

// Redis list mirror (RPUSH'd ChatMessage bytes): scan with LRange, set the
// flag and clear the body on a matched entry, then write it back in place
// with LSet — list order is untouched and other entries' readbacks are
// unaffected. Unparsable entries are skipped (if this tool did not write
// it, leave it alone). Already-marked entries are not written back again
// (idempotent, and it saves a pointless LSet). Returns whether every write
// that did happen succeeded.
bool MarkRecalledInRedisList(network::RedisClient& redis, const std::string& key,
                             const std::string& message_id);

} // namespace chat
} // namespace chirp

#endif // CHIRP_CHAT_RECALL_TOMBSTONE_H_
