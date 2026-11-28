// crash_handler unit tests: directory/URL/handler lookup order, leftover dump
// scan, degraded paths. In coverage builds crashpad is off (CHIRP_HAVE_CRASHPAD
// undefined) and Initialize takes the no-op stub — that branch can be asserted
// safely; in crashpad-ON builds Initialize actually spawns the handler process,
// so the matching cases compile to nothing (the real-spawn path's E2E lives in
// tools/crash_probe).

#include "common/crash_handler.h"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <vector>

#include <gtest/gtest.h>

namespace {

namespace fs = std::filesystem;

// getenv/setenv have no process-level concurrency and unit tests run in order; each case explicitly clears the stage before setting it up.
class ScopedEnv {
 public:
  ScopedEnv(const char* name, const std::string& value) : name_(name) {
    setenv(name_.c_str(), value.c_str(), 1);
  }
  ~ScopedEnv() { unsetenv(name_.c_str()); }

 private:
  std::string name_;
};

class UnsetEnv {
 public:
  explicit UnsetEnv(const char* name) : name_(name) { unsetenv(name_.c_str()); }

 private:
  std::string name_;
};

// argv builder: string list → char* (holds storage that lives for the test).
struct Argv {
  std::vector<std::string> args;
  std::vector<char*> ptrs;
  char** get() { return ptrs.data(); }
};

Argv MakeArgv(std::initializer_list<std::string> args) {
  Argv argv;
  argv.args = args;
  for (const std::string& a : argv.args) {
    argv.ptrs.push_back(const_cast<char*>(a.c_str()));
  }
  argv.ptrs.push_back(nullptr);
  return argv;
}

fs::path WriteFile(const fs::path& path) {
  fs::create_directories(path.parent_path());
  FILE* f = std::fopen(path.c_str(), "wb");
  if (f != nullptr) {
    std::fputs("x", f);
    std::fclose(f);
  }
  return path;
}

}  // namespace

TEST(CrashHandlerTest, ResolveOptionsDefaults) {
  UnsetEnv d("CHIRP_CRASH_DIR"), u("CHIRP_CRASH_UPLOAD_URL"), h("CHIRP_CRASH_HANDLER");
  Argv argv = MakeArgv({"prog", "--unrelated=1"});
  const auto opts = chirp::common::crash::ResolveOptions(1, argv.get(), "/nonexistent/exe/dir");
  EXPECT_EQ(opts.crash_dir, "crash_dumps");
  EXPECT_EQ(opts.upload_url, "");
  // No handler in the exe directory or any ancestor: empty string (collection disabled), no throw.
  EXPECT_EQ(opts.handler_path, "");
}

TEST(CrashHandlerTest, ResolveCrashDirPrecedence) {
  UnsetEnv u("CHIRP_CRASH_UPLOAD_URL"), h("CHIRP_CRASH_HANDLER");
  // flag > env > default.
  {
    ScopedEnv env("CHIRP_CRASH_DIR", "/from/env");
    Argv argv = MakeArgv({"prog"});
    EXPECT_EQ(chirp::common::crash::ResolveOptions(1, argv.get(), "").crash_dir, "/from/env");
  }
  {
    ScopedEnv env("CHIRP_CRASH_DIR", "/from/env");
    Argv argv = MakeArgv({"prog", "--crash_dir=/from/flag", "other"});
    EXPECT_EQ(chirp::common::crash::ResolveOptions(3, argv.get(), "").crash_dir, "/from/flag");
  }
  {
    UnsetEnv d("CHIRP_CRASH_DIR");
    Argv argv = MakeArgv({"prog"});
    EXPECT_EQ(chirp::common::crash::ResolveOptions(1, argv.get(), "").crash_dir, "crash_dumps");
  }
}

TEST(CrashHandlerTest, ResolveUploadUrlPrecedence) {
  UnsetEnv d("CHIRP_CRASH_DIR"), h("CHIRP_CRASH_HANDLER");
  {
    ScopedEnv env("CHIRP_CRASH_UPLOAD_URL", "https://collector/env");
    Argv argv = MakeArgv({"prog"});
    EXPECT_EQ(chirp::common::crash::ResolveOptions(1, argv.get(), "").upload_url, "https://collector/env");
  }
  {
    ScopedEnv env("CHIRP_CRASH_UPLOAD_URL", "https://collector/env");
    Argv argv = MakeArgv({"prog", "--crash_upload_url=https://collector/flag"});
    EXPECT_EQ(chirp::common::crash::ResolveOptions(2, argv.get(), "").upload_url, "https://collector/flag");
  }
  {
    UnsetEnv u("CHIRP_CRASH_UPLOAD_URL");
    Argv argv = MakeArgv({"prog"});
    EXPECT_EQ(chirp::common::crash::ResolveOptions(1, argv.get(), "").upload_url, "");
  }
}

TEST(CrashHandlerTest, ResolveHandlerEnvOverride) {
  UnsetEnv d("CHIRP_CRASH_DIR"), u("CHIRP_CRASH_UPLOAD_URL");
  Argv argv = MakeArgv({"prog"});
  const fs::path base = fs::path(::testing::TempDir()) / "crash_handler_test";
  fs::remove_all(base);

  // env points at a real file: used directly.
  const fs::path handler = WriteFile(base / "custom_handler");
  {
    ScopedEnv env("CHIRP_CRASH_HANDLER", handler.string());
    EXPECT_EQ(chirp::common::crash::ResolveOptions(1, argv.get(), "").handler_path, handler.string());
  }
  // env points at a nonexistent file: falls back to the exe-directory lookup order.
  {
    ScopedEnv env("CHIRP_CRASH_HANDLER", (base / "missing").string());
    EXPECT_EQ(chirp::common::crash::ResolveOptions(1, argv.get(), "/nonexistent/exe/dir").handler_path, "");
  }
}

