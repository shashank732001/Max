// The phone server on loopback: routing, auth, limits, pairing, long poll and a Schannel client (pinned leaf) round trip,
// all against a fake PhoneBridge.  Own test certificates (never the real Max ones), removed at exit.
#include <doctest/doctest.h>

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <thread>

#include <nlohmann/json.hpp>

#include "ask/http.hpp"
#include "ask/phone_assets.hpp"
#include "ask/phone_server.hpp"
#include "core/log.hpp"
#include "ask/tls.hpp"

using namespace max::ask;
using nlohmann::json;
namespace fs = std::filesystem;

PhoneCertOptions phone_test_cert_options(const std::wstring& tag);  // test_phone_cert.cpp

namespace {

struct WsaInit {
  WsaInit() {
    WSADATA d;
    WSAStartup(MAKEWORD(2, 2), &d);
  }
  ~WsaInit() { WSACleanup(); }
} g_wsa;

struct FakeBridge : PhoneBridge {
  std::mutex mu;
  std::string busy_why;  // non-empty: submit refuses with this
  std::vector<std::string> submitted, devices;
  std::string heard = "open notepad";
  size_t samples = 0;
  uint64_t version = 1;
  std::string state = "running";
  std::vector<std::pair<std::string, bool>> confirms;
  std::vector<std::string> cancels;
  bool have_question = true;
  std::optional<std::vector<uint8_t>> wav;
  std::optional<std::vector<uint8_t>> speech;  // what speak() returns ("On it.")
  int speaks = 0;
  std::optional<std::string> submit(const std::string& text, const std::string& device, std::string& why) override {
    std::lock_guard lk(mu);
    if (!busy_why.empty()) {
      why = busy_why;
      return std::nullopt;
    }
    submitted.push_back(text);
    devices.push_back(device);
    return std::string("t1");
  }
  PhoneTurnView poll(const std::string& id, uint64_t since, int wait_ms, uint64_t& v) override {
    PhoneTurnView t;
    if (id != "t1") {
      t.state = "unknown";
      v = 0;
      return t;
    }
    uint64_t cur;
    {
      std::lock_guard lk(mu);
      cur = version;
    }
    if (cur == since) std::this_thread::sleep_for(std::chrono::milliseconds(wait_ms));
    std::lock_guard lk(mu);
    v = version;
    t.id = id;
    t.state = state;
    t.heard = "h\xC3\xA9llo";  // UTF-8 passes through
    t.answer = "a";
    t.confirm_id = "c1";
    t.confirm_question = "Delete it?";
    t.has_audio = wav.has_value();
    return t;
  }
  bool confirm(const std::string& id, const std::string& cid, bool yes) override {
    std::lock_guard lk(mu);
    if (id != "t1" || cid != "c1" || !have_question) return false;
    confirms.emplace_back(cid, yes);
    return true;
  }
  void cancel(const std::string& id) override {
    std::lock_guard lk(mu);
    cancels.push_back(id);
  }
  std::optional<std::vector<uint8_t>> answer_audio(const std::string& id) override {
    std::lock_guard lk(mu);
    return id == "t1" ? wav : std::nullopt;
  }
  std::optional<std::vector<uint8_t>> speak(const std::string&) override {
    std::lock_guard lk(mu);
    ++speaks;
    return speech;
  }
  std::string transcribe(const std::vector<float>& s) override {
    std::lock_guard lk(mu);
    samples = s.size();
    return heard;
  }
};

struct TestCerts {
  PhoneCertOptions o = phone_test_cert_options(L"s");
  std::shared_ptr<PhoneCert> cert;
  TestCerts() {
    std::string err;
    cert = PhoneCert::load_or_create(o, err);
    REQUIRE_MESSAGE(cert, err);
  }
  ~TestCerts() {
    cert.reset();
    PhoneCert::destroy(o);
    std::error_code ec;
    fs::remove_all(o.dir, ec);
  }
};
TestCerts& certs() {
  static TestCerts t;
  return t;
}

struct Reply {
  int status = 0;  // 0 = no reply
  std::string raw, head, body;
  json j;
  std::string header(const std::string& name) const {
    const std::string key = "\r\n" + name + ": ";
    const size_t p = head.find(key);
    if (p == std::string::npos) return {};
    const size_t s = p + key.size();
    return head.substr(s, head.find("\r\n", s) - s);
  }
};

SOCKET tcp_connect(uint16_t port) {
  SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_port = htons(port);
  inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
  DWORD tmo = 8000;
  setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tmo), sizeof tmo);
  if (connect(s, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) {
    closesocket(s);
    return INVALID_SOCKET;
  }
  return s;
}

Reply tls_request(uint16_t port, const std::string& raw, const std::string& pin, int* protocol = nullptr) {
  Reply out;
  SOCKET s = tcp_connect(port);
  if (s == INVALID_SOCKET) return out;
  {
    TlsStream tls(static_cast<uintptr_t>(s));
    std::string err;
    if (tls.connect(pin, 10, err)) {
      if (protocol) *protocol = tls.protocol_version();
      tls.write(raw);
      char buf[8192];
      for (;;) {
        const int n = tls.read(buf, sizeof buf, 10);
        if (n <= 0) break;
        out.raw.append(buf, static_cast<size_t>(n));
      }
    } else {
      out.raw = "ERR " + err;
    }
    tls.shutdown();
  }
  closesocket(s);
  if (out.raw.rfind("HTTP/1.1 ", 0) == 0) out.status = std::stoi(out.raw.substr(9, 3));
  const size_t p = out.raw.find("\r\n\r\n");
  if (p != std::string::npos) {
    out.head = out.raw.substr(0, p + 2);
    out.body = out.raw.substr(p + 4);
    out.j = json::parse(out.body, nullptr, false);
  }
  return out;
}

std::string req(const std::string& method, const std::string& path, const std::string& body = {}, const std::string& token = {},
                const std::string& content_type = "application/json", bool with_length = true) {
  std::string r = method + " " + path + " HTTP/1.1\r\nHost: max\r\n";
  if (!token.empty()) r += "Authorization: Bearer " + token + "\r\n";
  if (method == "POST") {
    r += "Content-Type: " + content_type + "\r\n";
    if (with_length) r += "Content-Length: " + std::to_string(body.size()) + "\r\n";
  }
  return r + "\r\n" + body;
}

PhoneServerOptions loopback_options() {
  PhoneServerOptions o;
  o.port = 0;
  o.bind_ip = 0x7F000001;
  o.allow = {*parse_cidr("127.0.0.0/8")};
  o.loopback_ok = true;
  o.handshake_timeout_s = 1.5;
  o.idle_timeout_s = 1.5;
  o.request_timeout_s = 5.0;
  return o;
}

struct TmpDir {
  fs::path p;
  TmpDir() {
    static std::atomic<int> n{0};
    p = fs::temp_directory_path() / ("max_phone_srv_" + std::to_string(GetCurrentProcessId()) + "_" + std::to_string(n++));
    fs::create_directories(p);
  }
  ~TmpDir() {
    std::error_code ec;
    fs::remove_all(p, ec);
  }
};

struct Fixture {
  TmpDir dir;
  FakeBridge bridge;
  PhonePairing pairing{dir.p};
  std::string pin = certs().cert->leaf_sha256();
  std::unique_ptr<PhoneServer> server;
  std::string token;
  explicit Fixture(PhoneServerOptions o = loopback_options()) {
    server = std::make_unique<PhoneServer>(bridge, pairing, certs().cert, o);
    std::string err;
    REQUIRE_MESSAGE(server->start(err), err);
    const PairResult r = pairing.redeem(pairing.new_code(), "Test phone");
    REQUIRE(r.ok);
    token = r.token;
  }
  Reply call(const std::string& raw) { return tls_request(server->port(), raw, pin); }
  Reply get(const std::string& path, bool auth = true) { return call(req("GET", path, {}, auth ? token : "")); }
  Reply post(const std::string& path, const std::string& body, bool auth = true) { return call(req("POST", path, body, auth ? token : "")); }
};

double since(std::chrono::steady_clock::time_point t) { return std::chrono::duration<double>(std::chrono::steady_clock::now() - t).count(); }
}  // namespace

TEST_CASE("phone server: the web app is served with the security headers, no auth") {
  Fixture f;
  int proto = 0;
  Reply r = tls_request(f.server->port(), req("GET", "/"), f.pin, &proto);
  CHECK(proto >= 0x0303);
  REQUIRE(r.status == 200);
  CHECK(r.header("Content-Type") == "text/html; charset=utf-8");
  CHECK(r.header("Content-Security-Policy") ==
        "default-src 'self'; media-src 'self' blob:; img-src 'self' blob:; connect-src 'self'; object-src 'none'; base-uri 'none'; form-action 'self'; frame-ancestors 'none'");
  CHECK(r.header("X-Content-Type-Options") == "nosniff");
  CHECK(r.header("X-Frame-Options") == "DENY");
  CHECK(r.header("Referrer-Policy") == "no-referrer");
  CHECK(r.body == std::string(reinterpret_cast<const char*>(find_phone_asset("/")->data), find_phone_asset("/")->size));
  CHECK(f.get("/app.js", false).header("Content-Type") == "text/javascript; charset=utf-8");
  CHECK(f.get("/app.css", false).header("Content-Type") == "text/css; charset=utf-8");
  CHECK(f.get("/manifest.webmanifest", false).header("Content-Type") == "application/manifest+json");
  CHECK(f.get("/icon-180.png", false).header("Content-Type") == "image/png");
  CHECK(f.get("/icon-512.png", false).status == 200);
  CHECK(f.get("/?x=1", false).status == 200);  // a query string does not matter
  CHECK(f.get("/app.js", false).header("Cache-Control") == "no-cache");
}

