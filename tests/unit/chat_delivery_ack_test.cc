// Unit tests for the client delivery-ack manager: pending tracking, ack
// confirmation, timeout requeue into the offline path (with its per-device
// bucket slot), and the capability lifecycle of ack-aware sessions.

#include <gtest/gtest.h>

#include <memory>
#include <string>
#include <vector>

#include "delivery_ack_manager.h"

namespace chirp::chat {
namespace {

class FakeSession : public network::Session {
 public:
  void Send(std::string) override {}
  void SendAndClose(std::string) override {}
  void Close() override {}
  bool IsClosed() const override { return false; }
  std::string RemoteAddress() const override { return "127.0.0.1"; }
};

// Requeue/late-ack events: (user, slot, payload) triples -- slot is the
// offline bucket recorded for that delivery; both requeue and cleanup land
// precisely in that bucket (P1-5 per-device split).
struct Event {
  std::string user;
  std::string slot;
  std::string payload;
};

struct Recorded {
  std::vector<Event> requeued;
  std::vector<Event> late_acked;
};

DeliveryAckManager::Config FastConfig() {
  DeliveryAckManager::Config config;
  config.timeout_ms = 60;
  config.scan_interval_ms = 20;
  return config;
}

TEST(DeliveryAckTest, AckBeforeTimeoutClearsPendingWithoutRequeue) {
  asio::io_context io;
  Recorded recorded;
  DeliveryAckManager manager(io, FastConfig(),
                             [&](const std::string& u, const std::string& s,
                                 const std::string& p) {
                               recorded.requeued.push_back({u, s, p});
                             },
                             [&](const std::string& u, const std::string& s,
                                 const std::string& p) {
                               recorded.late_acked.push_back({u, s, p});
                             });
  manager.Start();

  manager.Track("msg_1", "", "user_2", kDefaultOfflineSlot, "payload");
  EXPECT_EQ(manager.pending_count(), 1u);
  EXPECT_TRUE(manager.Acknowledge("msg_1", ""));
  EXPECT_EQ(manager.pending_count(), 0u);

  io.run_for(std::chrono::milliseconds(200));

  EXPECT_TRUE(recorded.requeued.empty());
  EXPECT_TRUE(recorded.late_acked.empty());
}

TEST(DeliveryAckTest, TimeoutRequeuesExactlyOnce) {
  asio::io_context io;
  Recorded recorded;
  DeliveryAckManager manager(io, FastConfig(),
                             [&](const std::string& u, const std::string& s,
                                 const std::string& p) {
                               recorded.requeued.push_back({u, s, p});
                             },
                             [](const std::string&, const std::string&,
                                const std::string&) {});
  manager.Start();

  manager.Track("msg_1", "", "user_2", kDefaultOfflineSlot, "the-payload");
  io.run_for(std::chrono::milliseconds(200));

  ASSERT_EQ(recorded.requeued.size(), 1u);
  EXPECT_EQ(recorded.requeued[0].user, "user_2");
  EXPECT_EQ(recorded.requeued[0].slot, kDefaultOfflineSlot);
  EXPECT_EQ(recorded.requeued[0].payload, "the-payload");
  EXPECT_EQ(manager.pending_count(), 0u);
}

TEST(DeliveryAckTest, LateAckAfterRequeueInvokesCleanup) {
  asio::io_context io;
  Recorded recorded;
  DeliveryAckManager manager(io, FastConfig(),
                             [&](const std::string& u, const std::string& s,
                                 const std::string& p) {
                               recorded.requeued.push_back({u, s, p});
                             },
                             [&](const std::string& u, const std::string& s,
                                 const std::string& p) {
                               recorded.late_acked.push_back({u, s, p});
                             });
  manager.Start();

  manager.Track("msg_1", "", "user_2", kDefaultOfflineSlot, "the-payload");
  io.run_for(std::chrono::milliseconds(200));
  ASSERT_EQ(recorded.requeued.size(), 1u);

  EXPECT_TRUE(manager.Acknowledge("msg_1", ""));
  ASSERT_EQ(recorded.late_acked.size(), 1u);
  EXPECT_EQ(recorded.late_acked[0].user, "user_2");
  EXPECT_EQ(recorded.late_acked[0].slot, kDefaultOfflineSlot);
  EXPECT_EQ(recorded.late_acked[0].payload, "the-payload");

  // A second ack for the same id is a no-op (offline copy already removed).
  EXPECT_FALSE(manager.Acknowledge("msg_1", ""));
  EXPECT_EQ(recorded.late_acked.size(), 1u);
}

TEST(DeliveryAckTest, UnknownAckIsANoop) {
  asio::io_context io;
  Recorded recorded;
  DeliveryAckManager manager(io, FastConfig(),
                             [&](const std::string& u, const std::string& s,
                                 const std::string& p) {
                               recorded.requeued.push_back({u, s, p});
                             },
                             [&](const std::string& u, const std::string& s,
                                 const std::string& p) {
                               recorded.late_acked.push_back({u, s, p});
                             });
  manager.Start();

  EXPECT_FALSE(manager.Acknowledge("never_tracked", ""));
  EXPECT_FALSE(manager.Acknowledge("", ""));
  EXPECT_TRUE(recorded.requeued.empty());
  EXPECT_TRUE(recorded.late_acked.empty());
}

TEST(DeliveryAckTest, RetrackingSameMessageRefreshesInsteadOfDuplicating) {
  asio::io_context io;
  Recorded recorded;
  DeliveryAckManager manager(io, FastConfig(),
                             [&](const std::string& u, const std::string& s,
                                 const std::string& p) {
                               recorded.requeued.push_back({u, s, p});
                             },
                             [](const std::string&, const std::string&,
                                const std::string&) {});
  manager.Start();

  manager.Track("msg_1", "", "user_2", kDefaultOfflineSlot, "first");
  manager.Track("msg_1", "", "user_2", kDefaultOfflineSlot, "second");
  EXPECT_EQ(manager.pending_count(), 1u);

  EXPECT_TRUE(manager.Acknowledge("msg_1", ""));
  io.run_for(std::chrono::milliseconds(200));
  EXPECT_TRUE(recorded.requeued.empty());
}

TEST(DeliveryAckTest, AckMatchesByDeliverySubject) {
  // P1-5 remainder: with two in-flight deliveries for the same message_id
  // (initial send + replay copy), the ack's delivery_id targets exactly one
  // delivery without cross-talk.
  asio::io_context io;
  Recorded recorded;
  DeliveryAckManager manager(io, FastConfig(),
                             [&](const std::string& u, const std::string& s,
                                 const std::string& p) {
                               recorded.requeued.push_back({u, s, p});
                             },
                             [](const std::string&, const std::string&,
                                const std::string&) {});
  manager.Start();

  manager.Track("m1", "", "user_2", kDefaultOfflineSlot, "first-delivery");
  manager.Track("m1", "dlv_refill", "user_2", kDefaultOfflineSlot, "refill-copy");
  EXPECT_EQ(manager.pending_count(), 2u);

  // Subject of the other delivery: no match.
  EXPECT_FALSE(manager.Acknowledge("m1", "dlv_other"));
  // Exact hit on the replay copy.
  EXPECT_TRUE(manager.Acknowledge("m1", "dlv_refill"));
  EXPECT_EQ(manager.pending_count(), 1u);
  // Legacy client semantics: an empty delivery_id falls back to matching
  // the initial send by message_id.
  EXPECT_TRUE(manager.Acknowledge("m1", ""));
  EXPECT_EQ(manager.pending_count(), 0u);

  io.run_for(std::chrono::milliseconds(200));
  EXPECT_TRUE(recorded.requeued.empty());
}

TEST(DeliveryAckTest, RequeuedCopyIsAckedByDeliverySubject) {
  // After the replay copy times out and is requeued, a late ack carrying
  // the same delivery_id clears exactly that offline copy; a legacy client
  // with an empty delivery_id does not clear it by mistake (the initial
  // send was not requeued).
  asio::io_context io;
  Recorded recorded;
  DeliveryAckManager manager(io, FastConfig(),
                             [&](const std::string& u, const std::string& s,
                                 const std::string& p) {
                               recorded.requeued.push_back({u, s, p});
                             },
                             [&](const std::string& u, const std::string& s,
                                 const std::string& p) {
                               recorded.late_acked.push_back({u, s, p});
                             });
  manager.Start();

  manager.Track("m_refill", "dlv_kept", "user_2", kDefaultOfflineSlot, "kept-copy");
  io.run_for(std::chrono::milliseconds(200));
  ASSERT_EQ(recorded.requeued.size(), 1u);

  EXPECT_FALSE(manager.Acknowledge("m_refill", ""));
  EXPECT_TRUE(manager.Acknowledge("m_refill", "dlv_kept"));
  ASSERT_EQ(recorded.late_acked.size(), 1u);
  EXPECT_EQ(recorded.late_acked[0].user, "user_2");
  EXPECT_EQ(recorded.late_acked[0].slot, kDefaultOfflineSlot);
  EXPECT_EQ(recorded.late_acked[0].payload, "kept-copy");
}

TEST(DeliveryAckTest, RetrackingSameDeliveryIdRefreshesOnly) {
  // Resend with the same id (ack timeout requeue then replay, delivery_id
  // in the payload unchanged) -> refresh rather than duplicate the pending
  // entry -- a resend of one delivery keeps its id, so pending stays 1.
  asio::io_context io;
  Recorded recorded;
  DeliveryAckManager manager(io, FastConfig(),
                             [&](const std::string& u, const std::string& s,
                                 const std::string& p) {
                               recorded.requeued.push_back({u, s, p});
                             },
                             [](const std::string&, const std::string&,
                                const std::string&) {});
  manager.Start();

  manager.Track("m1", "dlv_re", "user_2", kDefaultOfflineSlot, "retry-1");
  manager.Track("m1", "dlv_re", "user_2", kDefaultOfflineSlot, "retry-2");
  EXPECT_EQ(manager.pending_count(), 1u);

  EXPECT_TRUE(manager.Acknowledge("m1", "dlv_re"));
  EXPECT_EQ(manager.pending_count(), 0u);
  io.run_for(std::chrono::milliseconds(200));
  EXPECT_TRUE(recorded.requeued.empty());
}

TEST(DeliveryAckTest, TimeoutRequeuesToTrackedSlot) {
  // P1-5 per-device split: the claiming endpoint records its own slot, and
  // a timeout requeue lands in that endpoint's device bucket, not the shared
  // default bucket -- a resend only looks for the claiming endpoint and
  // cannot be intercepted by another endpoint's login.
  asio::io_context io;
  Recorded recorded;
  DeliveryAckManager manager(io, FastConfig(),
                             [&](const std::string& u, const std::string& s,
                                 const std::string& p) {
                               recorded.requeued.push_back({u, s, p});
                             },
                             [](const std::string&, const std::string&,
                                const std::string&) {});
  manager.Start();

  manager.Track("m1", "dlv_web", "user_2", "web", "web-copy");
  io.run_for(std::chrono::milliseconds(200));

  ASSERT_EQ(recorded.requeued.size(), 1u);
  EXPECT_EQ(recorded.requeued[0].user, "user_2");
  EXPECT_EQ(recorded.requeued[0].slot, "web");
  EXPECT_EQ(recorded.requeued[0].payload, "web-copy");
}

TEST(DeliveryAckTest, LateAckCleansTrackedSlot) {
  // Late-ack cleanup lands precisely in the recorded slot bucket (the same
  // one used by requeue); it does not scan other device buckets.
  asio::io_context io;
  Recorded recorded;
  DeliveryAckManager manager(io, FastConfig(),
                             [&](const std::string& u, const std::string& s,
                                 const std::string& p) {
                               recorded.requeued.push_back({u, s, p});
                             },
                             [&](const std::string& u, const std::string& s,
                                 const std::string& p) {
                               recorded.late_acked.push_back({u, s, p});
                             });
  manager.Start();

  manager.Track("m1", "dlv_ios", "user_2", "ios", "ios-copy");
  io.run_for(std::chrono::milliseconds(200));
  ASSERT_EQ(recorded.requeued.size(), 1u);

  EXPECT_TRUE(manager.Acknowledge("m1", "dlv_ios"));
  ASSERT_EQ(recorded.late_acked.size(), 1u);
  EXPECT_EQ(recorded.late_acked[0].user, "user_2");
  EXPECT_EQ(recorded.late_acked[0].slot, "ios");
  EXPECT_EQ(recorded.late_acked[0].payload, "ios-copy");
}

TEST(DeliveryAckTest, CapabilityLifecycleTracksLiveSessionsOnly) {
  asio::io_context io;
  DeliveryAckManager manager(io, FastConfig(),
                             [](const std::string&, const std::string&,
                                const std::string&) {},
                             [](const std::string&, const std::string&,
                                const std::string&) {});
  manager.Start();

  auto session = std::make_shared<FakeSession>();
  EXPECT_FALSE(manager.IsCapable(session.get()));

  manager.MarkCapable(session);
  EXPECT_TRUE(manager.IsCapable(session.get()));

  manager.ForgetSession(session.get());
  EXPECT_FALSE(manager.IsCapable(session.get()));

  // An entry whose session died (shared_ptr dropped) reads as not capable,
  // even before ForgetSession runs.
  auto dying = std::make_shared<FakeSession>();
  manager.MarkCapable(dying);
  const network::Session* dying_raw = dying.get();
  dying.reset();
  EXPECT_FALSE(manager.IsCapable(dying_raw));
}

TEST(DeliveryAckTest, RepeatStartAndNullForgetSessionAreNoops) {
  asio::io_context io;
  DeliveryAckManager manager(io, FastConfig(),
                             [](const std::string&, const std::string&,
                                const std::string&) {},
                             [](const std::string&, const std::string&,
                                const std::string&) {});
  manager.Start();
  // A second start while running must not double-book the scan timer.
  manager.Start();
  manager.ForgetSession(nullptr);

  auto session = std::make_shared<FakeSession>();
  manager.MarkCapable(session);
  EXPECT_TRUE(manager.IsCapable(session.get()));

  io.run_for(std::chrono::milliseconds(100));
  EXPECT_TRUE(manager.IsCapable(session.get()));
}

TEST(DeliveryAckTest, NullSessionCapabilityProbesAreSafe) {
  asio::io_context io;
  DeliveryAckManager manager(io, FastConfig(),
                             [](const std::string&, const std::string&,
                                const std::string&) {},
                             [](const std::string&, const std::string&,
                                const std::string&) {});
  manager.Start();

  manager.MarkCapable(nullptr);
  EXPECT_FALSE(manager.IsCapable(nullptr));
  EXPECT_EQ(manager.pending_count(), 0u);
}

TEST(DeliveryAckTest, TrackRejectsEmptyIdentifiers) {
  asio::io_context io;
  DeliveryAckManager manager(io, FastConfig(),
                             [](const std::string&, const std::string&,
                                const std::string&) {},
                             [](const std::string&, const std::string&,
                                const std::string&) {});
  manager.Start();

  manager.Track("", "", "user_2", kDefaultOfflineSlot, "payload");
  manager.Track("msg_1", "", "", kDefaultOfflineSlot, "payload");
  EXPECT_EQ(manager.pending_count(), 0u);
}

TEST(DeliveryAckTest, HeapAllocatedIdentifiersTrackAndRequeue) {
  asio::io_context io;
  Recorded recorded;
  DeliveryAckManager manager(io, FastConfig(),
                             [&](const std::string& u, const std::string& s,
                                 const std::string& p) {
                               recorded.requeued.push_back({u, s, p});
                             },
                             [](const std::string&, const std::string&,
                                const std::string&) {});
  manager.Start();

  // Long ids/payloads force heap allocation past the SSO buffer.
  const std::string msg(64, 'm');
  const std::string user(64, 'u');
  const std::string payload(128, 'p');
  manager.Track(msg, "", user, kDefaultOfflineSlot, payload);
  EXPECT_EQ(manager.pending_count(), 1u);
  EXPECT_TRUE(manager.Acknowledge(msg, ""));
  EXPECT_EQ(manager.pending_count(), 0u);

  manager.Track(msg + "x", "", user, kDefaultOfflineSlot, payload);
  io.run_for(std::chrono::milliseconds(200));
  ASSERT_EQ(recorded.requeued.size(), 1u);
  EXPECT_EQ(recorded.requeued[0].user, user);
  EXPECT_EQ(recorded.requeued[0].payload, payload);
}

TEST(DeliveryAckTest, RequeuedRetentionWindowClosesLateAcks) {
  asio::io_context io;
  Recorded recorded;
  DeliveryAckManager::Config config = FastConfig();
  config.timeout_ms = 30;
  config.scan_interval_ms = 10;
  config.requeued_retention_ms = 10;
  DeliveryAckManager manager(io, config,
                             [&](const std::string& u, const std::string& s,
                                 const std::string& p) {
                               recorded.requeued.push_back({u, s, p});
                             },
                             [&](const std::string& u, const std::string& s,
                                 const std::string& p) {
                               recorded.late_acked.push_back({u, s, p});
                             });
  manager.Start();

  manager.Track("msg_1", "", "user_2", kDefaultOfflineSlot, "the-payload");
  // Within this window the message times out (~30ms), is requeued, and its
  // requeued_ entry is swept once the 10ms retention lapses.
  io.run_for(std::chrono::milliseconds(300));

  ASSERT_EQ(recorded.requeued.size(), 1u);
  // The retention window has closed: a late ack no longer cleans anything up.
  EXPECT_FALSE(manager.Acknowledge("msg_1", ""));
  EXPECT_TRUE(recorded.late_acked.empty());
}

TEST(DeliveryAckTest, DisabledManagerIsInert) {
  asio::io_context io;
  Recorded recorded;
  DeliveryAckManager::Config config;
  config.timeout_ms = 0;
  DeliveryAckManager manager(io, config,
                             [&](const std::string& u, const std::string& s,
                                 const std::string& p) {
                               recorded.requeued.push_back({u, s, p});
                             },
                             [&](const std::string& u, const std::string& s,
                                 const std::string& p) {
                               recorded.late_acked.push_back({u, s, p});
                             });

  manager.Start();
  auto session = std::make_shared<FakeSession>();
  manager.MarkCapable(session);
  manager.Track("msg_1", "", "user_2", kDefaultOfflineSlot, "payload");

  EXPECT_FALSE(manager.IsCapable(session.get()));
  EXPECT_EQ(manager.pending_count(), 0u);
  EXPECT_FALSE(manager.Acknowledge("msg_1", ""));

  io.run_for(std::chrono::milliseconds(60));
  EXPECT_TRUE(recorded.requeued.empty());
}

} // namespace
} // namespace chirp::chat
