#pragma once

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

#include <asio.hpp>

#include "group_manager.h"

namespace chirp::chat {

/// @brief Temporary channels (P1, 2026-10-15): periodically reclaims expired
/// temporary groups (game_chat_features P1 "auto cleanup when the activity
/// ends").
///
/// Lazy removal on the read path (GroupManager::LookupLocked) only clears
/// expired groups that are actually read; expired groups nobody touches are
/// reclaimed by this periodic sweep.
class GroupExpirySweeper {
 public:
  /// One pass every 5 minutes: cleanup is a background best-effort and the
  /// ttl has second-level precision, so a tighter cadence is unnecessary.
  static constexpr int64_t kDefaultIntervalMs = 5LL * 60 * 1000;

  GroupExpirySweeper(asio::io_context& io, GroupManager& groups,
                     int64_t interval_ms = kDefaultIntervalMs);
  ~GroupExpirySweeper();

  void Start();
  void Stop();

  /// One synchronous sweep pass, returning the ids of the removed groups.
  /// now_ms is passed explicitly (the timer arm passes the wall clock,
  /// tests pass a fixed value to pin the verdict).
  std::vector<std::string> SweepOnce(int64_t now_ms);

 private:
  void ScheduleNextRun();

  asio::steady_timer timer_;
  asio::io_context& io_;
  // Serializes every touch of timer_ (same comment as
  // HistoryRetentionSweeper): Start()/Stop() run on the caller's thread
  // while expiry handling runs on the io context; asio timers do not
  // tolerate concurrent expires_after()/cancel().
  asio::strand<asio::io_context::executor_type> strand_;
  GroupManager& groups_;
  int64_t interval_ms_;
  std::atomic<bool> running_{false};
};

}  // namespace chirp::chat
