// maxapp: the phone remote's bridge into MaxApp (src/app/phone_bridge_impl.*): a phone turn is a normal turn through the fake brain, its
// answer is captured, it is not spoken on the PC unless asked, the risk gate asks on the phone, one turn at a time, cancel stops it.
#include <doctest/doctest.h>

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <wincrypt.h>

#include <filesystem>
#include <format>
#include <fstream>
#include <random>
#include <thread>

#include <nlohmann/json.hpp>

#include "app/gate_authorizer.hpp"
#include "app/phone_bridge_impl.hpp"
#include "ask/phone_server.hpp"
#include "ask/tls.hpp"
#include "fakes.hpp"

using namespace maxtest;
using max::ask::PhoneTurnView;

namespace {
PhoneTurnView wait_state(PhoneBridgeImpl& b, const std::string& id, const std::string& state, double timeout_s = 5.0) {
  PhoneTurnView v;
  uint64_t ver = 0;
  const double end = monotonic_seconds() + timeout_s;
  while (monotonic_seconds() < end) {
    v = b.poll(id, 0, 20, ver);
    if (v.state == state) return v;
  }
  return v;
}

struct PhoneRig {
  Rig r;
  std::shared_ptr<PhoneBridgeImpl> bridge;
  PhoneBridgeImpl::Options bo;
  void start() {
    r.start();
    bridge = PhoneBridgeImpl::create(*r.app, bo);
  }
  std::string submit(const std::string& text) {
    std::string why;
    auto id = bridge->submit(text, "test phone", why);
    REQUIRE_MESSAGE(id.has_value(), why);
    return *id;
  }
};

/// A real risk gate (strict profile: Glob needs a confirmation) whose dialogue goes to the phone during a phone turn, as in AppRunner.
struct GateRig {
  std::mutex dialog;
  PhoneBridgeImpl* phone = nullptr;
  std::vector<std::string> spoken, chimes;
  std::atomic<int> unanswered{0};
  std::shared_ptr<max::app::GateAuthorizer> gate;
  explicit GateRig(PhoneRig& p, const char* profile = "strict") {
    GateDeps d;
    d.say = [this](const std::string& t) {
            if (phone && phone->gate_active()) return phone->gate_say(t);
      spoken.push_back(t);
    };
    d.listen = [this](double timeout) -> std::optional<std::string> {
            if (phone && phone->gate_active()) return phone->gate_listen(timeout);
      return std::nullopt;
    };
    d.chime = [this](const std::string& k) {
      if (phone && phone->gate_active()) return;
      chimes.push_back(k);
    };
    d.audit = [](const max::gate::Json&) {};
    d.foreground = [] { return std::optional<max::gate::Fg>(); };
    d.unanswered = [this, &p] {
      ++unanswered;
      if (p.r.app) p.r.app->abandon_turn();
    };
    d.dialog_lock = &dialog;
    Json cfg = config_defaults();
    max::gate::PolicyContext ctx = make_policy_context(cfg, "C:\\Users\\nobody\\max", "C:\\Users\\nobody");
    ctx.home = "C:\\Users\\nobody";
    ctx.profile = profile;
    ctx.extra_confirm_tools = {"Glob"};
    gate = std::make_shared<max::app::GateAuthorizer>(ctx, d, 0.2);
    p.r.opt.dialog_lock = &dialog;
    p.r.opt.gate_begin_turn = [this] { gate->begin_turn(); };
    // the model asks for a call that needs a confirmation, then reports what happened
    p.r.brain->reply = [this](const std::string&) {
      const auto d = gate->authorize("Glob", nlohmann::ordered_json{{"pattern", "*.txt"}});
      return std::vector<std::string>{d.allow ? "It is allowed." : "It was not done."};
    };
  }
};
}  // namespace

TEST_CASE("phone: a phone turn runs through the brain like a voice turn; the answer is captured and not spoken on the PC") {
  PhoneRig p;
  p.r.brain->reply = [](const std::string&) { return std::vector<std::string>{"It is noon.", "Enjoy your day."}; };
  p.start();
  const std::string id = p.submit("what time is it");
  const PhoneTurnView v = wait_state(*p.bridge, id, "done");
  CHECK(v.state == "done");
  CHECK(v.heard == "what time is it");
  CHECK(v.answer == "It is noon. Enjoy your day.");
  CHECK(v.confirm_id.empty());
  CHECK(p.r.brain->asked_copy() == std::vector<std::string>{"what time is it"});
  CHECK(p.r.begin_turns == 1);                 // the gate's per-utterance reset ran, as for a voice turn
  CHECK(p.r.voice->texts().empty());           // [phone] speak_on_pc = false
  REQUIRE(wait_until([&] { return p.r.memory->lines_copy().size() == 1; }));
  CHECK(p.r.memory->lines_copy()[0] == "asked: what time is it | max: It is noon.");  // logged like any turn
  CHECK(p.r.state_names().size() > 2);
  {
    std::lock_guard lk(p.r.mu);
    bool shown = false;  // the window sees the exchange
    for (const auto& s : p.r.states)
      if (s.first == "speaking" && s.second == "It is noon.") shown = true;
    CHECK(shown);
  }
}

