// chirp_load_client: a concurrent send / RTT load test tool.
//
// N connections log in as N distinct users, exchange direct messages in a
// ring pairing (i -> i+1), and measure the SEND_MESSAGE_REQ -> RESP
// round-trip latency percentiles and throughput. All senders and receivers
// are online, so the numbers are pure server-side RTT with no offline queue path.
//
// Usage example (against a local basic chat):
//   ./chirp_load_client --host 127.0.0.1 --port 7000 --conns 32 --rounds 20
//
// Mind the server's send defenses (see docs/guide/integration-pitfalls.md):
//   - direct-message pacing 1s/user: the default --interval-ms 1100 avoids
//     it; going lower gets RATE_LIMITED (counted in the per-code stats, not
//     counted as failures);
//   - the flood gate defaults to 120 msgs/min/user: load throughput is bound
//     by it; to push the ceiling raise --send_rate_limit_per_min first;
//   - direct-message length cap 200 code points: --size defaults to 32.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#include <asio.hpp>

#include "network/byte_order.h"
#include "network/protobuf_framing.h"
#include "proto/auth.pb.h"
#include "proto/chat.pb.h"
#include "proto/common.pb.h"
#include "proto/gateway.pb.h"

namespace {

int64_t NowMs() {
  using namespace std::chrono;
  return duration_cast<milliseconds>(steady_clock::now().time_since_epoch())
      .count();
}

std::string GetArg(int argc, char** argv, const std::string& key,
                   const std::string& def) {
  for (int i = 1; i < argc; i++) {
    if (std::string(argv[i]) == key && i + 1 < argc) {
      return argv[i + 1];
    }
  }
  return def;
}

bool ReadFrame(asio::ip::tcp::socket& sock, std::string* payload) {
  uint8_t len_be[4];
  asio::error_code ec;
  asio::read(sock, asio::buffer(len_be, 4), ec);
  if (ec) {
    return false;
  }
  const uint32_t len = chirp::network::ReadU32BE(len_be);
  payload->resize(len);
  asio::read(sock, asio::buffer(payload->data(), payload->size()), ec);
  return !ec;
}

// Sends one frame and waits for the response with the matching sequence;
// notifies arriving mid-wait (chat pushes etc.) are skipped.
// With trace_frames > 0, every frame read (type/sequence) goes to stderr to
// verify that "skipping non-matching frames" is not swallowing real responses.
bool SendAndRead(asio::ip::tcp::socket& sock,
                 chirp::gateway::MsgID msg_id, int64_t seq,
                 const std::string& body,
                 chirp::gateway::Packet* out_pkt, bool trace_frames) {
  chirp::gateway::Packet pkt;
  pkt.set_msg_id(msg_id);
  pkt.set_sequence(seq);
  pkt.set_body(body);
  const auto out = chirp::network::ProtobufFraming::Encode(pkt);
  asio::write(sock, asio::buffer(out));
  for (;;) {
    std::string payload;
    if (!ReadFrame(sock, &payload)) {
      return false;
    }
    if (!out_pkt->ParseFromArray(payload.data(),
                                 static_cast<int>(payload.size()))) {
      return false;
    }
    if (out_pkt->sequence() == seq) {
      return true;
    }
    if (trace_frames) {
      std::cerr << "[frame] want seq=" << seq << " got msg_id="
                << static_cast<int>(out_pkt->msg_id()) << " seq="
                << out_pkt->sequence() << " @" << NowMs() << "\n";
    }
  }
}

// Connection barrier: all workers rendezvous here after login, then enter the
// measurement phase simultaneously. "N concurrent connections" requires N
// connections online at the same instant — if each connection fires its
// messages and leaves right after connecting, the online count at any moment
// is far below N and what is measured is not concurrency capacity.
// Exit condition is one of three: all arrived / quiet for quiet_ms (no need
// to wait forever when someone failed) / total timeout.
//
// Why not a polling barrier that "re-asks every 2ms": at tens of thousands of
// connections that is conns/2ms wakeups (12000 conns ≈ 6M/s), the load client
// itself starves the cores — observed loadavg hit 1181, while the chat/gateway
// under test got only scattered cores, so the measured RTT was client-side
// queuing, not server capacity.
// This instead uses a condition variable: each waiting worker wakes only once
// (everyone arrived, or the watchdog declares timeout), and the quiet/total
// timeout conditions are recomputed by a single watchdog thread from the
// "last arrival moment".
class Barrier {
 public:
  // Initialization order must match member declaration order (-Wreorder).
  // The quiet clock must start from the "construction moment": leaving 0
  // makes fire=min(0+quiet, deadline) a moment in the past relative to
  // steady_clock (milliseconds since boot), so the watchdog's very first beat
  // declares quiet-timeout and releases — nobody gets waited for at all (in
  // practice the same-instant online peak stayed constant at 0, and the
  // capacity mode degenerated into a "60s login pipeline" instead of "online
  // at the same instant"; handshake timeouts and throughput numbers were all
  // distorted).
  Barrier(int expected, int64_t quiet_ms, int64_t deadline_ms)
      : last_arrival_ms_(NowMs()), expected_(expected), quiet_ms_(quiet_ms),
        deadline_ms_(deadline_ms) {
    watchdog_ = std::thread([this] { Watchdog(); });
  }

