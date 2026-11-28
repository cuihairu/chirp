#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>

#include <asio.hpp>

#include "hybrid_message_store.h"

namespace chirp::chat {

/// @brief Message expiry (game_chat_features P2): periodically clears
/// history according to retention windows.
///
/// Shape: the hot tier (Redis history list) plus the cold tier (MySQL
/// archive) each use their own cutoff per channel type (the private-chat
/// window is configured independently; lands in
/// HybridMessageStore::ExpireBefore). This class only decides "when to
/// clean" — every interval it converts now - retention into a cutoff and
/// hands it to the store. A retention window <= 0 means this class does no
/// cleaning for that tier (default 0 0 = fully off; app/companion
/// deployments see nothing; the caller resolves "private window not
/// configured" to "follow the normal window", i.e. the knob for "keep
/// private chats longer").
class HistoryRetentionSweeper {
public:
  /// Once an hour: sweeping is a background best-effort task and needs no
  /// tighter cadence.
  static constexpr int64_t kDefaultIntervalMs = 60LL * 60 * 1000;

  HistoryRetentionSweeper(asio::io_context& io,
                          std::shared_ptr<HybridMessageStore> store,
                          int64_t other_retention_ms,
                          int64_t private_retention_ms,
                          int64_t interval_ms = kDefaultIntervalMs);
  ~HistoryRetentionSweeper();

  void Start();
  void Stop();

  /// One synchronous sweep, returning the number of entries removed. now_ms
  /// is passed explicitly (the timer arm passes the wall clock, tests pass a
  /// fixed value to pin the cutoff verdict). Returns immediately with no
  /// I/O when both retention windows are 0.
  size_t SweepOnce(int64_t now_ms);

private:
  void ScheduleNextRun();

  asio::steady_timer timer_;
  asio::io_context& io_;
  // Serialize every touch of timer_ (same comment as
  // MessageMigrationWorker): Start()/Stop() run on the caller's thread,
  // expiry handling runs on the io context, and asio timers are not safe
  // against concurrent expires_after()/cancel().
  asio::strand<asio::io_context::executor_type> strand_;
  std::shared_ptr<HybridMessageStore> store_;
  int64_t other_retention_ms_;
  int64_t private_retention_ms_;
  int64_t interval_ms_;
  std::atomic<bool> running_{false};
};

} // namespace chirp::chat