TEST_CASE("phone server: /ca.cer is the CA certificate") {
  Fixture f;
  const Reply r = f.get("/ca.cer", false);
  REQUIRE(r.status == 200);
  CHECK(r.header("Content-Type") == "application/x-x509-ca-cert");
  const auto& der = certs().cert->ca_der();
  CHECK(r.body == std::string(der.begin(), der.end()));
}

TEST_CASE("phone server: 404, 405, 401 and the API headers") {
  Fixture f;
  CHECK(f.get("/nope", false).status == 404);
  CHECK(f.get("/api/nope").status == 404);
  CHECK(f.get("/api/turn/", true).status == 404);
  CHECK(f.get("/api/turn/a%2e%2e", true).status == 404);  // ids are [A-Za-z0-9_-] only
  CHECK(f.get("/app.js.map", false).status == 404);
  CHECK(f.get("/index.html", false).status == 404);
  Reply r = f.call(req("POST", "/", "{}"));
  CHECK(r.status == 405);
  CHECK(r.header("Allow") == "GET");
  CHECK(f.call(req("GET", "/api/say")).status == 405);
  CHECK(f.call(req("DELETE", "/api/status", {}, f.token)).status == 405);
  CHECK(f.call(req("GET", "/api/pair")).status == 405);
  // no token / wrong token / malformed token
  for (const char* path : {"/api/status", "/api/turn/t1", "/api/turn/t1/audio"}) {
    CHECK_MESSAGE(f.get(path, false).status == 401, path);
    CHECK_MESSAGE(f.call(req("GET", path, {}, std::string(64, 'a'))).status == 401, path);
  }
  for (const char* path : {"/api/say", "/api/listen", "/api/confirm", "/api/cancel"}) CHECK_MESSAGE(f.post(path, "{}", false).status == 401, path);
  r = f.get("/api/status");
  REQUIRE(r.status == 200);
  CHECK(r.header("Cache-Control") == "no-store");
  CHECK(r.header("Content-Type") == "application/json");
  CHECK(r.j["ready"] == true);
  CHECK(r.j["device"] == "Test phone");
  CHECK(r.j["voice"] == true);
  CHECK(f.get("/api/status", false).j.contains("error"));
  f.pairing.forget_all();  // a forgotten phone is locked out at once
  CHECK(f.get("/api/status").status == 401);
}

TEST_CASE("phone server: pairing over the wire, single use, rate limited") {
  Fixture f;
  const std::string code = f.pairing.new_code();
  const std::string wrong = code == "123456" ? "654321" : "123456";
  Reply r = f.post("/api/pair", json{{"code", wrong}, {"name", "x"}}.dump(), false);
  CHECK(r.status == 403);
  CHECK(r.j.contains("error"));
  r = f.post("/api/pair", json{{"code", code}, {"name", "My iPhone"}}.dump(), false);
  REQUIRE(r.status == 200);
  const std::string tok = r.j["token"];
  CHECK(is_valid_token(tok));
  CHECK(r.j["device_id"].get<std::string>().size() == 16);
  CHECK(r.header("Cache-Control") == "no-store");
  CHECK(f.call(req("GET", "/api/status", {}, tok)).j["device"] == "My iPhone");
  CHECK(f.post("/api/pair", json{{"code", code}, {"name", "again"}}.dump(), false).status == 403);  // used up
  CHECK(f.post("/api/pair", "not json", false).status == 400);
  // 5 pair attempts per minute per address: this was the 5th (wrong, right, again, bad json = 4) -> one more, then 429
  CHECK(f.post("/api/pair", "{}", false).status == 403);
  CHECK(f.post("/api/pair", "{}", false).status == 429);
}

TEST_CASE("phone server: a deeply nested JSON body is refused cheaply (no recursion on hostile input)") {
  Fixture f;
  const std::string deep = R"({"code":)" + std::string(3000, '[') + std::string(3000, ']') + "}";
  CHECK(deep.size() < 8192);
  CHECK(f.post("/api/pair", deep, false).status == 400);
  // the server still answers, and ordinary nesting is fine
  f.pairing.new_code();
  CHECK(f.post("/api/pair", json{{"code", "x"}, {"name", "y"}}.dump(), false).status == 403);
}

TEST_CASE("phone server: say") {
  Fixture f;
  Reply r = f.post("/api/say", json{{"text", "open notepad"}}.dump());
  REQUIRE(r.status == 202);
  CHECK(r.j["turn_id"] == "t1");
  REQUIRE(f.bridge.submitted.size() == 1);
  CHECK(f.bridge.submitted[0] == "open notepad");
  CHECK(f.bridge.devices[0] == "Test phone");
  // limits and malformed bodies
  CHECK(f.post("/api/say", json{{"text", ""}}.dump()).status == 400);
  CHECK(f.post("/api/say", "{}").status == 400);
  CHECK(f.post("/api/say", "[1]").status == 400);
  CHECK(f.post("/api/say", json{{"text", std::string(2001, 'a')}}.dump()).status == 400);
  CHECK(f.post("/api/say", json{{"text", std::string(2000, 'a')}}.dump()).status == 202);
  CHECK(f.post("/api/say", json{{"text", std::string(9000, 'a')}}.dump()).status == 413);  // > 8 KB body
  CHECK(f.call(req("POST", "/api/say", "{\"text\":\"x\"}", f.token, "application/json", false)).status == 400);  // no Content-Length
  CHECK(f.bridge.submitted.size() == 2);
  // a phone turn is already running -> 409; not ready -> 503
  f.bridge.busy_why = "A phone instruction is already running.";
  r = f.post("/api/say", json{{"text", "again"}}.dump());
  CHECK(r.status == 409);
  CHECK(r.j["error"] == "A phone instruction is already running.");
  f.bridge.busy_why = "The vault is locked.";
  CHECK(f.post("/api/say", json{{"text", "again"}}.dump()).status == 503);
}

TEST_CASE("phone server: not ready is 503 and shows in status") {
  bool ready = false;
  PhoneServerOptions o = loopback_options();
  o.ready = [&] { return ready; };
  Fixture f(o);
  CHECK(f.get("/api/status").j["ready"] == false);
  CHECK(f.post("/api/say", json{{"text", "hi"}}.dump()).status == 503);
  CHECK(f.bridge.submitted.empty());
  ready = true;
  CHECK(f.get("/api/status").j["ready"] == true);
  CHECK(f.post("/api/say", json{{"text", "hi"}}.dump()).status == 202);
}

TEST_CASE("phone server: listen (audio) transcribes then queues; limits") {
  Fixture f;
  std::string pcm(32000, '\0');  // 1 s of silence
  pcm[0] = '\x00';
  pcm[1] = '\x40';  // 0x4000 = 0.5
  auto listen = [&](const std::string& body, const std::string& ct = "audio/L16; rate=16000") {
    return f.call(req("POST", "/api/listen", body, f.token, ct));
  };
  Reply r = listen(pcm);
  REQUIRE(r.status == 202);
  CHECK(r.j["turn_id"] == "t1");
  CHECK(r.j["heard"] == "open notepad");
  CHECK(f.bridge.samples == 16000);
  CHECK(f.bridge.submitted.back() == "open notepad");
  CHECK(listen(pcm, "application/json").status == 415);
  CHECK(listen(pcm, "audio/L16; rate=44100").status == 415);
  CHECK(listen("abc").status == 400);  // odd
  CHECK(listen("").status == 400);
  f.bridge.heard = "  \n";
  r = listen(pcm);
  CHECK(r.status == 422);
  CHECK(f.bridge.submitted.size() == 1);  // nothing was queued
  // over 1 MB is refused from the header alone
  Reply big = f.call("POST /api/listen HTTP/1.1\r\nHost: max\r\nAuthorization: Bearer " + f.token +
                     "\r\nContent-Type: audio/L16; rate=16000\r\nContent-Length: 1048577\r\n\r\n");
  CHECK(big.status == 413);
  // exactly 1 MB is accepted
  f.bridge.heard = "ok";
  CHECK(listen(std::string(1024 * 1024, '\0')).status == 202);
  f.bridge.busy_why = "A phone instruction is already running.";
  CHECK(listen(pcm).status == 409);
}

TEST_CASE("phone server: turn view, long poll, 404 for unknown turns") {
  Fixture f;
  Reply r = f.get("/api/turn/t1?since=0&wait=0");
  REQUIRE(r.status == 200);
  CHECK(r.j["id"] == "t1");
  CHECK(r.j["state"] == "running");
  CHECK(r.j["heard"] == "h\xC3\xA9llo");
  CHECK(r.j["answer"] == "a");
  CHECK(r.j["confirm_id"] == "c1");
  CHECK(r.j["confirm_question"] == "Delete it?");
  CHECK(r.j["has_audio"] == false);
  CHECK(r.j["version"] == 1);
  CHECK(r.header("Cache-Control") == "no-store");
  CHECK(f.get("/api/turn/zz").status == 404);
  CHECK(f.get("/api/turn/t1?since=abc").status == 400);
  CHECK(f.get("/api/turn/t1?wait=-5").status == 400);
  // nothing newer than version 1: the poll holds for about `wait`
  auto t0 = std::chrono::steady_clock::now();
  r = f.get("/api/turn/t1?since=1&wait=700");
  CHECK(r.status == 200);
  CHECK(since(t0) >= 0.6);
  CHECK(since(t0) < 3.0);
  CHECK(r.j["version"] == 1);
  // a change ends it early
  std::thread bump([&] {
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    std::lock_guard lk(f.bridge.mu);
    f.bridge.version = 2;
    f.bridge.state = "done";
  });
  bump.join();  // fake poll only checks at entry: version 2 > since 1 returns at once
  t0 = std::chrono::steady_clock::now();
  r = f.get("/api/turn/t1?since=1&wait=20000");
  CHECK(since(t0) < 2.0);
  CHECK(r.j["state"] == "done");
  CHECK(r.j["version"] == 2);
}

