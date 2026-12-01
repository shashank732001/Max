// maxapp: the screen_share tool against a fake Triton control pipe (CreateNamedPipeW with a test pipe name).
#include <doctest/doctest.h>

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "app/gate_authorizer.hpp"
#include "app/screen_share.hpp"
#include "brain/speech.hpp"
#include "gate/assess.hpp"

using namespace max::app;
using nlohmann::json;

namespace {

// One pipe instance; each connection: read a line, answer with the next scripted reply (or, with a handler, with handler(line)).  A client
// connected first and held (`hold`) keeps the instance busy so the real client has to retry.
struct FakePipe {
  std::wstring name = L"\\\\.\\pipe\\MaxTestScreenShare-" + std::to_wstring(GetCurrentProcessId());
  std::deque<std::string> replies;
  std::function<std::string(const std::string&)> handler;
  std::vector<std::string> got;
  std::atomic<bool> stop{false};
  std::thread th;
  HANDLE pipe = INVALID_HANDLE_VALUE;

  explicit FakePipe(std::deque<std::string> r) : replies(std::move(r)) { start(); }
  explicit FakePipe(std::function<std::string(const std::string&)> h) : handler(std::move(h)) { start(); }
  void start() {
    pipe = CreateNamedPipeW(name.c_str(), PIPE_ACCESS_DUPLEX, PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT, 1, 4096, 4096, 0, nullptr);
    th = std::thread([this] {
      while (!stop) {
        if (!ConnectNamedPipe(pipe, nullptr) && GetLastError() != ERROR_PIPE_CONNECTED) break;
        std::string line;
        char c;
        DWORD n = 0;
        while (ReadFile(pipe, &c, 1, &n, nullptr) && n == 1 && c != '\n') line += c;
        if (!stop && n == 1) {
          std::string out = handler ? handler(line) : replies.empty() ? "{\"ok\":true}" : replies.front();
          if (!handler && !replies.empty()) replies.pop_front();
          got.push_back(line);
          out += "\n";
          WriteFile(pipe, out.data(), static_cast<DWORD>(out.size()), &n, nullptr);
          FlushFileBuffers(pipe);
        }
        DisconnectNamedPipe(pipe);
      }
    });
  }
  ~FakePipe() {
    stop = true;
    HANDLE h = CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);  // wake the accept
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    th.join();
    CloseHandle(pipe);
  }
  int count(const std::string& line) const { return static_cast<int>(std::count(got.begin(), got.end(), line)); }
  int index(const std::string& line) const {
    auto it = std::find(got.begin(), got.end(), line);
    return it == got.end() ? -1 : static_cast<int>(it - got.begin());
  }
};

ScreenShareOpts fast(const FakePipe& p) {
  ScreenShareOpts o;
  o.pipe = p.name;
  o.busy_ms = 3000;
  o.read_ms = 2000;
  o.total_ms = 4000;
  o.find_ms = 1200;
  o.find_warm_ms = 1200;
  o.connect_ms = 1500;
  o.legacy_stable_ms = 400;
  o.poll_ms = 50;
  return o;
}

// A scripted app: `status` lists the TV when `tv` is set; a successful `share` flips it to sharing; `connected` is what status then says
// (nullopt = an old app without the field).
struct App {
  bool tv = true, shared = false;
  std::optional<bool> connected = true;
  std::string share_reply = "{\"ok\":true,\"mode\":\"sharing\"}";
  std::string handle(const std::string& line) {
    if (line.rfind("share", 0) == 0) {
      if (share_reply.find("\"ok\":true") != std::string::npos) shared = true;
      return share_reply;
    }
    if (line == "stop") {
      shared = false;
      return "{\"ok\":true,\"mode\":\"idle\"}";
    }
    if (line == "status") {
      json j = {{"ok", true}, {"mode", shared ? "sharing" : "idle"}, {"session", false}, {"paired_nearby", tv ? json::array({"TV"}) : json::array()}};
      if (connected) j["connected"] = shared && *connected;
      return j.dump();
    }
    return "{\"ok\":true}";
  }
};

}  // namespace

TEST_CASE("screen_share: the share is only reported once connected, and the right lines are sent") {
  auto app = std::make_shared<App>();
  FakePipe p([app](const std::string& l) { return app->handle(l); });
  auto r = run_screen_share(fast(p), "");
  CHECK_FALSE(r.is_error);
  CHECK(r.text == "Sharing your screen to the TV.");
  CHECK(p.got.front() == "status");
  CHECK(p.index("share mirror") == 1);
  CHECK(p.got.back() == "status");
  auto e = run_screen_share(fast(p), "share_extend");  // already sharing and connected: idempotent
  CHECK(e.text == "Already sharing to the TV.");
  CHECK(p.count("share extend") == 0);
  CHECK(p.count("share mirror") == 1);
}

