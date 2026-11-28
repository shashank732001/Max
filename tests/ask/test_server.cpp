// The loopback listener with a fake AskService on an ephemeral port, and the hardening of the real ask brain config.
#include <doctest/doctest.h>

#include <winsock2.h>
#include <ws2tcpip.h>

#include <atomic>
#include <chrono>
#include <thread>

#include <nlohmann/json.hpp>

#include "ask/brain_service.hpp"
#include "ask/http.hpp"
#include "ask/server.hpp"
#include "brain/authorizer.hpp"

using namespace max::ask;
using nlohmann::json;

namespace {

struct WsaInit {
  WsaInit() {
    WSADATA d;
    WSAStartup(MAKEWORD(2, 2), &d);
  }
  ~WsaInit() { WSACleanup(); }
} g_wsa;

struct FakeService : AskService {
  std::atomic<int> calls{0};
  std::atomic<bool> hold{false};
  std::atomic<bool> entered{false};
  AskResult::Status status = AskResult::Status::Ok;
  std::string last;
  AskResult ask(const std::string& q) override {
    ++calls;
    last = q;
    entered = true;
    while (hold) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    AskResult r;
    r.status = status;
    r.answer = "You asked: " + q;
    return r;
  }
};

struct Reply {
  int status = 0;
  json body;
  std::string raw;
};

SOCKET connect_to(uint16_t port) {
  SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_port = htons(port);
  inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
  DWORD tmo = 20000;
  setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tmo), sizeof tmo);
  if (connect(s, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) {
    closesocket(s);
    return INVALID_SOCKET;
  }
  return s;
}

// One request on a fresh connection; `raw` is sent as is.  status 0 = no reply.
Reply send_raw(uint16_t port, const std::string& raw) {
  Reply out;
  SOCKET s = connect_to(port);
  if (s == INVALID_SOCKET) return out;
  size_t off = 0;
  while (off < raw.size()) {
    int n = send(s, raw.data() + off, static_cast<int>(raw.size() - off), 0);
    if (n <= 0) break;
    off += static_cast<size_t>(n);
  }
  char buf[4096];
  for (;;) {
    int n = recv(s, buf, sizeof buf, 0);
    if (n <= 0) break;
    out.raw.append(buf, static_cast<size_t>(n));
  }
  closesocket(s);
  if (out.raw.rfind("HTTP/1.1 ", 0) == 0) out.status = std::stoi(out.raw.substr(9, 3));
  size_t p = out.raw.find("\r\n\r\n");
  if (p != std::string::npos) out.body = json::parse(out.raw.substr(p + 4), nullptr, false);
  return out;
}

const std::string kToken = generate_token();

std::string post(const std::string& body, const std::string& token = kToken, const std::string& path = "/ask",
                 const std::string& method = "POST") {
  std::string r = method + " " + path + " HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: application/json\r\n";
  if (!token.empty()) r += "Authorization: Bearer " + token + "\r\n";
  r += "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
  return r;
}

struct Fixture {
  std::shared_ptr<FakeService> svc = std::make_shared<FakeService>();
  AskServer server;
  Fixture() : server(svc, kToken, AskServerOptions{0, 4, 2.0, 5.0}) {
    std::string err;
    REQUIRE_MESSAGE(server.start(err), err);
  }
};

}  // namespace

TEST_CASE("ask server: success") {
  Fixture f;
  Reply r = send_raw(f.server.port(), post(R"({"text":"why is the sky blue?"})"));
  CHECK(r.status == 200);
  CHECK(r.body["answer"] == "You asked: why is the sky blue?");
  CHECK(f.svc->last == "why is the sky blue?");
}

TEST_CASE("ask server: unicode round trip") {
  Fixture f;
  Reply r = send_raw(f.server.port(), post(json{{"text", "caf\xC3\xA9 \xE4\xB8\xAD"}}.dump()));
  CHECK(r.status == 200);
  CHECK(r.body["answer"] == "You asked: caf\xC3\xA9 \xE4\xB8\xAD");
}

TEST_CASE("ask server: 401 without or with a wrong token, brain never called") {
  Fixture f;
  CHECK(send_raw(f.server.port(), post(R"({"text":"hi there"})", "")).status == 401);
  CHECK(send_raw(f.server.port(), post(R"({"text":"hi there"})", generate_token())).status == 401);
  CHECK(f.svc->calls == 0);
  Reply r = send_raw(f.server.port(), post(R"({"text":"hi there"})", ""));
  CHECK(r.body.contains("error"));
}

TEST_CASE("ask server: 400 for bad JSON, empty, missing text, too long, oversized body") {
  Fixture f;
  CHECK(send_raw(f.server.port(), post("not json")).status == 400);
  CHECK(send_raw(f.server.port(), post(R"({"text":"   "})")).status == 400);
  CHECK(send_raw(f.server.port(), post(R"({"q":"x"})")).status == 400);
  CHECK(send_raw(f.server.port(), post(json{{"text", std::string(2001, 'x')}}.dump())).status == 400);
  Reply big = send_raw(f.server.port(), post(json{{"text", std::string(20000, 'x')}}.dump()));
  CHECK(big.status == 400);
  CHECK(big.body.contains("error"));
  CHECK(send_raw(f.server.port(), "garbage\r\n\r\n").status == 400);
  CHECK(send_raw(f.server.port(), "POST /ask HTTP/1.1\r\nAuthorization: Bearer " + kToken + "\r\n\r\n").status == 400);  // no length
  CHECK(f.svc->calls == 0);
}