TEST_CASE("phone server: wait is capped, and stop() ends a long poll") {
  PhoneServerOptions o = loopback_options();
  o.max_wait_ms = 400;
  Fixture f(o);
  auto t0 = std::chrono::steady_clock::now();
  const Reply r = f.get("/api/turn/t1?since=1&wait=25000");
  CHECK(r.status == 200);
  CHECK(since(t0) < 3.0);

  Fixture g;
  std::thread poller([&] { g.get("/api/turn/t1?since=1&wait=25000"); });
  std::this_thread::sleep_for(std::chrono::milliseconds(400));
  t0 = std::chrono::steady_clock::now();
  g.server->stop();
  CHECK(since(t0) < 5.0);
  poller.join();
}

TEST_CASE("phone server: confirm, cancel, audio") {
  Fixture f;
  Reply r = f.post("/api/confirm", json{{"turn_id", "t1"}, {"confirm_id", "c1"}, {"yes", true}}.dump());
  CHECK(r.status == 200);
  REQUIRE(f.bridge.confirms.size() == 1);
  CHECK(f.bridge.confirms[0] == std::make_pair(std::string("c1"), true));
  CHECK(f.post("/api/confirm", json{{"turn_id", "t1"}, {"confirm_id", "zzz"}, {"yes", false}}.dump()).status == 404);
  CHECK(f.post("/api/confirm", json{{"turn_id", "t1"}, {"confirm_id", "c1"}, {"yes", "yes"}}.dump()).status == 400);  // must be a boolean
  CHECK(f.post("/api/confirm", json{{"turn_id", "t1"}, {"yes", true}}.dump()).status == 400);
  CHECK(f.post("/api/confirm", "garbage").status == 400);
  CHECK(f.bridge.confirms.size() == 1);

  CHECK(f.post("/api/cancel", json{{"turn_id", "t1"}}.dump()).status == 200);
  REQUIRE(f.bridge.cancels.size() == 1);
  CHECK(f.bridge.cancels[0] == "t1");
  CHECK(f.post("/api/cancel", "{}").status == 400);

  CHECK(f.get("/api/turn/t1/audio").status == 404);
  f.bridge.wav = std::vector<uint8_t>{'R', 'I', 'F', 'F', 0, 0, 0, 0, 0xFF, 0x00, 0x80};
  r = f.get("/api/turn/t1/audio");
  REQUIRE(r.status == 200);
  CHECK(r.header("Content-Type") == "audio/wav");
  CHECK(r.header("Cache-Control") == "no-store");
  CHECK(r.body == std::string("RIFF\0\0\0\0\xFF\x00\x80", 11));  // binary-safe
  CHECK(f.get("/api/turn/zz/audio").status == 404);
}

TEST_CASE("phone server: /api/ask waits for the answer (done, error, cancelled, confirm, still running)") {
  PhoneServerOptions o = loopback_options();
  o.ask_wait_ms = 400;
  Fixture f(o);
  const std::string body = json{{"text", "what time is it"}}.dump();
  f.bridge.state = "done";
  Reply r = f.post("/api/ask", body);
  REQUIRE(r.status == 200);
  CHECK(r.j == json{{"state", "done"}, {"answer", "a"}, {"turn_id", "t1"}});  // no audio made: no audio_path
  f.bridge.wav = std::vector<uint8_t>{'R', 'I', 'F', 'F', 0, 0, 0, 0, 'W', 'A', 'V', 'E'};
  r = f.post("/api/ask", body);
  CHECK(r.j["audio_path"] == "/api/turn/t1/audio");
  const Reply audio = f.get(r.j["audio_path"].get<std::string>());  // what the Shortcut fetches next: Content-Type and Content-Length set
  CHECK(audio.status == 200);
  CHECK(audio.header("Content-Type") == "audio/wav");
  CHECK(audio.header("Content-Length") == "12");
  f.bridge.wav.reset();
  REQUIRE(f.bridge.submitted.size() == 2);
  CHECK(f.bridge.submitted[0] == "what time is it");
  f.bridge.state = "error";
  r = f.post("/api/ask", body);
  CHECK(r.j["state"] == "error");
  CHECK(r.j["answer"].is_string());
  f.bridge.state = "cancelled";
  CHECK(f.post("/api/ask", body).j["state"] == "error");
  f.bridge.state = "confirm";
  r = f.post("/api/ask", body);
  REQUIRE(r.status == 200);
  CHECK(r.j == json{{"state", "confirm"}, {"question", "Delete it?"}, {"turn_id", "t1"}, {"confirm_id", "c1"}, {"say", "Delete it? Say yes or no."}});
  f.bridge.state = "running";
  const auto t0 = std::chrono::steady_clock::now();
  r = f.post("/api/ask", body);
  CHECK(since(t0) < 3.0);
  CHECK(r.j == json{{"state", "running"}, {"answer", "On it."}, {"turn_id", "t1"}});
}

TEST_CASE("phone server: Siri quick reply (On it.), then /api/ask/result brings the answer; per-device; nothing twice") {
  PhoneServerOptions o = loopback_options();
  o.quick_ms = 300;  // the Siri budget (7 s in real life)
  o.ask_wait_ms = 5000;
  Fixture f(o);
  const PairResult other = f.pairing.redeem(f.pairing.new_code(), "Other phone");
  REQUIRE(other.ok);
  const auto ask = [&](bool voice) { return f.post("/api/ask", json{{"text", "open chrome"}, {"voice", voice}}.dump()); };
  const auto result = [&](bool voice, const std::string& tok) { return f.call(req("POST", "/api/ask/result", json{{"voice", voice}}.dump(), tok)); };
  const auto finish = [&] {
    std::lock_guard lk(f.bridge.mu);
    f.bridge.state = "done";
    f.bridge.version = 2;
    f.bridge.wav = std::vector<uint8_t>{'R', 'I', 'F', 'F', 0, 0, 0, 0, 'W', 'A', 'V', 'E'};
  };

  // nothing asked yet: the Shortcut can still call result
  Reply r = result(true, f.token);
  REQUIRE(r.status == 200);
  CHECK(r.header("Content-Type") == "audio/wav");
  CHECK(r.header("X-Max-State") == "none");
  CHECK(r.body.compare(0, 4, "RIFF") == 0);
  CHECK(result(false, f.token).j == json{{"state", "none"}, {"answer", ""}});

  // slow turn: JSON, then voice with the TTS wav (cached after the first use), then a silent WAV when TTS cannot
  auto t0 = std::chrono::steady_clock::now();
  r = ask(false);
  CHECK(since(t0) < 2.0);
  CHECK(r.j == json{{"state", "running"}, {"answer", "On it."}, {"turn_id", "t1"}});
  f.bridge.speech = std::vector<uint8_t>{'R', 'I', 'F', 'F', 1, 2, 3, 4, 'W', 'A', 'V', 'E'};
  for (int i = 0; i < 2; ++i) {
    r = ask(true);
    REQUIRE(r.status == 200);
    CHECK(r.header("Content-Type") == "audio/wav");
    CHECK(r.header("X-Max-State") == "running");
    CHECK(r.header("X-Max-Turn") == "t1");
    CHECK(r.body == std::string("RIFFWAVE", 12));
  }
  CHECK(f.bridge.speaks == 1);

  // another device never gets this turn's result
  CHECK(result(false, other.token).j["state"] == "none");

  // still running when the wait ends
  t0 = std::chrono::steady_clock::now();
  r = result(false, f.token);
  CHECK(since(t0) < 2.0);
  CHECK(r.j == json{{"state", "running"}, {"answer", "Still working on it. I'll show the result in the Max app."}, {"turn_id", "t1"}});

  // the turn finishes: result returns the final answer (voice WAV), once
  finish();
  r = result(true, f.token);
  CHECK(r.header("X-Max-State") == "done");
  CHECK(r.header("X-Max-Answer") == "a");
  CHECK(r.header("Content-Length") == "12");
  r = result(true, f.token);
  CHECK(r.header("X-Max-State") == "none");
  CHECK(r.body.size() > 44);  // a valid tiny silent WAV
  CHECK(result(false, f.token).j["state"] == "none");

  // an answer already delivered by /api/ask leaves nothing for result
  r = ask(true);
  CHECK(r.header("X-Max-State") == "done");
  CHECK(result(true, f.token).header("X-Max-State") == "none");

  // no TTS at all: running reply is a silent WAV, not an error
  Fixture g(o);  // fresh fake: running, no TTS
  r = g.post("/api/ask", json{{"text", "x"}, {"voice", true}}.dump());
  CHECK(r.header("Content-Type") == "audio/wav");
  CHECK(r.header("X-Max-State") == "running");
  CHECK(r.body.compare(0, 4, "RIFF") == 0);
  CHECK(g.call(req("POST", "/api/ask/result", "{}", g.token)).j["state"] == "running");  // no voice: JSON
  CHECK(g.call(req("POST", "/api/ask/result", "{}", "")).status == 401);
}