TEST_CASE("phone: speak_on_pc = true speaks the reply as usual") {
  PhoneRig p;
  p.bo.speak_on_pc = true;
  p.r.brain->reply = [](const std::string&) { return std::vector<std::string>{"Four."}; };
  p.start();
  const std::string id = p.submit("what is two plus two");
  CHECK(wait_state(*p.bridge, id, "done").answer == "Four.");
  CHECK(p.r.voice->texts() == std::vector<std::string>{"Four."});
}

TEST_CASE("phone: local commands work: \"stop\" is answered without the model") {
  PhoneRig p;
  p.start();
  const std::string id = p.submit("stop");
  const PhoneTurnView v = wait_state(*p.bridge, id, "done");
  CHECK(v.answer == "Okay.");
  CHECK(p.r.brain->asked_copy().empty());
}

TEST_CASE("phone: one phone turn at a time; a new one is accepted once it is done") {
  PhoneRig p;
  p.r.brain->first_delay_ms = 400;
  p.start();
  const std::string id = p.submit("first");
  std::string why;
  CHECK_FALSE(p.bridge->submit("second", "test phone", why).has_value());
  CHECK_FALSE(why.empty());
  CHECK(wait_state(*p.bridge, id, "done").state == "done");
  p.r.brain->first_delay_ms = 0;
  const std::string id2 = p.submit("third");
  CHECK(id2 != id);
  CHECK(wait_state(*p.bridge, id2, "done").state == "done");
  CHECK(p.r.brain->asked_copy() == std::vector<std::string>{"first", "third"});
}

TEST_CASE("phone: an empty instruction is refused; an unknown turn is \"unknown\"") {
  PhoneRig p;
  p.start();
  std::string why;
  CHECK_FALSE(p.bridge->submit("   ", "test phone", why).has_value());
  uint64_t ver = 7;
  CHECK(p.bridge->poll("nope", 0, 0, ver).state == "unknown");
  CHECK_FALSE(p.bridge->confirm("nope", "x", true));
}

TEST_CASE("phone: cancel stops a running turn like \"stop\"") {
  PhoneRig p;
  p.r.brain->first_delay_ms = 5000;
  p.start();
  const std::string id = p.submit("do something slow");
  REQUIRE(wait_until([&] { return !p.r.brain->asked_copy().empty(); }));
  sleep_ms(80);
  const double t0 = monotonic_seconds();
  p.bridge->cancel(id);
  CHECK(wait_state(*p.bridge, id, "cancelled").state == "cancelled");
  CHECK(monotonic_seconds() - t0 < 3.0);
  CHECK(p.r.brain->interrupt_calls >= 1);
  std::string why;
  p.r.brain->first_delay_ms = 0;
  CHECK(wait_until([&] { return p.bridge->submit("again", "test phone", why).has_value(); }));  // free again
}

TEST_CASE("phone: the risk gate's question goes to the phone; Yes carries the action out") {
  PhoneRig p;
  GateRig g(p);
  p.start();
  g.phone = p.bridge.get();
  const std::string id = p.submit("find the text files");
  const PhoneTurnView q = wait_state(*p.bridge, id, "confirm");
  REQUIRE(q.state == "confirm");
  CHECK(q.confirm_question.rfind("Heads up, ", 0) == 0);
  CHECK(q.confirm_question.find("Yes or no") != std::string::npos);
  CHECK_FALSE(q.confirm_id.empty());
  CHECK_FALSE(p.bridge->confirm(id, "wrong-id", true));  // a stale or foreign id is never taken
  CHECK(p.bridge->confirm(id, q.confirm_id, true));
  const PhoneTurnView v = wait_state(*p.bridge, id, "done");
  CHECK(v.answer == "It is allowed.");
  CHECK(g.spoken.empty());  // nothing was asked aloud
  CHECK(g.chimes.empty());
  CHECK(p.r.voice->texts().empty());
}

TEST_CASE("phone: No on the phone declines, like a spoken no") {
  PhoneRig p;
  GateRig g(p);
  p.start();
  g.phone = p.bridge.get();
  const std::string id = p.submit("find the text files");
  const PhoneTurnView q = wait_state(*p.bridge, id, "confirm");
  REQUIRE(q.state == "confirm");
  CHECK(p.bridge->confirm(id, q.confirm_id, false));
  CHECK(wait_state(*p.bridge, id, "done").answer == "It was not done.");
  CHECK_FALSE(p.bridge->confirm(id, q.confirm_id, true));  // answered once: the question is closed
}

TEST_CASE("phone: no answer in time is a No (never an allow) and the turn ends") {
  PhoneRig p;
  p.bo.confirm_timeout_s = 0.4;
  GateRig g(p);
  p.start();
  g.phone = p.bridge.get();
  const std::string id = p.submit("find the text files");
  REQUIRE(wait_state(*p.bridge, id, "confirm").state == "confirm");
  const PhoneTurnView v = wait_state(*p.bridge, id, "done", 8.0);
  CHECK(v.state == "done");
  CHECK(v.answer.find("It is allowed.") == std::string::npos);
  CHECK(v.answer == max::app::kUnansweredLine);  // the gate's own "I left it" line, as the owner would have heard it
  CHECK(g.unanswered == 1);
  CHECK(v.confirm_id.empty());
}