TEST_CASE("screen_share: cold start waits for the TV to appear before sending share") {
  auto app = std::make_shared<App>();
  app->tv = false;
  auto polls = std::make_shared<int>(0);
  FakePipe p([app, polls](const std::string& l) {
    if (l == "status" && ++*polls >= 4) app->tv = true;
    return app->handle(l);
  });
  auto r = run_screen_share(fast(p), "share_mirror");
  CHECK_FALSE(r.is_error);
  CHECK(r.text == "Sharing your screen to the TV.");
  CHECK(p.index("share mirror") >= 4);  // after three empty status replies
}

TEST_CASE("screen_share: a TV that never appears is a clear failure and share is never sent") {
  auto app = std::make_shared<App>();
  app->tv = false;
  FakePipe p([app](const std::string& l) { return app->handle(l); });
  auto r = run_screen_share(fast(p), "share_mirror");
  CHECK(r.is_error);
  CHECK(r.text.find("Show here") != std::string::npos);
  CHECK(p.count("share mirror") == 0);
}

TEST_CASE("screen_share: no_screen is retried exactly once") {
  auto app = std::make_shared<App>();
  app->share_reply = "{\"ok\":false,\"error\":\"no_screen\",\"mode\":\"idle\"}";
  FakePipe p([app](const std::string& l) { return app->handle(l); });
  auto r = run_screen_share(fast(p), "share_extend");
  CHECK(r.is_error);
  CHECK(r.text == "I can't see the TV. It needs to be in Show here.");
  CHECK(p.count("share extend") == 2);
}

TEST_CASE("screen_share: an app without the connected field gets the weaker wording") {
  auto app = std::make_shared<App>();
  app->connected.reset();
  FakePipe p([app](const std::string& l) { return app->handle(l); });
  auto r = run_screen_share(fast(p), "share_mirror");
  CHECK_FALSE(r.is_error);
  CHECK(r.text == "Sent your screen to the TV.");
}

TEST_CASE("screen_share: connected:false for good cancels with stop, within the budget") {
  auto app = std::make_shared<App>();
  app->connected = false;
  FakePipe p([app](const std::string& l) { return app->handle(l); });
  auto o = fast(p);
  o.total_ms = 800;
  o.connect_ms = 5000;
  const auto t0 = std::chrono::steady_clock::now();
  auto r = run_screen_share(o, "share_mirror");
  const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
  CHECK(r.is_error);
  CHECK(r.text.find("didn't answer in time") != std::string::npos);
  CHECK(p.got.back() == "stop");
  CHECK(ms < o.total_ms + 500);
}

TEST_CASE("screen_share: falling back to idle after share is reported") {
  auto app = std::make_shared<App>();
  FakePipe p([app](const std::string& l) {
    auto r = app->handle(l);
    if (l.rfind("share", 0) == 0) app->shared = false;  // the TV did not take it
    return r;
  });
  auto r = run_screen_share(fast(p), "share_mirror");
  CHECK(r.is_error);
  CHECK(r.text == "The TV didn't take the screen.");
}

TEST_CASE("screen_share: sound idle is a flag for next time; while sharing the share is restarted; hide while sharing sends nothing") {
  {
    auto app = std::make_shared<App>();
    FakePipe p([app](const std::string& l) { return app->handle(l); });
    auto r = run_screen_share(fast(p), "sound_off");
    CHECK_FALSE(r.is_error);
    CHECK(r.text == "Okay, I'll share without sound next time.");
    CHECK(p.got.back() == "sound off");
    CHECK(p.count("share mirror") == 0);
  }
  {
    auto app = std::make_shared<App>();
    app->shared = true;
    FakePipe p([app](const std::string& l) { return app->handle(l); });
    auto r = run_screen_share(fast(p), "sound_off");
    CHECK_FALSE(r.is_error);
    CHECK(r.text == "Sound's off; I restarted the share.");
    CHECK(p.index("stop") < p.index("sound off"));
    CHECK(p.index("sound off") < p.index("share mirror"));
    CHECK(p.index("share mirror") > 0);
  }
  {
    auto app = std::make_shared<App>();
    app->shared = true;
    FakePipe p([app](const std::string& l) { return app->handle(l); });
    auto r = run_screen_share(fast(p), "hide");
    CHECK(r.is_error);
    CHECK(r.text.find("stop sharing") != std::string::npos);
    CHECK(p.got == std::vector<std::string>{"status"});
  }
}