TEST_CASE("phone server: voice:true answers with the WAV itself, JSON in every other case") {
  PhoneServerOptions o = loopback_options();
  o.ask_wait_ms = 400;
  Fixture f(o);
  f.bridge.state = "done";
  const auto ask = [&](const json& extra) { json b = {{"text", "hi"}}; if (extra.is_object()) b.update(extra); return f.post("/api/ask", b.dump()); };
  Reply r = ask({{"voice", true}});  // no audio: today's JSON
  CHECK(r.status == 200);
  CHECK(r.j == json{{"state", "done"}, {"answer", "a"}, {"turn_id", "t1"}});
  f.bridge.wav = std::vector<uint8_t>{'R', 'I', 'F', 'F', 0, 0, 0, 0, 'W', 'A', 'V', 'E'};
  for (const json& v : {json(true), json("true"), json("Yes")}) {
    r = ask({{"voice", v}});
    CHECK(r.status == 200);
    CHECK(r.header("Content-Type") == "audio/wav");
    CHECK(r.header("Content-Length") == "12");
    CHECK(r.header("X-Max-State") == "done");
    CHECK(r.header("X-Max-Answer") == "a");
    CHECK(r.body.compare(0, 4, "RIFF") == 0);
  }
  CHECK(ask({}).j["audio_path"] == "/api/turn/t1/audio");  // voice absent
  CHECK(ask({{"voice", false}}).j["audio_path"] == "/api/turn/t1/audio");
  f.bridge.state = "confirm";
  r = f.post("/api/ask/confirm", json{{"turn_id", "t1"}, {"confirm_id", "c1"}, {"yes", true}, {"voice", true}}.dump());
  CHECK(r.header("X-Max-State") == "running");  // the answered question still shows: the quick "On it." (silent WAV, no TTS in the fake)
  f.bridge.state = "confirm";
  r = ask({{"voice", true}});
  CHECK(r.j["state"] == "confirm");
}

TEST_CASE("phone server: /api/ask/confirm takes a boolean or dictated yes/no and then waits like /api/ask") {
  PhoneServerOptions o = loopback_options();
  o.ask_wait_ms = 400;
  Fixture f(o);
  f.bridge.state = "done";  // the turn has moved on once the answer is in
  auto ask = [&](const json& yes) { return f.post("/api/ask/confirm", json{{"turn_id", "t1"}, {"confirm_id", "c1"}, {"yes", yes}}.dump()); };
  Reply r = ask(true);
  REQUIRE(r.status == 200);
  CHECK(r.j["state"] == "done");
  CHECK(r.j["answer"] == "a");
  CHECK(!r.j.contains("audio_path"));
  f.bridge.wav = std::vector<uint8_t>{'R', 'I', 'F', 'F'};
  CHECK(ask(true).j["audio_path"] == "/api/turn/t1/audio");
  f.bridge.wav.reset();
  CHECK(ask("Yes.").status == 200);
  CHECK(ask("no").status == 200);
  CHECK(ask(false).status == 200);
  REQUIRE(f.bridge.confirms.size() == 5);
  CHECK(f.bridge.confirms[0].second == true);
  CHECK(f.bridge.confirms[2].second == true);
  CHECK(f.bridge.confirms[3].second == false);
  CHECK(f.bridge.confirms[4].second == false);
  for (const json& bad : {json("maybe"), json(1), json(nullptr), json("")}) {
    r = ask(bad);
    CHECK(r.status == 400);
    CHECK(r.j["answer"].is_string());
  }
  CHECK(f.bridge.confirms.size() == 5);
  r = f.post("/api/ask/confirm", json{{"turn_id", "t1"}, {"confirm_id", "zzz"}, {"yes", true}}.dump());
  CHECK(r.status == 404);
  CHECK(r.j["answer"].is_string());
  CHECK(f.post("/api/ask/confirm", json{{"turn_id", "t1"}, {"yes", true}}.dump()).status == 400);
  CHECK(f.post("/api/ask/confirm", json{{"turn_id", "t1"}, {"confirm_id", "c1"}, {"yes", true}}.dump(), false).status == 401);
  // the same question still showing right after the answer is not reported as a new confirmation; it times out as "running"
  f.bridge.state = "confirm";
  CHECK(ask(true).j["state"] == "running");
}

TEST_CASE("phone server: /api/ask needs the token (nothing submitted), refuses when busy or not ready, bad bodies are 400 with an answer") {
  bool ready = true;
  PhoneServerOptions o = loopback_options();
  o.ask_wait_ms = 300;
  o.ready = [&] { return ready; };
  Fixture f(o);
  const std::string body = json{{"text", "hi"}}.dump();
  CHECK(f.post("/api/ask", body, false).status == 401);
  CHECK(f.bridge.submitted.empty());
  CHECK(f.call(req("GET", "/api/ask", {}, f.token)).status == 405);
  f.bridge.busy_why = "Max is already working on a phone instruction.";
  Reply r = f.post("/api/ask", body);
  CHECK(r.status == 409);
  CHECK(r.j["answer"] == f.bridge.busy_why);
  f.bridge.busy_why.clear();
  ready = false;
  r = f.post("/api/ask", body);
  CHECK(r.status == 503);
  CHECK(r.j["answer"].is_string());
  ready = true;
  for (const std::string& b : {std::string("garbage"), json{{"text", ""}}.dump(), json{{"text", std::string(2001, 'x')}}.dump()}) {
    r = f.post("/api/ask", b);
    CHECK_MESSAGE(r.status == 400, b.substr(0, 20));
    CHECK(r.j["answer"].is_string());
  }
  CHECK(f.bridge.submitted.empty());
}

TEST_CASE("phone server: authorised /api/ask calls are long polls (not rate limited); stop() ends a wait") {
  PhoneServerOptions o = loopback_options();
  o.rate_max = 2;
  o.ask_wait_ms = 100;
  Fixture f(o);
  for (int i = 0; i < 5; ++i) CHECK_MESSAGE(f.post("/api/ask", json{{"text", "hi"}}.dump()).status == 200, i);

  PhoneServerOptions o2 = loopback_options();
  Fixture g(o2);  // default 50 s wait, the fake bridge never finishes
  std::thread asker([&] { g.post("/api/ask", json{{"text", "hi"}}.dump()); });
  std::this_thread::sleep_for(std::chrono::milliseconds(500));
  const auto t0 = std::chrono::steady_clock::now();
  g.server->stop();
  CHECK(since(t0) < 5.0);
  asker.join();
}

TEST_CASE("phone server: 60 requests a minute per address, bad tokens count, authorised polls do not") {
  PhoneServerOptions o = loopback_options();
  o.rate_max = 6;
  Fixture f(o);
  for (int i = 0; i < 12; ++i) CHECK_MESSAGE(f.get("/api/turn/t1?since=1&wait=0").status == 200, i);  // never counted
  int ok = 0;
  for (int i = 0; i < 6; ++i) ok += f.get("/api/status").status == 200;
  CHECK(ok == 6);
  CHECK(f.get("/api/status").status == 429);
  CHECK(f.get("/api/status", false).status == 429);
  CHECK(f.get("/").status == 429);
  CHECK(f.get("/api/turn/t1?since=1&wait=0").status == 200);  // polls still go through
  CHECK(f.get("/api/turn/t1?since=1&wait=0", false).status == 429);  // an unauthorised "poll" counts
}

TEST_CASE("phone server: the allowlist decides before TLS") {
  PhoneServerOptions o = loopback_options();
  o.allow = {*parse_cidr("10.0.0.0/8")};  // loopback is not listed
  Fixture f(o);
  SOCKET s = tcp_connect(f.server->port());
  REQUIRE(s != INVALID_SOCKET);
  // the server closes without a handshake: a plain read ends at once (clean close or reset)
  char b[16];
  const int n = recv(s, b, sizeof b, 0);
  CHECK(n <= 0);
  closesocket(s);
  const Reply r = f.get("/api/status");
  CHECK(r.status == 0);

  // loopback is never admitted without the tests-only flag, even when listed
  PhoneServerOptions p = loopback_options();
  p.loopback_ok = false;
  Fixture g(p);
  CHECK(g.get("/api/status").status == 0);
}

TEST_CASE("phone server: options from [phone]") {
  max::Json cfg = max::Json::object();
  PhoneConfig d = PhoneConfig::from_config(cfg);
  CHECK(!d.enabled);
  CHECK(d.port == 8780);
  CHECK(d.allow.empty());
  CHECK(!d.speak_on_pc);
  CHECK(d.voice_on_phone);
  CHECK(d.confirm_timeout_s == 60);
  cfg["phone"] = {{"confirm_timeout_s", 1}};
  CHECK(PhoneConfig::from_config(cfg).confirm_timeout_s == 5);  // clamped
  cfg["phone"] = {{"confirm_timeout_s", 90.5}};
  CHECK(PhoneConfig::from_config(cfg).confirm_timeout_s == 90.5);
  cfg["phone"] = {{"enabled", true}, {"port", 9001}, {"allow", {"192.168.1.0/24", "10.0.0.7"}}, {"speak_on_pc", true}, {"voice_on_phone", false}};
  PhoneConfig c = PhoneConfig::from_config(cfg);
  CHECK(c.enabled);
  CHECK(c.port == 9001);
  CHECK(c.allow.size() == 2);
  CHECK(c.speak_on_pc);
  CHECK(!c.voice_on_phone);
  PhoneServerOptions o;
  std::string err;
  std::vector<std::string> invalid;
  CHECK(make_phone_options(c, o, err, &invalid));
  CHECK(o.port == 9001);
  CHECK(o.allow.size() == 2);
  CHECK(!o.voice_on_phone);
  // public ranges parse but never admit a public peer (lan_peer_allowed)
  c.allow = {"8.8.8.0/24"};
  REQUIRE(make_phone_options(c, o, err, &invalid));
  CHECK(!lan_peer_allowed(*parse_ipv4("8.8.8.8"), o.allow));
  CHECK(!o.tailscale);
  cfg["phone"] = {{"tailscale", true}};
  c = PhoneConfig::from_config(cfg);
  CHECK(c.tailscale);
  REQUIRE(make_phone_options(c, o, err));
  CHECK(o.tailscale);
  c.tailscale = false;
  c.allow = {"8.8.8.0/24"};
  // set but nothing valid: off, no fallback to the /24
  c.allow = {"garbage", "1.2.3"};
  CHECK(!make_phone_options(c, o, err, &invalid));
  CHECK(invalid.size() == 2);
  CHECK(!err.empty());
  // a typo next to a valid entry is ignored but reported
  c.allow = {"garbage", "192.168.1.0/24"};
  CHECK(make_phone_options(c, o, err, &invalid));
  CHECK(invalid.size() == 1);
  CHECK(o.allow.size() == 1);
  c.allow = {};
  c.port = 70000;
  CHECK(!make_phone_options(c, o, err));
  cfg["phone"] = {{"allow", 5}, {"port", "x"}};  // ill-typed: kept as invalid text, port default
  c = PhoneConfig::from_config(cfg);
  CHECK(c.port == 8780);
  CHECK(!make_phone_options(c, o, err));
}

