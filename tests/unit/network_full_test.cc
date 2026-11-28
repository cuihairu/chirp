// Coverage tests for the full network library:
// redis_protocol, redis_client (against an in-process mock Redis server),
// tcp/websocket sessions, servers, clients, message_router.
#include <gtest/gtest.h>

#include <asio.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <future>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

#include "network/length_prefixed_framer.h"
#include "network/message_router.h"
#include "network/protobuf_framing.h"
#include "network/redis_client.h"
#include "network/redis_protocol.h"
#include "network/session.h"
#include "network/tcp_client.h"
#include "network/tcp_server.h"
#include "network/tcp_session.h"
#include "network/websocket_client.h"
#include "network/websocket_frame.h"
#include "network/websocket_server.h"
#include "network/websocket_session.h"
#include "network/websocket_util.h"
#include "network/websocket_util.h"

#include "proto/chat.pb.h"

namespace chirp::network {
namespace {

using Clock = std::chrono::steady_clock;

constexpr auto kPostDeadline = std::chrono::seconds(2);

template <typename Pred>
bool WaitFor(Pred&& pred, int timeout_ms = 3000) {
  const auto deadline = Clock::now() + std::chrono::milliseconds(timeout_ms);
  while (Clock::now() < deadline) {
    if (pred()) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return pred();
}

uint16_t FreePort() {
  asio::io_context io;
  asio::ip::tcp::acceptor a(io, asio::ip::tcp::endpoint(asio::ip::tcp::v4(), 0));
  return static_cast<uint16_t>(a.local_endpoint().port());
}

std::string LpFrame(std::string_view payload) {
  const uint32_t n = static_cast<uint32_t>(payload.size());
  std::string out;
  out.push_back(static_cast<char>((n >> 24) & 0xFF));
  out.push_back(static_cast<char>((n >> 16) & 0xFF));
  out.push_back(static_cast<char>((n >> 8) & 0xFF));
  out.push_back(static_cast<char>(n & 0xFF));
  out.append(payload);
  return out;
}

// ---------------------------------------------------------------------------
// In-process mock Redis server: accepts many connections, parses RESP
// commands, records them and replies with canned responses keyed by the
// command verb (e.g. "GET" -> "$5\r\nhello\r\n").
// ---------------------------------------------------------------------------
class MockRedisServer {
public:
  using Replies = std::unordered_map<std::string, std::string>;

  MockRedisServer() : acceptor_(io_, asio::ip::tcp::endpoint(asio::ip::tcp::v4(), 0)) {}

  ~MockRedisServer() { Stop(); }

  MockRedisServer(const MockRedisServer&) = delete;
  MockRedisServer& operator=(const MockRedisServer&) = delete;

  uint16_t port() const {
    std::error_code ec;
    return static_cast<uint16_t>(acceptor_.local_endpoint(ec).port());
  }

  void Start(Replies replies) {
    replies_ = std::move(replies);
    DoAccept();
    th_ = std::thread([this] { io_.run(); });
  }

  void Stop() {
    if (stopped_.exchange(true)) {
      return;
    }
    io_.stop();
    if (th_.joinable()) {
      th_.join();
    }
  }

  std::vector<std::vector<std::string>> Commands() const {
    std::lock_guard<std::mutex> lock(mu_);
    return cmds_;
  }

  size_t ConnectionCount() const {
    std::lock_guard<std::mutex> lock(mu_);
    return conns_.size();
  }

  // Writes raw bytes to every open connection (used to feed the subscriber).
  void PushRaw(const std::string& data) {
    asio::post(io_, [this, data] {
      std::lock_guard<std::mutex> lock(mu_);
      for (auto& c : conns_) {
        if (c->sock.is_open()) {
          std::error_code ec;
          asio::write(c->sock, asio::buffer(data), ec);
        }
      }
    });
  }

  // Abruptly resets every open connection (SO_LINGER 0 -> RST to the peer).
  void ResetConnections() {
    auto done = std::make_shared<std::promise<void>>();
    auto done_future = done->get_future();
    asio::post(io_, [this, done] {
      std::lock_guard<std::mutex> lock(mu_);
      for (auto& c : conns_) {
        if (c->sock.is_open()) {
          std::error_code ec;
          c->sock.set_option(asio::socket_base::linger(true, 0), ec);
          c->sock.close(ec);
        }
      }
      done->set_value();
    });
    (void)done_future.wait_for(kPostDeadline);
  }

  // Closes the listener: new connects are refused, existing connections keep
  // being served (redis-server process gone would refuse connects too).
  void StopAccepting() {
    asio::post(io_, [this] {
      std::error_code ec;
      acceptor_.close(ec);
    });
  }

  // Gracefully closes every open connection (peer sees EOF on read).
  void CloseConnections() {
    auto done = std::make_shared<std::promise<void>>();
    auto done_future = done->get_future();
    asio::post(io_, [this, done] {
      std::lock_guard<std::mutex> lock(mu_);
      for (auto& c : conns_) {
        if (c->sock.is_open()) {
          std::error_code ec;
          c->sock.close(ec);
        }
      }
      done->set_value();
    });
    (void)done_future.wait_for(kPostDeadline);
  }

  // Bytes written to the socket immediately after accept (e.g. a fake HTTP
  // response for WebSocket handshake tests).
  void SetPushOnConnect(std::string data) { push_on_connect_ = std::move(data); }

private:
  struct Conn {
    explicit Conn(asio::ip::tcp::socket s) : sock(std::move(s)) {}
    asio::ip::tcp::socket sock;
    std::string rbuf;
    std::array<char, 4096> buf{};
  };

  void DoAccept() {
    acceptor_.async_accept([this](std::error_code ec, asio::ip::tcp::socket sock) {
      if (stopped_.load()) {
        return;
      }
      if (!ec) {
        auto conn = std::make_shared<Conn>(std::move(sock));
        {
          std::lock_guard<std::mutex> lock(mu_);
          conns_.push_back(conn);
          if (!push_on_connect_.empty()) {
            std::error_code wec;
            asio::write(conn->sock, asio::buffer(push_on_connect_), wec);
          }
        }
        DoRead(conn);
      }
      if (acceptor_.is_open() && !stopped_.load()) {
        DoAccept();
      }
    });
  }

  void DoRead(std::shared_ptr<Conn> conn) {
    conn->sock.async_read_some(asio::buffer(conn->buf),
                               [this, conn](std::error_code ec, std::size_t n) {
                                 if (ec) {
                                   return;
                                 }
                                 conn->rbuf.append(conn->buf.data(), n);
                                 HandleBytes(conn);
                                 DoRead(conn);
                               });
  }

  void HandleBytes(std::shared_ptr<Conn> conn) {
    auto parsed = ParseRespCommands(conn->rbuf);
    if (parsed.empty()) {
      return;
    }
    std::error_code ec;
    for (const auto& cmd : parsed) {
      {
        std::lock_guard<std::mutex> lock(mu_);
        cmds_.push_back(cmd);
      }
      auto it = replies_.find(cmd.at(0));
      if (it != replies_.end() && conn->sock.is_open()) {
        asio::write(conn->sock, asio::buffer(it->second), ec);
      }
    }
  }

  // Parses complete RESP arrays ("<*n> <$len> <arg>...") from the buffer,
  // removing consumed bytes; stops at the first incomplete command.
  static std::vector<std::vector<std::string>> ParseRespCommands(std::string& buf) {
    std::vector<std::vector<std::string>> out;
    size_t pos = 0;
    while (pos < buf.size() && buf[pos] == '*') {
      auto line_end = buf.find("\r\n", pos);
      if (line_end == std::string::npos) {
        break;
      }
      const long n = std::strtol(buf.c_str() + pos + 1, nullptr, 10);
      if (n < 0 || n > 32) {
        pos = line_end + 2;
        continue;
      }
      size_t cur = line_end + 2;
      std::vector<std::string> args;
      bool complete = true;
      for (long i = 0; i < n; ++i) {
        if (cur >= buf.size() || buf[cur] != '$') {
          complete = false;
          break;
        }
        auto le = buf.find("\r\n", cur);
        if (le == std::string::npos) {
          complete = false;
          break;
        }
        const long len = std::strtol(buf.c_str() + cur + 1, nullptr, 10);
        if (len < 0 || buf.size() < le + 2 + static_cast<size_t>(len) + 2) {
          complete = false;
          break;
        }
        args.emplace_back(buf.substr(le + 2, static_cast<size_t>(len)));
        cur = le + 2 + static_cast<size_t>(len) + 2;
      }
      if (!complete) {
        break;
      }
      out.push_back(std::move(args));
      pos = cur;
    }
    buf.erase(0, pos);
    return out;
  }

  asio::io_context io_;
  asio::ip::tcp::acceptor acceptor_;
  std::thread th_;
  std::atomic<bool> stopped_{false};
  Replies replies_;
  std::string push_on_connect_;

  mutable std::mutex mu_;
  std::vector<std::shared_ptr<Conn>> conns_;
  std::vector<std::vector<std::string>> cmds_;
};

// ---------------------------------------------------------------------------
// RedisRespParser / BuildRedisCommand (pure logic)
// ---------------------------------------------------------------------------

TEST(RedisProtocolTest, PopsSimpleStringErrorAndInteger) {
  RedisRespParser p;
  p.Append(reinterpret_cast<const uint8_t*>("+OK\r\n"), 5);
  auto r = p.Pop();
  ASSERT_TRUE(r.has_value());
  EXPECT_EQ(r->type, RedisResp::Type::kSimpleString);
  EXPECT_EQ(r->str, "OK");

  p.Append(reinterpret_cast<const uint8_t*>("-ERR bad\r\n"), 10);
  r = p.Pop();
  ASSERT_TRUE(r.has_value());
  EXPECT_EQ(r->type, RedisResp::Type::kError);
  EXPECT_EQ(r->str, "ERR bad");

  p.Append(reinterpret_cast<const uint8_t*>(":42\r\n"), 6);
  r = p.Pop();
  ASSERT_TRUE(r.has_value());
  EXPECT_EQ(r->type, RedisResp::Type::kInteger);
  EXPECT_EQ(r->integer, 42);
}

TEST(RedisProtocolTest, BulkStringAndNullBulk) {
  RedisRespParser p;
  p.Append(reinterpret_cast<const uint8_t*>("$5\r\nhello\r\n"), 11);
  auto r = p.Pop();
  ASSERT_TRUE(r.has_value());
  EXPECT_EQ(r->type, RedisResp::Type::kBulkString);
  EXPECT_EQ(r->str, "hello");

  p.Append(reinterpret_cast<const uint8_t*>("$-1\r\n"), 5);
  r = p.Pop();
  ASSERT_TRUE(r.has_value());
  EXPECT_EQ(r->type, RedisResp::Type::kNull);
}

TEST(RedisProtocolTest, IncompleteBulkStringWaitsForData) {
  RedisRespParser p;
  const std::string full = "$5\r\nhello\r\n";
  p.Append(reinterpret_cast<const uint8_t*>(full.data()), 4);
  EXPECT_FALSE(p.Pop().has_value());
  p.Append(reinterpret_cast<const uint8_t*>(full.data() + 4), 3);
  EXPECT_FALSE(p.Pop().has_value());
  p.Append(reinterpret_cast<const uint8_t*>(full.data() + 7), 4);
  auto r = p.Pop();
  ASSERT_TRUE(r.has_value());
  EXPECT_EQ(r->str, "hello");
}

TEST(RedisProtocolTest, ArrayHeaderWithoutLinesYieldsNothing) {
  RedisRespParser p;
  const std::string hdr = "*3\r"; // no trailing newline: line read fails
  p.Append(reinterpret_cast<const uint8_t*>(hdr.data()), hdr.size());
  EXPECT_FALSE(p.Pop().has_value());
}

TEST(RedisProtocolTest, ArrayFlatAndNested) {
  RedisRespParser p;
  const std::string data = "*2\r\n$3\r\nabc\r\n$3\r\ndef\r\n";
  p.Append(reinterpret_cast<const uint8_t*>(data.data()), data.size());
  auto r = p.Pop();
  ASSERT_TRUE(r.has_value());
  ASSERT_EQ(r->type, RedisResp::Type::kArray);
  ASSERT_EQ(r->array.size(), 2u);
  EXPECT_EQ(r->array[0].str, "abc");
  EXPECT_EQ(r->array[1].str, "def");

  const std::string nested = "*2\r\n:7\r\n*1\r\n$2\r\nhi\r\n";
  p.Append(reinterpret_cast<const uint8_t*>(nested.data()), nested.size());
  r = p.Pop();
  ASSERT_TRUE(r.has_value());
  ASSERT_EQ(r->array.size(), 2u);
  EXPECT_EQ(r->array[0].type, RedisResp::Type::kInteger);
  EXPECT_EQ(r->array[0].integer, 7);
  ASSERT_EQ(r->array[1].array.size(), 1u);
  EXPECT_EQ(r->array[1].array[0].str, "hi");
}

TEST(RedisProtocolTest, NullAndIncompleteArrays) {
  RedisRespParser p;
  p.Append(reinterpret_cast<const uint8_t*>("*-1\r\n"), 5);
  auto r = p.Pop();
  ASSERT_TRUE(r.has_value());
  EXPECT_EQ(r->type, RedisResp::Type::kNull);

  // Only the header line has arrived so far.
  p.Append(reinterpret_cast<const uint8_t*>("*2\r\n$1\r\na"), 9);
  EXPECT_FALSE(p.Pop().has_value());

  // Empty array pops fine.
  p.Clear();
  p.Append(reinterpret_cast<const uint8_t*>("*0\r\n"), 4);
  r = p.Pop();
  ASSERT_TRUE(r.has_value());
  EXPECT_TRUE(r->array.empty());
}

TEST(RedisProtocolTest, IncompleteLineAndUnknownType) {
  RedisRespParser p;
  EXPECT_FALSE(p.Pop().has_value());            // empty buffer
  p.Append(reinterpret_cast<const uint8_t*>("+"), 1);
  EXPECT_FALSE(p.Pop().has_value());            // no CRLF yet
  p.Clear();
  p.Append(reinterpret_cast<const uint8_t*>("X!"), 2);
  EXPECT_FALSE(p.Pop().has_value());            // unknown type marker
  p.Clear();
  p.Append(reinterpret_cast<const uint8_t*>("$"), 1);
  EXPECT_FALSE(p.Pop().has_value());            // '$' without line
}

TEST(RedisProtocolTest, QueuedMessagesPopInOrder) {
  RedisRespParser p;
  const std::string data = "+a\r\n+b\r\n:3\r\n";
  p.Append(reinterpret_cast<const uint8_t*>(data.data()), data.size());
  auto r1 = p.Pop();
  auto r2 = p.Pop();
  auto r3 = p.Pop();
  ASSERT_TRUE(r1 && r2 && r3);
  EXPECT_EQ(r1->str, "a");
  EXPECT_EQ(r2->str, "b");
  EXPECT_EQ(r3->integer, 3);
  EXPECT_FALSE(p.Pop().has_value());
}

TEST(RedisProtocolTest, BuildRedisCommandFormat) {
  const std::string cmd = BuildRedisCommand({"GET", "key"});
  EXPECT_EQ(cmd, "*2\r\n$3\r\nGET\r\n$3\r\nkey\r\n");

  const std::string empty = BuildRedisCommand({});
  EXPECT_EQ(empty, "*0\r\n");
}

// ---------------------------------------------------------------------------
// websocket_util
// ---------------------------------------------------------------------------

TEST(WebSocketUtilTest, AcceptKeyRfc6455Vector) {
  // RFC 6455 section 1.3 example nonce/accept pair.
  EXPECT_EQ(ComputeWebSocketAccept("dGhlIHNhbXBsZSBub25jZQ=="), "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=");
}

TEST(WebSocketUtilTest, IStartsWithCases) {
  EXPECT_TRUE(IStartsWith("Sec-WebSocket-Key: x", "sec-websocket-key:"));
  EXPECT_TRUE(IStartsWith("UPGRADE: websocket", "Upgrade:"));
  EXPECT_TRUE(IStartsWith("anything", ""));
  EXPECT_FALSE(IStartsWith("short", "shorter-than-s"));
  EXPECT_FALSE(IStartsWith("Connection: close", "Connect:"));
}

TEST(WebSocketUtilTest, TrimAsciiWhitespaceCases) {
  EXPECT_EQ(TrimAsciiWhitespace("  ab \t\r\n"), "ab");
  EXPECT_EQ(TrimAsciiWhitespace("\t\t"), "");
  EXPECT_EQ(TrimAsciiWhitespace("x"), "x");
  EXPECT_EQ(TrimAsciiWhitespace(""), "");
  EXPECT_EQ(TrimAsciiWhitespace(" a b "), "a b");
}

TEST(WebSocketUtilsTest, HandshakeAndUpgradeCheck) {
  const std::string hs = BuildWebSocketHandshake("example.com", 8080, "/ws");
  EXPECT_NE(hs.find("GET /ws HTTP/1.1\r\n"), std::string::npos);
  EXPECT_NE(hs.find("Host: example.com:8080\r\n"), std::string::npos);
  EXPECT_NE(hs.find("Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"), std::string::npos);
  EXPECT_NE(hs.find("Sec-WebSocket-Version: 13\r\n"), std::string::npos);

  EXPECT_TRUE(IsWebSocketUpgradeSuccessful("HTTP/1.1 101 Switching Protocols\r\n"));
  EXPECT_FALSE(IsWebSocketUpgradeSuccessful("HTTP/1.1 400 Bad Request\r\n"));
  EXPECT_FALSE(IsWebSocketUpgradeSuccessful(""));
}

// ---------------------------------------------------------------------------
// WebSocketFrameParser / BuildWebSocketFrame
// ---------------------------------------------------------------------------

TEST(WebSocketFrameTest, RoundTripAllLengthClasses) {
  const std::string small = "abc";
  const std::string medium(300, 'm');
  const std::string large(70000, 'L');

  for (const std::string& payload : {small, medium, large}) {
    WebSocketFrameParser p;
    const std::string unmasked = BuildWebSocketFrame(0x2, payload, false);
    p.Append(reinterpret_cast<const uint8_t*>(unmasked.data()), unmasked.size());
    auto f = p.PopFrame();
    ASSERT_TRUE(f.has_value()) << payload.size();
    EXPECT_TRUE(f->fin);
    EXPECT_EQ(f->opcode, 0x2);
    EXPECT_EQ(f->payload, payload);
    EXPECT_FALSE(p.PopFrame().has_value());

    const std::string masked = BuildWebSocketFrame(0x2, payload, true);
    p.Append(reinterpret_cast<const uint8_t*>(masked.data()), masked.size());
    f = p.PopFrame();
    ASSERT_TRUE(f.has_value()) << payload.size();
    EXPECT_EQ(f->payload, payload);
  }
}

TEST(WebSocketFrameTest, EmptyPayloadFrame) {
  WebSocketFrameParser p;
  const std::string frame = BuildWebSocketFrame(0x8, "", false);
  p.Append(reinterpret_cast<const uint8_t*>(frame.data()), frame.size());
  auto f = p.PopFrame();
  ASSERT_TRUE(f.has_value());
  EXPECT_EQ(f->opcode, 0x8);
  EXPECT_TRUE(f->payload.empty());
}

TEST(WebSocketFrameTest, IncompleteHeaders) {
  WebSocketFrameParser p;
  // One byte only.
  p.Append(reinterpret_cast<const uint8_t*>("\x82"), 1);
  EXPECT_FALSE(p.PopFrame().has_value());

  // 16-bit extended length header split.
  p.Clear();
  p.Append(reinterpret_cast<const uint8_t*>("\x82\xfe\x01"), 3);
  EXPECT_FALSE(p.PopFrame().has_value());

  // 64-bit extended length missing.
  p.Clear();
  p.Append(reinterpret_cast<const uint8_t*>("\x82\xff\x00"), 3);
  EXPECT_FALSE(p.PopFrame().has_value());

  // Mask key incomplete.
  p.Clear();
  p.Append(reinterpret_cast<const uint8_t*>("\x82\x83\x01\x02"), 4);
  EXPECT_FALSE(p.PopFrame().has_value());

  // Payload incomplete.
  p.Clear();
  p.Append(reinterpret_cast<const uint8_t*>("\x82\x05" "ab"), 4);
  EXPECT_FALSE(p.PopFrame().has_value());
}

TEST(WebSocketFrameTest, OversizePayloadClearsBuffer) {
  WebSocketFrameParser p;
  // Header claims 16MB + 1 bytes (above the 16MiB safety limit).
  std::string frame;
  frame += static_cast<char>(0x82);
  frame += static_cast<char>(0xFF); // 64-bit length follows
  for (int i = 0; i < 8; ++i) {
    frame += static_cast<char>((i == 0) ? 0x01 : 0x00); // 0x0100000000... > limit
  }
  p.Append(reinterpret_cast<const uint8_t*>(frame.data()), frame.size());
  EXPECT_FALSE(p.PopFrame().has_value());

  // The buffer was dropped; a fresh valid frame parses afterwards.
  const std::string ok = BuildWebSocketFrame(0x2, "fine", false);
  p.Append(reinterpret_cast<const uint8_t*>(ok.data()), ok.size());
  auto f = p.PopFrame();
  ASSERT_TRUE(f.has_value());
  EXPECT_EQ(f->payload, "fine");
}

TEST(WebSocketFrameTest, FragmentedFrameFlagAndMultipleFrames) {
  WebSocketFrameParser p;
  // Hand-rolled unmasked frame with FIN=0, opcode=2, len=2.
  const std::string frag = std::string("\x02\x02hi", 4);
  p.Append(reinterpret_cast<const uint8_t*>(frag.data()), frag.size());
  auto f = p.PopFrame();
  ASSERT_TRUE(f.has_value());
  EXPECT_FALSE(f->fin);
  EXPECT_EQ(f->opcode, 0x2);

  // Two complete frames in a single buffer pop in order.
  p.Clear();
  const std::string two =
      BuildWebSocketFrame(0x2, "first", false) + BuildWebSocketFrame(0x9, "second", false);
  p.Append(reinterpret_cast<const uint8_t*>(two.data()), two.size());
  auto a = p.PopFrame();
  auto b = p.PopFrame();
  ASSERT_TRUE(a && b);
  EXPECT_EQ(a->payload, "first");
  EXPECT_EQ(b->opcode, 0x9);
  EXPECT_EQ(b->payload, "second");
}

// ---------------------------------------------------------------------------
// LengthPrefixedFramer edge cases
// ---------------------------------------------------------------------------

TEST(LengthPrefixedFramerTest, SplitFramesAndClear) {
  LengthPrefixedFramer f;
  const std::string frame = LpFrame("payload");
  f.Append(reinterpret_cast<const uint8_t*>(frame.data()), 3);
  EXPECT_FALSE(f.PopFrame().has_value());
  EXPECT_EQ(f.BufferedBytes(), 3u);
  f.Append(reinterpret_cast<const uint8_t*>(frame.data() + 3), frame.size() - 3);
  auto out = f.PopFrame();
  ASSERT_TRUE(out.has_value());
  EXPECT_EQ(*out, "payload");
  EXPECT_EQ(f.BufferedBytes(), 0u);

  f.Append(reinterpret_cast<const uint8_t*>(frame.data()), frame.size());
  f.Clear();
  EXPECT_EQ(f.BufferedBytes(), 0u);
  EXPECT_FALSE(f.PopFrame().has_value());
}

TEST(LengthPrefixedFramerTest, OversizeLengthDropsBufferAndFlagsOverflow) {
  LengthPrefixedFramer f;
  // A hostile 0xffffffff header must not park the buffer waiting on 4GiB.
  f.Append(reinterpret_cast<const uint8_t*>("\xff\xff\xff\xff"), 4);
  EXPECT_FALSE(f.PopFrame().has_value());
  EXPECT_TRUE(f.overflow());
  EXPECT_EQ(f.BufferedBytes(), 0u);
  // Bytes appended after the flush land in a clean buffer.
  const std::string good = LpFrame("still fine");
  f.Append(reinterpret_cast<const uint8_t*>(good.data()), good.size());
  auto out = f.PopFrame();
  ASSERT_TRUE(out.has_value());
  EXPECT_EQ(*out, "still fine");

  // One byte past the cap is refused; exactly at the cap is not.
  LengthPrefixedFramer over;
  over.Append(reinterpret_cast<const uint8_t*>("\x01\x00\x00\x01"), 4); // 16MB + 1
  EXPECT_FALSE(over.PopFrame().has_value());
  EXPECT_TRUE(over.overflow());
  EXPECT_EQ(over.BufferedBytes(), 0u);

  LengthPrefixedFramer at_cap;
  at_cap.Append(reinterpret_cast<const uint8_t*>("\x01\x00\x00\x00"), 4); // 16MB
  EXPECT_FALSE(at_cap.PopFrame().has_value()); // incomplete, waiting on the body
  EXPECT_FALSE(at_cap.overflow());
  EXPECT_EQ(at_cap.BufferedBytes(), 4u);
}

TEST(LengthPrefixedFramerTest, ClearResetsTheOverflowLatch) {
  // The SDK client Clear()s its framer on every (re)connect: a latch left
  // set from the previous connection would make the fresh connection drop
  // every frame forever. Clear is a full reset, latch included.
  LengthPrefixedFramer f;
  f.Append(reinterpret_cast<const uint8_t*>("\xff\xff\xff\xff"), 4);
  EXPECT_FALSE(f.PopFrame().has_value());
  ASSERT_TRUE(f.overflow());

  f.Clear();
  EXPECT_FALSE(f.overflow());
  EXPECT_EQ(f.BufferedBytes(), 0u);

  // Post-reset the framer processes frames again.
  const std::string good = LpFrame("after reset");
  f.Append(reinterpret_cast<const uint8_t*>(good.data()), good.size());
  auto out = f.PopFrame();
  ASSERT_TRUE(out.has_value());
  EXPECT_EQ(*out, "after reset");
  EXPECT_FALSE(f.overflow());
}

TEST(ProtobufFramingTest, EncodeDecodeRoundTripAndNullOut) {
  chirp::chat::SendMessageRequest req;
  req.set_content("hello framing");
  const auto bytes = ProtobufFraming::Encode(req);
  ASSERT_EQ(bytes.size(), 4 + req.ByteSizeLong());
  // Length prefix is u32 BE.
  const uint32_t len = (static_cast<uint32_t>(bytes[0]) << 24) | (static_cast<uint32_t>(bytes[1]) << 16) |
                        (static_cast<uint32_t>(bytes[2]) << 8) | static_cast<uint32_t>(bytes[3]);
  EXPECT_EQ(len, req.ByteSizeLong());

  chirp::chat::SendMessageRequest parsed;
  ASSERT_TRUE(ProtobufFraming::Decode(std::string(bytes.begin() + 4, bytes.end()), &parsed));
  EXPECT_EQ(parsed.content(), "hello framing");

  EXPECT_FALSE(ProtobufFraming::Decode("", nullptr));
  EXPECT_FALSE(ProtobufFraming::Decode("\xff\xff\xff\xff", &parsed)); // invalid wire data
}

// ---------------------------------------------------------------------------
// RedisClient against the mock server
// ---------------------------------------------------------------------------

class RedisClientTest : public ::testing::Test {
protected:
  void SetUp() override {
    server_.Start({
        {"GET", "$5\r\nhello\r\n"},
        {"SET", "+OK\r\n"},
        {"DEL", ":2\r\n"},
        {"PUBLISH", ":1\r\n"},
        {"RPUSH", ":3\r\n"},
        {"EXPIRE", ":1\r\n"},
        {"LRANGE", "*3\r\n$3\r\nabc\r\n$3\r\ndef\r\n:9\r\n"},
        {"KEYS", "*2\r\n$2\r\nk1\r\n+ok2\r\n"},
    });
    // After connection pooling, RedisClient is not copyable; client is built in SetUp
    // against the mock port, and reset(new ...) installs a fresh instance when a case
    // attaches to a different mock.
    client_.reset(new RedisClient("127.0.0.1", server_.port()));
  }

  MockRedisServer server_;
  std::unique_ptr<RedisClient> client_;
};

TEST_F(RedisClientTest, GetReturnsBulkStringValue) {
  auto v = client_->Get("greeting");
  ASSERT_TRUE(v.has_value());
  EXPECT_EQ(*v, "hello");
  auto cmds = server_.Commands();
  ASSERT_FALSE(cmds.empty());
  EXPECT_EQ(cmds.back(), (std::vector<std::string>{"GET", "greeting"}));
}

TEST_F(RedisClientTest, GetHandlesNullAndErrorReplies) {
  MockRedisServer null_server;
  null_server.Start({{"GET", "$-1\r\n"}});
  RedisClient c("127.0.0.1", null_server.port());
  EXPECT_FALSE(c.Get("missing").has_value());

  MockRedisServer err_server;
  err_server.Start({{"GET", "-ERR boom\r\n"}});
  RedisClient e("127.0.0.1", err_server.port());
  EXPECT_FALSE(e.Get("k").has_value());
}

TEST_F(RedisClientTest, BooleanCommands) {
  EXPECT_TRUE(client_->SetEx("k", "v", 60));
  EXPECT_TRUE(client_->Del("k"));
  EXPECT_TRUE(client_->Publish("chan", "msg"));
  EXPECT_TRUE(client_->RPush("list", "item"));
  EXPECT_TRUE(client_->Expire("k", 30));

  MockRedisServer wrong_types;
  wrong_types.Start({
      {"SET", "$-1\r\n"},   // not +OK
      {"DEL", "+OK\r\n"},   // not integer
      {"EXPIRE", ":0\r\n"}, // zero
  });
  RedisClient w("127.0.0.1", wrong_types.port());
  EXPECT_FALSE(w.SetEx("k", "v", 1));
  EXPECT_FALSE(w.Del("k"));
  EXPECT_FALSE(w.Expire("k", 1));
}

TEST_F(RedisClientTest, ListAndKeysCommands) {
  // LRANGE mixes bulk and integer elements; only strings are returned.
  EXPECT_EQ(client_->LRange("list", 0, -1), (std::vector<std::string>{"abc", "def"}));
  // KEYS mixes bulk and simple strings; both are returned.
  EXPECT_EQ(client_->Keys("k*"), (std::vector<std::string>{"k1", "ok2"}));

  // The int64 extremes produce >15-char to_string results and the long
  // keys/pattern force heap construction of the command-argument strings
  // (short ones stay in the SSO buffer). The mock answers with the same
  // scripted reply regardless of the argument.
  EXPECT_EQ(client_->LRange("list-with-a-longer-than-15-char-key",
                            std::numeric_limits<int64_t>::min(),
                            std::numeric_limits<int64_t>::max()),
            (std::vector<std::string>{"abc", "def"}));
  EXPECT_TRUE(client_->Expire("expire-key-longer-than-fifteen-chars", 1));
  EXPECT_EQ(client_->Keys(std::string("pat-").append(20, 'x')),
            (std::vector<std::string>{"k1", "ok2"}));

  MockRedisServer not_array;
  not_array.Start({
      {"LRANGE", "+OK\r\n"},
      {"KEYS", "$-1\r\n"},
  });
  RedisClient n("127.0.0.1", not_array.port());
  EXPECT_TRUE(n.LRange("l", 0, -1).empty());
  EXPECT_TRUE(n.Keys("*").empty());
}

TEST_F(RedisClientTest, ConnectionFailureYieldsDefaults) {
  const uint16_t dead = FreePort(); // nothing listens here
  RedisClient c("127.0.0.1", dead);
  EXPECT_FALSE(c.Get("k").has_value());
  EXPECT_FALSE(c.SetEx("k", "v", 1));
  EXPECT_FALSE(c.Set("k", "v"));
  EXPECT_FALSE(c.Del("k"));
  EXPECT_FALSE(c.Publish("ch", "m"));
  EXPECT_FALSE(c.RPush("k", "v"));
  EXPECT_FALSE(c.Expire("k", 1));
  EXPECT_TRUE(c.LRange("k", 0, -1).empty());
  EXPECT_TRUE(c.Keys("*").empty());
}

TEST_F(RedisClientTest, SetOkAndNonOkReplies) {
  MockRedisServer ok;
  ok.Start({{"SET", "+OK\r\n"}});
  RedisClient good("127.0.0.1", ok.port());
  EXPECT_TRUE(good.Set("k", "v"));

  // Mirrors SetExNonOkSimpleStringFails but for the no-TTL Set() return.
  MockRedisServer s;
  s.Start({{"SET", "+QUEUED\r\n"}});
  RedisClient c("127.0.0.1", s.port());
  EXPECT_FALSE(c.Set("k", "v"));

  // Non-simple reply takes the type-mismatch arm.
  MockRedisServer bulk;
  bulk.Start({{"SET", "$-1\r\n"}});
  RedisClient b("127.0.0.1", bulk.port());
  EXPECT_FALSE(b.Set("k", "v"));
}

TEST_F(RedisClientTest, PublishCountAndLRemHandleTypeMismatches) {
  MockRedisServer wrong;
  wrong.Start({
      {"PUBLISH", "+OK\r\n"},  // integer required
      {"LREM", "+OK\r\n"},     // integer required
  });
  RedisClient w("127.0.0.1", wrong.port());
  EXPECT_EQ(w.PublishCount("ch", "m"), -1);
  EXPECT_EQ(w.LRem("list", 1, "item"), -1);

  MockRedisServer ok;
  ok.Start({{"LREM", ":2\r\n"}});
  RedisClient c("127.0.0.1", ok.port());
  EXPECT_EQ(c.LRem("list", 1, "item"), 2);

  RedisClient dead("127.0.0.1", FreePort());
  EXPECT_EQ(dead.PublishCount("ch", "m"), -1);
  EXPECT_EQ(dead.LRem("list", 1, "item"), -1);
}

TEST_F(RedisClientTest, LSetRequiresSimpleStringOkReply) {
  MockRedisServer ok;
  ok.Start({{"LSET", "+OK\r\n"}});
  RedisClient good("127.0.0.1", ok.port());
  EXPECT_TRUE(good.LSet("list", 0, "v"));

  // Real Redis answers -ERR for a missing key / out-of-range index.
  MockRedisServer err;
  err.Start({{"LSET", "-ERR no such key\r\n"}});
  RedisClient e("127.0.0.1", err.port());
  EXPECT_FALSE(e.LSet("list", 0, "v"));

  // A simple string that is not +OK (e.g. a proxy's +QUEUED) is not an ack.
  MockRedisServer queued;
  queued.Start({{"LSET", "+QUEUED\r\n"}});
  RedisClient q("127.0.0.1", queued.port());
  EXPECT_FALSE(q.LSet("list", 0, "v"));

  RedisClient dead("127.0.0.1", FreePort());
  EXPECT_FALSE(dead.LSet("list", 0, "v"));
}

TEST_F(RedisClientTest, ListAndKeysAcceptStringAndSkipNonStringElements) {
  // LRANGE: bulk + simple strings are kept; integer elements are skipped.
  MockRedisServer mixed;
  mixed.Start({{"LRANGE", "*3\r\n$3\r\nabc\r\n+ok2\r\n:9\r\n"}});
  RedisClient m("127.0.0.1", mixed.port());
  EXPECT_EQ(m.LRange("list", 0, -1), (std::vector<std::string>{"abc", "ok2"}));

  // KEYS: non-string (integer) elements are skipped entirely.
  MockRedisServer ints;
  ints.Start({{"KEYS", "*2\r\n:5\r\n$2\r\nk1\r\n"}});
  RedisClient k("127.0.0.1", ints.port());
  EXPECT_EQ(k.Keys("*"), (std::vector<std::string>{"k1"}));
}

TEST_F(RedisClientTest, PooledSocketReusedAcrossWrappers) {
  // The core property of pooling: every wrapper goes through the same Command
  // pool, so consecutive commands build only one connection — in the short-lived
  // era this was one connection per command.
  EXPECT_TRUE(client_->Set("k", "v"));
  EXPECT_EQ(client_->Get("k"), std::optional<std::string>("hello"));
  EXPECT_TRUE(client_->RPush("list", "item"));
  EXPECT_EQ(client_->LRange("list", 0, -1), (std::vector<std::string>{"abc", "def"}));
  EXPECT_EQ(client_->Keys("k*"), (std::vector<std::string>{"k1", "ok2"}));
  EXPECT_TRUE(client_->Expire("k", 5));
  EXPECT_TRUE(client_->Del("k"));
  EXPECT_EQ(client_->PublishCount("ch", "m"), 1);
  EXPECT_EQ(server_.Commands().size(), 8u);
  EXPECT_EQ(server_.ConnectionCount(), 1u);
}

TEST_F(RedisClientTest, ProbeDetectsResetPooledSocketAndReconnects) {
  EXPECT_TRUE(client_->Set("k", "v"));
  EXPECT_EQ(server_.ConnectionCount(), 1u);
  // The server RSTs the pooled connection (a near-real form of a redis process
  // restart). The RST reaching this side's kernel is asynchronous (a
  // millisecond-scale window): if the probe catches it, this command goes
  // straight over a fresh connection; if not, this command fails, the
  // connection is discarded, and the retry goes over a fresh connection — both
  // paths converge to "success + exactly two connections".
  server_.ResetConnections();
  bool ok = false;
  for (int i = 0; i < 100; ++i) {
    if (client_->Set("k2", "v")) {
      ok = true;
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  EXPECT_TRUE(ok);
  EXPECT_EQ(server_.Commands().size(), 2u);
  EXPECT_EQ(server_.ConnectionCount(), 2u);
}

TEST_F(RedisClientTest, ProbeDetectsClosedPooledSocketAndReconnects) {
  EXPECT_TRUE(client_->Set("k", "v"));
  EXPECT_EQ(server_.ConnectionCount(), 1u);
  // The server closes the connection gracefully (the redis timeout / restart
  // form): EOF is likewise swallowed by the probe, and the convergence
  // semantics match the RST arm.
  server_.CloseConnections();
  bool ok = false;
  for (int i = 0; i < 100; ++i) {
    if (client_->Set("k2", "v")) {
      ok = true;
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  EXPECT_TRUE(ok);
  EXPECT_EQ(server_.Commands().size(), 2u);
  EXPECT_EQ(server_.ConnectionCount(), 2u);
}

TEST_F(RedisClientTest, FailedCommandReturnsFalseOnceWithoutRetry) {
  EXPECT_TRUE(client_->Set("k", "v"));
  // The redis-process-gone form: the pooled connection is RST and new
  // connections are refused. The next command must fail exactly once — Command
  // does not retry internally (a blind retry of a write command could take
  // effect twice; the at-most-once semantics are not changed by pooling), and
  // the server only ever saw the one successful command.
  server_.ResetConnections();
  server_.StopAccepting();
  std::this_thread::sleep_for(std::chrono::milliseconds(50));  // wait for the RST to land
  EXPECT_FALSE(client_->Set("k2", "v"));
  EXPECT_EQ(server_.Commands().size(), 1u);
  EXPECT_EQ(server_.ConnectionCount(), 1u);
}

TEST_F(RedisClientTest, ConcurrentCheckoutsStayExclusiveAndRecovered) {
  // Two threads check out from an empty pool concurrently: the unique_ptr
  // handoff ensures one socket is never lent to both threads at once (RESP
  // replies cannot cross wires); each builds one during the concurrent window,
  // then they reuse each other's returned connections.
  std::atomic<int> arrived{0};
  auto worker = [&] {
    arrived.fetch_add(1);
    while (arrived.load() < 2) {
      std::this_thread::yield();
    }
    for (int i = 0; i < 8; ++i) {
      EXPECT_TRUE(client_->SetEx("k", "v", 1));
    }
  };
  std::thread a(worker), b(worker);
  a.join();
  b.join();
  EXPECT_EQ(server_.Commands().size(), 16u);
  EXPECT_LE(server_.ConnectionCount(), 2u);
}

TEST_F(RedisClientTest, ZeroMaxIdleDisablesPooling) {
  // max_idle=0: returns never go back into the pool, equivalent to one
  // connection per command in the short-lived era — the regression surface for
  // the pooling switch, also covering the over-cap discard arm on return
  // (always over cap in this form).
  client_.reset(new RedisClient("127.0.0.1", server_.port(), 0));
  EXPECT_TRUE(client_->Set("a", "v"));
  EXPECT_TRUE(client_->Set("b", "v"));
  EXPECT_EQ(server_.Commands().size(), 2u);
  EXPECT_EQ(server_.ConnectionCount(), 2u);
}

// ---------------------------------------------------------------------------
// RedisSubscriber against the mock server
// ---------------------------------------------------------------------------

TEST(RedisSubscriberTest, SubscribeBeforeStartFails) {
  RedisSubscriber sub("127.0.0.1", FreePort());
  EXPECT_FALSE(sub.Subscribe("chan"));
  EXPECT_FALSE(sub.Unsubscribe("chan"));
  EXPECT_FALSE(sub.IsConnected());
  sub.Stop();
}

TEST(RedisSubscriberTest, LifecycleDeliversMessages) {
  MockRedisServer server;
  server.Start({});

  RedisSubscriber sub("127.0.0.1", server.port());

  std::mutex mu;
  std::atomic<int> connects{0};  // polled by the test thread, written by callbacks
  std::vector<std::pair<std::string, std::string>> messages;  // guarded by mu
  std::vector<std::string> errors;                            // guarded by mu

  sub.SetConnectCallback([&] { connects.fetch_add(1); });
  sub.SetErrorCallback([&](const std::string& e) {
    std::lock_guard<std::mutex> l(mu);
    errors.push_back(e);
  });
  sub.SetMessageCallback([&](const std::string& ch, const std::string& payload) {
    std::lock_guard<std::mutex> l(mu);
    messages.emplace_back(ch, payload);
  });

  sub.Start();
  ASSERT_TRUE(WaitFor([&] { return connects.load() == 1; }));
  EXPECT_EQ(connects.load(), 1);
  EXPECT_TRUE(sub.IsConnected());

  EXPECT_TRUE(sub.Subscribe("room1"));
  EXPECT_TRUE(WaitFor([&] {
    auto cmds = server.Commands();
    return !cmds.empty() && cmds.back() == (std::vector<std::string>{"SUBSCRIBE", "room1"});
  }));

  // Push a real "message" event (array of 3 bulk strings).
  server.PushRaw("*3\r\n$7\r\nmessage\r\n$5\r\nroom1\r\n$8\r\nhi-there\r\n");
  EXPECT_TRUE(WaitFor([&] {
    std::lock_guard<std::mutex> l(mu);
    return messages.size() == 1;
  }));
  {
    std::lock_guard<std::mutex> l(mu);
    EXPECT_EQ(messages[0].first, "room1");
    EXPECT_EQ(messages[0].second, "hi-there");
  }

  // Non-"message" arrays (subscribe confirmations) are ignored.
  server.PushRaw("*3\r\n$9\r\nsubscribe\r\n$5\r\nroom1\r\n:1\r\n");
  std::this_thread::sleep_for(std::chrono::milliseconds(150));
  {
    std::lock_guard<std::mutex> l(mu);
    EXPECT_EQ(messages.size(), 1u);
  }

  EXPECT_TRUE(sub.Unsubscribe("room1"));

  // A >15-char channel exercises the heap-construction arm of the temporary
  // command strings (the short ones above stay in the SSO buffer).
  EXPECT_TRUE(sub.Subscribe("chirp:chat:user:long-name"));
  EXPECT_TRUE(sub.Unsubscribe("chirp:chat:user:long-name"));

  sub.Stop();
  EXPECT_FALSE(sub.IsConnected());

  // Stop is idempotent; Subscribe after stop fails again.
  sub.Stop();
  EXPECT_FALSE(sub.Subscribe("room1"));
}

TEST(RedisSubscriberTest, RestartReconnects) {
  MockRedisServer server;
  server.Start({});

  RedisSubscriber sub("127.0.0.1", server.port());
  std::atomic<int> connects{0};
  sub.SetConnectCallback([&] { connects.fetch_add(1); });

  sub.Start();
  EXPECT_TRUE(WaitFor([&] { return connects.load() == 1; }));
  sub.Stop();

  sub.Start();
  EXPECT_TRUE(WaitFor([&] { return connects.load() == 2; }));
  EXPECT_TRUE(sub.IsConnected());
  sub.Stop();
}

TEST(RedisSubscriberTest, ConnectionRefusedReportsError) {
  std::mutex mu;
  std::vector<std::string> errors;  // guarded by mu
  std::atomic<bool> connected{false};

  RedisSubscriber sub("127.0.0.1", FreePort());
  sub.SetErrorCallback([&](const std::string& e) {
    std::lock_guard<std::mutex> l(mu);
    errors.push_back(e);
  });
  sub.SetConnectCallback([&] { connected.store(true); });

  sub.Start();
  EXPECT_TRUE(WaitFor([&] {
    std::lock_guard<std::mutex> l(mu);
    return !errors.empty() || connected.load();
  }));
  EXPECT_FALSE(sub.IsConnected());
  sub.Stop();
}

// ---------------------------------------------------------------------------
// TcpSession over a real loopback socket pair
// ---------------------------------------------------------------------------

class TcpHarness {
public:
  TcpHarness()
      : work_(asio::make_work_guard(io_)),
        acceptor_(io_, asio::ip::tcp::endpoint(asio::ip::tcp::v4(), 0)),
        client_(io_) {
    runner_ = std::thread([this] { io_.run(); });
  }

  ~TcpHarness() {
    io_.stop();
    if (runner_.joinable()) {
      runner_.join();
    }
  }

  uint16_t port() const {
    std::error_code ec;
    return static_cast<uint16_t>(acceptor_.local_endpoint(ec).port());
  }

  asio::ip::tcp::socket& client() { return client_; }

  void ConnectClient() {
    std::error_code ec;
    client_.connect(asio::ip::tcp::endpoint(asio::ip::make_address("127.0.0.1"), port()), ec);
    ASSERT_FALSE(ec) << ec.message();
  }

  void WriteAll(asio::ip::tcp::socket& s, const std::string& data) {
    std::error_code ec;
    asio::write(s, asio::buffer(data), ec);
    ASSERT_FALSE(ec) << ec.message();
  }

  std::string ReadN(asio::ip::tcp::socket& s, size_t n) {
    std::string out;
    out.resize(n);
    size_t got = 0;
    std::error_code ec;
    while (got < n) {
      const size_t r = s.read_some(asio::buffer(&out[got], n - got), ec);
      if (ec) {
        return out.substr(0, got);
      }
      got += r;
    }
    return out;
  }

  asio::io_context& io() { return io_; }

protected:
  asio::io_context io_;
  asio::executor_work_guard<asio::io_context::executor_type> work_;
  asio::ip::tcp::acceptor acceptor_;
  asio::ip::tcp::socket client_;
  std::thread runner_;
};

class TcpSessionTest : public TcpHarness, public ::testing::Test {
protected:
  std::shared_ptr<TcpSession> MakeSession(TcpSession::FrameCallback on_frame,
                                          TcpSession::CloseCallback on_close = nullptr) {
    std::promise<std::shared_ptr<TcpSession>> p;
    acceptor_.async_accept([this, &p, on_frame, on_close](std::error_code ec,
                                                          asio::ip::tcp::socket sock) {
      if (ec) {
        p.set_exception(std::make_exception_ptr(std::runtime_error(ec.message())));
        return;
      }
      auto s = std::make_shared<TcpSession>(std::move(sock), on_frame, std::move(on_close));
      s->Start();
      p.set_value(s);
    });
    ConnectClient();
    return p.get_future().get();
  }
};

TEST_F(TcpSessionTest, ReceivesLengthPrefixedFrames) {
  std::mutex mu;
  std::vector<std::string> frames;
  auto session = MakeSession([&](std::shared_ptr<Session>, std::string&& payload) {
    std::lock_guard<std::mutex> l(mu);
    frames.push_back(std::move(payload));
  });

  EXPECT_GT(session->RemoteEndpoint().port(), 0u);
  EXPECT_EQ(session->RemoteAddress(), "127.0.0.1");

  const std::string frame = LpFrame("hello tcp");
  WriteAll(client(), frame.substr(0, 3));
  std::this_thread::sleep_for(std::chrono::milliseconds(50)); // partial frame waits
  {
    std::lock_guard<std::mutex> l(mu);
    EXPECT_TRUE(frames.empty());
  }
  WriteAll(client(), frame.substr(3));
  EXPECT_TRUE(WaitFor([&] {
    std::lock_guard<std::mutex> l(mu);
    return frames.size() == 1;
  }));
  EXPECT_EQ(frames[0], "hello tcp");
  session->Close();
}

TEST_F(TcpSessionTest, SendQueuesInOrderAndSendAndClose) {
  std::atomic<int> closes{0};
  auto session = MakeSession(nullptr, [&](std::shared_ptr<Session>) { closes.fetch_add(1); });

  session->Send("one");
  session->Send("two");
  session->SendAndClose("three");

  EXPECT_EQ(ReadN(client(), 11), "onetwothree");
  // After the flush the server closes; the client sees EOF.
  std::array<char, 16> buf{};
  std::error_code ec;
  while (true) {
    const size_t n = client().read_some(asio::buffer(buf), ec);
    if (ec || n == 0) {
      break;
    }
  }
  EXPECT_TRUE(ec);
  EXPECT_TRUE(WaitFor([&] { return closes.load() == 1; }));
}

TEST_F(TcpSessionTest, ClientDisconnectTriggersCloseCallbackOnce) {
  std::atomic<int> closes{0};
  auto session = MakeSession(nullptr, [&](std::shared_ptr<Session>) { closes.fetch_add(1); });

  client().close();
  EXPECT_TRUE(WaitFor([&] { return closes.load() == 1 && session->IsClosed(); }));

  session->Close(); // idempotent
  session->Close();
  EXPECT_TRUE(WaitFor([&] { return closes.load() == 1; }));
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  EXPECT_EQ(closes.load(), 1);
}

TEST_F(TcpSessionTest, IncompleteFrameHeldUntilMoreData) {
  std::mutex mu;
  std::vector<std::string> frames;
  auto session = MakeSession([&](std::shared_ptr<Session>, std::string&& payload) {
    std::lock_guard<std::mutex> l(mu);
    frames.push_back(std::move(payload));
  });

  // Length prefix says 4 bytes but only 2 arrive.
  WriteAll(client(), std::string("\x00\x00\x00\x04"
                                 "ab",
                                 6));
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  {
    std::lock_guard<std::mutex> l(mu);
    EXPECT_TRUE(frames.empty());
  }
  WriteAll(client(), "cd");
  EXPECT_TRUE(WaitFor([&] {
    std::lock_guard<std::mutex> l(mu);
    return frames.size() == 1;
  }));
  EXPECT_EQ(frames[0], "abcd");
  session->Close();
}

TEST_F(TcpSessionTest, OversizeFrameLengthClosesSession) {
  std::mutex mu;
  std::vector<std::string> frames;
  std::atomic<int> closes{0};
  auto session = MakeSession([&](std::shared_ptr<Session>, std::string&& payload) {
                               std::lock_guard<std::mutex> l(mu);
                               frames.push_back(std::move(payload));
                             },
                             [&](std::shared_ptr<Session>) { closes.fetch_add(1); });

  // Normal traffic still flows, then a hostile header kills the connection
  // instead of the session buffering toward a multi-gigabyte frame.
  WriteAll(client(), LpFrame("ok"));
  WriteAll(client(), std::string("\xff\xff\xff\xff", 4));
  EXPECT_TRUE(WaitFor([&] { return closes.load() == 1 && session->IsClosed(); }));
  std::lock_guard<std::mutex> l(mu);
  ASSERT_EQ(frames.size(), 1u);
  EXPECT_EQ(frames[0], "ok");
}

// ---------------------------------------------------------------------------
// WebSocketSession over a loopback socket pair
// ---------------------------------------------------------------------------

class WsSessionTest : public TcpHarness, public ::testing::Test {
protected:
  std::shared_ptr<WebSocketSession> MakeSession(WebSocketSession::FrameCallback on_frame,
                                                WebSocketSession::CloseCallback on_close = nullptr) {
    std::promise<std::shared_ptr<WebSocketSession>> p;
    acceptor_.async_accept([this, &p, on_frame, on_close](std::error_code ec,
                                                          asio::ip::tcp::socket sock) {
      if (ec) {
        p.set_exception(std::make_exception_ptr(std::runtime_error(ec.message())));
        return;
      }
      auto s = std::make_shared<WebSocketSession>(std::move(sock), on_frame, std::move(on_close));
      s->Start();
      p.set_value(s);
    });
    ConnectClient();
    return p.get_future().get();
  }

  std::string Handshake() {
    const std::string hs =
        "GET /ws HTTP/1.1\r\n"
        "Host: localhost\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
        "Sec-WebSocket-Version: 13\r\n\r\n";
    WriteAll(client(), hs);
    std::string resp;
    while (resp.find("\r\n\r\n") == std::string::npos) {
      std::array<char, 512> buf{};
      std::error_code ec;
      const size_t n = client().read_some(asio::buffer(buf), ec);
      if (ec) {
        break;
      }
      resp.append(buf.data(), n);
    }
    return resp;
  }

  void SendWs(uint8_t opcode, const std::string& payload, bool fin = true) {
    std::string frame = BuildWebSocketFrame(opcode, payload, true);
    if (!fin) {
      frame[0] = static_cast<char>(opcode & 0x0F); // clear FIN bit
    }
    WriteAll(client(), frame);
  }
};

TEST_F(WsSessionTest, HandshakeRepliesWithRfcAccept) {
  auto session = MakeSession(nullptr);
  const std::string resp = Handshake();
  EXPECT_NE(resp.find("HTTP/1.1 101 Switching Protocols"), std::string::npos);
  EXPECT_NE(resp.find("Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo="), std::string::npos);
  session->Close();
}

TEST_F(WsSessionTest, BinaryFrameDeliversLpPayload) {
  std::mutex mu;
  std::vector<std::string> frames;
  auto session = MakeSession([&](std::shared_ptr<Session>, std::string&& payload) {
    std::lock_guard<std::mutex> l(mu);
    frames.push_back(std::move(payload));
  });

  ASSERT_NO_FATAL_FAILURE(Handshake());
  SendWs(0x2, LpFrame("ws-payload"));
  EXPECT_TRUE(WaitFor([&] {
    std::lock_guard<std::mutex> l(mu);
    return frames.size() == 1;
  }));
  EXPECT_EQ(frames[0], "ws-payload");
  session->Close();
}

TEST_F(WsSessionTest, OversizeLpLengthClosesSession) {
  std::atomic<int> frames{0};
  std::atomic<int> closes{0};
  auto session = MakeSession([&](std::shared_ptr<Session>, std::string&&) { frames.fetch_add(1); },
                             [&](std::shared_ptr<Session>) { closes.fetch_add(1); });
  ASSERT_NO_FATAL_FAILURE(Handshake());

  // A binary frame whose LP header declares more than the 16MB cap drops
  // the connection without delivering anything.
  SendWs(0x2, std::string("\xff\xff\xff\xff", 4));
  EXPECT_TRUE(WaitFor([&] { return closes.load() == 1 && session->IsClosed(); }));
  EXPECT_EQ(frames.load(), 0);
}

TEST_F(WsSessionTest, PingAnsweredWithPong) {
  auto session = MakeSession(nullptr);
  ASSERT_NO_FATAL_FAILURE(Handshake());

  SendWs(0x9, "ping-data");
  const std::string pong = ReadN(client(), 2 + 9); // header + unmasked payload
  ASSERT_GE(pong.size(), 2u);
  EXPECT_EQ(static_cast<uint8_t>(pong[0]) & 0x0F, 0xA);
  EXPECT_EQ(pong.substr(2), "ping-data");
  session->Close();
}

TEST_F(WsSessionTest, CloseFrameEchoesAndCloses) {
  std::atomic<int> closes{0};
  auto session = MakeSession(nullptr, [&](std::shared_ptr<Session>) { closes.fetch_add(1); });
  ASSERT_NO_FATAL_FAILURE(Handshake());

  SendWs(0x8, "");
  const std::string echo = ReadN(client(), 2);
  ASSERT_GE(echo.size(), 2u);
  EXPECT_EQ(static_cast<uint8_t>(echo[0]) & 0x0F, 0x8);
  EXPECT_TRUE(WaitFor([&] { return closes.load() == 1 && session->IsClosed(); }));

  // Sends after close are dropped without crashing.
  session->Send("late");
  session->SendAndClose("late2");
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
}

TEST_F(WsSessionTest, WriteErrorAfterPeerCloseTriggersCloseCallback) {
  std::atomic<int> closes{0};
  auto session = MakeSession(nullptr, [&](std::shared_ptr<Session>) { closes.fetch_add(1); });
  ASSERT_NO_FATAL_FAILURE(Handshake());

  // Queue a write that cannot drain (the peer never reads), then reset the
  // peer: the pending async write completes with an error and the session
  // must run its close path.
  session->Send(LpFrame(std::string(4 * 1024 * 1024, 'x')));
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  std::error_code ec;
  client().set_option(asio::socket_base::linger(true, 0), ec);
  client().close(ec);

  EXPECT_TRUE(WaitFor([&] { return closes.load() >= 1 && session->IsClosed(); }));
}

TEST_F(WsSessionTest, FragmentedBinaryFrameCloses) {
  std::atomic<int> closes{0};
  auto session = MakeSession(nullptr, [&](std::shared_ptr<Session>) { closes.fetch_add(1); });
  ASSERT_NO_FATAL_FAILURE(Handshake());

  SendWs(0x2, "part", /*fin=*/false);
  EXPECT_TRUE(WaitFor([&] { return closes.load() == 1 && session->IsClosed(); }));
}

TEST_F(WsSessionTest, UnknownOpcodeIgnoredAndHandshakeLeftover) {
  std::mutex mu;
  std::vector<std::string> frames;
  auto session = MakeSession([&](std::shared_ptr<Session>, std::string&& payload) {
    std::lock_guard<std::mutex> l(mu);
    frames.push_back(std::move(payload));
  });

  // Send handshake WITH a binary frame piggybacked on the same write.
  std::string hs =
      "GET /ws HTTP/1.1\r\n"
      "Host: localhost\r\n"
      "Upgrade: websocket\r\n"
      "Connection: Upgrade\r\n"
      "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
      "Sec-WebSocket-Version: 13\r\n\r\n";
  hs += BuildWebSocketFrame(0x1, "text-ignored", true); // text frame: ignored
  hs += BuildWebSocketFrame(0x2, LpFrame("after-text"), true);
  WriteAll(client(), hs);

  // Read the 101 response first.
  std::string resp;
  while (resp.find("\r\n\r\n") == std::string::npos) {
    std::array<char, 512> buf{};
    std::error_code ec;
    const size_t n = client().read_some(asio::buffer(buf), ec);
    if (ec) {
      break;
    }
    resp.append(buf.data(), n);
  }
  EXPECT_NE(resp.find("101"), std::string::npos);

  EXPECT_TRUE(WaitFor([&] {
    std::lock_guard<std::mutex> l(mu);
    return frames.size() == 1;
  }));
  EXPECT_EQ(frames[0], "after-text");
  EXPECT_GT(session->RemoteEndpoint().port(), 0u);
  EXPECT_EQ(session->RemoteAddress(), "127.0.0.1");
  session->Close();
}

TEST_F(WsSessionTest, SplitHandshakeStillCompletes) {
  auto session = MakeSession(nullptr);
  const std::string hs =
      "GET /ws HTTP/1.1\r\n"
      "Host: localhost\r\n"
      "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n";
  WriteAll(client(), hs.substr(0, 20));
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  WriteAll(client(), hs.substr(20));
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  WriteAll(client(), "\r\n"); // terminator

  std::string resp;
  while (resp.find("\r\n\r\n") == std::string::npos) {
    std::array<char, 512> buf{};
    std::error_code ec;
    const size_t n = client().read_some(asio::buffer(buf), ec);
    if (ec) {
      break;
    }
    resp.append(buf.data(), n);
  }
  EXPECT_NE(resp.find("101"), std::string::npos);
  session->Close();
}

// ---------------------------------------------------------------------------
// TcpServer / TcpClient
// ---------------------------------------------------------------------------

TEST(TcpClientTest, ConnectFailsToDeadPortAndBadHost) {
  asio::io_context io;
  TcpClient client(io);
  client.SetCallbacks(nullptr, nullptr);
  EXPECT_FALSE(client.Connect("127.0.0.1", FreePort()));
  EXPECT_FALSE(client.Connect("not-an-ip-address", 80)); // make_address throws
  EXPECT_FALSE(client.IsConnected());
}

TEST(TcpServerClientTest, EndToEndFrameEcho) {
  asio::io_context io;
  auto work = asio::make_work_guard(io);
  std::thread runner([&] { io.run(); });

  const uint16_t port = FreePort();
  TcpServer server(io, port,
                   [&](std::shared_ptr<Session> s, std::string&& payload) {
                     s->Send(LpFrame("echo:" + payload)); // note: raw Send, prefix already applied
                   },
                   nullptr);
  server.Start();

  TcpClient client(io);
  std::mutex mu;
  std::vector<std::string> frames;
  client.SetCallbacks([&](std::shared_ptr<Session>, std::string&& payload) {
    std::lock_guard<std::mutex> l(mu);
    frames.push_back(std::move(payload));
  });
  ASSERT_TRUE(client.Connect("127.0.0.1", port));
  EXPECT_TRUE(client.IsConnected());

  client.GetSession()->Send(LpFrame("ping"));
  EXPECT_TRUE(WaitFor([&] {
    std::lock_guard<std::mutex> l(mu);
    return frames.size() == 1;
  }));
  EXPECT_EQ(frames[0], "echo:ping");

  client.Disconnect();
  client.Disconnect(); // idempotent
  server.Stop();
  io.stop();
  runner.join();
}

TEST(TcpServerBindTest, BindsWildcardV4ByDefault) {
  asio::io_context io;
  TcpServer server(io, 0, [](std::shared_ptr<Session>, std::string&&) {});
  EXPECT_GT(server.Port(), 0);
  EXPECT_EQ(server.BoundAddress().to_string(), "0.0.0.0");
}

TEST(TcpServerBindTest, HonorsLoopbackBindHost) {
  asio::io_context io;
  TcpServer server(io, 0, [](std::shared_ptr<Session>, std::string&&) {},
                   nullptr, "127.0.0.1");
  EXPECT_EQ(server.BoundAddress().to_string(), "127.0.0.1");
}

TEST(TcpServerBindTest, RejectsNonLiteralBindHost) {
  asio::io_context io;
  EXPECT_THROW(TcpServer(io, 0, [](std::shared_ptr<Session>, std::string&&) {},
                         nullptr, "bogus-host"),
               asio::system_error);
}

// ---------------------------------------------------------------------------
// WebSocketServer / WebSocketClient
// ---------------------------------------------------------------------------

TEST(WebSocketClientTest, ConnectFailsToDeadPortAndBadHost) {
  asio::io_context io;
  WebSocketClient client(io);
  client.SetCallbacks(nullptr, nullptr);
  EXPECT_FALSE(client.Connect("127.0.0.1", FreePort()));
  EXPECT_FALSE(client.Connect("not-an-ip-address", 80, "/ws"));
  EXPECT_FALSE(client.IsConnected());
  EXPECT_FALSE(client.GetSession() != nullptr);
}

TEST(WebSocketServerClientTest, HandshakeAndFrameRoundTrip) {
  asio::io_context io;
  auto work = asio::make_work_guard(io);
  std::thread runner([&] { io.run(); });

  const uint16_t port = FreePort();
  WebSocketServer server(io, port,
                         [](std::shared_ptr<Session> s, std::string&& payload) {
                           s->Send(LpFrame(payload)); // must re-frame: LP prefix already stripped
                         },
                         nullptr);
  server.Start();

  WebSocketClient client(io);
  std::mutex mu;
  std::vector<std::string> frames;
  std::atomic<int> closes{0};
  client.SetCallbacks(
      [&](std::shared_ptr<Session>, std::string&& payload) {
        std::lock_guard<std::mutex> l(mu);
        frames.push_back(std::move(payload));
      },
      [&](std::shared_ptr<Session>) { closes.fetch_add(1); });

  ASSERT_TRUE(client.Connect("127.0.0.1", port, "/ws"));
  EXPECT_TRUE(client.IsConnected());

  client.GetSession()->Send(LpFrame("hello-ws"));
  ASSERT_TRUE(WaitFor([&] {
    std::lock_guard<std::mutex> l(mu);
    return frames.size() == 1;
  }));
  EXPECT_EQ(frames[0], "hello-ws");

  client.Disconnect();
  server.Stop();
  io.stop();
  runner.join();
}

TEST(WebSocketServerBindTest, BindsWildcardV4ByDefault) {
  asio::io_context io;
  WebSocketServer server(io, 0, [](std::shared_ptr<Session>, std::string&&) {});
  EXPECT_GT(server.Port(), 0);
  EXPECT_EQ(server.BoundAddress().to_string(), "0.0.0.0");
}

TEST(WebSocketServerBindTest, HonorsLoopbackBindHost) {
  asio::io_context io;
  WebSocketServer server(io, 0, [](std::shared_ptr<Session>, std::string&&) {},
                         nullptr, "127.0.0.1");
  EXPECT_EQ(server.BoundAddress().to_string(), "127.0.0.1");
}

TEST(WebSocketServerBindTest, RejectsNonLiteralBindHost) {
  asio::io_context io;
  EXPECT_THROW(WebSocketServer(io, 0, [](std::shared_ptr<Session>, std::string&&) {},
                               nullptr, "bogus-host"),
               asio::system_error);
}

// ---------------------------------------------------------------------------
// MessageRouter (redis pub/sub routing)
// ---------------------------------------------------------------------------

TEST(MessageRouterTest, ChannelHelpers) {
  EXPECT_EQ(RouterChannels::UserChat("u1"), "chirp:chat:user:u1");
  EXPECT_EQ(RouterChannels::GroupChat("g1"), "chirp:chat:group:g1");
  EXPECT_EQ(RouterChannels::UserSocial("u1"), "chirp:social:user:u1");
  EXPECT_EQ(RouterChannels::UserPresence("u1"), "chirp:presence:user:u1");
  EXPECT_EQ(RouterChannels::KickNotification("i1"), "chirp:kick:instance:i1");
  EXPECT_EQ(RouterChannels::ServiceRegister("chat", "i1"), "chirp:service:chat:i1");
}

TEST(MessageRouterTest, SubscriptionsPublishAndRouting) {
  MockRedisServer server;
  server.Start({{"PUBLISH", ":1\r\n"}});

  asio::io_context io;
  auto work = asio::make_work_guard(io);
  std::thread runner([&] { io.run(); });

  MessageRouter router(io, "127.0.0.1", server.port());
  EXPECT_EQ(router.RedisHost(), "127.0.0.1");
  EXPECT_EQ(router.RedisPort(), server.port());

  // Subscribing before the subscriber is connected fails but still registers.
  EXPECT_FALSE(router.SubscribeUserChat("alice", nullptr));

  ASSERT_TRUE(router.Start());

  // Once connected, re-subscription from the connect callback runs and new
  // subscriptions succeed.
  EXPECT_TRUE(WaitFor([&] {
    for (const auto& c : server.Commands()) {
      if (c.size() == 2 && c[0] == "SUBSCRIBE" && c[1] == "chirp:chat:user:alice") {
        return true;
      }
    }
    return false;
  }));

  std::atomic<int> got_msg{0};
  EXPECT_TRUE(router.SubscribeUserChat("alice", [&](const std::string& m) {
    if (m == "routed") {
      got_msg.fetch_add(1);
    }
  }));
  EXPECT_TRUE(router.SubscribeGroupChat("g1", [](const std::string&) {}));
  EXPECT_TRUE(router.SubscribeUserSocial("alice", [](const std::string&) {}));
  EXPECT_TRUE(router.SubscribeKickNotification("inst1", [](const std::string&) {}));

  // Routing: a pub/sub "message" event for a subscribed channel reaches the cb
  // (dispatched through the router's io_context).
  server.PushRaw("*3\r\n$7\r\nmessage\r\n$21\r\nchirp:chat:user:alice\r\n$6\r\nrouted\r\n");
  EXPECT_TRUE(WaitFor([&] { return got_msg.load() == 1; }));

  // A message on a channel nobody subscribed (and a channel whose local
  // entry was never wired) is dropped by the find/null-callback guards.
  server.PushRaw("*3\r\n$7\r\nmessage\r\n$5\r\nroomX\r\n$2\r\nhi\r\n");
  server.PushRaw(
      "*3\r\n$7\r\nmessage\r\n$21\r\nchirp:chat:user:nobody\r\n$3\r\nzzz\r\n");
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  EXPECT_EQ(got_msg.load(), 1);

  // Registered-but-null callback: entry exists, it->second is empty → skip.
  EXPECT_TRUE(router.SubscribeUserChat("nullcb", nullptr));
  server.PushRaw(
      "*3\r\n$7\r\nmessage\r\n$22\r\nchirp:chat:user:nullcb\r\n$4\r\nnone\r\n");
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  EXPECT_EQ(got_msg.load(), 1);

  // Publish goes through RedisClient and reports the integer reply.
  EXPECT_TRUE(router.Publish("some:channel", "payload"));
  EXPECT_TRUE(WaitFor([&] {
    for (const auto& c : server.Commands()) {
      if (c.size() == 3 && c[0] == "PUBLISH" && c[1] == "some:channel") {
        return true;
      }
    }
    return false;
  }));

  // Local-first routing: local hit short-circuits; local miss falls back to
  // redis publish (which the mock answers with :1 -> true).
  EXPECT_TRUE(router.SendChatMessage("bob", "m", [](const std::string& uid) { return uid == "bob"; }));
  EXPECT_TRUE(router.SendChatMessage("bob", "m", [](const std::string&) { return false; }));
  EXPECT_TRUE(router.BroadcastToGroup("g1", "group-msg"));

  // Unsubscribe sends UNSUBSCRIBE to redis.
  router.Unsubscribe("chirp:chat:user:alice");
  EXPECT_TRUE(WaitFor([&] {
    for (const auto& c : server.Commands()) {
      if (c.size() == 2 && c[0] == "UNSUBSCRIBE" && c[1] == "chirp:chat:user:alice") {
        return true;
      }
    }
    return false;
  }));

  router.Stop();
  router.Stop(); // idempotent

  io.stop();
  runner.join();
}

TEST(MessageRouterTest, PublishWithoutRedisFails) {
  asio::io_context io;
  const uint16_t dead = FreePort();
  MessageRouter router(io, "127.0.0.1", dead);
  ASSERT_TRUE(router.Start());
  EXPECT_FALSE(router.Publish("chan", "m"));
  EXPECT_FALSE(router.BroadcastToGroup("g", "m"));
  EXPECT_FALSE(router.SendChatMessage("u", "m", nullptr));
  router.Stop();
}

// ---------------------------------------------------------------------------
// Edge-path coverage: abrupt server drops and malformed subscriber input.
// ---------------------------------------------------------------------------

TEST_F(RedisClientTest, ServerCloseMidCommandYieldsNothing) {
  MockRedisServer server;
  server.Start({}); // no replies: client blocks reading the response

  RedisClient c("127.0.0.1", server.port());
  std::atomic<bool> done{false};
  std::thread reader([&] {
    EXPECT_FALSE(c.Get("k").has_value());
    done.store(true);
  });
  // Wait until the command is in flight, then drop the connection so the
  // blocking read fails with an error.
  for (int i = 0; i < 500 && !done.load(); ++i) {
    if (!server.Commands().empty()) {
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  server.CloseConnections();
  reader.join();
  EXPECT_TRUE(done.load());
}

TEST(RedisSubscriberTest, MalformedPushesAreIgnoredAndRecoveryWorks) {
  MockRedisServer server;
  server.Start({});

  RedisSubscriber sub("127.0.0.1", server.port());
  std::atomic<int> connects{0};
  std::mutex mu;
  std::vector<std::pair<std::string, std::string>> messages;
  sub.SetConnectCallback([&] { connects.fetch_add(1); });
  sub.SetMessageCallback([&](const std::string& ch, const std::string& payload) {
    std::lock_guard<std::mutex> l(mu);
    messages.emplace_back(ch, payload);
  });

  sub.Start();
  EXPECT_TRUE(WaitFor([&] { return connects.load() == 1; }));
  ASSERT_TRUE(sub.Subscribe("room1"));

  // Empty line, bad bulk length and null bulk string: none of these may
  // crash or misalign the parser.
  server.PushRaw("\r\n");
  server.PushRaw("*1\r\n$x\r\n");
  server.PushRaw("*1\r\n$-1\r\n");

  // Arrays of 3 that are not ["message", ...]: null-bulk first element
  // (type != kBulkString) and bulk first element with a different command
  // name must be dropped. Non-$ lines are skipped by the parser, so the
  // "wrong type" case has to use a $-1 null bulk.
  server.PushRaw("*3\r\n$-1\r\n$5\r\nroom1\r\n$2\r\nok\r\n");
  server.PushRaw("*3\r\n$7\r\npmessage\r\n$5\r\nroom1\r\n$2\r\nok\r\n");
  server.PushRaw("*3\r\n$7\r\nsubscribe\r\n$5\r\nroom1\r\n$2\r\nok\r\n");
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  {
    std::lock_guard<std::mutex> l(mu);
    EXPECT_TRUE(messages.empty());
  }

  // A well-formed push after the garbage is still delivered.
  server.PushRaw("*3\r\n$7\r\nmessage\r\n$5\r\nroom1\r\n$2\r\nok\r\n");
  EXPECT_TRUE(WaitFor([&] {
    std::lock_guard<std::mutex> l(mu);
    return messages.size() == 1;
  }));
  {
    std::lock_guard<std::mutex> l(mu);
    EXPECT_EQ(messages[0].first, "room1");
    EXPECT_EQ(messages[0].second, "ok");
  }

  // Dangling line with no CRLF at all: SubscribeParser::Process must park on
  // the npos arm (buffer stays non-empty, no callback).
  server.PushRaw("dangling-no-crln");
  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  {
    std::lock_guard<std::mutex> l(mu);
    EXPECT_EQ(messages.size(), 1u);
  }

  // Truncated array: declared bulk length longer than the delivered data so
  // the read stays incomplete (line 199), then a second dangling chunk.
  server.PushRaw("*2\r\n$7\r\nmessage\r\n$50\r\nshort");
  server.PushRaw("partial-without-crln");
  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  {
    std::lock_guard<std::mutex> l(mu);
    EXPECT_EQ(messages.size(), 1u);
  }
  sub.Stop();
}

TEST(RedisSubscriberTest, ResetConnectionReportsReadError) {
  // Accepts connections but never reads: closing a socket whose receive
  // buffer still holds unread bytes makes the kernel send a reset (not a
  // plain EOF), which must surface as a read error at the subscriber.
  class NoReadServer {
   public:
    NoReadServer()
        : acceptor_(io_, asio::ip::tcp::endpoint(asio::ip::tcp::v4(), 0)) {
      port_ = static_cast<uint16_t>(acceptor_.local_endpoint().port());
      DoAccept();
      thread_ = std::thread([this] { io_.run(); });
    }
    ~NoReadServer() {
      io_.stop();
      if (thread_.joinable()) {
        thread_.join();
      }
    }
    uint16_t port() const { return port_; }
    void CloseAll() {
      asio::post(io_, [this] {
        std::lock_guard<std::mutex> lock(mu_);
        for (auto& s : sockets_) {
          asio::error_code ec;
          s->close(ec);
        }
      });
    }

   private:
    void DoAccept() {
      auto sock = std::make_shared<asio::ip::tcp::socket>(io_);
      acceptor_.async_accept(*sock, [this, sock](const std::error_code& ec) {
        if (!ec) {
          std::lock_guard<std::mutex> lock(mu_);
          sockets_.push_back(sock);
        }
        DoAccept();
      });
    }
    asio::io_context io_;
    asio::ip::tcp::acceptor acceptor_;
    uint16_t port_{0};
    std::mutex mu_;
    std::vector<std::shared_ptr<asio::ip::tcp::socket>> sockets_;
    std::thread thread_;
  };

  NoReadServer server;

  RedisSubscriber sub("127.0.0.1", server.port());
  std::atomic<int> connects{0};
  std::mutex mu;
  std::vector<std::string> errors;
  sub.SetConnectCallback([&] { connects.fetch_add(1); });
  sub.SetErrorCallback([&](const std::string& e) {
    std::lock_guard<std::mutex> l(mu);
    errors.push_back(e);
  });

  sub.Start();
  EXPECT_TRUE(WaitFor([&] { return connects.load() == 1; }));

  // The SUBSCRIBE command lands in the server's receive buffer; closing
  // the socket with pending unread data triggers a TCP reset.
  ASSERT_TRUE(sub.Subscribe("room1"));
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  server.CloseAll();

  EXPECT_TRUE(WaitFor([&] {
    std::lock_guard<std::mutex> l(mu);
    return !errors.empty();
  }));
  sub.Stop();
}

TEST(WebSocketClientTest, HandshakeRejectedByNonUpgradeResponse) {
  MockRedisServer server; // plain TCP acceptor is enough
  server.SetPushOnConnect("HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n");
  server.Start({});

  asio::io_context io;
  WebSocketClient client(io);
  EXPECT_FALSE(client.Connect("127.0.0.1", server.port(), "/ws"));
  EXPECT_FALSE(client.IsConnected());
}

TEST(WebSocketClientTest, HandshakeAgainstClosedConnectionFails) {
  MockRedisServer server;
  server.Start({});

  asio::io_context io;
  WebSocketClient client(io);
  // Connect then drop the server side immediately: either the handshake
  // write or the response read fails, both must return false.
  std::thread connector([&] {
    for (int i = 0; i < 50; ++i) {
      if (server.ConnectionCount() > 0) {
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    server.ResetConnections();
  });
  EXPECT_FALSE(client.Connect("127.0.0.1", server.port(), "/ws"));
  connector.join();
  EXPECT_FALSE(client.IsConnected());
}

TEST(WebSocketClientTest, HandshakeWriteAgainstResetPeerFails) {
  // Server that resets the connection as soon as it is accepted. The reset
  // races with the client's handshake write; repeating the attempt makes
  // the write-error branch (as opposed to the read-error branch) fire.
  class ResetOnAcceptServer {
   public:
    ResetOnAcceptServer()
        : acceptor_(io_, asio::ip::tcp::endpoint(asio::ip::tcp::v4(), 0)) {
      port_ = static_cast<uint16_t>(acceptor_.local_endpoint().port());
      DoAccept();
      thread_ = std::thread([this] { io_.run(); });
    }
    ~ResetOnAcceptServer() {
      io_.stop();
      if (thread_.joinable()) {
        thread_.join();
      }
    }
    uint16_t port() const { return port_; }

   private:
    void DoAccept() {
      auto sock = std::make_shared<asio::ip::tcp::socket>(io_);
      acceptor_.async_accept(*sock, [this, sock](const std::error_code& ec) {
        if (ec) {
          return;
        }
        std::error_code ignore;
        sock->set_option(asio::socket_base::linger(true, 0), ignore);
        sock->close(ignore);
        DoAccept();
      });
    }
    asio::io_context io_;
    asio::ip::tcp::acceptor acceptor_;
    uint16_t port_{0};
    std::thread thread_;
  };

  ResetOnAcceptServer server;
  for (int attempt = 0; attempt < 20; ++attempt) {
    asio::io_context io;
    WebSocketClient client(io);
    EXPECT_FALSE(client.Connect("127.0.0.1", server.port(), "/ws"));
    EXPECT_FALSE(client.IsConnected());
  }
}

} // namespace
} // namespace chirp::network
