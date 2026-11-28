#ifndef CHIRP_CHAT_BASIC_MESSAGE_STORE_H_
#define CHIRP_CHAT_BASIC_MESSAGE_STORE_H_

#include <algorithm>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "delivery_ack_manager.h"
#include "network/redis_client.h"
#include "proto/chat.pb.h"
#include "recall_tombstone.h"
#include "runtime_utils.h"

namespace chirp::chat::basic {

struct MessageStore {
  static constexpr size_t kMaxHistory = 100;
  static constexpr size_t kMaxOfflineInMemory = 200;

  std::shared_ptr<chirp::network::RedisClient> redis;
  int offline_ttl_seconds{0};

  // channel_key -> messages
  std::unordered_map<std::string, std::vector<chirp::chat::ChatMessage>> history;
  // receiver_id -> pending messages (in-memory backstop when redis is unavailable)
  std::unordered_map<std::string, std::vector<chirp::chat::ChatMessage>> offline_messages;

  explicit MessageStore(std::shared_ptr<chirp::network::RedisClient> redis_client, int ttl)
      : redis(std::move(redis_client)), offline_ttl_seconds(ttl) {}

  std::string HistoryKey(chirp::chat::ChannelType type, const std::string& channel_id) {
    return "chat:history:" + ChannelKey(type, channel_id);
  }

  std::string ChannelKey(chirp::chat::ChannelType type, const std::string& channel_id) {
    return std::to_string(static_cast<int>(type)) + ":" + channel_id;
  }

  std::string PrivateChannelId(const std::string& a, const std::string& b) {
    if (a <= b) {
      return a + "|" + b;
    }
    return b + "|" + a;
  }

  // Message references (game_chat_features P1): the reply target must be
  // found in the same conversation's history, otherwise the client cannot
  // render a quote summary. History always holds every message written by
  // this process (Redis is only a mirror), so scanning memory is a complete
  // check.
  bool HasMessage(chirp::chat::ChannelType type, const std::string& channel_id,
                  const std::string& message_id) {
    const auto it = history.find(ChannelKey(type, channel_id));
    if (it == history.end()) {
      return false;
    }
    for (const auto& msg : it->second) {
      if (msg.message_id() == message_id) {
        return true;
      }
    }
    return false;
  }

  void AddMessage(const chirp::chat::ChatMessage& msg) {
    if (redis) {
      redis->RPush(HistoryKey(msg.channel_type(), msg.channel_id()), msg.SerializeAsString());
    }

    auto& msgs = history[ChannelKey(msg.channel_type(), msg.channel_id())];
    msgs.push_back(msg);

    // Keep only the newest 100 messages
    if (msgs.size() > kMaxHistory) {
      msgs.erase(msgs.begin());
    }
  }

  // Per-device split of the offline queue (P1-5 remaining item, second
  // block): the bucket slot is the normalized platform, in the same units
  // as SessionRegistry's (user, platform) slots. The default bucket keeps
  // its pre-split key shape (zero migration): when the receiver has no
  // online endpoint at send time the target is unknown, so the copy goes
  // into the shared bucket, first login from any endpoint claims it; a
  // named device bucket only holds copies explicitly meant for that
  // endpoint (requeued redelivery of unacked messages after login claims
  // them). Redis keeps no device roster (that is the Presence adjacency
  // surface, explicitly out of scope).
  std::string OfflineKey(const std::string& user_id, const std::string& slot) {
    if (slot == chirp::chat::kDefaultOfflineSlot) {
      return "chat:offline:" + user_id;  // legacy key shape = default bucket
    }
    return "chat:offline:" + user_id + ":" + slot;
  }

  void AddOffline(const std::string& receiver_id, const std::string& slot,
                  const chirp::chat::ChatMessage& msg) {
    if (receiver_id.empty()) {
      return;
    }
    if (redis && redis->RPush(OfflineKey(receiver_id, slot), msg.SerializeAsString())) {
      if (offline_ttl_seconds > 0) {
        redis->Expire(OfflineKey(receiver_id, slot), offline_ttl_seconds);
      }
      return;
    }

    auto& pending = offline_messages[OfflineKey(receiver_id, slot)];
    pending.push_back(msg);
    if (pending.size() > kMaxOfflineInMemory) {
      pending.erase(pending.begin());
    }
  }

  // Redelivery arm: pop the logging-in endpoint's own bucket union the
  // default shared bucket (own slot first). "Unowned" copies (enqueued into
  // default) are cleared by a login on any endpoint, first come first
  // served; requeued redelivery copies in other device buckets are only
  // claimed by a login on the matching endpoint and are not intercepted
  // here.
  std::vector<chirp::chat::ChatMessage> PopOffline(const std::string& user_id,
                                                   const std::string& slot) {
    std::vector<chirp::chat::ChatMessage> out;
    if (user_id.empty()) {
      return out;
    }

    out = DrainBucket(user_id, slot);
    if (slot != chirp::chat::kDefaultOfflineSlot) {
      auto shared = DrainBucket(user_id, chirp::chat::kDefaultOfflineSlot);
      out.insert(out.end(), std::make_move_iterator(shared.begin()),
                 std::make_move_iterator(shared.end()));
    }
    return out;
  }