TEST_CASE("phone server: a plain-text or garbage client gets no data") {
  Fixture f;
  SOCKET s = tcp_connect(f.server->port());
  REQUIRE(s != INVALID_SOCKET);
  const std::string plain = "GET /api/status HTTP/1.1\r\nHost: x\r\n\r\n";
  send(s, plain.data(), static_cast<int>(plain.size()), 0);
  char b[256];
  const int n = recv(s, b, sizeof b, 0);
  // either a TLS alert or a close: never an HTTP answer
  CHECK((n <= 0 || std::string(b, static_cast<size_t>(n)).find("HTTP/1.1") == std::string::npos));
  closesocket(s);
  CHECK(f.get("/api/status").status == 200);  // the server is still fine
}

TEST_CASE("phone server: an unexpected Host or a foreign Origin is refused (DNS rebinding / CSRF)") {
  Fixture f;
  auto with = [&](const std::string& host, const std::string& origin = {}) {
    std::string r = "GET /api/status HTTP/1.1\r\nHost: " + host + "\r\nAuthorization: Bearer " + f.token + "\r\n";
    if (!origin.empty()) r += "Origin: " + origin + "\r\n";
    return f.call(r + "\r\n");
  };
  for (const char* h : {"evil.example.com", "evil.example.com:8780", "192.168.1.7.evil.com", "max.local.evil.com", "[::1]:8780"})
    CHECK_MESSAGE(with(h).status == 403, h);
  CHECK(f.call("GET /api/status HTTP/1.0\r\nAuthorization: Bearer " + f.token + "\r\n\r\n").status == 403);  // no Host at all
  CHECK(f.call("GET / HTTP/1.1\r\nHost: evil.example.com\r\n\r\n").status == 403);                           // the page too
  CHECK(f.call("GET /ca.cer HTTP/1.1\r\nHost: evil.example.com\r\n\r\n").status == 403);
  CHECK(f.call("POST /api/pair HTTP/1.1\r\nHost: evil.example.com\r\nContent-Length: 2\r\n\r\n{}").status == 403);
  for (const char* h : {"192.168.1.7:8780", "max", "max.local:8780", "localhost"}) CHECK_MESSAGE(with(h).status == 200, h);
  CHECK(with("192.168.1.7:8780", "https://192.168.1.7:8780").status == 200);  // same origin (the page's own fetch)
  CHECK(with("192.168.1.7:8780", "https://evil.example.com").status == 403);
  CHECK(with("192.168.1.7:8780", "null").status == 403);
  CHECK(with("192.168.1.7:8780", "http://192.168.1.7:8780").status == 403);
  CHECK(f.get("/api/status").header("Access-Control-Allow-Origin").empty());  // no CORS, ever
}

TEST_CASE("phone server: a .ts.net Host is accepted only with [phone] tailscale") {
  auto status = [](Fixture& f, const std::string& host, const std::string& origin = {}) {
    std::string r = "GET /api/status HTTP/1.1\r\nHost: " + host + "\r\nAuthorization: Bearer " + f.token + "\r\n";
    if (!origin.empty()) r += "Origin: " + origin + "\r\n";
    return f.call(r + "\r\n").status;
  };
  Fixture off;
  CHECK(status(off, "pc.tailnet-1.ts.net:8780") == 403);
  PhoneServerOptions o = loopback_options();
  o.tailscale = true;
  Fixture on(o);
  CHECK(status(on, "pc.tailnet-1.ts.net:8780") == 200);
  CHECK(status(on, "pc.tailnet-1.ts.net:8780", "https://pc.tailnet-1.ts.net:8780") == 200);
  CHECK(status(on, "pc.tailnet-1.ts.net:8780", "https://evil.example.com") == 403);
  for (const char* h : {"ts.net", "evil.com", "pc.ts.net.evil.com", "pc.tsxnet", "pc.ts.network"}) CHECK_MESSAGE(status(on, h) == 403, h);
}

// ---------------------------------------------------------------------------------------------------- photo upload
namespace {
std::string pct(const std::string& s) {
  std::string o;
  for (unsigned char c : s) o += std::isalnum(c) ? std::string(1, static_cast<char>(c)) : std::format("%{:02X}", c);
  return o;
}

std::string fake_image(size_t n, char kind = 'j', unsigned seed = 1) {
  std::string head = kind == 'j' ? "\xFF\xD8\xFF\xE0" : kind == 'p' ? "\x89PNG\r\n\x1A\n" : "GIF89a";
  std::string s = head;
  uint32_t x = seed * 2654435761u + 12345u;
  while (s.size() < n) {
    x = x * 1664525u + 1013904223u;
    s.push_back(static_cast<char>(x >> 24));
  }
  s.resize(std::max(n, head.size()));
  return s;
}

std::string upload_raw(const std::string& name, const std::string& body, const std::string& token, bool with_length = true) {
  std::string r = "POST /api/upload" + (name.empty() ? std::string() : "?name=" + pct(name)) + " HTTP/1.1\r\nHost: max\r\nOrigin: https://max\r\n";
  if (!token.empty()) r += "Authorization: Bearer " + token + "\r\n";
  r += "Content-Type: image/jpeg\r\n";
  if (with_length) r += "Content-Length: " + std::to_string(body.size()) + "\r\n";
  return r + "\r\n" + body;
}

std::vector<std::string> names_in(const fs::path& d) {
  std::vector<std::string> v;
  std::error_code ec;
  for (const auto& e : fs::directory_iterator(d, ec)) v.push_back(e.path().filename().string());
  std::sort(v.begin(), v.end());
  return v;
}

std::string slurp(const fs::path& p) {
  std::ifstream in(p, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(in), {});
}

struct UpRig {
  TmpDir tmp;
  fs::path up = tmp.p / "Max uploads";
  std::unique_ptr<Fixture> f;
  explicit UpRig(PhoneServerOptions o = loopback_options()) {
    o.upload_dir = up;
    o.upload_min_free_bytes = 1 << 20;
    o.upload_idle_timeout_s = 3;
    f = std::make_unique<Fixture>(o);
  }
  Reply put(const std::string& name, const std::string& body, bool auth = true) { return f->call(upload_raw(name, body, auth ? f->token : "")); }
  bool no_files() const { return !fs::exists(up) || names_in(up).empty(); }
};

/// A client that sends `raw` over TLS and then keeps the connection open (or closes it at once).
struct OpenConn {
  SOCKET s = INVALID_SOCKET;
  std::unique_ptr<TlsStream> tls;
  OpenConn(uint16_t port, const std::string& pin, const std::string& raw) {
    s = tcp_connect(port);
    REQUIRE(s != INVALID_SOCKET);
    tls = std::make_unique<TlsStream>(static_cast<uintptr_t>(s));
    std::string err;
    REQUIRE_MESSAGE(tls->connect(pin, 10, err), err);
    tls->write(raw);
  }
  std::string read_all() {
    std::string all;
    char buf[4096];
    for (int n; (n = tls->read(buf, sizeof buf, 5)) > 0;) all.append(buf, static_cast<size_t>(n));
    return all;
  }
  void close() {
    if (tls) tls->shutdown();
    tls.reset();
    if (s != INVALID_SOCKET) closesocket(s);
    s = INVALID_SOCKET;
  }
  ~OpenConn() { close(); }
};
}  // namespace

TEST_CASE("phone upload: no token is 401 and nothing is written (the body is never read)") {
  UpRig r;
  CHECK(r.put("a.jpg", fake_image(5000), false).status == 401);
  CHECK(r.f->call(upload_raw("a.jpg", fake_image(5000), std::string(64, 'a'))).status == 401);
  CHECK(r.no_files());
  CHECK(!fs::exists(r.up));
  // refused before the body: a huge announced body with no bytes behind it still answers at once
  const Reply big = r.f->call("POST /api/upload?name=a.jpg HTTP/1.1\r\nHost: max\r\nContent-Length: 100000000\r\n\r\n");
  CHECK(big.status == 401);
  CHECK(r.f->call("GET /api/upload HTTP/1.1\r\nHost: max\r\nAuthorization: Bearer " + r.f->token + "\r\n\r\n").status == 405);
}