TEST_CASE("ask server: 404 for other paths, 405 for other methods") {
  Fixture f;
  CHECK(send_raw(f.server.port(), post("{}", kToken, "/")).status == 404);
  CHECK(send_raw(f.server.port(), post("{}", kToken, "/ask/x")).status == 404);
  CHECK(send_raw(f.server.port(), post("", kToken, "/ask", "GET")).status == 405);
  CHECK(send_raw(f.server.port(), post("", kToken, "/ask", "DELETE")).status == 405);
  CHECK(f.svc->calls == 0);
}

TEST_CASE("ask server: 429 while a question is in progress, then free again") {
  Fixture f;
  f.svc->hold = true;
  Reply first;
  std::thread t([&] { first = send_raw(f.server.port(), post(R"({"text":"first question"})")); });
  for (int i = 0; i < 500 && !f.svc->entered; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
  REQUIRE(f.svc->entered);
  CHECK(send_raw(f.server.port(), post(R"({"text":"second question"})")).status == 429);
  f.svc->hold = false;
  t.join();
  CHECK(first.status == 200);
  CHECK(send_raw(f.server.port(), post(R"({"text":"third question"})")).status == 200);
}

TEST_CASE("ask server: service statuses map to 503 / 504 / 429") {
  Fixture f;
  f.svc->status = AskResult::Status::NotReady;
  CHECK(send_raw(f.server.port(), post(R"({"text":"hello there"})")).status == 503);
  f.svc->status = AskResult::Status::Timeout;
  CHECK(send_raw(f.server.port(), post(R"({"text":"hello there"})")).status == 504);
  f.svc->status = AskResult::Status::Busy;
  CHECK(send_raw(f.server.port(), post(R"({"text":"hello there"})")).status == 429);
}

TEST_CASE("ask server: a stalled client is dropped without a reply and does not block others") {
  Fixture f;
  SOCKET s = connect_to(f.server.port());
  REQUIRE(s != INVALID_SOCKET);
  send(s, "POST /ask HTT", 13, 0);
  CHECK(send_raw(f.server.port(), post(R"({"text":"still works"})")).status == 200);
  char c;
  DWORD tmo = 8000;
  setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tmo), sizeof tmo);
  CHECK(recv(s, &c, 1, 0) <= 0);  // the server gave up after its read timeout (2 s) and closed
  closesocket(s);
}

TEST_CASE("ask server: loopback only, port in use is reported") {
  Fixture f;
  CHECK(send_raw(f.server.port(), post(R"({"text":"hello there"})")).status == 200);
  auto svc2 = std::make_shared<FakeService>();
  AskServer other(svc2, kToken, AskServerOptions{f.server.port()});
  std::string err;
  CHECK(!other.start(err));  // reported, not thrown
  CHECK(!err.empty());
}

TEST_CASE("ask server: stop is idempotent and frees the port") {
  auto svc = std::make_shared<FakeService>();
  AskServer s(svc, kToken, AskServerOptions{0});
  std::string err;
  REQUIRE(s.start(err));
  const uint16_t port = s.port();
  s.stop();
  s.stop();
  CHECK(send_raw(port, post(R"({"text":"hello there"})")).status == 0);
}

TEST_CASE("ask brain: no tools of any kind, every tool request denied") {
  max::brain::BrainConfig base;  // the app's default [brain] config: tools on, Task/Agent disallowed
  REQUIRE(!base.tools.empty());
  const auto c = make_ask_brain_config(base, 45);
  CHECK(c.tools.empty());
  CHECK(c.require_subscription);
  CHECK(c.system_prompt_override == kAskSystemPrompt);
  CHECK(c.turn_timeout_s == 45);
  for (const char* t : {"Bash", "PowerShell", "Read", "Write", "Edit", "MultiEdit", "NotebookEdit", "Glob", "Grep", "WebSearch", "WebFetch",
                        "TodoWrite", "Task", "Agent", "mcp__max"})
    CHECK_MESSAGE(c.disallowed_tools.find(t) != std::string::npos, t);
  // the argument list the CLI is started with: empty --tools, the disallow list, the stdio permission prompt
  max::brain::Brain b(c, std::make_shared<max::brain::DenyAll>(), std::make_shared<max::brain::SimpleToolRegistry>());
  const auto args = b.build_args(std::nullopt);
  auto at = [&](const std::string& flag) -> std::string {
    for (size_t i = 0; i + 1 < args.size(); ++i)
      if (args[i] == flag) return args[i + 1];
    return "<missing>";
  };
  CHECK(at("--tools") == "");
  CHECK(std::find(args.begin(), args.end(), "--no-session-persistence") != args.end());  // no plain-text CLI transcript
  CHECK(at("--disallowedTools") == ask_disallowed_tools());
  CHECK(at("--permission-prompt-tool") == "stdio");
  CHECK(at("--permission-mode") == "default");
  CHECK(at("--system-prompt") == kAskSystemPrompt);
  // the authorizer behind both the PreToolUse hook and can_use_tool refuses everything
  max::brain::DenyAll deny;
  for (const char* t : {"Bash", "Read", "WebFetch", "mcp__max__remember", "mcp__max__desktop_click", "anything"})
    CHECK(!deny.authorize(t, nlohmann::ordered_json::object()).allow);
}
