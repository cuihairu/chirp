#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#include "message_store.h"
#include "proto/chat.pb.h"

namespace chirp {
namespace sdk {

// File-persisted message store (header-only, same file format as the C#
// SDK's FileMessageStore): an append-only log, file header `CHIRPLOG1` +
// record sequence `[1B kind][4B len(LE)][payload]`; kind 0x01 = message
// (ChatMessage protobuf bytes), 0x02 = read marker ("`channelKey\nmessageId`"
// UTF-8 text).
//
// Semantics aligned entry-for-entry with the C# version:
// - Replay at startup builds the in-memory index; a bad header (empty file
// / another program's file) is treated as corruption and reset to a fresh
// archive; a bad record keeps only what was replayed before it and does not
// throw.
// - Over-limit eviction / Cleanup only touch the in-memory index, never
// rewriting the file - so an uncompacted channel can resurrect evicted old
// entries after a restart; call Compact() when history must be tightened
// (tmp + atomic replace, POSIX; rewrite cost O(existing data), so do not call
// on a hot path). For an eviction to actually settle, Compact must be run
// by "a capped instance": during replay the old entry is already evicted in
// memory, so the Compact snapshot won't contain it.
// - A torn tail (half-written at crash time) is truncated in place after
// replay, and later appends always continue from a clean boundary.
// - Save is called from the SDK io thread; queries such as Load/MarkRead can
// be called directly from the game thread, protected by an internal mutex.
class FileMessageStore : public MessageStore {
 public:
  struct Options {
    std::string path;  // archive file path; created if missing, replayed if present.
    size_t max_per_channel = 200;  // in-memory cap per channel; evicts the oldest past the cap; 0 = unlimited.
  };

  explicit FileMessageStore(Options opts);

  void Save(const chirp::chat::ChatMessage& msg) override;
  std::vector<chirp::chat::ChatMessage> Load(
      chirp::chat::ChannelType type, const std::string& channel_id, int limit,
      int64_t before_timestamp = 0) override;
  void MarkRead(chirp::chat::ChannelType type, const std::string& channel_id,
                const std::string& message_id) override;
  int GetUnreadCount(chirp::chat::ChannelType type,
                     const std::string& channel_id) override;
  void Cleanup(int64_t older_than) override;

  /// Atomically rewrite the current in-memory snapshot back to the file: evicted/cleaned entries no longer resurrect on replay.
  void Compact();

 private:
  using Bucket = std::vector<chirp::chat::ChatMessage>;

  static std::string Key(chirp::chat::ChannelType type,
                         const std::string& channel_id) {
    return std::to_string(static_cast<int>(type)) + "|" + channel_id;
  }

  void Replay();
  void AddToBucketLocked(const chirp::chat::ChatMessage& msg);
  void AppendRecordLocked(uint8_t kind, const std::string& payload);
  void WriteHeaderLocked();
  void TruncateTo(std::uintmax_t length);
  void CompactLocked();