TEST_CASE("screen_share: the error map") {
  const std::pair<const char*, const char*> t[] = {{"closing", "Screen Share is closing, try again in a moment."},
                                                   {"bad_command", "Screen Share didn't understand that. It may need updating."},
                                                   {"sharing_here", "This PC is already sharing."},
                                                   {"weird", "Screen share couldn't do that."}};
  for (const auto& [code, text] : t) {
    CAPTURE(code);
    FakePipe p([code = std::string(code)](const std::string&) { return "{\"ok\":false,\"error\":\"" + code + "\"}"; });
    auto r = run_screen_share(fast(p), "stop");
    CHECK(r.is_error);
    CHECK(r.text == text);
  }
  FakePipe odd([](const std::string&) { return std::string("not json at all"); });
  auto r = run_screen_share(fast(odd), "status");
  CHECK(r.is_error);
  CHECK(r.text == "Screen Share gave an odd answer.");
}

TEST_CASE("screen_share: a busy pipe is retried") {
  FakePipe p({"{\"ok\":true,\"mode\":\"sharing\"}"});
  HANDLE hold = CreateFileW(p.name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);  // takes the only instance
  REQUIRE(hold != INVALID_HANDLE_VALUE);
  std::thread release([hold] {
    Sleep(400);
    CloseHandle(hold);
  });
  auto o = fast(p);
  auto r = run_screen_share(o, "status");
  release.join();
  CHECK_FALSE(r.is_error);
  CHECK(r.text == "Sharing your screen to the TV.");
}

TEST_CASE("screen_share: a pipe that stays busy ends in a sentence") {
  FakePipe p(std::deque<std::string>{});
  HANDLE hold = CreateFileW(p.name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
  REQUIRE(hold != INVALID_HANDLE_VALUE);
  auto o = fast(p);
  o.busy_ms = 300;
  auto r = run_screen_share(o, "status");
  CHECK(r.is_error);
  CHECK(r.text == "Screen share didn't answer.");
  CloseHandle(hold);
}

TEST_CASE("screen_share: no pipe and no exe is a clear failure") {
  ScreenShareOpts o;
  o.pipe = L"\\\\.\\pipe\\MaxTestScreenShare-missing-" + std::to_wstring(GetCurrentProcessId());
  o.exe = L"C:\\no\\such\\TritonScreenShare.exe";
  CHECK_FALSE(screen_share_pipe_exists(o));
  auto r = run_screen_share(o, "status");
  CHECK(r.is_error);
  CHECK(r.text.find("isn't running") != std::string::npos);
  CHECK(run_screen_share(o, "bogus").is_error);
}

TEST_CASE("screen_share: the gate allows it without asking; the library default is unchanged") {
  for (const char* profile : {"relaxed", "strict"}) {
    max::Json cfg = max::config_defaults();
    cfg["gate"]["profile"] = profile;
    auto ctx = make_policy_context(cfg, "C:\\max", "C:\\work");
    max::gate::Json facts = {{"real", max::gate::Json::object()}, {"exists", max::gate::Json::object()}};
    CHECK(max::gate::assess("mcp__max__screen_share", {{"action", "share_mirror"}}, ctx, &facts).decision == max::gate::Decision::Allow);
  }
  max::gate::PolicyContext lib;
  lib.profile = "strict";
  lib.home = "C:\\Users\\x";
  lib.max_root = "C:\\max";
  lib.cwd = "C:\\work";
  max::gate::Json facts = {{"real", max::gate::Json::object()}, {"exists", max::gate::Json::object()}};
  CHECK(max::gate::assess("mcp__max__screen_share", {{"action", "stop"}}, lib, &facts).decision == max::gate::Decision::Confirm);
}

TEST_CASE("screen_share: the result sentence survives condense_reply") {
  max::brain::ReplyContext ctx;
  ctx.used_tools = true;
  auto out = max::brain::condense_reply({"Sharing your screen to the TV."}, ctx);
  REQUIRE(out.size() == 1);
  CHECK(out[0] == "Sharing your screen to the TV.");
  auto bad = max::brain::condense_reply({"I can't see the TV. It needs to be in Show here."}, ctx);
  REQUIRE(bad.size() == 1);
  CHECK(bad[0] == "I can't see the TV. It needs to be in Show here.");
}
