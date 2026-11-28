// Chirp integration example: the full integration path end to end (not the
// minimal smoke path, which is sdk_example.cc).
//
// This example covers the six things an integrator really has to handle:
//   1. State-machine listening (AddListener): full connect/login/reconnect/KICK lifecycle
//   2. AuthProvider: token supplied by the game login system + one renewal on AUTH_FAILED
//   3. Typed sends + full business-code handling (ec == OK does not mean business success)
//   4. Server-side defense in action: world pacing (RATE_LIMITED) / oversized content (CONTENT_TOO_LONG)
//   5. History and read state: FetchHistory (server-authoritative) + MarkChannelRead
//   6. Local persistence: MemoryMessageStore + LoadHistory (readable offline)
//
// Run against a default-configured game_chat (basic profile):
//   ./integration_example --host 127.0.0.1 --port 7000 --user user_1
//
// Callback-thread note: all callbacks fire on the SDK's internal io thread.
// This example bridges with atomics + main-thread polling (in an engine
// adapter, swapping in AsyncTask/Dispatcher is the same pattern).

#include "chirp/auth_provider.h"
#include "chirp/chat_event_listener.h"
#include "chirp/message_store.h"
#include "chirp/sdk_client.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <functional>
#include <iostream>
#include <memory>
#include <string>
#include <thread>

using chirp::sdk::ChatClient;
using chirp::sdk::ChatConfig;
using chirp::sdk::ConnectionState;

namespace {

// ---- Main-thread wait predicate: in an engine adapter, swap in a main-thread dispatch; semantics are the same ----
bool WaitUntil(const std::function<bool()>& done, int timeout_ms) {
  const auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::milliseconds(timeout_ms);
  while (std::chrono::steady_clock::now() < deadline) {
    if (done()) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(25));
  }
  return done();
}

const char* StateName(ConnectionState s) {
  switch (s) {
    case ConnectionState::Disconnected: return "Disconnected";
    case ConnectionState::Connecting: return "Connecting";
    case ConnectionState::Connected: return "Connected";
    case ConnectionState::LoggedIn: return "LoggedIn";
    case ConnectionState::WaitingReconnect: return "WaitingReconnect";
    case ConnectionState::Kicked: return "Kicked";
  }
  return "?";
}

const char* CodeName(int code) {
  switch (code) {
    case 0: return "OK";
    case 1: return "INTERNAL_ERROR";
    case 2: return "INVALID_PARAM";
    case 3: return "AUTH_FAILED";
    case 4: return "SESSION_EXPIRED";
    case 5: return "USER_NOT_FOUND";
    case 6: return "TARGET_OFFLINE";
    case 7: return "SERVER_UNAVAILABLE";
    case 8: return "RATE_LIMITED";
    case 9: return "VERSION_MISMATCH";
    case 10: return "WORD_FILTERED";
    case 11: return "CONTENT_TOO_LONG";
  }
  return "UNKNOWN";
}

// ---- Scenario 1/5: lifecycle listening. Override the callbacks you need; the rest fall through to the default empty implementations ----
class GameListener : public chirp::sdk::ChatEventListener {
 public:
  std::atomic<ConnectionState> last_state{ConnectionState::Disconnected};
  std::atomic<int> reconnect_attempts{0};
  std::atomic<bool> kicked{false};

  void OnConnectionStateChanged(int state) override {
    // io thread: only write atomics / post events here; never touch UI.
    last_state.store(static_cast<ConnectionState>(state));
    std::cout << "[状态] " << StateName(static_cast<ConnectionState>(state))
              << std::endl;
  }
  void OnReconnecting(int attempt, int delay_ms) override {
    reconnect_attempts.store(attempt);
    std::cout << "[重连] 第 " << attempt << " 次," << delay_ms << "ms 后重试"
              << std::endl;
  }
  void OnKicked(const std::string& reason) override {
    kicked.store(true);
    std::cout << "[顶号] reason=" << reason << "(终态,不要再自动重连)"
              << std::endl;
  }
};

// ---- Scenario 2: auth provider. The token comes from the game's own login system ----
class GameAuthProvider : public chirp::sdk::AuthProvider {
 public:
  explicit GameAuthProvider(std::string initial_token)
      : token_(std::move(initial_token)) {}

  std::string GetToken() override { return token_; }

  // On AUTH_FAILED the SDK offers one renewal chance: calling
  // renew(new_token) re-logs in automatically; not calling it leaves the
  // client in Disconnected (the game should return to its login screen).
  void OnTokenExpired(std::function<void(const std::string&)> renew) override {
    std::cout << "[认证] token 被拒,续期一次(真实游戏里这里刷新登录态)"
              << std::endl;
    // Demo: retry with the original token. Real case: renew(RefreshFromLoginServer());
    renew(token_);
  }