TEST_CASE("phone: the confirm window is the phone's (default 60 s), not the gate's 0.2 s; one window per question") {
  CHECK(PhoneBridgeImpl::Options{}.confirm_timeout_s == 60.0);
  {  // answered after the gate's own per-attempt timeout (0.2 s here, 8 s in the app) is a valid Yes
    PhoneRig p;
    GateRig g(p);
    p.bo.confirm_timeout_s = 20;
    p.start();
    g.phone = p.bridge.get();
    const std::string id = p.submit("find the text files");
    const PhoneTurnView q = wait_state(*p.bridge, id, "confirm");
    REQUIRE(q.state == "confirm");
    std::this_thread::sleep_for(std::chrono::milliseconds(900));
    uint64_t ver = 0;
    CHECK(p.bridge->poll(id, 0, 0, ver).state == "confirm");  // still waiting
    CHECK(p.bridge->confirm(id, q.confirm_id, true));
    CHECK(wait_state(*p.bridge, id, "done").answer == "It is allowed.");
  }
  {  // the gate's second attempt does not wait a second window: total about one window, then No
    PhoneRig p;
    GateRig g(p);
    p.bo.confirm_timeout_s = 0.8;
    p.start();
    g.phone = p.bridge.get();
    const double t0 = monotonic_seconds();
    const std::string id = p.submit("find the text files");
    const PhoneTurnView v = wait_state(*p.bridge, id, "done", 8.0);
    CHECK(v.answer == max::app::kUnansweredLine);
    CHECK(monotonic_seconds() - t0 < 1.6);
  }
}

TEST_CASE("phone: cancelling while the gate waits for the phone declines at once") {
  PhoneRig p;
  GateRig g(p);
  p.start();
  g.phone = p.bridge.get();
  const std::string id = p.submit("find the text files");
  REQUIRE(wait_state(*p.bridge, id, "confirm").state == "confirm");
  p.bridge->cancel(id);
  CHECK(wait_state(*p.bridge, id, "cancelled", 8.0).state == "cancelled");
}

TEST_CASE("phone: a voice turn's gate questions stay on the speakers (the phone channel is off outside a phone turn)") {
  PhoneRig p;
  GateRig g(p);
  p.r.ears->wakes = {"find the text files"};
  p.r.ears->listens = {std::string("yes")};
  p.start();
  g.phone = p.bridge.get();
  CHECK_FALSE(p.bridge->gate_active());
  REQUIRE(wait_until([&] { return !p.r.brain->asked_copy().empty(); }));
  sleep_ms(300);
  CHECK_FALSE(p.bridge->gate_active());
  CHECK(wait_until([&] { return !g.spoken.empty(); }));  // asked "aloud" (to the gate's own say)
}

TEST_CASE("phone: answer audio is made on demand with Max's voice, only when voice_on_phone is on") {
  PhoneRig p;
  std::atomic<int> calls{0};
  p.bo.synthesize = [&](const std::string& t) {
    ++calls;
    return std::optional<std::vector<uint8_t>>(std::vector<uint8_t>{'R', 'I', 'F', 'F', static_cast<uint8_t>(t.size())});
  };
  p.r.brain->reply = [](const std::string&) { return std::vector<std::string>{"Hello there."}; };
  p.start();
  const std::string id = p.submit("hi");
  const PhoneTurnView v = wait_state(*p.bridge, id, "done");
  CHECK(v.has_audio);
  const auto wav = p.bridge->answer_audio(id);
  REQUIRE(wav.has_value());
  CHECK((*wav)[0] == 'R');
  CHECK(p.bridge->answer_audio(id).has_value());
  CHECK(calls == 1);  // cached
  CHECK_FALSE(p.bridge->answer_audio("nope").has_value());
}

TEST_CASE("phone: no audio when voice_on_phone is off or synthesis fails") {
  {
    PhoneRig p;
    p.bo.voice_on_phone = false;
    p.bo.synthesize = [](const std::string&) { return std::optional<std::vector<uint8_t>>(std::vector<uint8_t>{1}); };
    p.start();
    const std::string id = p.submit("hi");
    const PhoneTurnView v = wait_state(*p.bridge, id, "done");
    CHECK_FALSE(v.has_audio);
    CHECK_FALSE(p.bridge->answer_audio(id).has_value());
  }
  {
    PhoneRig p;
    p.bo.synthesize = [](const std::string&) { return std::optional<std::vector<uint8_t>>(); };
    p.start();
    const std::string id = p.submit("hi");
    CHECK(wait_state(*p.bridge, id, "done").has_audio);
    CHECK_FALSE(p.bridge->answer_audio(id).has_value());
    uint64_t ver = 0;
    CHECK_FALSE(p.bridge->poll(id, 0, 0, ver).has_audio);  // the phone falls back to its own voice
  }
}