 private:
  // Drain one bucket: Redis first (LRange + Del), then fall back to memory
  // if it is empty. The map key is the same string as the Redis key, so
  // both kinds of bucket follow one contract.
  std::vector<chirp::chat::ChatMessage> DrainBucket(const std::string& user_id,
                                                    const std::string& slot) {
    std::vector<chirp::chat::ChatMessage> out;
    const std::string key = OfflineKey(user_id, slot);

    if (redis) {
      auto raw = redis->LRange(key, 0, -1);
      if (!raw.empty()) {
        out.reserve(raw.size());
        for (const auto& item : raw) {
          chirp::chat::ChatMessage m;
          if (m.ParseFromArray(item.data(), static_cast<int>(item.size()))) {
            out.push_back(std::move(m));
          }
        }
      }
      redis->Del(key);
      if (!out.empty()) {
        return out;
      }
    }

    auto it = offline_messages.find(key);
    if (it == offline_messages.end()) {
      return out;
    }
    out = std::move(it->second);
    offline_messages.erase(it);
    return out;
  }

 public:
  // Delivery-ack requeue path: pushes the exact bytes that were tracked so a
  // late ack can remove the copy byte-for-byte (no parse/re-serialize).
  // slot comes from the Track ledger: the first online delivery requeues
  // into the default shared bucket, while a requeue after redelivery goes
  // into the claiming endpoint's bucket.
  void AddOfflineBytes(const std::string& receiver_id, const std::string& slot,
                       const std::string& bytes) {
    if (receiver_id.empty()) {
      return;
    }
    if (redis && redis->RPush(OfflineKey(receiver_id, slot), bytes)) {
      if (offline_ttl_seconds > 0) {
        redis->Expire(OfflineKey(receiver_id, slot), offline_ttl_seconds);
      }
      return;
    }
    chirp::chat::ChatMessage msg;
    if (msg.ParseFromArray(bytes.data(), static_cast<int>(bytes.size()))) {
      auto& pending = offline_messages[OfflineKey(receiver_id, slot)];
      pending.push_back(std::move(msg));
      if (pending.size() > kMaxOfflineInMemory) {
        pending.erase(pending.begin());
      }
    }
  }

  // Late-ack cleanup: drop the offline copy the client confirmed after it had
  // already been requeued. The Redis entry matches byte-for-byte; the
  // in-memory fallback matches by message_id. slot pinpoints the bucket
  // used at requeue time.
  bool RemoveOffline(const std::string& receiver_id, const std::string& slot,
                     const std::string& bytes) {
    if (receiver_id.empty()) {
      return false;
    }
    bool removed = false;
    if (redis) {
      removed = redis->LRem(OfflineKey(receiver_id, slot), 1, bytes) > 0;
    }
    chirp::chat::ChatMessage msg;
    if (msg.ParseFromArray(bytes.data(), static_cast<int>(bytes.size()))) {
      auto it = offline_messages.find(OfflineKey(receiver_id, slot));
      if (it != offline_messages.end()) {
        auto& pending = it->second;
        for (auto mit = pending.begin(); mit != pending.end(); ++mit) {
          if (mit->message_id() == msg.message_id()) {
            pending.erase(mit);
            removed = true;
            break;
          }
        }
      }
    }
    return removed;
  }

