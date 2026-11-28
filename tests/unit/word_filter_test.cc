#include <sys/stat.h>

#include <fcntl.h>
#include <unistd.h>

#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

#include "gtest/gtest.h"
#include "word_filter.h"

namespace {

using chirp::chat::WordFilter;
using chirp::chat::WordFilterOptions;
using chirp::chat::WordFilterPolicy;
using chirp::chat::WordFilterPolicyFromString;

// A lexicon file that removes itself when the test ends.
class TempLexicon {
 public:
  TempLexicon() {
    path_ = (std::filesystem::temp_directory_path() /
             ("chirp_word_filter_" + std::to_string(::getpid()) + "_" +
              std::to_string(reinterpret_cast<long>(this)) + ".txt"))
                .string();
  }
  ~TempLexicon() { std::remove(path_.c_str()); }

  TempLexicon(const TempLexicon&) = delete;
  TempLexicon& operator=(const TempLexicon&) = delete;

  const std::string& path() const { return path_; }

  void Write(const std::string& content) const {
    FILE* f = std::fopen(path_.c_str(), "w");
    ASSERT_NE(f, nullptr);
    std::fputs(content.c_str(), f);
    std::fclose(f);
  }

  // Forces a fresh mtime regardless of the filesystem's timestamp
  // granularity, so hot-reload tests do not depend on wall-clock timing.
  void TouchNewMtime() const {
    struct timespec times[2];
    times[0].tv_sec = 0;
    times[0].tv_nsec = UTIME_NOW;
    times[1].tv_sec = 1'700'000'000 + static_cast<long>(counter_++) * 10;
    times[1].tv_nsec = 0;
    ::utimensat(AT_FDCWD, path_.c_str(), times, 0);
  }

