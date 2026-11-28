// Unit tests for the recall tombstone primitives (recall_tombstone.h): the
// basic in-memory history vector and the Redis history mirror share this one
// "flag + erase the body" implementation, and HybridMessageStore's hot-tier
// rewrite goes through it too. A tombstone means the original text no longer
// exists, so content must be cleared along with is_recalled — setting only the
// flag would leave the original text lying in the archive.

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "fake_servers.h"
#include "in_memory_redis.h"
#include "network/redis_client.h"
#include "proto/chat.pb.h"
#include "recall_tombstone.h"

namespace {

chirp::chat::ChatMessage MakeMsg(const std::string& id, const std::string& content) {
  chirp::chat::ChatMessage msg;
  msg.set_message_id(id);
  msg.set_sender_id("alice");
  msg.set_content(content);
  msg.set_timestamp(1000);
  return msg;
}

// --- in-memory history vector ---------------------------------------------

TEST(RecallTombstoneMemoryTest, MarksInPlaceAndErasesBody) {
  std::vector<chirp::chat::ChatMessage> history = {
      MakeMsg("m1", "the original text"), MakeMsg("m2", "keep me")};

  chirp::chat::MarkRecalledInMemory(history, "m1");

  EXPECT_TRUE(history[0].is_recalled());
  EXPECT_TRUE(history[0].content().empty());
  EXPECT_EQ(history[0].message_id(), "m1");
  EXPECT_EQ(history[0].sender_id(), "alice");  // only the body is erased; all other fields are untouched
  EXPECT_FALSE(history[1].is_recalled());
  EXPECT_EQ(history[1].content(), "keep me");
}

TEST(RecallTombstoneMemoryTest, IdempotentAndUnknownIdIsNoop) {
  std::vector<chirp::chat::ChatMessage> history = {MakeMsg("m1", "secret")};
  chirp::chat::MarkRecalledInMemory(history, "m1");
  const chirp::chat::ChatMessage after_first = history[0];

  chirp::chat::MarkRecalledInMemory(history, "m1");  // repeated recall
  EXPECT_EQ(history[0].SerializeAsString(), after_first.SerializeAsString());

  chirp::chat::MarkRecalledInMemory(history, "nope");  // no hit: nothing changes
  ASSERT_EQ(history.size(), 1u);
  EXPECT_TRUE(history[0].is_recalled());
  EXPECT_TRUE(history[0].content().empty());
}

// --- Redis history mirror (ChatMessage proto bytes) -----------------------

class RecallTombstoneRedisTest : public ::testing::Test {
 protected:
  void SetUp() override {
    store_ = std::make_unique<chirp_test::InMemoryRedis>();
    fake_ = std::make_unique<chirp_test::FakeRedisServer>(
        [this](const std::vector<std::string>& args) { return store_->Handle(args); });
    client_ = std::make_unique<chirp::network::RedisClient>("127.0.0.1", fake_->port());
  }

  void TearDown() override {
    client_.reset();
    fake_.reset();
  }

  void Seed(const std::vector<std::string>& blobs) {
    for (const auto& blob : blobs) {
      store_->PushDirect(key_, blob);
    }
  }