  ~Barrier() {
    {
      std::lock_guard<std::mutex> lk(mu_);
      stop_ = true;
    }
    arrive_cv_.notify_all();
    if (watchdog_.joinable()) watchdog_.join();
  }

  void Arrive() {
    std::unique_lock<std::mutex> lk(mu_);
    if (state_ != kOpen) return;
    last_arrival_ms_ = NowMs();
    if (++arrived_ >= expected_) {
      peak_arrived_ = arrived_;
      state_ = kSatisfied;  // last arrival: wake all waiting connections to enter together
      release_cv_.notify_all();
      return;
    }
    if (arrived_ > peak_arrived_) peak_arrived_ = arrived_;
    arrive_cv_.notify_one();  // wake only the watchdog to recompute the quiet moment, not the waiting connections
  }

  // The peak of "arrived and holding a live connection while waiting" at any
  // moment. After release (satisfied or timed out) early arrivals exit one by
  // one, so the peak is a provable same-instant online connection count — a
  // stricter contract than "eventually established".
  int peak_arrived() {
    std::lock_guard<std::mutex> lk(mu_);
    return peak_arrived_;
  }

  bool Wait() {
    std::unique_lock<std::mutex> lk(mu_);
    release_cv_.wait_until(
        lk, std::chrono::steady_clock::now() + std::chrono::milliseconds(deadline_ms_),
        [this] { return state_ != kOpen; });
    return state_ == kSatisfied;
  }

  int arrived() {
    std::lock_guard<std::mutex> lk(mu_);
    return arrived_;
  }

 private:
  enum State { kOpen, kSatisfied, kBail };

  // Single watchdog thread: wait until "last arrival + quiet_ms" or the total
  // deadline; if not everyone is in by then, release anyway.
  void Watchdog() {
    std::unique_lock<std::mutex> lk(mu_);
    while (!stop_ && state_ == kOpen) {
      const int64_t now = NowMs();
      const int64_t fire = std::min(last_arrival_ms_ + quiet_ms_, deadline_ms_);
      if (now >= fire) break;
      // A new arrival notifies this cv; after waking, recompute fire (the quiet window is pushed back)
      arrive_cv_.wait_until(
          lk, std::chrono::steady_clock::now() + std::chrono::milliseconds(fire - now),
          [this] { return stop_ || state_ != kOpen; });
    }
    if (!stop_ && state_ == kOpen) {
      state_ = kBail;  // quiet or total timeout: enter at the deadline, established connections still join the measurement
      release_cv_.notify_all();
    }
  }

