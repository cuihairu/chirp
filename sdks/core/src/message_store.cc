#include "chirp/message_store.h"

#include <algorithm>

namespace chirp {
namespace sdk {

namespace {

// The same channel_id under different ChannelTypes must not interfere;
// combined into a flat key.
std::string StoreKey(chirp::chat::ChannelType type, const std::string& channel_id) {
  return std::to_string(static_cast<int>(type)) + "|" + channel_id;
}

}  // namespace

MemoryMessageStore::MemoryMessageStore(size_t max_per_channel)
    : max_per_channel_(max_per_channel) {}

void MemoryMessageStore::Save(const chirp::chat::ChatMessage& msg) {
  std::lock_guard<std::mutex> lock(mutex_);
  auto& bucket = store_[StoreKey(msg.channel_type(), msg.channel_id())];
  // Delivery idempotence (P1-5 AT_MOST_ONCE, enforced on the consumer side):
  // duplicate delivery copies of the same message (offline catch-up racing
  // online push, re-delivery after ack timeout) are dropped by message_id --
  // the UI layer's subject is message_id; transport-level dedupe of
  // delivery_id happens in callbacks/upper layers. Edits/recalls use separate
  // notifies, never go through CHAT_MESSAGE_NOTIFY, and are not swallowed
  // here.
  for (const auto& existing : bucket) {
    if (!msg.message_id().empty() && existing.message_id() == msg.message_id()) {
      return;
    }
  }
  bucket.push_back(msg);
  // max_per_channel_ == 0 means no cap; when exceeded, evict the oldest while
  // keeping the bucket in time order.
  if (max_per_channel_ > 0 && bucket.size() > max_per_channel_) {
    bucket.erase(bucket.begin());
  }
}

std::vector<chirp::chat::ChatMessage> MemoryMessageStore::Load(
    chirp::chat::ChannelType type, const std::string& channel_id,
    int limit, int64_t before_timestamp) {
  std::vector<chirp::chat::ChatMessage> result;
  if (limit <= 0) {
    return result;
  }
  std::lock_guard<std::mutex> lock(mutex_);
  const auto it = store_.find(StoreKey(type, channel_id));
  if (it == store_.end()) {
    return result;
  }
  result.reserve(static_cast<size_t>(limit));
  // The bucket is stored in time order; collecting at most limit entries from
  // the tail backwards makes the result newest-first naturally.
  for (auto rit = it->second.rbegin();
       rit != it->second.rend() && static_cast<int>(result.size()) < limit;
       ++rit) {
    if (before_timestamp != 0 && rit->timestamp() >= before_timestamp) {
      continue;
    }
    result.push_back(*rit);
  }
  return result;
}

void MemoryMessageStore::Cleanup(int64_t older_than) {
  std::lock_guard<std::mutex> lock(mutex_);
  for (auto it = store_.begin(); it != store_.end();) {
    auto& bucket = it->second;
    bucket.erase(
        std::remove_if(bucket.begin(), bucket.end(),
                       [older_than](const chirp::chat::ChatMessage& msg) {
                         return msg.timestamp() < older_than;
                       }),
        bucket.end());
    if (bucket.empty()) {
      it = store_.erase(it);
    } else {
      ++it;
    }
  }
}

}  // namespace sdk
}  // namespace chirp
