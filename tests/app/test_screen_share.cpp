// maxapp: the screen_share tool against a fake Triton control pipe (CreateNamedPipeW with a test pipe name).
#include <doctest/doctest.h>

#include <windows.h>

#include <atomic>
#include <chrono>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "app/gate_authorizer.hpp"
#include "app/screen_share.hpp"
#include "brain/speech.hpp"
#include "gate/assess.hpp"

using namespace max::app;

namespace {

// One pipe instance; each connection: read a line, answer with the next scripted reply.  A client connected first and held (`hold`)
// keeps the instance busy so the real client has to retry.
struct FakePipe {
  std::wstring name = L"\\\\.\\pipe\\MaxTestScreenShare-" + std::to_wstring(GetCurrentProcessId());
  std::deque<std::string> replies;
  std::vector<std::string> got;
  std::atomic<bool> stop{false};
  std::thread th;
  HANDLE pipe = INVALID_HANDLE_VALUE;

  explicit FakePipe(std::deque<std::string> r) : replies(std::move(r)) {
    pipe = CreateNamedPipeW(name.c_str(), PIPE_ACCESS_DUPLEX, PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT, 1, 4096, 4096, 0, nullptr);
    th = std::thread([this] {
      while (!stop) {
        if (!ConnectNamedPipe(pipe, nullptr) && GetLastError() != ERROR_PIPE_CONNECTED) break;
        std::string line;
        char c;
        DWORD n = 0;
        while (ReadFile(pipe, &c, 1, &n, nullptr) && n == 1 && c != '\n') line += c;
        if (!stop && n == 1) {
          std::string out = replies.empty() ? "{\"ok\":true}" : replies.front();
          if (!replies.empty()) replies.pop_front();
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
};

ScreenShareOpts fast(const FakePipe& p) {
  ScreenShareOpts o;
  o.pipe = p.name;
  o.busy_ms = 3000;
  o.read_ms = 2000;
  o.share_wait_ms = 600;
  o.poll_ms = 100;
  return o;
}

}  // namespace

TEST_CASE("screen_share: ok reply gives the short sentence and sends the right line") {
  FakePipe p({"{\"ok\":true,\"mode\":\"sharing\",\"session\":false}", "{\"ok\":true,\"mode\":\"sharing\",\"session\":true}"});
  auto r = run_screen_share(fast(p), "");
  CHECK_FALSE(r.is_error);
  CHECK(r.text == "Sharing your screen to the TV.");
  REQUIRE(p.got.size() >= 1);
  CHECK(p.got[0] == "share mirror");
  auto s = run_screen_share(fast(p), "sound_off");
  CHECK(s.text == "Sound off.");
  CHECK(p.got.back() == "sound off");
}

TEST_CASE("screen_share: an error reply becomes a friendly sentence") {
  FakePipe p({"{\"ok\":false,\"error\":\"no_screen\",\"mode\":\"idle\"}", "{\"ok\":false,\"error\":\"weird\"}"});
  auto r = run_screen_share(fast(p), "share_extend");
  CHECK(r.is_error);
  CHECK(r.text == "I can't find the TV. Open Show here on it first.");
  CHECK(p.got[0] == "share extend");
  CHECK(run_screen_share(fast(p), "stop").text == "Screen share couldn't do that.");
}

TEST_CASE("screen_share: a share that falls back to idle is reported") {
  FakePipe p({"{\"ok\":true,\"mode\":\"sharing\"}", "{\"ok\":true,\"mode\":\"idle\",\"session\":false}"});
  auto r = run_screen_share(fast(p), "share_mirror");
  CHECK(r.is_error);
  CHECK(r.text == "The TV didn't take the screen.");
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
  FakePipe p({});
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
}
