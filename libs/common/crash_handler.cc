#include "common/crash_handler.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

// Platform headers: exe-dir detection uses readlink(/proc/self/exe) on
// Linux/macOS and GetModuleFileNameA on Windows; likewise pid via
// getpid/_getpid. NOMINMAX keeps windows.h's min/max macros from
// polluting this TU.
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <process.h>
#define CHIRP_GETPID _getpid
#else
#include <unistd.h>
#define CHIRP_GETPID getpid
#endif

#include "common/logger.h"

#if defined(CHIRP_HAVE_CRASHPAD)
// The crashpad headers use GCC extensions such as #include_next; suppressing
// pedantic only applies to this TU's third-party include, while this file's
// own code stays under -Wall -Wextra -Wpedantic.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
#include "client/crashpad_client.h"
#pragma GCC diagnostic pop
#endif

namespace chirp::common::crash {

namespace {

namespace fs = std::filesystem;

constexpr std::string_view kDefaultCrashDir = "crash_dumps";
constexpr std::string_view kCrashDirFlag = "--crash_dir=";
constexpr std::string_view kUploadUrlFlag = "--crash_upload_url=";
constexpr const char* kEnvCrashDir = "CHIRP_CRASH_DIR";
constexpr const char* kEnvUploadUrl = "CHIRP_CRASH_UPLOAD_URL";
constexpr const char* kEnvHandler = "CHIRP_CRASH_HANDLER";
constexpr std::string_view kHandlerName = "crashpad_handler";
// Level depth from build/services/<group>/<service>/ up to build/.
constexpr int kHandlerWalkUpLevels = 4;
// Truncation limit for annotations["cmd"].
constexpr std::size_t kCmdAnnotationLimit = 256;

// Peek for a prefix flag argument by argument (of the form --crash_dir=DIR)
// without consuming it. Returns "" for an empty value or no match.
std::string PeekFlag(int argc, char** argv, std::string_view prefix) {
  for (int i = 1; i < argc; ++i) {
    if (argv[i] == nullptr) {
      continue;
    }
    const std::string_view arg(argv[i]);
    if (arg.size() > prefix.size() && arg.substr(0, prefix.size()) == prefix) {
      std::string value(arg.substr(prefix.size()));
      if (!value.empty()) {
        return value;
      }
    }
  }
  return std::string();
}

std::string GetEnv(const char* name) {
  const char* value = std::getenv(name);
  return value == nullptr ? std::string() : std::string(value);
}

}  // namespace

std::string SelfExeDir() {
#if defined(_WIN32)
  char buf[MAX_PATH];
  const DWORD n = ::GetModuleFileNameA(nullptr, buf, static_cast<DWORD>(sizeof(buf)));
  if (n == 0 || n >= sizeof(buf)) {
    return std::string();
  }
#else
  char buf[4096];
  const ssize_t n = ::readlink("/proc/self/exe", buf, sizeof(buf) - 1);
  if (n <= 0) {
    return std::string();
  }
#endif
  buf[n] = '\0';
  const fs::path exe(buf);
  return exe.has_filename() ? exe.parent_path().string() : std::string();
}

Options ResolveOptions(int argc, char** argv, const std::string& exe_dir) {
  Options opts;

  opts.crash_dir = PeekFlag(argc, argv, kCrashDirFlag);
  if (opts.crash_dir.empty()) {
    opts.crash_dir = GetEnv(kEnvCrashDir);
  }
  if (opts.crash_dir.empty()) {
    opts.crash_dir = std::string(kDefaultCrashDir);
  }

  opts.upload_url = PeekFlag(argc, argv, kUploadUrlFlag);
  if (opts.upload_url.empty()) {
    opts.upload_url = GetEnv(kEnvUploadUrl);
  }

  // Handler lookup order: ops env override → next to the exe (flat install
  // layout) → up to 4 levels upward (build tree layout). No hit at all = "",
  // and Initialize degrades and logs a Warn.
  const std::string env_handler = GetEnv(kEnvHandler);
  if (!env_handler.empty()) {
    std::error_code ec;
    if (fs::is_regular_file(fs::path(env_handler), ec)) {
      opts.handler_path = env_handler;
      return opts;
    }
  }

  if (exe_dir.empty()) {
    return opts;
  }
  fs::path dir = fs::path(exe_dir).lexically_normal();
  for (int level = 0; level <= kHandlerWalkUpLevels; ++level) {
    std::error_code ec;
    if (fs::is_regular_file(dir / kHandlerName, ec)) {
      opts.handler_path = (dir / kHandlerName).string();
      return opts;
    }
    if (!dir.has_parent_path() || dir.parent_path() == dir) {
      break;
    }
    dir = dir.parent_path();
  }
  return opts;
}

std::vector<std::string> PendingReports(const std::string& crash_dir) {
  // The crashpad database only puts "unprocessed" dumps in new/ and pending/;
  // completed/ holds ones that were successfully uploaded (uploading is off
  // by default in this repo, so it is not scanned).
  static constexpr const char* kPendingSubdirs[] = {"new", "pending"};
  std::vector<std::string> reports;
  for (const char* sub : kPendingSubdirs) {
    const fs::path base = fs::path(crash_dir) / sub;
    std::error_code ec;
    if (!fs::is_directory(base, ec)) {
      continue;
    }
    // If directory iteration fails to construct (ec set) the range is empty,
    // equivalent to no leftover reports.
    for (const auto& entry : fs::directory_iterator(base, ec)) {
      if (!entry.is_regular_file(ec)) {
        continue;
      }
      if (entry.path().extension() == ".dmp") {
        reports.push_back(std::string(sub) + "/" + entry.path().filename().string());
      }
    }
  }
  std::sort(reports.begin(), reports.end());
  return reports;
}

bool Initialize(int argc, char** argv) {
  const Options opts = ResolveOptions(argc, argv, SelfExeDir());

  std::error_code ec;
  fs::create_directories(opts.crash_dir, ec);
  if (ec) {
    Logger::Instance().Warn("crash dir unusable: " + opts.crash_dir + " (" + ec.message() + ")");
    return false;
  }

  // Log/monitoring hook point: leftover dumps are picked up by the
  // deployment side's existing log collection (disk/stdout).
  for (const std::string& report : PendingReports(opts.crash_dir)) {
    Logger::Instance().Warn("crash report pending: " + (fs::path(opts.crash_dir) / report).string());
  }

#if !defined(CHIRP_HAVE_CRASHPAD)
  // crashpad not compiled in (coverage build / unsupported platform): degrade
  // normally, with no crash collection.
  return false;
#else
  if (opts.handler_path.empty()) {
    Logger::Instance().Warn("crashpad_handler not found; crash collection disabled");
    return false;
  }

  // Test paths that drive main() a second time in-process (e.g.
  // chat_basic_session_tests #defines main to drive the renamed main directly)
  // enter here twice; the crashpad client is one instance per process, and a
  // second StartHandler hits its Debug CHECK(!handler_) and traps outright.
  // When a handler is already running, skip the restart and return true
  // (collection is treated as managed).
  static std::atomic<bool> handler_started{false};
  if (handler_started.exchange(true)) {
    return true;
  }

  std::map<std::string, std::string> annotations;
  annotations["binary"] = argv[0] == nullptr ? std::string() : std::string(argv[0]);
  annotations["pid"] = std::to_string(CHIRP_GETPID());
  std::string cmd;
  for (int i = 0; i < argc && cmd.size() < kCmdAnnotationLimit; ++i) {
    if (argv[i] == nullptr) {
      continue;
    }
    if (i > 0) {
      cmd += ' ';
    }
    if (cmd.size() + std::char_traits<char>::length(argv[i]) > kCmdAnnotationLimit) {
      break;
    }
    cmd += argv[i];
  }
  annotations["cmd"] = cmd;
  annotations["crash_dir"] = opts.crash_dir;

  // Empty URL = no egress: the handler starts no uploader thread, and dumps
  // are written locally only. The database and metrics share crash_dir and
  // are managed as one database.
  const base::FilePath db(opts.crash_dir);
  return crashpad::CrashpadClient().StartHandler(
      base::FilePath(opts.handler_path), db, db, opts.upload_url, annotations,
      /*arguments=*/std::vector<std::string>(),
      /*restartable=*/true,
      /*asynchronous_start=*/false);
#endif
}

}  // namespace chirp::common::crash
