// The Wi-Fi listener end to end on loopback: a Schannel client (InitializeSecurityContext, certificate pinned by SHA-256)
// against LanServer with a fake AskService.  The certificate used here has its own friendly name, key name and folder, so
// the real one (Max-Ask-LAN) is never touched; it is deleted when the test program ends.
#include <doctest/doctest.h>

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <wincrypt.h>
#include <ncrypt.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <thread>

#include <nlohmann/json.hpp>

#include "ask/http.hpp"
#include "ask/lan_server.hpp"
#include "ask/tls.hpp"

using namespace max::ask;
using nlohmann::json;
namespace fs = std::filesystem;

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
  std::string last;
  AskResult ask(const std::string& q) override {
    ++calls;
    last = q;
    AskResult r;
    r.status = AskResult::Status::Ok;
    r.answer = "You asked: " + q;
    return r;
  }
};

LanCertOptions test_options() {
  LanCertOptions o;
  o.dir = fs::temp_directory_path() / ("max_ask_lan_test_" + std::to_string(GetCurrentProcessId()));
  o.friendly_name = L"Max ask TEST certificate (safe to delete)";
  o.key_name = L"Max-Ask-LAN-TEST-" + std::to_wstring(GetCurrentProcessId());
  return o;
}

/// One test certificate for the whole program, removed (certificate, key, files) at exit.
struct TestCert {
  LanCertOptions opts = test_options();
  std::shared_ptr<LanCert> cert;
  TestCert() {
    std::string err;
    cert = LanCert::load_or_create(opts, err);
    REQUIRE_MESSAGE(cert, err);
  }
  ~TestCert() {
    cert.reset();
    LanCert::destroy(opts);
    std::error_code ec;
    fs::remove_all(opts.dir, ec);
  }
};
TestCert& test_cert() {
  static TestCert t;
  return t;
}

const std::string kToken = generate_token();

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

struct Reply {
  int status = 0;  // 0 = no reply
  json body;
  std::string raw;
};

std::string request(const std::string& body, const std::string& token = kToken, const std::string& path = "/ask", const std::string& method = "POST") {
  std::string r = method + " " + path + " HTTP/1.1\r\nHost: max\r\nContent-Type: application/json\r\n";
  if (!token.empty()) r += "Authorization: Bearer " + token + "\r\n";
  r += "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
  return r;
}

