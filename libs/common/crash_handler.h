#pragma once

#include <string>
#include <vector>

namespace chirp::common::crash {

// Crash collection options (result of the lookup-order resolution; see
// docs/design-notes/CRASH_COLLECTION.md).
struct Options {
  std::string crash_dir;     // directory where dumps are written (also the crashpad database root)
  std::string upload_url;    // empty = no external upload (default; uploading is a data-egress decision)
  std::string handler_path;  // standalone handler executable; empty = not found (collection disabled)
};

// Directory of this process's executable (/proc/self/exe; returns "" on failure).
std::string SelfExeDir();

// Resolve the crash dir / upload URL / handler path (testable surface).
//   crash_dir:   --crash_dir= > $CHIRP_CRASH_DIR > ./crash_dumps
//   upload_url:  --crash_upload_url= > $CHIRP_CRASH_UPLOAD_URL > ""
//   handler:     $CHIRP_CRASH_HANDLER > exe_dir/crashpad_handler > up to 4 levels upward
// argv is only peeked at argument by argument; it neither consumes nor takes
// over each service's own flag parsing.
Options ResolveOptions(int argc, char** argv, const std::string& exe_dir);

// Scan the database for leftover dumps (unprocessed from a previous session)
// and return paths relative to crash_dir.
// Returns empty when the directory does not exist; results are emitted in
// stable lexicographic order.
std::vector<std::string> PendingReports(const std::string& crash_dir);

// Called as the first statement of a service's main(): create the directory
// → log leftover dumps at Warn (log/monitoring hook point)
// → launch the standalone handler process. Returns true = handler is in
// place. When crashpad is not compiled in (coverage builds / unsupported
// platform), the directory is unusable, the handler is missing, or
// StartHandler fails, returns false and the service keeps running
// (degraded to no crash collection).
bool Initialize(int argc, char** argv);

}  // namespace chirp::common::crash