TEST_CASE("phone: transcribe hands the samples to the speech model") {
  PhoneRig p;
  size_t got = 0;
  p.bo.transcribe = [&](const std::vector<float>& s) {
    got = s.size();
    return std::string("  open the pod bay doors ");
  };
  p.start();
  CHECK(p.bridge->transcribe(std::vector<float>(1600, 0.0f)) == "open the pod bay doors");
  CHECK(got == 1600);
  CHECK(p.bridge->transcribe({}).empty());
}

// ---- End to end: the real PhoneServer (TLS on 127.0.0.1) -> the real PhoneBridgeImpl -> MaxApp over the app fakes, with a real risk gate.
// Own test certificates and data folder (never the real Max ones), removed at the end.
namespace e2e {
namespace fs = std::filesystem;
using nlohmann::json;
using namespace max::ask;

struct Reply {
  int status = 0;
  std::string head, body;
  json j;
  std::string header(const std::string& n) const {
    const std::string key = "\r\n" + n + ": ";
    const size_t p = head.find(key);
    if (p == std::string::npos) return {};
    const size_t b = p + key.size();
    return head.substr(b, head.find("\r\n", b) - b);
  }
};

Reply tls_call(uint16_t port, const std::string& raw, const std::string& pin) {
  Reply out;
  SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_port = htons(port);
  inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
  DWORD tmo = 10000;
  setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tmo), sizeof tmo);
  if (connect(s, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) {
    closesocket(s);
    return out;
  }
  std::string all;
  {
    TlsStream tls(static_cast<uintptr_t>(s));
    std::string err;
    if (tls.connect(pin, 10, err)) {
      tls.write(raw);
      char buf[8192];
      for (int n; (n = tls.read(buf, sizeof buf, 10)) > 0;) all.append(buf, static_cast<size_t>(n));
    }
    tls.shutdown();
  }
  closesocket(s);
  if (all.rfind("HTTP/1.1 ", 0) == 0) out.status = std::stoi(all.substr(9, 3));
  const size_t p = all.find("\r\n\r\n");
  if (p != std::string::npos) {
    out.head = all.substr(0, p + 2);
    out.body = all.substr(p + 4);
    out.j = json::parse(out.body, nullptr, false);
  }
  return out;
}

struct Stack {
  PhoneRig p;
  std::unique_ptr<GateRig> g;
  PhoneCertOptions co;
  std::shared_ptr<PhoneCert> cert;
  fs::path dir;
  std::unique_ptr<PhonePairing> pairing;
  std::unique_ptr<PhoneServer> server;
  std::string token, pin;
  std::vector<std::string> synthesized;
  fs::path up;                                                   // the injected uploads folder (inside `dir`)
  std::mutex opened_mu;
  std::vector<std::pair<std::string, std::string>> opened;       // what the fake local tool was asked to run