 private:
  std::string token_;
};

struct Args {
  std::string host = "127.0.0.1";
  int port = 7000;
  std::string user = "user_1";
  std::string peer = "user_2";
  int timeout_ms = 10000;
};

Args ParseArgs(int argc, char** argv) {
  Args a;
  for (int i = 1; i < argc; ++i) {
    std::string arg = argv[i];
    auto next = [&]() -> std::string {
      return (i + 1 < argc) ? argv[++i] : "";
    };
    if (arg == "--host") a.host = next();
    else if (arg == "--port") a.port = std::stoi(next());
    else if (arg == "--user") a.user = next();
    else if (arg == "--peer") a.peer = next();
    else if (arg == "--timeout-ms") a.timeout_ms = std::stoi(next());
    else if (arg == "--help" || arg == "-h") {
      std::cout
          << "用法: integration_example [--host H] [--port P] [--user U]\n"
             "                        [--peer R] [--timeout-ms N]\n"
             "默认: --host 127.0.0.1 --port 7000 --user user_1 --peer user_2\n"
             "对着 basic 形态的 chirp_game_chat 运行。\n";
      std::exit(0);
    }
  }
  return a;
}

} // namespace

int main(int argc, char** argv) {
  const Args args = ParseArgs(argc, argv);
  int failures = 0;
  auto check = [&](bool ok, const std::string& what) {
    std::cout << (ok ? "  [通过] " : "  [失败] ") << what << std::endl;
    if (!ok) ++failures;
  };

  ChatConfig config;
  config.gateway_host = args.host;
  config.gateway_port = static_cast<uint16_t>(args.port);
  // Heartbeat/reconnect/timeout all take the defaults (25s heartbeat, 2
  // unanswered beats declare death, 500ms→15s backoff, 10s request timeout) -
  // integrators usually never need to change them; read the pitfalls guide
  // before touching any of them.

  ChatClient client(config);

  auto listener = std::make_shared<GameListener>();
  client.AddListener(listener);

  // Local persistence: received messages are saved; during a network outage
  // LoadHistory remains readable (offline UI).
  client.SetMessageStore(std::make_unique<chirp::sdk::MemoryMessageStore>(500));

  auto auth = std::make_shared<GameAuthProvider>(args.user);
  client.SetAuthProvider(auth);

  // ---- Scenario 1: connect + login (Login("") obtains the token via AuthProvider) ----
  std::cout << "== 场景 1:连接与登录 ==" << std::endl;
  client.Connect();
  check(WaitUntil([&] { return client.GetState() == ConnectionState::Connected; },
                  args.timeout_ms),
        "连接建立 (Connected)");

  std::atomic<bool> login_done{false};
  std::error_code login_ec;
  client.Login("", [&](const std::error_code& ec, const std::string& uid) {
    login_ec = ec;
    std::cout << (ec ? std::string("[登录失败] ") + ec.message()
                     : "[登录成功] user_id=" + uid)
              << std::endl;
    login_done = true;
  });
  check(WaitUntil([&] { return login_done.load() && !login_ec; },
                  args.timeout_ms),
        "登录完成 (LoggedIn)");
  if (failures) {
    std::cerr << "无法建立连接/登录,后续场景跳过(先确认 chat 在 "
              << args.host << ":" << args.port << " 上)" << std::endl;
    client.Disconnect();
    return 1;
  }

  // ---- Scenario 3: typed send + full business-code handling ----
  std::cout << "== 场景 3:私聊发送 + 业务码处理 ==" << std::endl;
  {
    ChatClient::SendOptions opts;  // defaults to PRIVATE
    opts.receiver_id = args.peer;
    std::atomic<bool> sent{false};
    client.SendMessage(opts, "hello from integration_example",
                       [&](const std::error_code& ec,
                           const chirp::chat::SendMessageResponse& resp) {
                         // ec only covers the transport layer; the business outcome is always read from resp.code().
                         if (ec) {
                           std::cout << "  [传输错误] " << ec.message()
                                     << "(重连后由业务层补发)" << std::endl;
                         } else if (resp.code() != chirp::common::OK) {
                           std::cout << "  [业务拒绝] code=" << resp.code()
                                     << " (" << CodeName(resp.code()) << ")"
                                     << std::endl;
                         } else {
                           std::cout << "  [已受理] message_id="
                                     << resp.message_id() << std::endl;
                         }
                         sent = true;
                       });
    check(WaitUntil([&] { return sent.load(); }, args.timeout_ms),
          "发送往返完成");
  }

  // ---- Scenario 4: server-side defenses (world pacing / content length) ----
  std::cout << "== 场景 4:防线体验(RATE_LIMITED / CONTENT_TOO_LONG) =="
            << std::endl;
  {
    ChatClient::SendOptions world;
    world.channel_type = chirp::chat::WORLD;
    world.channel_id = "world";

    std::atomic<int> replies{0};
    std::atomic<int> second_code{-1};
    auto on_reply = [&](const chirp::chat::SendMessageResponse& resp) {
      if (replies.fetch_add(1) == 1) second_code = resp.code();
    };
    auto send_world = [&](const std::string& text) {
      client.SendMessage(world, text,
                         [&](const std::error_code& ec,
                             const chirp::chat::SendMessageResponse& resp) {
                           if (ec) {
                             std::cout << "  [传输错误] " << ec.message()
                                       << std::endl;
                           }
                           on_reply(resp);
                         });
    };
    // World channel minimum interval is 5s: two back-to-back sends, and the
    // second should return RATE_LIMITED.
    send_world("first world message");
    send_world("second world message (too fast)");
    check(WaitUntil([&] { return replies.load() >= 2; }, args.timeout_ms),
          "世界频道两连发完成往返");
    std::cout << "  第二条 code=" << second_code.load() << " ("
              << CodeName(second_code.load()) << ")"
              << "(basic 默认世界节奏 5s;非 RATE_LIMITED 说明部署改过阈值)"
              << std::endl;

    // Private-chat limit is 200 code points: 210 CJK characters must be
    // overlong and should return CONTENT_TOO_LONG.
    ChatClient::SendOptions priv;
    priv.receiver_id = args.peer;
    std::atomic<int> long_code{-1};
    std::atomic<bool> long_done{false};
    std::string overlong;
    for (int i = 0; i < 210; ++i) {
      overlong += "超";  // append char by char: the single-quoted CJK character is a multibyte literal and not portable
    }
    client.SendMessage(priv, overlong,
                       [&](const std::error_code& ec,
                           const chirp::chat::SendMessageResponse& resp) {
                         if (!ec) long_code = resp.code();
                         long_done = true;
                       });
    check(WaitUntil([&] { return long_done.load(); }, args.timeout_ms),
          "超长消息完成往返");
    std::cout << "  超长 code=" << long_code.load() << " ("
              << CodeName(long_code.load()) << ")"
              << "(私聊上限 200 码点,按字符数不是字节数)" << std::endl;
  }

  // ---- Scenario 5: history and read state ----
  std::cout << "== 场景 5:服务端历史 + 标已读 ==" << std::endl;
  {
    std::atomic<bool> hist_done{false};
    int hist_count = -1;
    client.FetchHistory(
        chirp::chat::PRIVATE, args.peer, 20, 0,
        [&](const std::error_code& ec,
            const chirp::chat::GetHistoryResponse& resp) {
          if (!ec && resp.code() == chirp::common::OK) {
            hist_count = resp.messages_size();
          }
          hist_done = true;
        });
    check(WaitUntil([&] { return hist_done.load(); }, args.timeout_ms),
          "FetchHistory 完成");
    std::cout << "  与 " << args.peer << " 的服务端历史 " << hist_count
              << " 条" << std::endl;

    std::atomic<bool> read_done{false};
    bool read_ok = false;
    client.MarkChannelRead(
        chirp::chat::PRIVATE, args.peer, "latest",
        [&](const std::error_code& ec,
            const chirp::chat::MarkReadResponse& resp) {
          read_ok = !ec && resp.code() == chirp::common::OK;
          read_done = true;
        });
    check(WaitUntil([&] { return read_done.load() && read_ok; },
                    args.timeout_ms),
          "MarkChannelRead 完成");
  }

  // ---- Scenario 6: local persistence (readable offline) ----
  std::cout << "== 场景 6:本地存档 LoadHistory ==" << std::endl;
  {
    auto local = client.LoadHistory(chirp::chat::PRIVATE, args.peer, 10);
    std::cout << "  本地存档 " << local.size() << " 条(断网也能读)"
              << std::endl;
    check(true, "LoadHistory 返回(条数取决于本会话收发)");
  }

  client.Disconnect();
  std::cout << (failures == 0 ? "全部场景通过"
                              : std::to_string(failures) + " 项失败")
            << std::endl;
  return failures == 0 ? 0 : 1;
}