  std::mutex mu_;
  std::condition_variable arrive_cv_;    // broadcast to the watchdog only
  std::condition_variable release_cv_;  // broadcast to waiting connections only
  std::thread watchdog_;
  int arrived_ = 0;
  int peak_arrived_ = 0;
  int64_t last_arrival_ms_ = 0;
  int expected_;
  int64_t quiet_ms_;
  int64_t deadline_ms_;
  State state_ = kOpen;
  bool stop_ = false;
};

struct WorkerResult {
  std::vector<int64_t> rtts_ms;      // send RTTs accepted with OK
  std::vector<int> reject_codes;     // responses whose business code is not OK
  int transport_failures = 0;        // read/write/parse failures (connection-level)
  std::string detail;
  int64_t login_ms = -1;             // connect+login round trip (not in RTT percentiles)
  int64_t send_begin_ms = -1;        // moment the first send went out (start of send window)
  int64_t send_end_ms = -1;          // moment the last response came back (end of send window)
  bool barrier_released = true;      // whether the barrier waited for everyone (false on timeout/quiet)
  int worst_round = -1;              // which round carried the slowest RTT
  int64_t worst_rtt_ms = -1;
};

// Single-connection worker: logs in as bench user idx and sends rounds direct
// messages to the next user in the ring.
// With ramp_ms > 0, starts are staggered by index across the total spread
// window, capping the connection establishment rate at ramp_ms/conns per
// connection — avoiding a same-instant connection flood punching through the
// gateway->chat handshake channel.
// With the barrier disabled there is no rendezvous: the barrier would re-align
// the ramp-spread phases into one thundering herd, measuring the queuing of "N
// simultaneous first sends" rather than steady-state send latency; turn it off
// to measure throughput/steady latency (concurrency is attested separately by
// the "online connections" figure).
// With peer_mode = "fixed", everything goes to one sink user who never sends,
// decoupling send-side capacity from receive-side delivery (in ring mode the
// same pair sends and receives, entangling both and making the latency numbers
// unattributable).
WorkerResult RunWorker(const std::string& host, uint16_t port, int idx,
                       int conns, int rounds, int interval_ms, int size,
                       const std::string& prefix, int ramp_ms,
                       bool peer_fixed, int trace_stride, bool use_barrier,
                       Barrier* barrier) {
  WorkerResult res;
  if (ramp_ms > 0 && conns > 1) {
    const int64_t delay_ms =
        static_cast<int64_t>(idx) * ramp_ms / conns;
    std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
  }
  asio::io_context io;
  asio::ip::tcp::resolver resolver(io);
  asio::ip::tcp::socket sock(io);
  asio::error_code ec;
  asio::connect(sock, resolver.resolve(host, std::to_string(port)), ec);
  if (ec) {
    res.transport_failures = 1;
    res.detail = "connect: " + ec.message();
    return res;
  }

  const std::string self = prefix + std::to_string(idx);
  const std::string peer =
      peer_fixed ? (prefix + "sink")
                 : (prefix + std::to_string((idx + 1) % conns));

  chirp::auth::LoginRequest login;
  login.set_token(self);
  login.set_device_id("load");
  login.set_platform("pc");
  chirp::gateway::Packet resp_pkt;
  const int64_t t_login = NowMs();
  if (!SendAndRead(sock, chirp::gateway::LOGIN_REQ, 1,
                   login.SerializeAsString(), &resp_pkt,
                   trace_stride > 0 && (idx % trace_stride) == 0) ||
      resp_pkt.msg_id() != chirp::gateway::LOGIN_RESP) {
    res.transport_failures = 1;
    res.detail = "login transport failure";
    return res;
  }
  chirp::auth::LoginResponse login_resp;
  if (!login_resp.ParseFromArray(resp_pkt.body().data(),
                                 static_cast<int>(resp_pkt.body().size())) ||
      login_resp.code() != chirp::common::OK) {
    res.transport_failures = 1;
    res.detail = "login rejected";
    return res;
  }
  res.login_ms = NowMs() - t_login;

  // Rendezvous: wait for all connections to finish login, then enter the
  // measurement phase simultaneously.
  if (use_barrier && barrier != nullptr) {
    barrier->Arrive();
    res.barrier_released = barrier->Wait();
  }
  if (rounds == 0) {
    return res;  // pure connection-capacity mode: stop at the barrier, no message phase
  }

  const std::string content(size, 'x');
  for (int r = 0; r < rounds; ++r) {
    if (r > 0 && interval_ms > 0) {
      std::this_thread::sleep_for(std::chrono::milliseconds(interval_ms));
    }
    // The content varies per round: sending the same content 3 times in a row
    // triggers the server's duplicate-mute (5 minutes), so a fixed-content
    // load run would be all RATE_LIMITED from the 3rd message on.
    const std::string varied =
        "r" + std::to_string(r) + "/" + content.substr(
            std::min<std::string::size_type>(content.size(),
                                             2 + std::to_string(r).size()));
    chirp::chat::SendMessageRequest req;
    req.set_sender_id(self);
    req.set_receiver_id(peer);
    req.set_channel_type(chirp::chat::PRIVATE);
    req.set_content(varied);

    const int64_t t0 = NowMs();
    if (r == 0) {
      res.send_begin_ms = t0;
    }
    const bool traced = trace_stride > 0 && (idx % trace_stride) == 0;
    if (traced) {
      std::cerr << "[trace] conn#" << idx << " r" << r << " send@" << t0 << "\n";
    }
    if (!SendAndRead(sock, chirp::gateway::SEND_MESSAGE_REQ, 2 + r,
                     req.SerializeAsString(), &resp_pkt, traced) ||
        resp_pkt.msg_id() != chirp::gateway::SEND_MESSAGE_RESP) {
      ++res.transport_failures;
      res.detail = "send transport failure at round " + std::to_string(r);
      break;
    }
    const int64_t rtt = NowMs() - t0;
    if (traced) {
      std::cerr << "[trace] conn#" << idx << " r" << r << " resp@" << (t0 + rtt)
                << " rtt=" << rtt << "\n";
    }
    chirp::chat::SendMessageResponse sresp;
    if (!sresp.ParseFromArray(resp_pkt.body().data(),
                              static_cast<int>(resp_pkt.body().size()))) {
      ++res.transport_failures;
      res.detail = "unparseable SEND_MESSAGE_RESP";
      break;
    }
    if (sresp.code() == chirp::common::OK) {
      res.rtts_ms.push_back(rtt);
      if (rtt > res.worst_rtt_ms) {
        res.worst_rtt_ms = rtt;
        res.worst_round = r;
      }
    } else {
      res.reject_codes.push_back(sresp.code());
    }
  }
  if (res.send_begin_ms >= 0) {
    res.send_end_ms = NowMs();
  }
  return res;
}

int Percentile(std::vector<int64_t> samples, double p) {
  if (samples.empty()) {
    return -1;
  }
  std::sort(samples.begin(), samples.end());
  const size_t idx = std::min(
      samples.size() - 1,
      static_cast<size_t>(p * static_cast<double>(samples.size() - 1)));
  return static_cast<int>(samples[idx]);
}

} // namespace