  // `intents`: local intents on and the gate in the default (relaxed) profile, as in a real install; off for the older tests below.
  explicit Stack(bool intents = false) {
    const std::wstring pid = std::to_wstring(GetCurrentProcessId());
    dir = fs::temp_directory_path() / (L"max_phone_e2e_" + pid);
    fs::create_directories(dir);
    co.dir = dir;
    co.ca_key_name = L"Max-Phone-CA-E2ETEST-" + pid;
    co.leaf_key_name = L"Max-Phone-Leaf-E2ETEST-" + pid;
    co.ca_friendly = L"Max phone E2E TEST CA (safe to delete) " + pid;
    co.leaf_friendly = L"Max phone E2E TEST leaf (safe to delete) " + pid;
    co.ips = std::vector<uint32_t>{0x7F000001u};
    co.host = L"MAXE2E";
    std::string err;
    cert = PhoneCert::load_or_create(co, err);
    REQUIRE_MESSAGE(cert, err);
    pin = cert->leaf_sha256();
    g = std::make_unique<GateRig>(p, intents ? "relaxed" : "strict");
    p.bo.confirm_timeout_s = 1.2;
    p.bo.synthesize = [this](const std::string& t) -> std::optional<std::vector<uint8_t>> {
      synthesized.push_back(t);
      std::vector<uint8_t> w{'R', 'I', 'F', 'F', 36, 0, 0, 0, 'W', 'A', 'V', 'E'};
      w.resize(44, 0);
      return w;
    };
    p.bo.transcribe = [](const std::vector<float>& s) { return s.size() == 1600 ? std::string("what time is it") : std::string(); };
    p.r.brain->reply = [this](const std::string& q) {
      if (q.find("find") != std::string::npos) {
        const auto d = g->gate->authorize("Glob", nlohmann::ordered_json{{"pattern", q}});  // a Yes grants that very call for a while: every question differs
        return std::vector<std::string>{d.allow ? "It is allowed." : "It was not done."};
      }
      return std::vector<std::string>{"It is noon."};
    };
    up = dir / "Max uploads";
    p.r.cfg["app"]["local_intents"] = intents;
    p.r.opt.uploads_dir = [this] { return up; };
    p.r.opt.local_tool = [this](const std::string& tool, const nlohmann::ordered_json& input) {  // the real gate, a fake desktop
      LocalToolResult r;
      const auto d = g->gate->authorize("mcp__max__" + tool, input);
      r.allowed = d.allow;
      r.text = d.message;
      if (!d.allow) return r;
      std::lock_guard lk(opened_mu);
      opened.emplace_back(tool, input.dump());
      r.ok = true;
      return r;
    };
    p.start();
    g->phone = p.bridge.get();
    pairing = std::make_unique<PhonePairing>(dir);
    PhoneServerOptions o;
    o.port = 0;
    o.bind_ip = 0x7F000001;
    o.allow = {*parse_cidr("127.0.0.0/8")};
    o.loopback_ok = true;
    o.request_timeout_s = 5;
    o.rate_max = 1000;
    o.upload_dir = up;
    o.upload_min_free_bytes = 1 << 20;
    server = std::make_unique<PhoneServer>(*p.bridge, *pairing, cert, o);
    REQUIRE_MESSAGE(server->start(err), err);
  }
  ~Stack() {
    server.reset();
    if (p.bridge) p.bridge->close();
    cert.reset();
    PhoneCert::destroy(co);
    std::error_code ec;
    fs::remove_all(dir, ec);
  }
  Reply call(const std::string& raw) { return tls_call(server->port(), raw, pin); }
  Reply get(const std::string& path, bool auth = true, const std::string& host = "127.0.0.1:8780") {
    return call("GET " + path + " HTTP/1.1\r\nHost: " + host + "\r\n" + (auth ? "Authorization: Bearer " + token + "\r\n" : "") + "\r\n");
  }
  Reply post(const std::string& path, const std::string& body, const std::string& type = "application/json", bool auth = true) {
    return call("POST " + path + " HTTP/1.1\r\nHost: 127.0.0.1:8780\r\nOrigin: https://127.0.0.1:8780\r\n" + (auth ? "Authorization: Bearer " + token + "\r\n" : "") +
                "Content-Type: " + type + "\r\nContent-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body);
  }
  Reply upload(const std::string& name, const std::string& body, bool auth = true) {
    std::string enc;
    for (unsigned char c : name) enc += std::isalnum(c) ? std::string(1, static_cast<char>(c)) : std::format("%{:02X}", c);
    return call("POST /api/upload?name=" + enc + " HTTP/1.1\r\nHost: 127.0.0.1:8780\r\nOrigin: https://127.0.0.1:8780\r\n" +
                (auth ? "Authorization: Bearer " + token + "\r\n" : "") + "Content-Type: application/octet-stream\r\nContent-Length: " +
                std::to_string(body.size()) + "\r\n\r\n" + body);
  }
  json poll_until(const std::string& id, const std::string& state, double timeout_s = 8) {
    json v;
    uint64_t since = 0;
    const double end = monotonic_seconds() + timeout_s;
    while (monotonic_seconds() < end) {
      const Reply r = get("/api/turn/" + id + "?since=" + std::to_string(since) + "&wait=1000");
      if (r.status != 200) break;
      v = r.j;
      since = v["version"].get<uint64_t>();
      if (v["state"] == state) break;
    }
    return v;
  }
  std::string say(const std::string& text, int expect = 202) {
    const Reply r = post("/api/say", json{{"text", text}}.dump());
    REQUIRE_MESSAGE(r.status == expect, r.body);
    return expect == 202 ? r.j["turn_id"].get<std::string>() : std::string();
  }
};
}  // namespace e2e