 private:
  std::string path_;
  mutable long counter_ = 0;
};

TEST(WordFilterTest, PolicyFromStringAcceptsTheThreeLevels) {
  EXPECT_EQ(WordFilterPolicyFromString("replace"), WordFilterPolicy::kReplace);
  EXPECT_EQ(WordFilterPolicyFromString("REJECT"), WordFilterPolicy::kReject);
  EXPECT_EQ(WordFilterPolicyFromString("Record"), WordFilterPolicy::kRecord);
  // Unknown spellings fall back to the least surprising default.
  EXPECT_EQ(WordFilterPolicyFromString("nonsense"), WordFilterPolicy::kReplace);
}

TEST(WordFilterTest, DisabledWithoutLexiconPathIsNoOp) {
  WordFilter filter(WordFilterOptions{});
  EXPECT_FALSE(filter.enabled());
  std::string content = "anything goes";
  EXPECT_TRUE(filter.Filter("sender", &content));
  EXPECT_EQ(content, "anything goes");
  EXPECT_EQ(filter.word_count(), 0u);
}

TEST(WordFilterTest, MissingLexiconFileFailsOpen) {
  WordFilterOptions options;
  options.lexicon_path = "/nonexistent/chirp_lexicon.txt";
  WordFilter filter(options);
  // A broken lexicon must not take chat down: the filter runs empty.
  EXPECT_FALSE(filter.enabled());
  std::string content = "hello";
  EXPECT_TRUE(filter.Filter("sender", &content));
  EXPECT_EQ(content, "hello");
}

TEST(WordFilterTest, LoadSkipsBlankLinesCommentsAndDuplicates) {
  TempLexicon file;
  file.Write("# comment\n\n  spaced  \nbadword\nBADWORD\nlast\n");
  WordFilterOptions options;
  options.lexicon_path = file.path();
  options.reload_check_interval_ms = 0;
  WordFilter filter(options);
  EXPECT_TRUE(filter.enabled());
  // "spaced", the deduplicated "badword", and "last" survive.
  EXPECT_EQ(filter.word_count(), 3u);
}

TEST(WordFilterTest, LoadTrimsTrailingWhitespaceAndCrWithoutNewline) {
  TempLexicon file;
  // fgets splits on '\n' only: CRLF, bare trailing spaces on a middle line,
  // and a final line without a newline all exercise different trim exits.
  file.Write("alpha  \r\nbeta   \ngamma   ");
  WordFilterOptions options;
  options.lexicon_path = file.path();
  options.reload_check_interval_ms = 0;
  WordFilter filter(options);
  EXPECT_TRUE(filter.enabled());
  EXPECT_EQ(filter.word_count(), 3u);
  std::string content = "alpha beta gamma";
  EXPECT_TRUE(filter.Filter("sender", &content));
  EXPECT_EQ(content, "** ** **");
}

TEST(WordFilterTest, ReplaceMasksHitsAndKeepsTheRest) {
  TempLexicon file;
  file.Write("badword\nevil\n");
  WordFilterOptions options;
  options.lexicon_path = file.path();
  options.reload_check_interval_ms = 0;
  WordFilter filter(options);

  std::string content = "a BADWORD and an Evil plan";
  EXPECT_TRUE(filter.Filter("sender", &content));
  EXPECT_EQ(content, "a ** and an ** plan");
}

// Hits() is the read-only verdict the voice ASR chain consumes; the content
// must stay untouched and the count must match what kReplace would mask.
TEST(WordFilterTest, HitsCountsEveryOccurrenceAndLeavesContentUntouched) {
  TempLexicon file;
  file.Write("badword\nevil\n");
  WordFilterOptions options;
  options.lexicon_path = file.path();
  options.reload_check_interval_ms = 0;
  WordFilter filter(options);

  std::string content = "a BADWORD, an EVIL plan and one more badword";
  EXPECT_EQ(filter.Hits(content), 3);
  EXPECT_EQ(content, "a BADWORD, an EVIL plan and one more badword");

  std::string clean = "nothing wrong here";
  EXPECT_EQ(filter.Hits(clean), 0);
  EXPECT_EQ(clean, "nothing wrong here");
}

TEST(WordFilterTest, HitsIsZeroOnADisabledFilter) {
  WordFilterOptions options;  // no lexicon path
  WordFilter filter(options);
  EXPECT_EQ(filter.Hits("badword"), 0);
}

TEST(WordFilterTest, ReplaceCollapsesAdjacentMaskedRunsIntoOneReplacement) {
  TempLexicon file;
  file.Write("bad\n");
  WordFilterOptions options;
  options.lexicon_path = file.path();
  options.reload_check_interval_ms = 0;
  WordFilter filter(options);

  std::string content = "xbadbadbadx";
  EXPECT_TRUE(filter.Filter("sender", &content));
  EXPECT_EQ(content, "x**x");
}

TEST(WordFilterTest, ReplaceMatchesChineseTermsByteWise) {
  TempLexicon file;
  file.Write("敏感词\n");
  WordFilterOptions options;
  options.lexicon_path = file.path();
  options.reload_check_interval_ms = 0;
  WordFilter filter(options);

  std::string content = "这是敏感词内容";
  EXPECT_TRUE(filter.Filter("sender", &content));
  EXPECT_EQ(content, "这是**内容");
}

TEST(WordFilterTest, RejectReturnsFalseAndLeavesContentUntouched) {
  TempLexicon file;
  file.Write("badword\n");
  WordFilterOptions options;
  options.lexicon_path = file.path();
  options.policy = WordFilterPolicy::kReject;
  options.reload_check_interval_ms = 0;
  WordFilter filter(options);

  std::string content = "a badword here";
  EXPECT_FALSE(filter.Filter("sender", &content));
  EXPECT_EQ(content, "a badword here");
  // Clean content still passes under reject.
  std::string clean = "all good";
  EXPECT_TRUE(filter.Filter("sender", &clean));
}

TEST(WordFilterTest, RecordPassesContentThroughUnchanged) {
  TempLexicon file;
  file.Write("badword\n");
  WordFilterOptions options;
  options.lexicon_path = file.path();
  options.policy = WordFilterPolicy::kRecord;
  options.reload_check_interval_ms = 0;
  WordFilter filter(options);

  std::string content = "a badword here";
  EXPECT_TRUE(filter.Filter("sender", &content));
  EXPECT_EQ(content, "a badword here");
}

TEST(WordFilterTest, HotReloadPicksUpLexiconChanges) {
  TempLexicon file;
  file.Write("oldterm\n");
  WordFilterOptions options;
  options.lexicon_path = file.path();
  options.reload_check_interval_ms = 0;
  WordFilter filter(options);
  EXPECT_EQ(filter.word_count(), 1u);

  file.Write("newterm\n");
  file.TouchNewMtime();
  std::string content = "say newterm now";
  EXPECT_TRUE(filter.Filter("sender", &content));
  EXPECT_EQ(content, "say ** now");
  EXPECT_EQ(filter.word_count(), 1u);
}

TEST(WordFilterTest, ReloadCheckIsThrottledWithinTheInterval) {
  TempLexicon file;
  file.Write("oldterm\n");
  WordFilterOptions options;
  options.lexicon_path = file.path();
  options.reload_check_interval_ms = 60'000;
  WordFilter filter(options);
  ASSERT_EQ(filter.word_count(), 1u);

  file.Write("newterm\nsecond\n");
  file.TouchNewMtime();
  // Inside the throttle window the on-disk change is invisible; once the
  // window elapses, the next check reloads (two terms now).
  filter.ReloadIfStale(1'000);
  EXPECT_EQ(filter.word_count(), 1u);
  filter.ReloadIfStale(61'001);
  EXPECT_EQ(filter.word_count(), 2u);
}

TEST(WordFilterTest, MissingFileAfterLoadSkipsReload) {
  TempLexicon file;
  file.Write("oldterm\n");
  WordFilterOptions options;
  options.lexicon_path = file.path();
  options.reload_check_interval_ms = 0;
  WordFilter filter(options);
  ASSERT_EQ(filter.word_count(), 1u);

  // Unlink the lexicon: mtime reads as 0 and the reload is skipped so the
  // in-memory terms stay in place.
  std::remove(file.path().c_str());
  filter.ReloadIfStale(10'000);
  EXPECT_EQ(filter.word_count(), 1u);
  EXPECT_TRUE(filter.enabled());
}

} // namespace

// Lexicon distribution (docs/design-notes/word_filter.md, the lexicon
// distribution protocol section): monotonic versioning, SerializeLexicon
// normalizing the text, and the on_reload callback timing.
TEST(WordFilterTest, VersionStartsAtOneAndBumpsOnEveryLoad) {
  TempLexicon file;
  file.Write("spam\n");
  WordFilterOptions options;
  options.lexicon_path = file.path();
  options.reload_check_interval_ms = 0;
  WordFilter filter(options);
  EXPECT_EQ(filter.version(), 1);

  file.Write("spam\nsecond\n");
  file.TouchNewMtime();
  filter.ReloadIfStale(10'000);
  EXPECT_EQ(filter.version(), 2);
}

TEST(WordFilterTest, UnreadableFileStillBumpsTheVersion) {
  WordFilterOptions options;
  options.lexicon_path = "/nonexistent/chirp_lexicon_dir/none.txt";
  WordFilter filter(options);
  EXPECT_EQ(filter.version(), 1);
  EXPECT_EQ(filter.word_count(), 0u);
  EXPECT_FALSE(filter.enabled());
}

TEST(WordFilterTest, UnreadableFileReloadStillFiresTheCallback) {
  TempLexicon file;
  file.Write("spam\n");
  WordFilterOptions options;
  options.lexicon_path = file.path();
  options.reload_check_interval_ms = 0;
  WordFilter filter(options);
  ASSERT_EQ(filter.version(), 1);

  std::vector<int64_t> seen;
  filter.set_on_reload([&seen](int64_t version) { seen.push_back(version); });

  // The file must stay stat-able or ReloadIfStale skips the reload, so strip
  // read permission instead of removing it: the reload then fails at fopen,
  // the lexicon becomes empty+disabled, and the version still bumps with the
  // callback firing (fail-open consumers observe the transition).
  file.Write("second\n");
  file.TouchNewMtime();
  ::chmod(file.path().c_str(), 0000);
  filter.ReloadIfStale(10'000);
  ::chmod(file.path().c_str(), 0600);
  ASSERT_EQ(seen.size(), 1u);
  EXPECT_EQ(seen[0], 2);
  EXPECT_EQ(filter.version(), 2);
  EXPECT_EQ(filter.word_count(), 0u);
  EXPECT_FALSE(filter.enabled());
}

TEST(WordFilterTest, SerializeLexiconEmitsNormalizedLowercaseSortedText) {
  TempLexicon file;
  file.Write("Zeta\n  alpha  \n# comment\n\nalpha\n");
  WordFilterOptions options;
  options.lexicon_path = file.path();
  WordFilter filter(options);
  EXPECT_EQ(filter.SerializeLexicon(), "alpha\nzeta\n");
}

TEST(WordFilterTest, OnReloadFiresOnlyOnLoadsAfterSubscription) {
  TempLexicon file;
  file.Write("spam\n");
  WordFilterOptions options;
  options.lexicon_path = file.path();
  options.reload_check_interval_ms = 0;
  WordFilter filter(options);

  std::vector<int64_t> seen;
  filter.set_on_reload([&seen](int64_t version) { seen.push_back(version); });

  // No load happened since the callback was set: nothing fired yet.
  EXPECT_TRUE(seen.empty());
  file.Write("spam\nsecond\n");
  file.TouchNewMtime();
  filter.ReloadIfStale(10'000);
  ASSERT_EQ(seen.size(), 1u);
  EXPECT_EQ(seen[0], filter.version());
  // A throttled check that finds nothing must not fire the callback.
  filter.ReloadIfStale(10'001);
  EXPECT_EQ(seen.size(), 1u);
}