  std::unique_ptr<chirp_test::InMemoryRedis> store_;
  std::unique_ptr<chirp_test::FakeRedisServer> fake_;
  std::unique_ptr<chirp::network::RedisClient> client_;
  const std::string key_ = "chirp:chat:history:ch1";
};

TEST_F(RecallTombstoneRedisTest, RewritesHitInPlaceKeepingOrder) {
  Seed({MakeMsg("m1", "first").SerializeAsString(),
        "garbage-not-proto",
        MakeMsg("m2", "second").SerializeAsString()});

  EXPECT_TRUE(chirp::chat::MarkRecalledInRedisList(*client_, key_, "m2"));

  const auto blobs = store_->ListDirect(key_);
  ASSERT_EQ(blobs.size(), 3u);
  chirp::chat::ChatMessage head;
  ASSERT_TRUE(head.ParseFromArray(blobs[0].data(), static_cast<int>(blobs[0].size())));
  EXPECT_EQ(head.message_id(), "m1");
  EXPECT_FALSE(head.is_recalled());
  EXPECT_EQ(head.content(), "first");
  EXPECT_EQ(blobs[1], "garbage-not-proto");  // unparseable entries are neither touched nor fatal
  chirp::chat::ChatMessage hit;
  ASSERT_TRUE(hit.ParseFromArray(blobs[2].data(), static_cast<int>(blobs[2].size())));
  EXPECT_EQ(hit.message_id(), "m2");
  EXPECT_TRUE(hit.is_recalled());
  EXPECT_TRUE(hit.content().empty());
}

TEST_F(RecallTombstoneRedisTest, IdempotentSecondMarkWritesNothing) {
  const std::string blob = MakeMsg("m1", "text").SerializeAsString();
  Seed({blob});
  ASSERT_TRUE(chirp::chat::MarkRecalledInRedisList(*client_, key_, "m1"));
  const auto after_first = store_->ListDirect(key_);
  ASSERT_EQ(after_first.size(), 1u);

  // Entries already flagged skip the write-back: both idempotent and saves a needless LSET.
  EXPECT_TRUE(chirp::chat::MarkRecalledInRedisList(*client_, key_, "m1"));
  EXPECT_EQ(store_->ListDirect(key_)[0], after_first[0]);

  // A miss is also a success (nothing to do is not a failure), and no entry is rewritten.
  EXPECT_TRUE(chirp::chat::MarkRecalledInRedisList(*client_, key_, "absent"));
  EXPECT_EQ(store_->ListDirect(key_)[0], after_first[0]);
}

TEST_F(RecallTombstoneRedisTest, EmptyKeySucceedsWithoutWriting) {
  EXPECT_TRUE(chirp::chat::MarkRecalledInRedisList(*client_, "chirp:chat:history:empty", "m1"));
}

TEST_F(RecallTombstoneRedisTest, ReportsWriteFailure) {
  chirp_test::InMemoryRedis backing;
  chirp_test::FakeRedisServer refusing(
      [&backing](const std::vector<std::string>& args) {
        if (args[0] == "LSET") {
          return std::string("-ERR injected\r\n");
        }
        return backing.Handle(args);
      });
  chirp::network::RedisClient client("127.0.0.1", refusing.port());
  backing.PushDirect("k", MakeMsg("m1", "text").SerializeAsString());

  EXPECT_FALSE(chirp::chat::MarkRecalledInRedisList(client, "k", "m1"));
  // On write failure the entry stays as it was (unflagged, original text intact); the caller decides on compensation or alerting.
  chirp::chat::ChatMessage untouched;
  const auto blobs = backing.ListDirect("k");
  ASSERT_TRUE(untouched.ParseFromArray(blobs[0].data(),
                                       static_cast<int>(blobs[0].size())));
  EXPECT_FALSE(untouched.is_recalled());
  EXPECT_EQ(untouched.content(), "text");
}

TEST_F(RecallTombstoneRedisTest, PartialFailureKeepsFailingResult) {
  // Two entries hit the same id: the first LSET is injected to fail, the second
  // writes back normally. The second LSET succeeds, but the short-circuit's
  // right side has ok already false — the overall result stays failed. Entries
  // that wrote successfully are not rolled back; the caller compensates based on the return value.
  chirp_test::InMemoryRedis backing;
  int lset_calls = 0;
  chirp_test::FakeRedisServer partial(
      [&backing, &lset_calls](const std::vector<std::string>& args) {
        if (args[0] == "LSET" && ++lset_calls == 1) {
          return std::string("-ERR injected\r\n");
        }
        return backing.Handle(args);
      });
  chirp::network::RedisClient client("127.0.0.1", partial.port());
  backing.PushDirect("k", MakeMsg("m1", "first").SerializeAsString());
  backing.PushDirect("k", MakeMsg("m1", "second").SerializeAsString());

  EXPECT_FALSE(chirp::chat::MarkRecalledInRedisList(client, "k", "m1"));
  const auto blobs = backing.ListDirect("k");
  ASSERT_EQ(blobs.size(), 2u);
  chirp::chat::ChatMessage head, tail;
  ASSERT_TRUE(head.ParseFromArray(blobs[0].data(), static_cast<int>(blobs[0].size())));
  EXPECT_FALSE(head.is_recalled());  // the failed entry stays as it was
  EXPECT_EQ(head.content(), "first");
  ASSERT_TRUE(tail.ParseFromArray(blobs[1].data(), static_cast<int>(blobs[1].size())));
  EXPECT_TRUE(tail.is_recalled());  // the successful entry is written as usual
  EXPECT_TRUE(tail.content().empty());
}

} // namespace