int main(int argc, char** argv) {
  const std::string host = GetArg(argc, argv, "--host", "127.0.0.1");
  const uint16_t port = static_cast<uint16_t>(
      std::atoi(GetArg(argc, argv, "--port", "7000").c_str()));
  const int conns = std::atoi(GetArg(argc, argv, "--conns", "16").c_str());
  const int rounds = std::atoi(GetArg(argc, argv, "--rounds", "10").c_str());
  const int interval_ms =
      std::atoi(GetArg(argc, argv, "--interval-ms", "1100").c_str());
  const int size = std::atoi(GetArg(argc, argv, "--size", "32").c_str());
  const std::string prefix = GetArg(argc, argv, "--prefix", "load_user_");
  const int ramp_ms = std::atoi(GetArg(argc, argv, "--ramp-ms", "0").c_str());
  const bool peer_fixed =
      GetArg(argc, argv, "--peer-mode", "ring") == "fixed";
  const int trace_stride =
      std::atoi(GetArg(argc, argv, "--trace-stride", "0").c_str());
  // --barrier on (default): rendezvous after everyone logs in and start
  // measuring simultaneously, proving N connections online at the same instant.
  // --barrier off: each connection keeps its ramp-spread phase and starts
  // immediately, measuring steady-state send latency/throughput (the barrier
  // would re-align the phases into a thundering herd, so tail connections'
  // RTT would measure queuing, not server latency).
  const std::string barrier_mode = GetArg(argc, argv, "--barrier", "on");
  const bool use_barrier = barrier_mode != "off";
  // Quiet grace: how long after the last arrival to declare "everyone who can
  // come has come". Default 5s; on shared machines load jitter can stretch the
  // connection tail into a >5s gap, and releasing early breaks the
  // "everyone arrived" proof (after release early arrivals exit while late
  // ones are still logging in, so established ≠ online-at-the-same-instant).
  // Raise it when pushing large capacity tiers.
  const int barrier_quiet_ms =
      std::atoi(GetArg(argc, argv, "--barrier-quiet-ms", "5000").c_str());

  if (conns < 2 || rounds < 0) {
    std::cerr << "--conns >= 2(环形配对需要至少两个用户),--rounds >= 0"
                 "(0 = 只建连不测吞吐,纯连接容量档)\n";
    return 2;
  }

  std::cout << "chirp_load_client -> " << host << ":" << port
            << " conns=" << conns << " rounds=" << rounds
            << " interval_ms=" << interval_ms << " size=" << size
            << " ramp_ms=" << ramp_ms
            << " peer_mode=" << (peer_fixed ? "fixed" : "ring")
            << " barrier=" << (use_barrier ? "on" : "off")
            << (use_barrier ? "(quiet=" + std::to_string(barrier_quiet_ms) + "ms)" : "")
            << "\n";

  std::vector<WorkerResult> results(conns);
  std::vector<std::thread> threads;
  threads.reserve(conns);
  const int64_t t0 = NowMs();
  // Barrier deadline: spread window + backstop margin (at least covering the
  // quiet window, so the two do not fight each other).
  const int64_t barrier_margin_ms =
      std::max<int64_t>(60000, static_cast<int64_t>(barrier_quiet_ms) + 10000);
  Barrier barrier(conns, barrier_quiet_ms, t0 + ramp_ms + barrier_margin_ms);
  for (int i = 0; i < conns; ++i) {
    threads.emplace_back([&, i] {
      results[i] = RunWorker(host, port, i, conns, rounds, interval_ms, size,
                             prefix, ramp_ms, peer_fixed, trace_stride,
                             use_barrier, &barrier);
    });
  }
  for (auto& t : threads) {
    t.join();
  }
  const int64_t wall_ms = NowMs() - t0;

  std::vector<int64_t> all_rtts;
  int total_rejects = 0;
  int total_failures = 0;
  int code_count[16] = {0};
  for (const auto& r : results) {
    all_rtts.insert(all_rtts.end(), r.rtts_ms.begin(), r.rtts_ms.end());
    total_rejects += static_cast<int>(r.reject_codes.size());
    total_failures += r.transport_failures;
    for (int c : r.reject_codes) {
      if (c >= 0 && c < 16) {
        ++code_count[c];
      }
    }
    if (!r.detail.empty()) {
      std::cerr << "  [conn] " << r.detail << "\n";
    }
  }

  const int total_ok = static_cast<int>(all_rtts.size());
  const double throughput =
      wall_ms > 0 ? 1000.0 * total_ok / static_cast<double>(wall_ms) : 0.0;

  // Send-window throughput: counts only from "first send after everyone
  // passes the barrier" to "last response back". Whole-run throughput puts
  // the ramp connect + serial login handshakes in the denominator too, which
  // dilutes harder the bigger the scale and is not steady-state send
  // capability; the two numbers only make sense read together.
  int64_t send_begin = -1;
  int64_t send_end = -1;
  for (const auto& r : results) {
    if (r.send_begin_ms >= 0 && (send_begin < 0 || r.send_begin_ms < send_begin)) {
      send_begin = r.send_begin_ms;
    }
    if (r.send_end_ms > send_end) {
      send_end = r.send_end_ms;
    }
  }
  const int64_t send_wall_ms =
      (send_begin >= 0 && send_end > send_begin) ? send_end - send_begin : 0;
  const double send_throughput =
      send_wall_ms > 0 ? 1000.0 * total_ok / static_cast<double>(send_wall_ms)
                       : 0.0;

  std::cout << "结果: ok=" << total_ok << " 拒收=" << total_rejects
            << " 传输失败=" << total_failures << "\n";
  std::cout << "耗时 " << wall_ms << "ms,吞吐 " << throughput << " msg/s\n";
  if (send_wall_ms > 0) {
    std::cout << "发送窗口 " << send_wall_ms << "ms,窗口吞吐 "
              << send_throughput << " msg/s\n";
  }
  if (!all_rtts.empty()) {
    std::cout << "RTT(ms): p50=" << Percentile(all_rtts, 0.50)
              << " p90=" << Percentile(all_rtts, 0.90)
              << " p99=" << Percentile(all_rtts, 0.99)
              << " max=" << Percentile(all_rtts, 1.0) << "\n";
  }
  for (int c = 0; c < 16; ++c) {
    if (code_count[c] > 0) {
      std::cout << "  code=" << c << " x" << code_count[c]
                << (c == chirp::common::RATE_LIMITED
                        ? " (RATE_LIMITED:调大 --interval-ms 或服务端阈值)"
                        : "")
                << "\n";
    }
  }

  // Connect/login is the gateway->chat serialized-handshake window; report its
  // own percentiles so "connect capacity" and "steady-state send latency" can
  // be read apart.
  std::vector<int64_t> logins;
  for (const auto& r : results) {
    if (r.login_ms >= 0) {
      logins.push_back(r.login_ms);
    }
  }
  if (!logins.empty()) {
    std::cout << "登录RTT(ms): p50=" << Percentile(logins, 0.50)
              << " p90=" << Percentile(logins, 0.90)
              << " p99=" << Percentile(logins, 0.99)
              << " max=" << Percentile(logins, 1.0)
              << " (成功 " << logins.size() << "/" << conns << ")\n";
  }

  // Concurrency-capacity contract: the count of connections genuinely online
  // at the same time (those that passed the barrier), plus the connect rate.
  int established = 0;
  int barrier_timeout = 0;
  for (const auto& r : results) {
    if (r.login_ms >= 0) {
      ++established;
    }
    if (!r.barrier_released) {
      ++barrier_timeout;
    }
  }
  std::cout << "并发在线连接: " << established << "/" << conns
            << " (栅栏超时/静默退出 " << barrier_timeout << ")\n";
  if (use_barrier) {
    std::cout << "同刻在线峰值(栅栏在册): " << barrier.peak_arrived() << "/"
              << conns << "\n";
  }
  if (established > 1 && ramp_ms > 0) {
    std::cout << "建连速率: " << (1000.0 * established / ramp_ms)
              << " conn/s (铺开窗口 " << ramp_ms << "ms)\n";
  }

  // Per-round percentiles: distinguish "latency concentrated in one round
  // (position effect)" from "a uniform shift (server pressure)".
  std::vector<std::vector<int64_t>> per_round(rounds);
  for (const auto& r : results) {
    for (size_t i = 0; i < r.rtts_ms.size() && i < per_round.size(); ++i) {
      per_round[i].push_back(r.rtts_ms[i]);
    }
  }
  for (int r = 0; r < rounds; ++r) {
    if (per_round[r].empty()) {
      continue;
    }
    std::cout << "  round r" << r << " RTT(ms): n=" << per_round[r].size()
              << " p50=" << Percentile(per_round[r], 0.50)
              << " p99=" << Percentile(per_round[r], 0.99)
              << " max=" << Percentile(per_round[r], 1.0) << "\n";
  }

  // Slowest 5 connections: slow at connect or slow at send — the round number
  // gives the discriminator outright.
  std::vector<std::pair<int64_t, int>> by_worst;
  for (int i = 0; i < conns; ++i) {
    if (results[i].worst_rtt_ms >= 0) {
      by_worst.emplace_back(results[i].worst_rtt_ms, i);
    }
  }
  std::sort(by_worst.rbegin(), by_worst.rend());
  std::cout << "最慢连接(按最大发送 RTT):\n";
  for (size_t i = 0; i < by_worst.size() && i < 5; ++i) {
    const auto& r = results[by_worst[i].second];
    std::cout << "  conn#" << by_worst[i].second
              << " 登录=" << r.login_ms << "ms 最慢轮次=r" << r.worst_round
              << " RTT=" << by_worst[i].first << "ms\n";
  }

  return total_failures == 0 ? 0 : 1;
}