  // Reclaim offline-queue copies after a recall/moderator deletion
  // (game_chat_features P0 message recall): an offline receiver has no live
  // session and cannot receive MESSAGE_DELETED_NOTIFY, so if a copy remains
  // queued it would redeliver the original text on next login, making the
  // recall pointless. Redis has no message_id index, so we scan the queue,
  // match by message_id and LRem (queues are capped at 200 in-memory entries
  // per user plus a TTL, so the cost is bounded). After the per-device split
  // a copy may sit in any device bucket: scan the default bucket + all
  // device buckets via the KEYS prefix + the same-prefix in-memory fallback.
  // message_id is globally unique, so no cross-bucket accidental deletion.
  size_t PurgeOfflineByMessageId(const std::string& receiver_id,
                                 const std::string& message_id) {
    if (receiver_id.empty() || message_id.empty()) {
      return 0;
    }
    size_t removed = 0;

    // In-memory fallback: the default bucket key matches exactly; a device
    // bucket key = default key + ":" prefix (the prefix deliberately carries
    // the separator so it cannot collide with adjacent user names).
    const std::string default_key = OfflineKey(receiver_id, chirp::chat::kDefaultOfflineSlot);
    const std::string slot_prefix = default_key + ":";
    for (auto it = offline_messages.begin(); it != offline_messages.end();) {
      if (it->first == default_key || it->first.compare(0, slot_prefix.size(), slot_prefix) == 0) {
        auto& pending = it->second;
        const size_t before = pending.size();
        pending.erase(std::remove_if(pending.begin(), pending.end(),
                                     [&message_id](const chirp::chat::ChatMessage& queued) {
                                       return queued.message_id() == message_id;
                                     }),
                      pending.end());
        removed += before - pending.size();
        it = pending.empty() ? offline_messages.erase(it) : std::next(it);
      } else {
        ++it;
      }
    }

    if (redis) {
      std::vector<std::string> keys{default_key};
      for (const auto& key : redis->Keys(slot_prefix + "*")) {
        keys.push_back(key);
      }
      for (const auto& key : keys) {
        for (const auto& item : redis->LRange(key, 0, -1)) {
          chirp::chat::ChatMessage queued;
          if (queued.ParseFromArray(item.data(), static_cast<int>(item.size())) &&
              queued.message_id() == message_id && redis->LRem(key, 1, item) > 0) {
            ++removed;
          }
        }
      }
    }
    return removed;
  }

  // Recall tombstone (game_chat_features P0): after a recall/moderator soft
  // delete, mark this message in the history archive as recalled and wipe
  // its body -- a tombstone means the original text no longer exists; just
  // setting a flag would let GET_HISTORY still serve the original text.
  // The in-memory vector is rewritten in place; the Redis mirror is written
  // back in place with LSet (list order unchanged). Consolidated in
  // recall_tombstone.h, sharing the same logic as the Hybrid hot tier.
  bool MarkRecalled(chirp::chat::ChannelType type, const std::string& channel_id,
                    const std::string& message_id) {
    bool ok = true;

    auto it = history.find(ChannelKey(type, channel_id));
    if (it != history.end()) {
      chirp::chat::MarkRecalledInMemory(it->second, message_id);
    }

    if (redis) {
      ok = chirp::chat::MarkRecalledInRedisList(*redis, HistoryKey(type, channel_id),
                                                message_id) && ok;
    }
    return ok;
  }

  std::vector<chirp::chat::ChatMessage> GetHistory(chirp::chat::ChannelType type,
                                                   const std::string& channel_id,
                                                   int64_t before_timestamp,
                                                   int32_t limit,
                                                   bool* has_more) {
    if (has_more) {
      *has_more = false;
    }

    int64_t before = before_timestamp;
    if (before <= 0) {
      before = chirp::chat::runtime::NowMs() + 1;
    }
    int32_t lim = limit;
    if (lim <= 0) {
      lim = 50;
    }

    if (redis) {
      // Bounded fetch (audit 2026-11-12): take only the newest lim+1 entries
      // and filter in process, mirroring the hybrid store's tail window.
      // LRANGE 0,-1 would run a full scan of a list unbounded traffic can
      // grow, one hostile limit at a time. A full window (lim+1 entries
      // came back) means older entries exist beyond the examined slice,
      // which is exactly what has_more reports.
      auto raw = redis->LRange(HistoryKey(type, channel_id), -(lim + 1), -1);
      if (!raw.empty()) {
        std::vector<chirp::chat::ChatMessage> result;
        result.reserve(raw.size());
        for (auto rit = raw.rbegin(); rit != raw.rend(); ++rit) {
          chirp::chat::ChatMessage msg;
          if (!msg.ParseFromArray(rit->data(), static_cast<int>(rit->size()))) {
            continue;
          }
          if (msg.timestamp() >= before) {
            continue;
          }
          result.push_back(std::move(msg));
          if (static_cast<int32_t>(result.size()) >= lim) {
            break;
          }
        }
        if (has_more) {
          *has_more = raw.size() == static_cast<size_t>(lim) + 1;
        }
        std::reverse(result.begin(), result.end());
        return result;
      }
    }

    auto it = history.find(ChannelKey(type, channel_id));
    if (it == history.end()) {
      return {};
    }

    const auto& all_msgs = it->second;
    std::vector<chirp::chat::ChatMessage> result;
    for (auto rit = all_msgs.rbegin(); rit != all_msgs.rend(); ++rit) {
      if (rit->timestamp() >= before) {
        continue;
      }
      result.push_back(*rit);
      if (static_cast<int32_t>(result.size()) >= lim) {
        if (has_more) {
          *has_more = (rit + 1) != all_msgs.rend();
        }
        break;
      }
    }

    std::reverse(result.begin(), result.end());
    return result;
  }
};

}  // namespace chirp::chat::basic

#endif  // CHIRP_CHAT_BASIC_MESSAGE_STORE_H_