TEST(CrashHandlerTest, ResolveHandlerWalkUp) {
  UnsetEnv d("CHIRP_CRASH_DIR"), u("CHIRP_CRASH_UPLOAD_URL"), h("CHIRP_CRASH_HANDLER");
  Argv argv = MakeArgv({"prog"});
  const fs::path base = fs::path(::testing::TempDir()) / "crash_handler_walkup";
  fs::remove_all(base);

  // A hit in the same directory as the exe.
  WriteFile(base / "bin" / "crashpad_handler");
  EXPECT_EQ(chirp::common::crash::ResolveOptions(1, argv.get(), (base / "bin").string()).handler_path,
            (base / "bin" / "crashpad_handler").string());

  // A hit while walking up (build/services/<group>/<service>/ → build/ is 3 levels, within the 4-level cap).
  fs::remove_all(base);
  WriteFile(base / "crashpad_handler");
  EXPECT_EQ(chirp::common::crash::ResolveOptions(1, argv.get(), (base / "s1" / "s2" / "s3").string()).handler_path,
            (base / "crashpad_handler").string());

  // 5 levels deep: same directory + 4 levels up cannot reach the root, so no hit.
  fs::remove_all(base);
  WriteFile(base / "crashpad_handler");
  EXPECT_EQ(chirp::common::crash::ResolveOptions(1, argv.get(), (base / "a" / "b" / "c" / "d" / "e").string()).handler_path,
            "");

  // Empty exe directory: no lookup at all.
  fs::remove_all(base);
  EXPECT_EQ(chirp::common::crash::ResolveOptions(1, argv.get(), "").handler_path, "");
}

TEST(CrashHandlerTest, PeekFlagSkipsNullArgvSlots) {
  UnsetEnv d("CHIRP_CRASH_DIR"), u("CHIRP_CRASH_UPLOAD_URL"), h("CHIRP_CRASH_HANDLER");
  Argv argv = MakeArgv({"prog", "unused"});
  argv.ptrs[1] = nullptr;  // a null slot inside the loop body: skipped without crashing, lookup order unaffected
  const auto opts = chirp::common::crash::ResolveOptions(2, argv.get(), "");
  EXPECT_EQ(opts.crash_dir, "crash_dumps");
}

TEST(CrashHandlerTest, PendingReportsScansNewAndPendingOnly) {
  const fs::path base = fs::path(::testing::TempDir()) / "crash_pending_test";
  fs::remove_all(base);
  EXPECT_TRUE(chirp::common::crash::PendingReports(base.string()).empty());

  WriteFile(base / "new" / "b.dmp");
  WriteFile(base / "new" / "a.dmp");
  WriteFile(base / "new" / "ignored.txt");
  fs::create_directories(base / "new" / "subdir");  // directory entries are skipped
  WriteFile(base / "pending" / "c.dmp");
  WriteFile(base / "completed" / "d.dmp");  // the already-uploaded area is not scanned
  const auto reports = chirp::common::crash::PendingReports(base.string());
  EXPECT_EQ(reports, (std::vector<std::string>{"new/a.dmp", "new/b.dmp", "pending/c.dmp"}));
}

#ifndef CHIRP_HAVE_CRASHPAD
// No-op stub branch: directory creation succeeds, false is returned, and
// leftover dumps do not change the return value.
// (In crashpad-ON builds Initialize actually spawns the handler process, so
// that is not asserted here.)
TEST(CrashHandlerTest, InitializeNoopStubCreatesDirAndDegrades) {
  UnsetEnv d("CHIRP_CRASH_DIR"), u("CHIRP_CRASH_UPLOAD_URL"), h("CHIRP_CRASH_HANDLER");
  const fs::path base = fs::path(::testing::TempDir()) / "crash_init_test";
  fs::remove_all(base);

  Argv argv = MakeArgv({"prog", "--crash_dir=" + base.string()});
  EXPECT_FALSE(chirp::common::crash::Initialize(2, argv.get()));
  EXPECT_TRUE(fs::is_directory(base));

  // Re-run: leftover dumps present, the Warn line is still logged, degradation still normal.
  WriteFile(base / "new" / "leftover.dmp");
  EXPECT_FALSE(chirp::common::crash::Initialize(2, argv.get()));
  EXPECT_EQ(chirp::common::crash::PendingReports(base.string()),
            (std::vector<std::string>{"new/leftover.dmp"}));
}

TEST(CrashHandlerTest, InitializeBadCrashDirDegrades) {
  UnsetEnv u("CHIRP_CRASH_UPLOAD_URL"), h("CHIRP_CRASH_HANDLER");
  // The directory path is occupied by a regular file: create_directories fails → Warn + false.
  const fs::path blocker = WriteFile(fs::path(::testing::TempDir()) / "crash_init_blocker");
  Argv argv = MakeArgv({"prog", "--crash_dir=" + blocker.string()});
  EXPECT_FALSE(chirp::common::crash::Initialize(2, argv.get()));
}
#endif  // !CHIRP_HAVE_CRASHPAD