TEST_CASE("phone upload: a photo is saved byte for byte; 201 says where") {
  UpRig r;
  const std::string jpg = fake_image(300000, 'j', 7), png = fake_image(1000, 'p', 8);
  Reply a = r.put("IMG_0001.JPG", jpg);
  REQUIRE(a.status == 201);
  CHECK(a.header("Cache-Control") == "no-store");
  CHECK(a.j["saved"] == "IMG_0001.jpg");
  CHECK(a.j["bytes"] == jpg.size());
  CHECK(r.put("My Photo.png", png).j["saved"] == "My Photo.png");
  CHECK(names_in(r.up) == std::vector<std::string>{"IMG_0001.jpg", "My Photo.png"});
  CHECK(slurp(r.up / "IMG_0001.jpg") == jpg);
  CHECK(slurp(r.up / "My Photo.png") == png);
  CHECK(!(GetFileAttributesW((r.up / "IMG_0001.jpg").c_str()) & FILE_ATTRIBUTE_HIDDEN));  // the temp was hidden, the result is not
  // the extension follows the content; no name at all gets a time stamp
  CHECK(r.put("evil.dat", fake_image(100, 'g')).j["saved"] == "evil.gif");
  CHECK(r.put("evil.exe", fake_image(100, 'g')).status == 415);  // a blocked name is refused whatever the bytes
  const Reply anon = r.put("", fake_image(100));
  REQUIRE(anon.status == 201);
  CHECK(anon.j["saved"].get<std::string>().rfind("photo-", 0) == 0);
}

TEST_CASE("phone upload: not a photo is 415 and nothing is kept") {
  UpRig r;
  CHECK(r.put("a.jpg", "MZ\x90" + std::string(5000, '\0')).status == 415);
  CHECK(r.put("a.jpg", "<!DOCTYPE html><html><script>alert(1)</script></html>").status == 415);
  CHECK(r.put("a.jpg", std::string(5000, 'x')).status == 415);
  CHECK(r.put("a.jpg", "PK\x03\x04" + std::string(5000, 'x')).j["error"].is_string());
  CHECK(r.no_files());
}

TEST_CASE("phone upload: documents are saved byte for byte, marked with Mark-of-the-Web; photos are not marked") {
  UpRig r;
  const std::string pdf = "%PDF-1.7\n" + std::string(3000, 'p');
  const std::string docx = std::string("PK\x03\x04", 4) + std::string(3000, 'd');
  const std::string xls = std::string("\xD0\xCF\x11\xE0\xA1\xB1\x1A\xE1", 8) + std::string(3000, 'o');
  const std::string rtf = "{\\rtf1\\ansi hello}";
  const std::string csv = "a,b\n1,\xC3\xA9\n";
  CHECK(r.put("Report.pdf", pdf).j["saved"] == "Report.pdf");
  CHECK(r.put("notes.docx", docx).j["saved"] == "notes.docx");
  CHECK(r.put("old.xls", xls).j["saved"] == "old.xls");
  CHECK(r.put("letter.rtf", rtf).j["saved"] == "letter.rtf");
  CHECK(r.put("data.csv", csv).j["saved"] == "data.csv");
  CHECK(r.put("IMG_0001.JPG", fake_image(500)).j["saved"] == "IMG_0001.jpg");
  CHECK(slurp(r.up / "Report.pdf") == pdf);
  CHECK(slurp(r.up / "notes.docx") == docx);
  CHECK(slurp(r.up / "data.csv") == csv);
  auto zone_of = [&](const char* name) {
    std::ifstream in(fs::path((r.up / name).native() + L":Zone.Identifier"), std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), {});
  };
  CHECK(zone_of("Report.pdf") == "[ZoneTransfer]\r\nZoneId=3\r\n");
  CHECK(zone_of("notes.docx") == "[ZoneTransfer]\r\nZoneId=3\r\n");
  CHECK(zone_of("IMG_0001.jpg").empty());
}

TEST_CASE("phone upload: executables, scripts, markup, zips and mismatched documents are 415 and nothing is kept") {
  UpRig r;
  const std::string zeros(3000, '\0');
  CHECK(r.put("a.zip", std::string("PK\x03\x04", 4) + std::string(3000, 'x')).status == 415);
  CHECK(r.put("a.jar", std::string("PK\x03\x04", 4) + std::string(3000, 'x')).status == 415);
  CHECK(r.put("setup.msi", std::string("\xD0\xCF\x11\xE0\xA1\xB1\x1A\xE1", 8) + std::string(3000, 'x')).status == 415);
  CHECK(r.put("report.pdf", "MZ\x90" + zeros).status == 415);
  CHECK(r.put("a.html", "<!DOCTYPE html><html><script>alert(1)</script></html>").status == 415);
  CHECK(r.put("a.svg", "<svg xmlns=\"http://www.w3.org/2000/svg\"></svg>").status == 415);
  CHECK(r.put("notes.txt", std::string("hello\0world", 11)).status == 415);
  CHECK(r.put("a.exe.", "%PDF-1.4 " + zeros).status == 415);
  CHECK(r.put("a.EXE", "%PDF-1.4 " + zeros).status == 415);
  CHECK(r.put("a.docx", "%PDF-1.4 " + zeros).status == 415);
  CHECK(r.put("a.ps1", "hello").status == 415);
  CHECK(r.no_files());
}

TEST_CASE("phone upload: over the cap is 413, exactly at it is fine") {
  PhoneServerOptions o = loopback_options();
  o.upload_max_bytes = 4000;
  UpRig r(o);
  CHECK(r.put("a.jpg", fake_image(4001)).status == 413);
  CHECK(r.no_files());
  CHECK(r.put("a.jpg", fake_image(4000)).status == 201);
  // announced, never sent: refused from the header alone
  CHECK(r.f->call("POST /api/upload HTTP/1.1\r\nHost: max\r\nAuthorization: Bearer " + r.f->token + "\r\nContent-Length: 209715201\r\n\r\n").status == 413);
  CHECK(names_in(r.up).size() == 1);
}

TEST_CASE("phone upload: Content-Length is required (411); chunked is refused") {
  UpRig r;
  const Reply a = r.f->call(upload_raw("a.jpg", fake_image(500), r.f->token, false));
  CHECK(a.status == 411);
  CHECK(a.j["error"].is_string());
  CHECK(r.f->call("POST /api/upload HTTP/1.1\r\nHost: max\r\nAuthorization: Bearer " + r.f->token + "\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhello\r\n0\r\n\r\n").status == 400);
  CHECK(r.no_files());
}

TEST_CASE("phone upload: a name that exists gets (2), (3); nothing is ever overwritten") {
  UpRig r;
  const std::string one = fake_image(500, 'j', 1), two = fake_image(600, 'j', 2), three = fake_image(700, 'j', 3);
  CHECK(r.put("a.jpg", one).j["saved"] == "a.jpg");
  CHECK(r.put("a.jpg", two).j["saved"] == "a (2).jpg");
  CHECK(r.put("a.jpg", three).j["saved"] == "a (3).jpg");
  CHECK(slurp(r.up / "a.jpg") == one);
  CHECK(slurp(r.up / "a (2).jpg") == two);
  CHECK(slurp(r.up / "a (3).jpg") == three);
  CHECK(names_in(r.up).size() == 3);
}

TEST_CASE("phone upload: hostile names stay inside the folder") {
  UpRig r;
  struct { const char* in; const char* out; } cases[] = {
      {"../../x.jpg", "x.jpg"}, {"C:\\z.jpg", "z.jpg"}, {"CON.jpg", "_CON.jpg"}, {"..\\..\\Windows\\y.jpg", "y.jpg"},
      {"/etc/passwd", "passwd.jpg"}, {"a:b.jpg", "a_b.jpg"}};
  for (const auto& c : cases) {
    const Reply a = r.put(c.in, fake_image(200));
    REQUIRE_MESSAGE(a.status == 201, c.in);
    CHECK_MESSAGE(a.j["saved"] == c.out, c.in);
    CHECK_MESSAGE(fs::exists(r.up / c.out), c.in);
  }
  const auto all = names_in(r.up);
  CHECK(all.size() == 6);
  CHECK(!fs::exists(r.tmp.p / "x.jpg"));
  CHECK(!fs::exists(r.tmp.p.parent_path() / "x.jpg"));
  CHECK(!fs::exists(r.up.parent_path() / "y.jpg"));
}