TEST_CASE("phone e2e: TLS, assets, certificate chain, pairing, say, listen, audio over the wire") {
  e2e::Stack s;
  using namespace e2e;
  // web app + headers
  Reply r = s.get("/", false);
  REQUIRE(r.status == 200);
  CHECK(r.header("Content-Security-Policy").rfind("default-src 'self'; media-src 'self' blob:; img-src 'self' blob:; connect-src 'self'", 0) == 0);
  CHECK(r.header("X-Content-Type-Options") == "nosniff");
  CHECK(r.header("Access-Control-Allow-Origin").empty());
  CHECK(s.get("/app.js", false).status == 200);
  CHECK(s.get("/manifest.webmanifest", false).status == 200);
  // the CA the phone installs validates the leaf, and the leaf names 127.0.0.1
  r = s.get("/ca.cer", false);
  REQUIRE(r.status == 200);
  PCCERT_CONTEXT ca = CertCreateCertificateContext(X509_ASN_ENCODING, reinterpret_cast<const BYTE*>(r.body.data()), static_cast<DWORD>(r.body.size()));
  REQUIRE(ca);
  const BOOL chained = CryptVerifyCertificateSignatureEx(0, X509_ASN_ENCODING, CRYPT_VERIFY_CERT_SIGN_SUBJECT_CERT, const_cast<void*>(s.cert->leaf_context()),
                                                         CRYPT_VERIFY_CERT_SIGN_ISSUER_CERT, const_cast<void*>(static_cast<const void*>(ca)), 0, nullptr);
  CHECK(chained);
  CertFreeCertificateContext(ca);
  std::vector<uint32_t> ips;
  std::vector<std::wstring> dns;
  REQUIRE(cert_san(s.cert->leaf_context(), ips, dns));
  CHECK(std::find(ips.begin(), ips.end(), 0x7F000001u) != ips.end());
  // no code yet: pairing always fails; a wrong code, then the right one
  CHECK(s.post("/api/pair", R"({"code":"123456","name":"x"})", "application/json", false).status == 403);
  const std::string code = s.pairing->new_code();
  const std::string wrong = code == "000000" ? "000001" : "000000";
  CHECK(s.post("/api/pair", json{{"code", wrong}, {"name", "e2e phone"}}.dump(), "application/json", false).status == 403);
  r = s.post("/api/pair", json{{"code", code}, {"name", "e2e phone"}}.dump(), "application/json", false);
  REQUIRE(r.status == 200);
  s.token = r.j["token"].get<std::string>();
  CHECK(s.post("/api/pair", json{{"code", code}, {"name", "again"}}.dump(), "application/json", false).status == 403);  // single use
  CHECK(s.get("/api/status", false).status == 401);
  CHECK(s.get("/api/status").j["ready"] == true);
  // hostile requests
  CHECK(s.get("/api/status", true, "evil.example.com").status == 403);  // DNS rebinding
  CHECK(s.post("/api/say", std::string(9000, 'a')).status == 413);
  // say -> long poll -> done; the answer is not spoken on the PC
  std::string id = s.say("what time is it");
  json v = s.poll_until(id, "done");
  CHECK(v["state"] == "done");
  CHECK(v["answer"] == "It is noon.");
  CHECK(v["has_audio"] == true);
  CHECK(s.p.r.voice->texts().empty());
  r = s.get("/api/turn/" + id + "/audio");
  REQUIRE(r.status == 200);
  CHECK(r.header("Content-Type") == "audio/wav");
  CHECK(r.body.rfind("RIFF", 0) == 0);
  // listen: PCM16 body (100 ms of silence) -> fake STT -> turn
  r = s.post("/api/listen", std::string(3200, '\0'), "audio/L16; rate=16000");
  REQUIRE(r.status == 202);
  CHECK(r.j["heard"] == "what time is it");
  CHECK(s.poll_until(r.j["turn_id"].get<std::string>(), "done")["answer"] == "It is noon.");
  CHECK(s.post("/api/listen", std::string(6400, '\0'), "audio/L16; rate=16000").status == 422);  // nothing heard
  CHECK(s.post("/api/listen", std::string(3201, '\0'), "audio/L16; rate=16000").status == 400);   // odd sample count
  CHECK(s.call("POST /api/listen HTTP/1.1\r\nHost: 127.0.0.1:8780\r\nAuthorization: Bearer " + s.token +
               "\r\nContent-Type: audio/L16; rate=16000\r\nContent-Length: 2097152\r\n\r\n").status == 413);  // refused before the body is read
  // Siri route: one synchronous call through the real bridge returns the answer text and Max's own voice
  r = s.post("/api/ask", json{{"text", "what time is it"}}.dump());
  REQUIRE(r.status == 200);
  CHECK(r.j["state"] == "done");
  CHECK(r.j["answer"] == "It is noon.");
  REQUIRE(r.j.contains("audio_path"));
  r = s.get(r.j["audio_path"].get<std::string>());
  CHECK(r.status == 200);
  CHECK(r.header("Content-Type") == "audio/wav");
  CHECK(!r.header("Content-Length").empty());
  CHECK(s.post("/api/ask", json{{"text", "hi"}}.dump(), "application/json", false).status == 401);
  // one at a time (409), cancel
  s.p.r.brain->first_delay_ms = 5000;
  id = s.say("do something slow");
  s.say("another", 409);
  CHECK(s.post("/api/cancel", json{{"turn_id", id}}.dump(), "application/json", false).status == 401);  // cancel needs the token
  CHECK(s.post("/api/cancel", json{{"turn_id", id}}.dump()).status == 200);
  CHECK(s.poll_until(id, "cancelled")["state"] == "cancelled");
  s.p.r.brain->first_delay_ms = 0;
  CHECK(wait_until([&] { return s.post("/api/say", R"({"text":"again"})").status == 202; }));
}

