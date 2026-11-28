#ifndef CHIRP_SERVICES_CHAT_REPORT_LEDGER_H_
#define CHIRP_SERVICES_CHAT_REPORT_LEDGER_H_

#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace chirp {
namespace chat {

// Report ledger (game_chat_features P1 "reports", REPORT_MESSAGE 2253/2254):
// one report record per message_id — the reporter set (dedup key + count)
// and a capped list of retained reasons. Process-memory state, the same
// lifetime class as GroupManager's mute ledger: not persisted, no
// cross-instance fan-out; the reason list leaves material for a future
// admin-console review queue.
struct ReportRecord {
  std::unordered_set<std::string> reporter_ids;
  std::vector<std::string> reasons;  // capped at kMaxReasonsPerMessage entries
};

// Result of one report operation.
struct ReportOutcome {
  bool first_report = false;  // false = this reporter already reported (idempotent, not counted again)
  int32_t report_count = 0;   // deduplicated cumulative report count after this report
};

class ReportLedger {
 public:
  // Record one report: idempotent by (message_id, reporter_id) — a repeated
  // report is not counted again and the current cumulative count is echoed
  // back. A reason is retained only on the first report (excess entries are
  // dropped once the cap is reached).
  ReportOutcome Report(const std::string& message_id,
                       const std::string& reporter_id,
                       const std::string& reason);

  int32_t ReportCount(const std::string& message_id) const;
  size_t TrackedMessageCount() const;

 private:
  static constexpr size_t kMaxReasonsPerMessage = 100;

  mutable std::mutex mu_;
  std::unordered_map<std::string, ReportRecord> reports_;
};

}  // namespace chat
}  // namespace chirp

#endif  // CHIRP_SERVICES_CHAT_REPORT_LEDGER_H_