TEST_CASE("phone upload: a connection that ends early leaves no file and no .part") {
  UpRig r;
  {
    OpenConn c(r.f->server->port(), r.f->pin, upload_raw("a.jpg", fake_image(500000), r.f->token).substr(0, 600 + 40000));  // head + part of the body
    // let the server start the temp file, then hang up without finishing
    for (int i = 0; i < 100 && r.no_files(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(20));
    CHECK(!r.no_files());  // the .part exists meanwhile
    c.close();
  }
  bool gone = false;
  for (int i = 0; i < 150 && !gone; ++i) {
    gone = r.no_files();
    if (!gone) std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  CHECK(gone);
  CHECK(r.f->get("/api/status").status == 200);
  // silence for longer than the idle timeout (3 s here) ends it too
  OpenConn c2(r.f->server->port(), r.f->pin, upload_raw("a.jpg", fake_image(500000), r.f->token).substr(0, 600 + 1000));
  const auto t = std::chrono::steady_clock::now();
  c2.read_all();
  CHECK(since(t) < 8.0);
  CHECK(r.no_files());
}

TEST_CASE("phone upload: two at a time, the third is 429 (and the slots come back)") {
  UpRig r;
  auto half = [&](const char* n) { return upload_raw(n, fake_image(300000), r.f->token).substr(0, 600 + 2000); };
  {
    OpenConn a(r.f->server->port(), r.f->pin, half("a.jpg"));
    OpenConn b(r.f->server->port(), r.f->pin, half("b.jpg"));
    for (int i = 0; i < 100 && names_in(r.up).size() < 2; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(20));  // both are streaming
    REQUIRE(names_in(r.up).size() == 2);
    const Reply third = r.put("c.jpg", fake_image(500));
    CHECK(third.status == 429);
    CHECK(third.j["error"].is_string());
  }
  Reply again;
  for (int i = 0; i < 100; ++i) {
    again = r.put("d.jpg", fake_image(500));
    if (again.status == 201) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  CHECK(again.status == 201);
  CHECK(names_in(r.up) == std::vector<std::string>{"d.jpg"});
}

TEST_CASE("phone upload: a nearly full disk is 507; valid uploads do not use the 60/min allowance, bad tokens do") {
  {
    PhoneServerOptions o = loopback_options();
    UpRig r(o);
    r.f.reset();
    o.upload_dir = r.up;
    o.upload_min_free_bytes = ~0ull >> 1;  // more than any disk
    r.f = std::make_unique<Fixture>(o);
    CHECK(r.put("a.jpg", fake_image(500)).status == 507);
    CHECK(r.no_files());
  }
  PhoneServerOptions o = loopback_options();
  o.rate_max = 3;
  UpRig r(o);
  for (int i = 0; i < 8; ++i) REQUIRE(r.put("a.jpg", fake_image(200)).status == 201);
  CHECK(r.f->get("/api/status").status == 200);  // the allowance is untouched
  CHECK(r.put("a.jpg", fake_image(200), false).status == 401);
  CHECK(r.put("a.jpg", fake_image(200), false).status == 401);
  CHECK(r.put("a.jpg", fake_image(200), false).status == 429);  // wrong tokens count (the status call above was the first)
}

// ------------------------------------------------------------------------------------------------ remote screen
namespace {
struct FakeDesk : RemoteDesktop {
  std::atomic<int> frames{0}, inputs{0}, releases{0}, locks{0}, clip_gets{0}, clip_sets{0}, last_events{0};
  std::string secure;                    // non-empty: every call answers with this code
  std::string clip = "from the pc";
  std::string blocked;                   // non-empty: input answers with this code
  std::mutex mu;
  std::string last_clip;
  std::atomic<uint64_t> last_if_etag{0};
  std::optional<Frame> frame(int, uint64_t if_etag, std::string& code) override {
    ++frames;
    last_if_etag = if_etag;
    if (!secure.empty()) {
      code = secure;
      return std::nullopt;
    }
    Frame f;
    f.jpeg = {0xFF, 0xD8, 0xFF, 0xD9};
    f.w = 640;
    f.h = 360;
    f.rx = -1920;
    f.ry = 0;
    f.rw = 4480;
    f.rh = 1440;
    f.etag = 0xabc123;
    f.same = if_etag == f.etag;
    if (f.same) f.jpeg.clear();
    return f;
  }
  Sent input(const json& events, std::string&) override {
    ++inputs;
    last_events = static_cast<int>(events.size());
    if (!secure.empty()) return {false, secure, 0};
    if (!blocked.empty()) return {false, blocked, 0};
    return {true, "", static_cast<int>(events.size())};
  }
  void release_all() override { ++releases; }
  std::optional<std::string> clipboard_get(std::string& code) override {
    ++clip_gets;
    if (!secure.empty()) {
      code = secure;
      return std::nullopt;
    }
    return clip;
  }
  bool clipboard_set(const std::string& t) override {
    ++clip_sets;
    std::lock_guard lk(mu);
    last_clip = t;
    return true;
  }
  bool lock() override {
    ++locks;
    return true;
  }
  int total() const { return frames + inputs + clip_gets + clip_sets + locks; }
};

struct RemRig {
  TmpDir pdir;
  std::atomic<double> clock{1000};
  std::shared_ptr<ControlPin> pin = std::make_shared<ControlPin>(pdir.p);
  std::shared_ptr<FakeDesk> desk = std::make_shared<FakeDesk>();
  std::shared_ptr<RemoteSessions> rs;
  std::atomic<int> changes_on{0}, changes_off{0};
  std::unique_ptr<Fixture> f;
  explicit RemRig(bool enabled = true, bool set_pin = true, PhoneServerOptions o = loopback_options()) {
    RemoteSessions::Opts ro;
    ro.enabled = enabled;
    ro.now = [this] { return clock.load(); };
    rs = std::make_shared<RemoteSessions>(ro, pin, desk);
    rs->on_change = [this](bool on, const std::string&) { (on ? changes_on : changes_off)++; };
    if (set_pin) REQUIRE(pin->set("482916"));
    o.remote = rs;
    f = std::make_unique<Fixture>(o);
  }
  Reply rcall(const std::string& method, const std::string& path, const std::string& body = {}, const std::string& session = {}, bool auth = true,
              const std::string& host = "max") {
    std::string r = method + " " + path + " HTTP/1.1\r\nHost: " + host + "\r\n";
    if (auth) r += "Authorization: Bearer " + f->token + "\r\n";
    if (!session.empty()) r += "X-Max-Session: " + session + "\r\n";
    if (method == "POST") r += "Content-Type: application/json\r\nContent-Length: " + std::to_string(body.size()) + "\r\n";
    return f->call(r + "\r\n" + body);
  }
  std::string start(const std::string& pin_text = "482916") {
    const Reply r = rcall("POST", "/api/remote/start", json{{"pin", pin_text}}.dump());
    REQUIRE_MESSAGE(r.status == 200, r.body);
    return r.j["session"];
  }
};

std::string events_of(int n) {
  json e = json::array();
  for (int i = 0; i < n; ++i) e.push_back({{"t", "move"}, {"x", 0.5}, {"y", 0.5}});
  return json{{"events", e}}.dump();
}
}  // namespace

TEST_CASE("phone remote: off by default, lock still works, status says so") {
  RemRig r(false);
  CHECK(r.rcall("GET", "/api/remote/status").j["enabled"] == false);
  Reply s = r.rcall("POST", "/api/remote/start", R"({"pin":"482916"})");
  CHECK(s.status == 403);
  CHECK(s.j["code"] == "off");
  CHECK(r.rcall("GET", "/api/remote/frame", {}, std::string(64, 'a')).j["code"] == "off");
  CHECK(r.rcall("POST", "/api/remote/input", events_of(1), std::string(64, 'a')).status == 403);
  CHECK(r.rcall("POST", "/api/remote/lock", "{}").status == 200);
  CHECK(r.desk->locks == 1);
  CHECK(r.desk->frames + r.desk->inputs == 0);
  // no RemoteSessions at all: 403 off, status disabled, lock 503
  Fixture bare;
  auto raw = [&](const std::string& m, const std::string& path) {
    return bare.call(m + " " + path + " HTTP/1.1\r\nHost: max\r\nAuthorization: Bearer " + bare.token + "\r\n" + (m == "POST" ? "Content-Length: 2\r\n\r\n{}" : "\r\n"));
  };
  CHECK(raw("GET", "/api/remote/status").j["enabled"] == false);
  CHECK(raw("POST", "/api/remote/start").j["code"] == "off");
  CHECK(raw("POST", "/api/remote/lock").status == 503);
}

TEST_CASE("phone remote: PIN steps over the wire, busy, and the status") {
  RemRig none(true, false);
  CHECK(none.rcall("POST", "/api/remote/start", R"({"pin":"482916"})").j["code"] == "no_pin");
  RemRig r;
  CHECK(r.rcall("POST", "/api/remote/start", "{}").status == 400);
  CHECK(r.rcall("POST", "/api/remote/start", R"({"pin":"12ab56"})").status == 400);
  Reply w = r.rcall("POST", "/api/remote/start", R"({"pin":"000000"})");
  CHECK(w.status == 403);
  CHECK(w.j["code"] == "bad_pin");
  CHECK(w.j["tries_left"] == 4);
  CHECK(r.rcall("GET", "/api/remote/status").j["pin_set"] == true);
  const std::string sess = r.start();
  CHECK(sess.size() == 64);
  CHECK(r.changes_on == 1);
  Reply st = r.rcall("GET", "/api/remote/status");
  CHECK((st.j["active"] == true && st.j["mine"] == true && st.j["holder"] == "Test phone"));
  // a second paired phone is turned away
  const PairResult p2 = r.f->pairing.redeem(r.f->pairing.new_code(), "Other phone");
  REQUIRE(p2.ok);
  Reply busy = r.f->call(req("POST", "/api/remote/start", R"({"pin":"482916"})", p2.token));
  CHECK(busy.status == 409);
  CHECK(busy.j["code"] == "busy");
  CHECK(busy.j["holder"] == "Test phone");
  // the start limiter: 5 per minute per address (5 used above)
  Reply limited = r.rcall("POST", "/api/remote/start", R"({"pin":"482916"})");
  CHECK(limited.status == 429);
  CHECK(limited.j["code"] == "rate");
}

TEST_CASE("phone remote: the session header is required and bound to the device") {
  RemRig r;
  const std::string sess = r.start();
  CHECK(r.rcall("GET", "/api/remote/frame").status == 401);                       // no header
  CHECK(r.rcall("GET", "/api/remote/frame", {}, std::string(64, 'b')).status == 401);  // wrong session
  CHECK(r.rcall("GET", "/api/remote/frame", {}, "XYZ").status == 400);             // malformed
  CHECK(r.rcall("GET", "/api/remote/frame", {}, std::string(64, 'A')).status == 400);  // upper case is not allowed
  const PairResult p2 = r.f->pairing.redeem(r.f->pairing.new_code(), "Other phone");
  const std::string raw = "GET /api/remote/frame HTTP/1.1\r\nHost: max\r\nAuthorization: Bearer " + p2.token + "\r\nX-Max-Session: " + sess + "\r\n\r\n";
  CHECK(r.f->call(raw).status == 401);  // another device cannot use my session
  CHECK(r.desk->frames == 0);
  CHECK(r.rcall("GET", "/api/remote/frame", {}, sess).status == 200);
  CHECK(r.rcall("POST", "/api/remote/end", "{}", sess).status == 200);
  CHECK(r.rcall("GET", "/api/remote/frame", {}, sess).status == 401);
  CHECK(r.desk->releases == 1);
}

TEST_CASE("phone remote: frames, input and clipboard") {
  RemRig r;
  const std::string sess = r.start();
  Reply fr = r.rcall("GET", "/api/remote/frame?w=800", {}, sess);
  REQUIRE(fr.status == 200);
  CHECK(fr.header("Content-Type") == "image/jpeg");
  CHECK(fr.header("X-Max-Frame") == "640x360");
  CHECK(fr.header("X-Max-Rect") == "-1920,0,4480,1440");
  CHECK(fr.header("X-Max-Etag") == "abc123");
  CHECK(fr.header("Cache-Control") == "no-store");
  CHECK(fr.header("Content-Security-Policy").find("img-src 'self' blob:") != std::string::npos);
  CHECK(fr.body.size() == 4);
  CHECK(r.rcall("GET", "/api/remote/frame?w=abc", {}, sess).status == 400);
  // the picture is unchanged: 204 with no body, but the headers stay
  const Reply same = r.rcall("GET", "/api/remote/frame?w=800&e=abc123", {}, sess);
  CHECK(same.status == 204);
  CHECK(same.body.empty());
  CHECK(same.header("X-Max-Rect") == "-1920,0,4480,1440");
  CHECK(r.desk->last_if_etag == 0xabc123);
  CHECK(r.rcall("GET", "/api/remote/frame?e=zz", {}, sess).status == 400);
  CHECK(r.rcall("GET", "/api/remote/frame?e=" + std::string(17, 'a'), {}, sess).status == 400);
  int limited = 0;
  for (int i = 0; i < 30; ++i) limited += r.rcall("GET", "/api/remote/frame", {}, sess).status == 429;  // 24 per second
  CHECK(limited >= 1);
  std::this_thread::sleep_for(std::chrono::milliseconds(1100));

  const int before = r.desk->inputs;
  CHECK(r.rcall("POST", "/api/remote/input", events_of(65), sess).status == 400);
  CHECK(r.rcall("POST", "/api/remote/input", R"({"events":[]})", sess).status == 400);
  CHECK(r.rcall("POST", "/api/remote/input", R"({"nope":1})", sess).status == 400);
  CHECK(r.desk->inputs == before);  // nothing reached the PC
  Reply in = r.rcall("POST", "/api/remote/input", events_of(64), sess);
  CHECK(in.status == 200);
  CHECK(in.j["sent"] == 64);
  r.desk->blocked = "blocked";
  CHECK(r.rcall("POST", "/api/remote/input", events_of(1), sess).j["code"] == "blocked");
  r.desk->blocked.clear();

  CHECK(r.rcall("GET", "/api/remote/clipboard", {}, sess).j["text"] == "from the pc");
  r.desk->clip = std::string(40000, 'x');
  std::this_thread::sleep_for(std::chrono::milliseconds(1100));
  Reply big = r.rcall("GET", "/api/remote/clipboard", {}, sess);
  CHECK(big.j["text"].get<std::string>().size() == 32 * 1024);
  CHECK(big.j["truncated"] == true);
  std::this_thread::sleep_for(std::chrono::milliseconds(1100));
  CHECK(r.rcall("POST", "/api/remote/clipboard", json{{"text", std::string(4001, 'a')}}.dump(), sess).status == 400);
  std::this_thread::sleep_for(std::chrono::milliseconds(1100));
  CHECK(r.rcall("POST", "/api/remote/clipboard", R"({"text":"héllo"})", sess).status == 200);
  CHECK(r.desk->last_clip == "h\xC3\xA9llo");

  r.desk->secure = "secure_desktop";
  std::this_thread::sleep_for(std::chrono::milliseconds(1100));
  Reply sd = r.rcall("GET", "/api/remote/frame", {}, sess);
  CHECK(sd.status == 409);
  CHECK(sd.j["code"] == "secure_desktop");
  CHECK(r.rcall("POST", "/api/remote/input", events_of(1), sess).j["code"] == "secure_desktop");
}

TEST_CASE("phone remote: the lock route ends a session") {
  RemRig r;
  const std::string sess = r.start();
  CHECK(r.rcall("POST", "/api/remote/lock", "{}").status == 200);
  CHECK(r.desk->locks == 1);
  CHECK(r.rcall("GET", "/api/remote/frame", {}, sess).status == 401);
  CHECK(r.changes_off == 1);
}

TEST_CASE("phone remote: the idle limit ends the session from the accept loop's tick") {
  RemRig r;
  const std::string sess = r.start();
  r.clock = r.clock + 301;
  bool ended = false;
  for (int i = 0; i < 40 && !ended; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    ended = r.changes_off == 1;
  }
  CHECK(ended);
  CHECK(r.desk->releases == 1);
  CHECK(r.rcall("GET", "/api/remote/status").j["active"] == false);
  r.f->server->stop();  // an idempotent stop with nothing running
  CHECK(r.changes_off == 1);
}

TEST_CASE("phone remote: stopping the server ends the session") {
  RemRig r;
  r.start();
  r.f->server->stop();
  CHECK(r.changes_off == 1);
  CHECK(r.desk->releases == 1);
}

TEST_CASE("phone remote: Host, auth and rate rules apply; unauthorised requests never reach the PC") {
  RemRig r;
  const std::string sess = r.start();
  CHECK(r.rcall("GET", "/api/remote/status", {}, {}, true, "evil.example.com").status == 403);
  CHECK(r.rcall("GET", "/api/remote/frame", {}, sess, true, "evil.example.com").status == 403);
  CHECK(r.rcall("GET", "/api/remote/frame", {}, sess, false).status == 401);
  CHECK(r.rcall("POST", "/api/remote/input", events_of(1), sess, false).status == 401);
  CHECK(r.rcall("POST", "/api/remote/lock", "{}", {}, false).status == 401);
  CHECK(r.rcall("GET", "/api/remote/clipboard", {}, sess, false).status == 401);
  CHECK(r.rcall("POST", "/api/remote/clipboard", R"({"text":"a"})", sess, false).status == 401);
  CHECK(r.desk->total() == 0);
  // authorised session requests do not use the 60/min allowance; unauthorised ones do
  for (int i = 0; i < 70; ++i) REQUIRE(r.rcall("POST", "/api/remote/end", "{}", std::string(64, 'c')).status == 401);
  CHECK(r.rcall("GET", "/api/status").status == 200);
  int limited = 0;
  for (int i = 0; i < 70; ++i) limited += r.rcall("GET", "/api/remote/frame", {}, sess, false).status == 429;
  CHECK(limited > 0);
  CHECK(r.desk->total() == 0);
}

TEST_CASE("phone remote: typed text, the PIN and clipboard text never reach the log") {
  TmpDir ld;
  max::LogOptions lo;
  lo.file = ld.p / "max.log";
  lo.level = max::LogLevel::Debug;
  max::log_configure(lo);
  {
    RemRig r;
    CHECK(r.rcall("POST", "/api/remote/start", R"({"pin":"135790"})").status == 403);
    const std::string sess = r.start();
    json ev = {{"events", json::array({{{"t", "text"}, {"s", "SECRET123"}}, {{"t", "key"}, {"keys", "ctrl+SECRET123"}}})}};
    CHECK(r.rcall("POST", "/api/remote/input", ev.dump(), sess).status == 200);
    CHECK(r.rcall("POST", "/api/remote/input", R"({"events":"SECRET123"})", sess).status == 400);
    CHECK(r.rcall("POST", "/api/remote/clipboard", R"({"text":"SECRET123"})", sess).status == 200);
    CHECK(r.desk->last_clip == "SECRET123");
    r.rcall("POST", "/api/remote/end", "{}", sess);
  }
  max::log_close();
  std::ifstream in(lo.file, std::ios::binary);
  std::string log((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  CHECK(log.find("SECRET123") == std::string::npos);
  CHECK(log.find("482916") == std::string::npos);
  CHECK(log.find("135790") == std::string::npos);
  CHECK(log.find("remote control session started by \"Test phone\"") != std::string::npos);
  CHECK(log.find("remote control session ended (phone) for \"Test phone\"") != std::string::npos);
  CHECK(log.find("wrong control PIN from \"Test phone\" (1 of 5)") != std::string::npos);
}

TEST_CASE("phone remote: PhoneConfig reads the remote keys") {
  PhoneConfig d = PhoneConfig::from_config(nlohmann::json::object());
  CHECK_FALSE(d.remote_control);
  CHECK(d.remote_idle_minutes == 5);
  CHECK(d.remote_stop_hotkey == "ctrl+alt+shift+x");
  PhoneConfig c = PhoneConfig::from_config(json{{"phone", {{"remote_control", true}, {"remote_idle_minutes", 99}, {"remote_stop_hotkey", ""}}}});
  CHECK(c.remote_control);
  CHECK(c.remote_idle_minutes == 30);
  CHECK(c.remote_stop_hotkey.empty());
  CHECK(PhoneConfig::from_config(json{{"phone", {{"remote_idle_minutes", 0}}}}).remote_idle_minutes == 1);
}