TEST_CASE("phone e2e: a risk-gate question is answered on the phone over the wire: yes, no, stale id, timeout") {
  e2e::Stack s;
  using namespace e2e;
  s.token = [&] {
    const PairResult pr = s.pairing->redeem(s.pairing->new_code(), "e2e phone");
    REQUIRE(pr.ok);
    return pr.token;
  }();
  auto ask_and_wait = [&](const char* what) {
    const std::string id = s.say(std::string("find the ") + what + " files");
    json q = s.poll_until(id, "confirm");
    INFO(what << " " << q.dump());
    REQUIRE(q["state"] == "confirm");
    CHECK(q["confirm_question"].get<std::string>().rfind("Heads up, ", 0) == 0);
    return std::pair<std::string, json>(id, q);
  };
  {  // yes
    auto [id, q] = ask_and_wait("yes");
    CHECK(s.post("/api/confirm", json{{"turn_id", id}, {"confirm_id", "stale"}, {"yes", true}}.dump()).status == 404);
    CHECK(s.post("/api/confirm", json{{"turn_id", id}, {"confirm_id", q["confirm_id"]}, {"yes", true}}.dump(), "application/json", false).status == 401);
    CHECK(s.post("/api/confirm", json{{"turn_id", id}, {"confirm_id", q["confirm_id"]}, {"yes", true}}.dump()).status == 200);
    CHECK(s.poll_until(id, "done")["answer"] == "It is allowed.");
    CHECK(s.post("/api/confirm", json{{"turn_id", id}, {"confirm_id", q["confirm_id"]}, {"yes", true}}.dump()).status == 404);  // closed
  }
  {  // no
    auto [id, q] = ask_and_wait("no");
    CHECK(s.post("/api/confirm", json{{"turn_id", id}, {"confirm_id", q["confirm_id"]}, {"yes", false}}.dump()).status == 200);
    CHECK(s.poll_until(id, "done")["answer"] == "It was not done.");
  }
  {  // no answer: No (never an allow), after one window
    auto [id, q] = ask_and_wait("timeout");
    const json v = s.poll_until(id, "done", 10);
    CHECK(v["state"] == "done");
    CHECK(v["answer"] == max::app::kUnansweredLine);
    CHECK(s.post("/api/confirm", json{{"turn_id", id}, {"confirm_id", q["confirm_id"]}, {"yes", true}}.dump()).status == 404);  // a late Yes is refused
  }
  CHECK(s.p.r.voice->texts().empty());
  CHECK(s.g->spoken.empty());
}

TEST_CASE("phone e2e: photos upload over TLS, are saved byte for byte, and \"open my uploads folder\" opens that folder through the gate") {
  e2e::Stack s(true);
  using namespace e2e;
  s.token = [&] {
    const PairResult pr = s.pairing->redeem(s.pairing->new_code(), "e2e phone");
    REQUIRE(pr.ok);
    return pr.token;
  }();
  std::mt19937 rng(42);
  auto photo = [&](const std::string& head, size_t n) {
    std::string b = head;
    while (b.size() < n) b.push_back(static_cast<char>(rng() & 0xFF));
    return b;
  };
  const std::string jpg = photo("\xFF\xD8\xFF\xE0\x00\x10JFIF", 400000), png = photo("\x89PNG\r\n\x1A\n", 90000);
  CHECK(s.upload("IMG_1.JPG", jpg, false).status == 401);
  CHECK(!fs::exists(s.up));
  Reply r = s.upload("IMG_1.JPG", jpg);
  REQUIRE(r.status == 201);
  CHECK(r.j["saved"] == "IMG_1.jpg");
  CHECK(r.j["bytes"] == jpg.size());
  r = s.upload("Beach day.png", png);
  REQUIRE(r.status == 201);
  CHECK(r.j["saved"] == "Beach day.png");
  CHECK(s.upload("notes.exe", "MZ" + std::string(2000, 'x')).status == 415);
  auto slurp = [](const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), {});
  };
  CHECK(slurp(s.up / "IMG_1.jpg") == jpg);
  CHECK(slurp(s.up / "Beach day.png") == png);
  size_t files = 0;
  for ([[maybe_unused]] const auto& e : fs::directory_iterator(s.up)) ++files;
  CHECK(files == 2);

  // the phone asks for the folder: a local intent, the (fake) desktop is asked to open it, the answer comes back
  const std::string id = s.say("open my uploads folder");
  const json v = s.poll_until(id, "done");
  CHECK(v["state"] == "done");
  CHECK(v["answer"] == "Opened your uploads folder.");
  CHECK(s.p.r.brain->asked_copy().empty());  // no model call
  std::lock_guard lk(s.opened_mu);
  REQUIRE(s.opened.size() == 1);
  CHECK(s.opened[0].first == "desktop_open_app");
  CHECK(fs::path(json::parse(s.opened[0].second)["target"].get<std::string>()) == s.up);
}

// ------------------------------------------------------------------------------------------ never stuck on "thinking"

namespace {
bool settles_idle(Rig& r, double timeout_s = 5.0) {
  return wait_until(
      [&] {
        const auto s = r.state_names();
        return !s.empty() && s.back() == "idle" && r.app->state() == State::Idle;
      },
      timeout_s);
}
}  // namespace