  std::string path_;
  size_t max_per_channel_;
  mutable std::mutex mutex_;
  // channel_key -> messages (stored in ascending time order, returned reversed by Load)
  std::unordered_map<std::string, Bucket> channels_;
  // channel_key -> set of read message_ids
  std::unordered_map<std::string, std::set<std::string>> reads_;
};

namespace file_store_detail {

constexpr char kMagic[] = "CHIRPLOG1";
constexpr uint8_t kKindMessage = 0x01;
constexpr uint8_t kKindRead = 0x02;

inline void PutUint32Le(std::string& out, uint32_t value) {
  out.push_back(static_cast<char>(value & 0xFFu));
  out.push_back(static_cast<char>((value >> 8) & 0xFFu));
  out.push_back(static_cast<char>((value >> 16) & 0xFFu));
  out.push_back(static_cast<char>((value >> 24) & 0xFFu));
}

inline uint32_t GetUint32Le(const std::string& bytes, size_t offset) {
  return static_cast<uint32_t>(static_cast<uint8_t>(bytes[offset])) |
         (static_cast<uint32_t>(static_cast<uint8_t>(bytes[offset + 1])) << 8) |
         (static_cast<uint32_t>(static_cast<uint8_t>(bytes[offset + 2])) << 16) |
         (static_cast<uint32_t>(static_cast<uint8_t>(bytes[offset + 3])) << 24);
}

}  // namespace file_store_detail

inline FileMessageStore::FileMessageStore(Options opts)
    : path_(std::move(opts.path)), max_per_channel_(opts.max_per_channel) {
  Replay();
}

inline void FileMessageStore::Save(const chirp::chat::ChatMessage& msg) {
  std::lock_guard<std::mutex> lock(mutex_);
  AppendRecordLocked(file_store_detail::kKindMessage, msg.SerializeAsString());
  AddToBucketLocked(msg);
}

inline std::vector<chirp::chat::ChatMessage> FileMessageStore::Load(
    chirp::chat::ChannelType type, const std::string& channel_id, int limit,
    int64_t before_timestamp) {
  std::vector<chirp::chat::ChatMessage> result;
  if (limit <= 0) return result;
  const auto key = Key(type, channel_id);
  std::lock_guard<std::mutex> lock(mutex_);
  const auto it = channels_.find(key);
  if (it == channels_.end()) return result;
  for (auto i = it->second.size();
       i-- > 0 && result.size() < static_cast<size_t>(limit);) {
    const auto& message = it->second[i];
    if (before_timestamp == 0 || message.timestamp() < before_timestamp) {
      result.push_back(message);
    }
  }
  return result;
}

inline void FileMessageStore::MarkRead(chirp::chat::ChannelType type,
                                       const std::string& channel_id,
                                       const std::string& message_id) {
  if (message_id.empty()) return;
  const auto key = Key(type, channel_id);
  std::lock_guard<std::mutex> lock(mutex_);
  if (!reads_[key].insert(message_id).second) return;  // already read: keep the log lean
  AppendRecordLocked(file_store_detail::kKindRead, key + "\n" + message_id);
}

inline int FileMessageStore::GetUnreadCount(chirp::chat::ChannelType type,
                                            const std::string& channel_id) {
  const auto key = Key(type, channel_id);
  std::lock_guard<std::mutex> lock(mutex_);
  const auto bucket = channels_.find(key);
  if (bucket == channels_.end()) return 0;
  const auto ids = reads_.find(key);
  int unread = 0;
  for (const auto& message : bucket->second) {
    // The sender's local archive has an empty message_id, so it naturally does not count as unread.
    if (!message.message_id().empty() &&
        (ids == reads_.end() || ids->second.find(message.message_id()) ==
                                    ids->second.end())) {
      ++unread;
    }
  }
  return unread;
}

inline void FileMessageStore::Cleanup(int64_t older_than) {
  std::lock_guard<std::mutex> lock(mutex_);
  bool removed = false;
  for (auto& [key, bucket] : channels_) {
    const auto keep =
        std::remove_if(bucket.begin(), bucket.end(), [&](const auto& m) {
          return m.timestamp() < older_than;
        });
    if (keep != bucket.end()) {
      bucket.erase(keep, bucket.end());
      removed = true;
    }
  }
  if (removed) CompactLocked();
}

inline void FileMessageStore::Compact() {
  std::lock_guard<std::mutex> lock(mutex_);
  CompactLocked();
}

// ---- internals -----------------------------------------------------------

inline void FileMessageStore::Replay() {
  namespace fs = std::filesystem;
  std::string blob;
  try {
    if (fs::exists(path_)) {
      std::ifstream in(path_, std::ios::binary);
      blob.assign(std::istreambuf_iterator<char>(in),
                  std::istreambuf_iterator<char>());
    }
  } catch (const std::exception&) {
    blob.clear();
  }

  namespace d = file_store_detail;
  const size_t magic_len = sizeof(d::kMagic) - 1;
  size_t offset = 0;
  if (blob.size() >= magic_len && blob.compare(0, magic_len, d::kMagic) == 0) {
    offset = magic_len;
    try {
      while (offset + 5 <= blob.size()) {
        const auto kind = static_cast<uint8_t>(blob[offset]);
        const uint32_t length = d::GetUint32Le(blob, offset + 1);
        if (kind != d::kKindMessage && kind != d::kKindRead) break;
        if (offset + 5 + length > blob.size()) break;  // truncated tail
        const std::string payload = blob.substr(offset + 5, length);
        offset += 5 + length;
        if (kind == d::kKindMessage) {
          chirp::chat::ChatMessage message;
          if (!message.ParseFromString(payload)) break;
          AddToBucketLocked(message);
        } else {
          const auto nl = payload.find('\n');
          if (nl == std::string::npos || nl == 0) continue;
          reads_[payload.substr(0, nl)].insert(payload.substr(nl + 1));
        }
      }
    } catch (const std::exception&) {
      // Corrupt record: keep everything replayed before it.
    }

    // Truncate the torn tail in place so later appends always continue from a
    // clean boundary; complete records are not touched by a single byte.
    if (offset < blob.size()) TruncateTo(offset);
  }

  // Bad header / empty file: lay down a fresh header; a recognized log: only fill in the missing header.
  if (offset < magic_len) {
    std::lock_guard<std::mutex> lock(mutex_);
    WriteHeaderLocked();
  }
}

inline void FileMessageStore::AddToBucketLocked(
    const chirp::chat::ChatMessage& msg) {
  const auto key = Key(msg.channel_type(), msg.channel_id());
  auto& bucket = channels_[key];
  bucket.push_back(msg);
  if (max_per_channel_ > 0 && bucket.size() > max_per_channel_) {
    bucket.erase(bucket.begin());  // in-memory only; Compact() retires it on disk
  }
}

inline void FileMessageStore::AppendRecordLocked(uint8_t kind,
                                                 const std::string& payload) {
  std::string record;
  record.reserve(5 + payload.size());
  record.push_back(static_cast<char>(kind));
  file_store_detail::PutUint32Le(record,
                                 static_cast<uint32_t>(payload.size()));
  record.append(payload);
  std::ofstream out(path_, std::ios::app | std::ios::binary);
  out.write(record.data(), static_cast<std::streamsize>(record.size()));
}

inline void FileMessageStore::WriteHeaderLocked() {
  const auto parent = std::filesystem::path(path_).parent_path();
  std::error_code ec;
  if (!parent.empty()) std::filesystem::create_directories(parent, ec);
  std::ofstream out(path_, std::ios::binary | std::ios::trunc);
  out.write(file_store_detail::kMagic,
            static_cast<std::streamsize>(sizeof(file_store_detail::kMagic) - 1));
}

inline void FileMessageStore::TruncateTo(std::uintmax_t length) {
  std::error_code ec;
  std::filesystem::resize_file(path_, length, ec);
  // Failing to truncate does not affect this session: the in-memory index is
  // already a clean prefix, and the torn tail will be removed by another
  // attempt at the next replay.
}

inline void FileMessageStore::CompactLocked() {
  namespace d = file_store_detail;
  // Read markers for deleted messages serve no purpose: drop them first, then
  // persist the snapshot, so the file holds no dead entries after Compact.
  for (auto it = reads_.begin(); it != reads_.end();) {
    if (channels_.find(it->first) == channels_.end()) {
      it = reads_.erase(it);
    } else {
      std::set<std::string> live;
      for (const auto& message : channels_[it->first]) {
        if (!message.message_id().empty()) live.insert(message.message_id());
      }
      std::set<std::string> kept;
      for (const auto& id : it->second) {
        if (live.count(id) > 0) kept.insert(id);
      }
      it->second = std::move(kept);
      ++it;
    }
  }

  // Write the temp file first, then atomically replace: a crash mid-rewrite
  // will not corrupt the old archive (POSIX rename atomically overwrites;
  // on Windows targets add MoveFileEx REPLACE_EXISTING when porting).
  const std::string tmp = path_ + ".tmp";
  {
    std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
    out.write(d::kMagic, static_cast<std::streamsize>(sizeof(d::kMagic) - 1));
    std::string record;
    for (const auto& [key, bucket] : channels_) {
      for (const auto& message : bucket) {
        record.clear();
        record.push_back(static_cast<char>(d::kKindMessage));
        const std::string bytes = message.SerializeAsString();
        d::PutUint32Le(record, static_cast<uint32_t>(bytes.size()));
        record.append(bytes);
        out.write(record.data(), static_cast<std::streamsize>(record.size()));
      }
    }
    for (const auto& [key, ids] : reads_) {
      for (const auto& id : ids) {
        record.clear();
        record.push_back(static_cast<char>(d::kKindRead));
        const std::string bytes = key + "\n" + id;
        d::PutUint32Le(record, static_cast<uint32_t>(bytes.size()));
        record.append(bytes);
        out.write(record.data(), static_cast<std::streamsize>(record.size()));
      }
    }
  }
  std::error_code ec;
  std::filesystem::rename(tmp, path_, ec);
}

}  // namespace sdk
}  // namespace chirp
