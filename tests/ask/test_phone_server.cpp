// The phone server on loopback: routing, auth, limits, pairing, long poll and a Schannel client (pinned leaf) round trip,
// all against a fake PhoneBridge.  Own test certificates (never the real Max ones), removed at exit.
#include <doctest/doctest.h>

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <map>
#include <thread>

#include <nlohmann/json.hpp>

#include "ask/http.hpp"
#include "ask/phone_assets.hpp"
#include "ask/phone_server.hpp"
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
  CHECK(r.header("Content-Security-Policy") == "default-src 'self'; media-src 'self' blob:; connect-src 'self'");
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