TEST_CASE("phone: a hung model is killed by the watchdog; the phone gets an answer and Max is idle and usable again") {
  PhoneRig p;
  p.r.cfg["app"]["turn_watchdog_s"] = 0.4;
  p.r.cfg["app"]["turn_kill_grace_s"] = 0.2;
  p.r.brain->hang = true;
  p.r.brain->hang_ignores_interrupt = true;  // the CLI does not even answer the interrupt: only killing it ends the turn
  p.start();
  const double t0 = monotonic_seconds();
  const std::string id = p.submit("what is the weather");
  const PhoneTurnView v = wait_state(*p.bridge, id, "done", 15.0);
  CHECK(v.state == "done");
  CHECK(v.answer.find("took too long") != std::string::npos);
  CHECK(monotonic_seconds() - t0 < 10.0);
  CHECK(p.r.brain->kill_calls >= 1);
  CHECK(settles_idle(p.r));
  p.r.brain->hang = false;  // the next request gets a fresh session and an answer
  const std::string id2 = p.submit("and now");
  const PhoneTurnView v2 = wait_state(*p.bridge, id2, "done");
  CHECK(v2.answer == "Okay then.");
  CHECK(settles_idle(p.r));
}

TEST_CASE("voice: a hung model is cancelled by the watchdog, the owner is told, and Max goes back to idle") {
  Rig r;
  r.cfg["app"]["turn_watchdog_s"] = 0.4;
  r.cfg["app"]["turn_kill_grace_s"] = 0.2;
  r.brain->hang = true;
  r.brain->hang_ignores_interrupt = true;
  r.ears->wakes = {"what is the weather"};
  r.start();
  REQUIRE(wait_until([&] { return !r.voice->texts().empty(); }, 15.0));
  CHECK(r.voice->texts()[0].find("took too long") != std::string::npos);
  CHECK(r.brain->kill_calls >= 1);
  CHECK(settles_idle(r));
}

TEST_CASE("phone: cancelling a model that is thinking ends the turn and leaves Max idle") {
  PhoneRig p;
  p.r.brain->hang = true;  // answers the interrupt
  p.start();
  const std::string id = p.submit("think about it");
  REQUIRE(wait_until([&] { return !p.r.brain->asked_copy().empty(); }));
  sleep_ms(80);
  p.bridge->cancel(id);
  CHECK(wait_state(*p.bridge, id, "cancelled", 5.0).state == "cancelled");
  CHECK(settles_idle(p.r));
}

TEST_CASE("phone: a model that throws ends the phone turn, and Max is idle") {
  PhoneRig p;
  p.r.brain->throw_in_ask = true;
  p.start();
  const std::string id = p.submit("this will fail");
  const PhoneTurnView v = wait_state(*p.bridge, id, "done", 5.0);
  CHECK((v.state == "done" || v.state == "error"));
  CHECK_FALSE(v.answer.empty());
  CHECK(settles_idle(p.r));
}

TEST_CASE("phone: a silent local command (\"stop\") does not leave the window on \"thinking\"") {
  PhoneRig p;
  p.start();
  const std::string id = p.submit("stop");
  CHECK(wait_state(*p.bridge, id, "done").state == "done");
  CHECK(settles_idle(p.r));  // the answer showed "thinking" after it; nothing changed the state, so only the final idle clears it
}

TEST_CASE("phone: a phone request during a voice turn waits its turn; both are answered and Max ends idle") {
  PhoneRig p;
  p.r.brain->first_delay_ms = 400;
  p.r.ears->wakes = {"what time is it"};
  p.start();
  REQUIRE(wait_until([&] { return p.r.brain->asked_copy().size() == 1; }));  // the voice turn is running
  const std::string id = p.submit("and what is the date");
  const PhoneTurnView v = wait_state(*p.bridge, id, "done", 15.0);
  CHECK(v.state == "done");
  CHECK(v.answer == "Okay then.");
  REQUIRE(wait_until([&] { return !p.r.voice->texts().empty(); }));
  CHECK(p.r.voice->texts()[0] == "Okay then.");  // the voice turn was answered aloud
  CHECK(p.r.brain->asked_copy().size() == 2);
  CHECK(settles_idle(p.r));
  std::string why;
  CHECK(p.bridge->submit("one more", "test phone", why).has_value());  // nothing is left busy
}

TEST_CASE("phone: a request that waits too long behind a voice conversation gets a clear busy answer, not endless Thinking") {
  PhoneRig p;
  p.bo.queue_timeout_s = 0.3;
  p.r.brain->first_delay_ms = 2500;  // a slow voice turn
  p.r.ears->wakes = {"tell me something long"};
  p.start();
  REQUIRE(wait_until([&] { return p.r.brain->asked_copy().size() == 1; }));
  const std::string id = p.submit("hello from the phone");
  const PhoneTurnView v = wait_state(*p.bridge, id, "error", 10.0);
  CHECK(v.state == "error");
  CHECK(v.error.find("busy") != std::string::npos);
  REQUIRE(wait_until([&] { return !p.r.voice->texts().empty(); }, 15.0));  // the voice turn was not disturbed
  p.r.brain->first_delay_ms = 0;
  REQUIRE(settles_idle(p.r, 10.0));
  const std::string id2 = p.submit("now it is free");
  CHECK(wait_state(*p.bridge, id2, "done").state == "done");
  CHECK(p.r.brain->asked_copy().size() == 2);  // the dropped request never reached the model
}