/// One request over a fresh TLS connection with the server certificate pinned.
Reply tls_request(uint16_t port, const std::string& raw, const std::string& pin, int* protocol = nullptr, bool tls12_only = false) {
  Reply out;
  SOCKET s = tcp_connect(port);
  if (s == INVALID_SOCKET) return out;
  {
    TlsStream tls(static_cast<uintptr_t>(s));
    std::string err;
    if (tls.connect(pin, 10, err, tls12_only)) {
      if (protocol) *protocol = tls.protocol_version();
      tls.write(raw);
      char buf[4096];
      for (;;) {
        const int n = tls.read(buf, sizeof buf, 10);
        if (n <= 0) {
          if (out.raw.empty()) out.raw = "NODATA n=" + std::to_string(n) + " proto=" + std::to_string(tls.protocol_version()) + " st=" + std::to_string(tls.last_status());
          break;
        }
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
  if (p != std::string::npos) out.body = json::parse(out.raw.substr(p + 4), nullptr, false);
  return out;
}

LanServerOptions loopback_options() {
  LanServerOptions o;
  o.port = 0;
  o.bind_ip = 0x7F000001;  // 127.0.0.1: no firewall prompt for the test program
  o.allow = {*parse_cidr("127.0.0.0/8")};
  o.loopback_ok = true;
  o.handshake_timeout_s = 1.5;
  o.idle_timeout_s = 1.5;
  o.request_timeout_s = 5.0;
  return o;
}

struct Fixture {
  std::shared_ptr<FakeService> svc = std::make_shared<FakeService>();
  std::string pin = test_cert().cert->sha256();
  std::unique_ptr<LanServer> server;
  explicit Fixture(LanServerOptions o = loopback_options()) {
    server = std::make_unique<LanServer>(svc, kToken, test_cert().cert, o);
    std::string err;
    REQUIRE_MESSAGE(server->start(err), err);
  }
  Reply ask(const std::string& raw) { return tls_request(server->port(), raw, pin); }
};

double since(std::chrono::steady_clock::time_point t) { return std::chrono::duration<double>(std::chrono::steady_clock::now() - t).count(); }

}  // namespace

TEST_CASE("lan cert: self-signed, stored once, found again, fingerprint file written") {
  TestCert& t = test_cert();
  const std::string fp = t.cert->sha256();
  CHECK(fp.size() == 64);
  CHECK(fp.find_first_not_of("0123456789abcdef") == std::string::npos);
  CHECK(read_cert_fingerprint(t.opts.dir) == fp);
  CHECK(t.cert->thumbprint().size() == 40);
  const auto* c = static_cast<PCCERT_CONTEXT>(t.cert->context());
  CHECK(sha256_hex(c->pbCertEncoded, c->cbCertEncoded) == fp);
  wchar_t name[128] = {};
  CertGetNameStringW(c, CERT_NAME_SIMPLE_DISPLAY_TYPE, 0, nullptr, name, 128);
  CHECK(std::wstring(name).rfind(L"Max-", 0) == 0);
  // ten years
  SYSTEMTIME a, b;
  FileTimeToSystemTime(&c->pCertInfo->NotBefore, &a);
  FileTimeToSystemTime(&c->pCertInfo->NotAfter, &b);
  CHECK(b.wYear - a.wYear >= 9);
  // a restart finds the same certificate
  std::string err;
  auto again = LanCert::load_or_create(t.opts, err);
  REQUIRE_MESSAGE(again, err);
  CHECK(again->sha256() == fp);
  // ... also when only the friendly name is left (thumbprint file lost)
  fs::remove(t.opts.dir / cert_thumb_file());
  auto third = LanCert::load_or_create(t.opts, err);
  REQUIRE_MESSAGE(third, err);
  CHECK(third->sha256() == fp);
  CHECK(fs::exists(t.opts.dir / cert_thumb_file()));
}

TEST_CASE("lan cert: the private key cannot be exported") {
  TestCert& t = test_cert();
  NCRYPT_PROV_HANDLE prov = 0;
  NCRYPT_KEY_HANDLE key = 0;
  REQUIRE(NCryptOpenStorageProvider(&prov, MS_KEY_STORAGE_PROVIDER, 0) == ERROR_SUCCESS);
  REQUIRE(NCryptOpenKey(prov, &key, t.cert->key_name().c_str(), 0, NCRYPT_SILENT_FLAG) == ERROR_SUCCESS);
  DWORD cb = 0;
  CHECK(NCryptExportKey(key, 0, BCRYPT_ECCPRIVATE_BLOB, nullptr, nullptr, 0, &cb, 0) != ERROR_SUCCESS);
  CHECK(NCryptExportKey(key, 0, NCRYPT_PKCS8_PRIVATE_KEY_BLOB, nullptr, nullptr, 0, &cb, 0) != ERROR_SUCCESS);
  DWORD policy = 0xFFFF, got = 0;
  CHECK(NCryptGetProperty(key, NCRYPT_EXPORT_POLICY_PROPERTY, reinterpret_cast<PBYTE>(&policy), sizeof policy, &got, 0) == ERROR_SUCCESS);
  CHECK(policy == 0);
  NCryptFreeObject(key);
  NCryptFreeObject(prov);
}

TEST_CASE("lan tls: 200 with the pinned certificate, TLS 1.2 or newer") {
  Fixture f;
  int proto = 0;
  Reply r = tls_request(f.server->port(), request(R"({"text":"why is the sky blue?"})"), f.pin, &proto);
  CHECK(r.status == 200);
  CHECK(r.body["answer"] == "You asked: why is the sky blue?");
  CHECK(proto >= 0x0303);
  CHECK(f.svc->last == "why is the sky blue?");
  Reply u = f.ask(request(json{{"text", "caf\xC3\xA9 \xE4\xB8\xAD"}}.dump()));
  CHECK(u.status == 200);
  CHECK(u.body["answer"] == "You asked: caf\xC3\xA9 \xE4\xB8\xAD");
}

TEST_CASE("lan tls: a different certificate fingerprint is refused by the client") {
  Fixture f;
  Reply r = tls_request(f.server->port(), request(R"({"text":"hi there"})"), std::string(64, '0'));
  CHECK(r.status == 0);
  CHECK(r.raw.find("pinned fingerprint") != std::string::npos);
  CHECK(f.svc->calls == 0);
}

TEST_CASE("lan tls: 401 for a missing or wrong token, brain never called") {
  Fixture f;
  CHECK(f.ask(request(R"({"text":"hi there"})", "")).status == 401);
  CHECK(f.ask(request(R"({"text":"hi there"})", generate_token())).status == 401);
  CHECK(f.svc->calls == 0);
  CHECK(f.ask(request(R"({"text":"hi there"})", "")).body.contains("error"));
}

TEST_CASE("lan tls: 404 and 405 for other paths and methods, 400 for bad bodies") {
  Fixture f;
  CHECK(f.ask(request("{}", kToken, "/")).status == 404);
  CHECK(f.ask(request("{}", kToken, "/ask/x")).status == 404);
  CHECK(f.ask(request("", kToken, "/ask", "GET")).status == 405);
  CHECK(f.ask(request("not json")).status == 400);
  CHECK(f.ask(request(R"({"text":"   "})")).status == 400);
  CHECK(f.ask(request(json{{"text", std::string(2001, 'x')}}.dump())).status == 400);
  CHECK(f.ask("garbage\r\n\r\n").status == 400);
  CHECK(f.svc->calls == 0);
}

TEST_CASE("lan tls: an oversized body is refused without being read") {
  Fixture f;
  Reply big = f.ask(request(json{{"text", std::string(20000, 'x')}}.dump()));
  CHECK(big.status == 400);
  CHECK(big.body.contains("error"));
  CHECK(f.svc->calls == 0);
  // a huge Content-Length that is never sent
  Reply lie = f.ask("POST /ask HTTP/1.1\r\nAuthorization: Bearer " + kToken + "\r\nContent-Length: 99999999\r\n\r\n");
  CHECK(lie.status == 400);
  // oversized headers
  Reply hdr = f.ask("POST /ask HTTP/1.1\r\nX-Pad: " + std::string(20000, 'a') + "\r\n\r\n");
  CHECK(hdr.status == 400);
  CHECK(f.svc->calls == 0);
}

TEST_CASE("lan tls: a client that never completes the handshake is dropped") {
  Fixture f;  // handshake timeout 1.5 s
  SOCKET s = tcp_connect(f.server->port());
  REQUIRE(s != INVALID_SOCKET);
  const auto t0 = std::chrono::steady_clock::now();
  char c;
  CHECK(recv(s, &c, 1, 0) <= 0);  // nothing is ever sent: the server gives up and closes
  CHECK(since(t0) < 4.0);
  CHECK(since(t0) >= 1.0);
  closesocket(s);
  // a half ClientHello is the same
  SOCKET h = tcp_connect(f.server->port());
  REQUIRE(h != INVALID_SOCKET);
  const char partial[] = {0x16, 0x03, 0x01, 0x02, 0x00, 0x01, 0x00};
  send(h, partial, sizeof partial, 0);
  const auto t1 = std::chrono::steady_clock::now();
  CHECK(recv(h, &c, 1, 0) <= 0);
  CHECK(since(t1) < 4.0);
  closesocket(h);
  // and the listener still answers
  CHECK(f.ask(request(R"({"text":"still works"})")).status == 200);
}

TEST_CASE("lan tls: plain HTTP on the TLS port gets no answer") {
  Fixture f;
  SOCKET s = tcp_connect(f.server->port());
  REQUIRE(s != INVALID_SOCKET);
  const std::string plain = request(R"({"text":"hi there"})");
  send(s, plain.data(), static_cast<int>(plain.size()), 0);
  char buf[64];
  const int n = recv(s, buf, sizeof buf, 0);
  // either closed, or (at most) a TLS alert record: never an HTTP reply
  CHECK((n <= 0 || static_cast<unsigned char>(buf[0]) == 0x15));
  closesocket(s);
  CHECK(f.svc->calls == 0);
}

TEST_CASE("lan tls: a silent client is dropped after the idle timeout") {
  Fixture f;  // idle 1.5 s
  SOCKET s = tcp_connect(f.server->port());
  REQUIRE(s != INVALID_SOCKET);
  TlsStream tls(static_cast<uintptr_t>(s));
  std::string err;
  REQUIRE_MESSAGE(tls.connect(f.pin, 10, err), err);
  const auto t0 = std::chrono::steady_clock::now();
  char c;
  const int n = tls.read(&c, 1, 8);  // sends nothing; the server closes (close_notify = 0, or an error)
  CHECK(n <= 0);
  CHECK(n != -2);  // not our own timeout
  CHECK(since(t0) < 5.0);
  tls.shutdown();
  closesocket(s);
}

TEST_CASE("lan tls: peers outside the allowlist are closed before TLS") {
  LanServerOptions o = loopback_options();
  o.allow = {*parse_cidr("10.20.30.0/24")};  // loopback is not listed
  Fixture f(o);
  SOCKET s = tcp_connect(f.server->port());
  REQUIRE(s != INVALID_SOCKET);
  TlsStream tls(static_cast<uintptr_t>(s));
  std::string err;
  CHECK(!tls.connect(f.pin, 5, err));
  closesocket(s);
  CHECK(f.svc->calls == 0);
  // loopback is never admitted without the test switch, even when listed
  LanServerOptions p = loopback_options();
  p.loopback_ok = false;
  Fixture g(p);
  CHECK(tls_request(g.server->port(), request(R"({"text":"hi there"})"), g.pin).status == 0);
  CHECK(g.svc->calls == 0);
}

TEST_CASE("lan tls: per-client rate limit answers 429") {
  LanServerOptions o = loopback_options();
  o.rate_max = 3;
  Fixture f(o);
  for (int i = 0; i < 3; ++i) CHECK(f.ask(request(R"({"text":"hello there"})")).status == 200);
  Reply r = f.ask(request(R"({"text":"hello there"})"));
  CHECK(r.status == 429);
  CHECK(r.body.contains("error"));
  CHECK(f.svc->calls == 3);
  // bad tokens count too
  LanServerOptions p = loopback_options();
  p.rate_max = 2;
  Fixture g(p);
  CHECK(g.ask(request("{}", "")).status == 401);
  CHECK(g.ask(request("{}", "")).status == 401);
  CHECK(g.ask(request("{}", "")).status == 429);
}

TEST_CASE("lan tls: connections are bounded and stop() is idempotent") {
  LanServerOptions o = loopback_options();
  o.max_connections = 1;
  Fixture f(o);
  SOCKET hold = tcp_connect(f.server->port());  // takes the only slot (no handshake yet)
  REQUIRE(hold != INVALID_SOCKET);
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  Reply r = f.ask(request(R"({"text":"hello there"})"));
  CHECK(r.status == 0);  // closed at once
  closesocket(hold);
  std::this_thread::sleep_for(std::chrono::milliseconds(2200));  // the held slot times out (handshake 1.5 s)
  CHECK(f.ask(request(R"({"text":"hello there"})")).status == 200);
  const uint16_t port = f.server->port();
  f.server->stop();
  f.server->stop();
  SOCKET s = tcp_connect(port);
  CHECK(s == INVALID_SOCKET);
}
