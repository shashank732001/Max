// maxapp: GateAuthorizer (the adapter of the C++ RiskGate to max::brain::Authorizer) against the scripted fake CLI
// (max_fake_claude.exe): allow, confirm-yes, confirm-no, silence, repeat-phrase, deny, gate exception => deny.
// The gate port is NOT approved for real tool execution: these tests only exercise the adapter with scripted calls.
#include <doctest/doctest.h>

#include <atomic>
#include <deque>
#include <fstream>
#include <thread>
#include "desktop/ui_automation.hpp"

#include "app/gate_authorizer.hpp"
#include "brain/brain.hpp"
#include "brain/messages.hpp"
#include "core/log.hpp"
#include "core/util.hpp"
#include "testutil.hpp"

using namespace max;
using namespace max::app;
using namespace max::brain;
using nlohmann::json;
namespace fs = std::filesystem;
using maxtest::TempDir;

namespace {
json expect(const std::string& what, const std::string& save = {}) {
  json s = {{"expect", what}};
  if (!save.empty()) s["save"] = save;
  return s;
}
json send(json j) { return json{{"send", std::move(j)}}; }
json handshake() {
  return json::array({expect("control_request:initialize", "init"),
                      send({{"type", "control_response"},
                            {"response", {{"subtype", "success"},
                                          {"request_id", "$init"},
                                          {"response", {{"hook_on_failure_supported", true}, {"hooks_applied", true}}}}}})});
}
json cat(json a, const json& b) {
  for (const auto& x : b) a.push_back(x);
  return a;
}
json result_ok() {
  return send({{"type", "result"}, {"subtype", "success"}, {"is_error", false}, {"duration_ms", 1}, {"duration_api_ms", 1}, {"num_turns", 1},
               {"result", "ok"}, {"session_id", "sess-1"}, {"terminal_reason", "completed"}});
}
json hook_request(const std::string& id, const std::string& tool, json input) {
  return send({{"type", "control_request"}, {"request_id", id},
               {"request", {{"subtype", "hook_callback"}, {"callback_id", "hook_0"},
                            {"input", {{"hook_event_name", "PreToolUse"}, {"tool_name", tool}, {"tool_input", std::move(input)}}}, {"tool_use_id", "tu1"}}}});
}

struct Fake {
  TempDir dir;
  fs::path script = dir.path / "script.json", log = dir.path / "log.jsonl", counter = dir.path / "counter.txt", cwd = dir.path / "cwd";
  Fake() { fs::create_directories(cwd); }
  void set(const json& steps) { std::ofstream(script, std::ios::binary) << steps.dump(); }
  BrainConfig config() const {
    BrainConfig c;
    c.cli_path = fs::path(FAKE_CLAUDE_PATH);
    c.cwd = cwd;
    c.system_prompt_override = "test prompt";
    c.turn_timeout_s = 30;
    c.gate_timeout_s = 30;
    c.extra_env = {{"MAX_FAKE_SCRIPT", script.string()}, {"MAX_FAKE_LOG", log.string()}, {"MAX_FAKE_COUNTER", counter.string()}};
    return c;
  }
  json response_for(const std::string& id) const {
    std::ifstream in(log, std::ios::binary);
    for (std::string l; std::getline(in, l);) {
      json j = json::parse(l, nullptr, false);
      if (j.is_discarded()) continue;
      if (j.contains("in") && j["in"].value("type", "") == "control_response" && j["in"]["response"].value("request_id", "") == id)
        return j["in"]["response"];
    }
    return json();
  }
  json decision(const std::string& id) const {
    json r = response_for(id);
    return r.is_null() ? json() : r["response"]["hookSpecificOutput"];
  }
};

/// One gate adapter wired to scripted say / listen / chime callbacks and a plain mutex as the dialog lock.
struct Rig {
  std::mutex dialog;
  std::vector<std::string> said, chimes;
  std::deque<std::optional<std::string>> replies;
  std::vector<double> listen_timeouts;
  std::vector<json> audit;
  std::vector<bool> lock_held_at_say;
  std::deque<std::string> words = {"amber", "anchor", "amber", "anchor"};
  std::mutex mu;
  std::shared_ptr<GateAuthorizer> gate;

  std::optional<gate::Fg> fg;
  std::vector<std::string> events;
  int listen_delay_ms = 0;
  std::atomic<int> unanswered{0};
  std::function<UiCheckResult(const std::string&, const json&)> ui_check;

  explicit Rig(bool repeat_challenge_fixed = true, const char* profile = "strict", bool ask_mode = false, double budget_s = 40.0) {
    GateDeps d;
    d.dialog_budget_s = budget_s;
    d.unanswered = [this] { ++unanswered; };
    d.say = [this](const std::string& t) {
      std::lock_guard lk(mu);
      said.push_back(t);
      lock_held_at_say.push_back(!dialog.try_lock() ? true : (dialog.unlock(), false));
    };
    d.listen = [this](double timeout) -> std::optional<std::string> {
      std::lock_guard lk(mu);
      listen_timeouts.push_back(timeout);
      events.push_back("listen_start");
      if (listen_delay_ms > 0) { mu.unlock(); std::this_thread::sleep_for(std::chrono::milliseconds(listen_delay_ms)); mu.lock(); }
      events.push_back("listen_end");
      if (replies.empty()) return std::nullopt;
      auto r = std::move(replies.front());
      replies.pop_front();
      return r;
    };
    d.chime = [this](const std::string& k) {
      std::lock_guard lk(mu);
      chimes.push_back(k);
    };
    d.audit = [this](const gate::Json& r) {
      std::lock_guard lk(mu);
      audit.push_back(json::parse(r.dump()));
    };
    d.dialog_lock = &dialog;
    d.foreground = [this]() { return fg; };
    d.ui_check = [this](const std::string& t, const json& i) { return ui_check ? ui_check(t, i) : UiCheckResult{}; };
    if (repeat_challenge_fixed)
      d.choice = [this]() -> std::string {
        std::lock_guard lk(mu);
        std::string w = words.empty() ? "zebra" : words.front();
        if (!words.empty()) words.pop_front();
        return w;
      };
    Json cfg = config_defaults();
    gate::PolicyContext ctx = make_policy_context(cfg, "C:\\Users\\nobody\\max", "C:\\Users\\nobody");
    ctx.home = "C:\\Users\\nobody";
    ctx.profile = profile;
    ctx.block_ask = ask_mode;
    if (std::string(profile) == "strict") ctx.extra_confirm_tools = {"Glob"};
    gate = std::make_shared<GateAuthorizer>(ctx, d, 0.2);
  }
};

void ask_once(Brain& b) { b.ask("hi", [](const std::string&) {}); }

const json kReadOk = {{"file_path", "C:\\Users\\nobody\\Documents\\notes.txt"}};
const json kReadVault = {{"file_path", "C:\\Users\\nobody\\max\\data\\vault.key"}};
const json kGlob = {{"pattern", "*.txt"}};
const json kRecursiveDelete = {{"command", "Remove-Item 'C:\\Users\\nobody\\zz_check' -Recurse -Force"}};

/// A throwing engine: what the adapter must turn into a denial.
struct Throwing final : GateAuthorizer {
  using GateAuthorizer::GateAuthorizer;
  std::pair<bool, std::string> run_gate(const std::string&, const gate::Json&) override { throw std::runtime_error("boom with secret-token-123"); }
};
}  // namespace

TEST_CASE("gate adapter: allow -> the model's call goes ahead with no prompt") {
  Fake f;
  f.set(cat(handshake(), json::array({expect("user"), hook_request("cli_1", "Read", kReadOk), expect("control_response"), result_ok()})));
  Rig r;
  Brain b(f.config(), r.gate, nullptr);
  ask_once(b);
  CHECK(f.decision("cli_1")["permissionDecision"] == "allow");
  CHECK(r.said.empty());
  CHECK(r.chimes.empty());
  CHECK(r.gate->home_dir() == "C:\\Users\\nobody");
}

TEST_CASE("gate adapter: deny -> blocked, announced aloud, reason reaches the model, audit record written") {
  Fake f;
  f.set(cat(handshake(), json::array({expect("user"), hook_request("cli_1", "Read", kReadVault), expect("control_response"), result_ok()})));
  Rig r;
  Brain b(f.config(), r.gate, nullptr);
  ask_once(b);
  const json d = f.decision("cli_1");
  CHECK(d["permissionDecision"] == "deny");
  CHECK_FALSE(d["permissionDecisionReason"].get<std::string>().empty());
  REQUIRE(r.said.size() == 1);
  CHECK(r.said[0].rfind("Nah, not touching that one:", 0) == 0);
  CHECK(r.lock_held_at_say[0]);  // the dialog lock was held while the gate spoke
  CHECK(r.chimes == std::vector<std::string>{"error"});
  REQUIRE_FALSE(r.audit.empty());
  CHECK(r.audit.back()["ev"] == "gate");
  CHECK(r.audit.back()["decision"] == "DENY");
}

TEST_CASE("gate adapter: confirm-yes allows; the same call again in the turn needs no second prompt (grant)") {
  Fake f;
  f.set(cat(handshake(), json::array({expect("user"), hook_request("cli_1", "Glob", kGlob), expect("control_response"),
                                      hook_request("cli_2", "Glob", kGlob), expect("control_response"), result_ok()})));
  Rig r;
  r.replies = {std::string("Yes, go ahead")};
  Brain b(f.config(), r.gate, nullptr);
  ask_once(b);
  CHECK(f.decision("cli_1")["permissionDecision"] == "allow");
  CHECK(f.decision("cli_2")["permissionDecision"] == "allow");
  REQUIRE(r.said.size() == 1);
  CHECK(r.said[0].rfind("Heads up, ", 0) == 0);
  CHECK(r.said[0].find("Yes or no") != std::string::npos);
  CHECK(r.chimes == std::vector<std::string>{"confirm"});
  CHECK(r.lock_held_at_say[0]);
  // after clear_grants (shutdown) it would ask again
  r.gate->clear_grants();
  CHECK_FALSE(r.dialog.try_lock() == false);  // the lock is free again
  r.dialog.unlock();
}

TEST_CASE("gate adapter: confirm-no denies with the 'user declined' reason") {
  Fake f;
  f.set(cat(handshake(), json::array({expect("user"), hook_request("cli_1", "Glob", kGlob), expect("control_response"), result_ok()})));
  Rig r;
  r.replies = {std::string("no")};
  Brain b(f.config(), r.gate, nullptr);
  ask_once(b);
  const json d = f.decision("cli_1");
  CHECK(d["permissionDecision"] == "deny");
  CHECK(d["permissionDecisionReason"].get<std::string>().find("declined") != std::string::npos);
}

TEST_CASE("gate adapter: silence (nothing heard) is a denial, never an allow") {
  Fake f;
  f.set(cat(handshake(), json::array({expect("user"), hook_request("cli_1", "Glob", kGlob), expect("control_response"), result_ok()})));
  Rig r;  // no replies: listen() returns nothing every time
  Brain b(f.config(), r.gate, nullptr);
  ask_once(b);
  CHECK(f.decision("cli_1")["permissionDecision"] == "deny");
  CHECK_FALSE(r.listen_timeouts.empty());
  CHECK(r.listen_timeouts[0] == doctest::Approx(0.2));
}

TEST_CASE("gate adapter: a dangerous action needs the spoken challenge phrase, and the phrase stays out of the audit trail") {
  {
    Fake f;
    f.set(cat(handshake(), json::array({expect("user"), hook_request("cli_1", "PowerShell", kRecursiveDelete), expect("control_response"), result_ok()})));
    Rig r;
    r.replies = {std::string("amber anchor")};
    Brain b(f.config(), r.gate, nullptr);
    ask_once(b);
    REQUIRE_FALSE(r.said.empty());
    CHECK(r.said[0].find("To confirm, say: amber anchor.") != std::string::npos);
    CHECK(f.decision("cli_1")["permissionDecision"] == "allow");
    for (const auto& rec : r.audit) CHECK(rec.dump().find("amber anchor") == std::string::npos);
  }
  {  // a wrong phrase
    Fake f;
    f.set(cat(handshake(), json::array({expect("user"), hook_request("cli_1", "PowerShell", kRecursiveDelete), expect("control_response"), result_ok()})));
    Rig r;
    r.replies = {std::string("yes please"), std::string("sure do it")};
    Brain b(f.config(), r.gate, nullptr);
    ask_once(b);
    CHECK(f.decision("cli_1")["permissionDecision"] == "deny");
  }
}

TEST_CASE("gate adapter: an exception inside the gate is a denial, with no tool input or exception text in the reason") {
  Fake f;
  f.set(cat(handshake(), json::array({expect("user"), hook_request("cli_1", "Read", kReadOk), expect("control_response"), result_ok()})));
  GateDeps d;
  d.say = [](const std::string&) {};
  d.listen = [](double) -> std::optional<std::string> { return std::nullopt; };
  d.audit = [](const gate::Json&) {};
  Json cfg = config_defaults();
  auto thrower = std::make_shared<Throwing>(make_policy_context(cfg, "C:\\Users\\nobody\\max", "C:\\Users\\nobody"), d);
  Brain b(f.config(), thrower, nullptr);
  ask_once(b);
  const json dec = f.decision("cli_1");
  CHECK(dec["permissionDecision"] == "deny");
  const std::string reason = dec["permissionDecisionReason"];
  CHECK(reason == kMsgGateError);
  CHECK(reason.find("secret-token") == std::string::npos);
  // called directly too
  auto a = thrower->authorize("Read", kReadOk);
  CHECK_FALSE(a.allow);
  CHECK(a.message == kMsgGateError);
}

TEST_CASE("gate adapter: a failing audit write fails closed for calls that need a decision") {
  GateDeps d;
  std::vector<std::string> said;
  d.say = [&](const std::string& t) { said.push_back(t); };
  d.listen = [](double) -> std::optional<std::string> { return std::string("yes"); };
  d.audit = [](const gate::Json&) { throw std::runtime_error("disk full"); };
  Json cfg = config_defaults();
  gate::PolicyContext ctx = make_policy_context(cfg, "C:\\Users\\nobody\\max", "C:\\Users\\nobody");
  ctx.profile = "strict";
  ctx.extra_confirm_tools = {"Glob"};
  GateAuthorizer g(ctx, d, 0.2);
  CHECK_FALSE(g.authorize("Glob", kGlob).allow);
}

TEST_CASE("gate adapter: begin_turn, clear_grants and approved_hwnd are callable and safe on a fresh gate") {
  Rig r;
  r.gate->begin_turn();
  r.gate->clear_grants();
  CHECK_FALSE(r.gate->approved_hwnd("mcp__max__desktop_click", json{{"x", 1}}).has_value());
}

namespace {
/// Starts a confirmation that is slow to hear back (Glob asks in the strict profile) and waits until the gate is listening.
std::thread start_slow_confirmation(Rig& r, std::atomic<bool>& allowed, std::atomic<bool>& finished) {
  r.listen_delay_ms = 700;
  std::thread t([&] {
    allowed = r.gate->authorize("Glob", nlohmann::ordered_json::parse(kGlob.dump())).allow;
    finished = true;
  });
  for (int i = 0; i < 400; ++i) {
    {
      std::lock_guard lk(r.mu);
      if (!r.events.empty()) break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return t;
}
}  // namespace

TEST_CASE("gate adapter: a new turn never waits behind a running confirmation, and the stale one ends the turn of nobody") {
  Rig r;
  std::atomic<bool> allowed{true}, finished{false};
  std::thread t = start_slow_confirmation(r, allowed, finished);
  const auto t0 = std::chrono::steady_clock::now();
  r.gate->begin_turn();  // the owner starts the next turn while the old question is still open
  r.gate->clear_grants();
  const auto waited = std::chrono::steady_clock::now() - t0;
  CHECK(waited < std::chrono::milliseconds(300));  // returned at once, not after the 700 ms listen
  CHECK_FALSE(finished.load());
  t.join();
  CHECK_FALSE(allowed.load());       // the stale confirmation is a denial
  CHECK(r.unanswered.load() == 0);   // ... that did not say "I didn't catch that" nor end the (newer) turn
  CHECK(r.said.size() == 1);         // only the question itself was spoken
  CHECK(r.dialog.try_lock());        // the dialogue lock was given back
  r.dialog.unlock();
  // The next turn's call is judged normally and is not blocked.
  CHECK(r.gate->authorize("Read", nlohmann::ordered_json::parse(kReadOk.dump())).allow);
}

TEST_CASE("gate adapter: cancel_pending ends a confirmation nobody waits for without ending a turn") {
  Rig r;
  std::atomic<bool> allowed{true}, finished{false};
  std::thread t = start_slow_confirmation(r, allowed, finished);
  r.gate->cancel_pending();
  t.join();
  CHECK_FALSE(allowed.load());
  CHECK(r.unanswered.load() == 0);
  CHECK(r.said.size() == 1);
}

TEST_CASE("gate adapter: an unanswered confirmation of the current turn still ends that turn") {
  Rig r;  // nothing is heard: the gate asks twice and gives up
  CHECK_FALSE(r.gate->authorize("Glob", nlohmann::ordered_json::parse(kGlob.dump())).allow);
  CHECK(r.unanswered.load() == 1);
}

TEST_CASE("gate adapter: policy context comes from the config (profile, allow_security_changes, extra_confirm_tools)") {
  Json cfg = config_defaults();
  cfg["gate"]["profile"] = "strict";
  cfg["gate"]["allow_security_changes"] = true;
  cfg["gate"]["extra_confirm_tools"] = nlohmann::json::array({"WebFetch"});
  auto c = make_policy_context(cfg, "C:\\m", "C:\\w");
  CHECK(c.profile == "strict");
  CHECK(c.allow_security_changes);
  CHECK(c.extra_confirm_tools == std::vector<std::string>{"WebFetch"});
  CHECK(c.max_root == "C:\\m");
  CHECK(c.cwd == "C:\\w");
  Json none = config_defaults();
  none["gate"].erase("profile");
  CHECK(make_policy_context(none, "C:\\m", "").profile == "relaxed");  // a missing key means relaxed, like Python
  none["gate"]["profile"] = "bogus";
  CHECK(make_policy_context(none, "C:\\m", "").profile == "strict");   // an unknown value means strict
}

// ------------------------------------------------------------------------------------------ key order (the CLI's order)

namespace {
/// Records the key order of every input the gate receives; always denies.
struct KeyCapture final : GateAuthorizer {
  using GateAuthorizer::GateAuthorizer;
  std::vector<std::string> keys;
  std::pair<bool, std::string> run_gate(const std::string&, const gate::Json& in) override {
    keys.clear();
    for (auto it = in.begin(); it != in.end(); ++it) keys.push_back(it.key());
    return {false, "captured"};
  }
};

/// Allows every call and asks for the home-folder pin (the session rewrites shell commands on top of it).
struct AllowAndPin final : brain::Authorizer {
  AuthDecision authorize(const std::string&, const nlohmann::ordered_json&) override { return AuthDecision{true, {}, std::nullopt}; }
  std::string home_dir() const override { return "C:/w"; }
};

const char* const kUnsortedRequest =
    R"({"type":"control_request","request_id":"cli_1","request":{"subtype":"hook_callback","callback_id":"hook_0",)"
    R"("input":{"hook_event_name":"PreToolUse","tool_name":"PowerShell","tool_input":{"timeout":5000,"command":"Get-Date","description":"d","zeta":1,"alpha":2}},)"
    R"("tool_use_id":"tu1"}})";
const std::vector<std::string> kUnsortedKeys = {"timeout", "command", "description", "zeta", "alpha"};
}  // namespace

TEST_CASE("key order: the gate receives the tool input keys in the order the CLI sent them (not sorted)") {
  GateDeps d;
  d.say = [](const std::string&) {};
  d.listen = [](double) -> std::optional<std::string> { return std::nullopt; };
  d.audit = [](const gate::Json&) {};
  const nlohmann::ordered_json in = nlohmann::ordered_json::parse(
      R"({"timeout":5000,"command":"Get-Date","description":"d","zeta":1,"alpha":2})");
  auto direct = std::make_shared<KeyCapture>(make_policy_context(config_defaults(), "C:\\m", "C:\\w"), d, 0.2);
  CHECK_FALSE(direct->authorize("PowerShell", in).allow);
  CHECK(direct->keys == kUnsortedKeys);

  // through the session: the raw bytes of the control request are not re-sorted on the way to the gate
  Fake f;
  f.set(cat(handshake(), json::array({expect("user"), json{{"send_raw", kUnsortedRequest}}, expect("control_response"), result_ok()})));
  auto viaCli = std::make_shared<KeyCapture>(make_policy_context(config_defaults(), "C:\\m", "C:\\w"), d, 0.2);
  Brain b(f.config(), viaCli, nullptr);
  ask_once(b);
  CHECK(viaCli->keys == kUnsortedKeys);
  CHECK(f.decision("cli_1")["permissionDecision"] == "deny");
}

TEST_CASE("key order: updatedInput for a shell call keeps the key order (the pin only changes the command)") {
  Fake f;
  f.set(cat(handshake(), json::array({expect("user"), json{{"send_raw", kUnsortedRequest}}, expect("control_response"), result_ok()})));
  Brain b(f.config(), std::make_shared<AllowAndPin>(), nullptr);
  ask_once(b);
  std::ifstream in(f.log, std::ios::binary);
  std::string all;  // the exact bytes the CLI received (the log keeps them in "raw")
  for (std::string l; std::getline(in, l);) {
    json j = json::parse(l, nullptr, false);
    if (!j.is_discarded() && j.contains("raw") && j["raw"].is_string()) all += j["raw"].get<std::string>() + "\n";
  }
  CHECK(all.find(R"("updatedInput":{"timeout":5000,"command":"Set-Location -LiteralPath 'C:/w'; Get-Date","description":"d","zeta":1,"alpha":2})") !=
        std::string::npos);
}

// ------------------------------------------------------------------------------------------ the wired path (relaxed profile, real gate)

namespace {
json assistant_text(const std::string& t) {
  return send({{"type", "assistant"}, {"message", {{"content", json::array({{{"type", "text"}, {"text", t}}})}}}});
}
const json kDeleteDownload = {{"command", "Remove-Item 'C:\\Users\\nobody\\Downloads\\old.zip'"}};
json run_one(Fake& f, Rig& r, const std::string& tool, json input) {
  f.set(cat(handshake(), json::array({expect("user"), hook_request("cli_1", tool, std::move(input)), expect("control_response"), result_ok()})));
  Brain b(f.config(), r.gate, nullptr);
  b.ask("hi", [](const std::string&) {});
  return f.decision("cli_1");
}
}  // namespace

TEST_CASE("wired: an allowed shell call is pinned to the working folder (updatedInput) and asks nothing") {
  Fake f;
  Rig r(true, "relaxed");
  const json d = run_one(f, r, "PowerShell", {{"command", "Get-Date"}});
  CHECK(d["permissionDecision"] == "allow");
  REQUIRE(d.contains("updatedInput"));
  CHECK(d["updatedInput"]["command"].get<std::string>().rfind("Set-Location -LiteralPath", 0) == 0);
  CHECK(r.said.empty());
}

TEST_CASE("wired: a delete asks aloud; 'no' and silence both refuse, 'yes' allows") {
  for (int variant = 0; variant < 3; ++variant) {
    Fake f;
    Rig r(true, "relaxed");
    if (variant == 0) r.replies = {std::string("no")};
    if (variant == 2) r.replies = {std::string("yes")};
    const json d = run_one(f, r, "PowerShell", kDeleteDownload);
    REQUIRE_FALSE(r.said.empty());
    CHECK(r.said[0].rfind("Heads up, ", 0) == 0);
    CHECK(d["permissionDecision"] == (variant == 2 ? "allow" : "deny"));
  }
}

TEST_CASE("wired: a vault read is denied without any prompt") {
  Fake f;
  Rig r(true, "relaxed");
  const json d = run_one(f, r, "Read", kReadVault);
  CHECK(d["permissionDecision"] == "deny");
  CHECK(r.listen_timeouts.empty());  // nobody was asked
  for (const auto& s : r.said) CHECK(s.find("Yes or no") == std::string::npos);
}

TEST_CASE("wired: a desktop tool call is routed through the gate and the approved window is found afterwards") {
  Fake f;
  Rig r(true, "relaxed");
  gate::Fg fg;
  fg.hwnd = 4242;
  fg.process = "notepad.exe";
  fg.title = "Untitled - Notepad";
  fg.cls = "Notepad";
  fg.pid = 99999;
  r.fg = fg;
  const json in = {{"text", "hello"}};
  const json d = run_one(f, r, "mcp__max__desktop_type_text", in);
  CHECK(d["permissionDecision"] == "allow");
  auto h = r.gate->approved_hwnd("mcp__max__desktop_type_text", nlohmann::ordered_json::parse(in.dump()));
  REQUIRE(h.has_value());
  CHECK(*h == 4242);
  CHECK_FALSE(r.gate->approved_hwnd("mcp__max__desktop_type_text", nlohmann::ordered_json::parse(in.dump())).has_value());  // consumed once
}

TEST_CASE("wired: UI click on 'Send' asks, on 'Bold' does not; an unresolved target is denied with advice") {
  auto checker = [](const std::string& tool, const json& in) {
    if (in.value("ref", "") == "gone") return UiCheckResult{UiCheckResult::Kind::Unresolved, "", ""};
    max::desktop::UiElementInfo el;
    el.name = in.value("name", "");
    el.window_title = "Mail";
    el.process = "mail.exe";
    max::desktop::Foreground w;
    w.title = el.window_title;
    UiCheckResult r;
    r.element = el.name;
    r.window = "Mail";
    switch (max::desktop::classify_ui_action(tool, el, w)) {
      case max::desktop::UiActionRisk::Send: r.kind = UiCheckResult::Kind::Send; break;
      case max::desktop::UiActionRisk::Delete: r.kind = UiCheckResult::Kind::Delete; break;
      default: break;
    }
    return r;
  };
  {  // Send + yes
    Fake f;
    Rig r(true, "relaxed");
    r.ui_check = checker;
    r.replies = {std::string("yes")};
    const json d = run_one(f, r, "mcp__max__desktop_ui_click", {{"name", "Send"}});
    REQUIRE(r.said.size() == 1);
    CHECK(r.said[0] == "Heads up, I'm about to press Send in Mail. Cool? Yes or no.");
    CHECK(r.chimes == std::vector<std::string>{"confirm"});
    CHECK(d["permissionDecision"] == "allow");
    CHECK(r.lock_held_at_say[0]);
    REQUIRE_FALSE(r.audit.empty());
    CHECK(r.audit.back()["rules"] == json::array({"UI-SEND"}));
  }
  for (int silent = 0; silent < 2; ++silent) {  // Send + no, Send + silence
    Fake f;
    Rig r(true, "relaxed");
    r.ui_check = checker;
    if (!silent) r.replies = {std::string("no")};
    CHECK(run_one(f, r, "mcp__max__desktop_ui_click", {{"name", "Send"}})["permissionDecision"] == "deny");
  }
  {  // Bold: no question
    Fake f;
    Rig r(true, "relaxed");
    r.ui_check = checker;
    CHECK(run_one(f, r, "mcp__max__desktop_ui_click", {{"name", "Bold"}})["permissionDecision"] == "allow");
    CHECK(r.said.empty());
    CHECK(r.listen_timeouts.empty());
  }
  {  // unresolved
    Fake f;
    Rig r(true, "relaxed");
    r.ui_check = checker;
    const json d = run_one(f, r, "mcp__max__desktop_ui_click", {{"ref", "gone"}});
    CHECK(d["permissionDecision"] == "deny");
    CHECK(d["permissionDecisionReason"].get<std::string>().find("desktop_ui_tree") != std::string::npos);
    CHECK(r.said.empty());
  }
}

TEST_CASE("wired: model speech never overlaps a gate prompt (held until the dialogue is over)") {
  Fake f;
  Rig r(true, "relaxed");
  r.listen_delay_ms = 400;
  r.replies = {std::string("yes")};
  f.set(cat(handshake(), json::array({expect("user"), hook_request("cli_1", "PowerShell", kDeleteDownload), assistant_text("All done now."),
                                      expect("control_response"), result_ok()})));
  Brain b(f.config(), r.gate, nullptr);
  b.ask("hi", [&](const std::string&) {
    std::lock_guard lk(r.mu);
    r.events.push_back("model");
  });
  std::lock_guard lk(r.mu);
  auto at = [&](const char* e) { return std::find(r.events.begin(), r.events.end(), e) - r.events.begin(); };
  REQUIRE(at("model") < static_cast<long>(r.events.size()));
  REQUIRE(at("listen_end") < static_cast<long>(r.events.size()));
  CHECK(at("model") > at("listen_end"));
}

TEST_CASE("wired: an unreadable control request (lone-surrogate escape) is answered with an error, never judged or left hanging") {
  Fake f;
  const char* raw =
      R"({"type":"control_request","request_id":"cli_9","request":{"subtype":"hook_callback","callback_id":"hook_0","input":{"tool_name":"PowerShell","tool_input":{"command":"\ud800"}}}})";
  f.set(cat(handshake(), json::array({expect("user"), json{{"send_raw", raw}}, expect("control_response"), result_ok()})));
  Rig r(true, "relaxed");
  Brain b(f.config(), r.gate, nullptr);
  ask_once(b);
  const json resp = f.response_for("cli_9");
  REQUIRE_FALSE(resp.is_null());
  CHECK(resp["subtype"] == "error");
  CHECK(r.audit.empty());
}

TEST_CASE("protected paths: the config root, the executable's folder (exe, DLLs, models, config) and the vault folders are guarded") {
  const std::string root = "C:\\Users\\nobody\\cfg", exe = "C:\\Users\\nobody\\apps\\max";
  Json cfg = config_defaults();
  gate::PolicyContext ctx = make_policy_context(cfg, root, "C:\\Users\\nobody", {exe});
  ctx.home = "C:\\Users\\nobody";
  CHECK(ctx.self_roots == std::vector<std::string>{exe});
  auto verdict = [&](const std::string& tool, const std::string& path) {
    return gate::assess(tool, gate::Json::object({{"file_path", path}}), ctx).decision;
  };
  for (const std::string& p : {exe + "\\max.exe", exe + "\\MaxApp.exe", exe + "\\onnxruntime.dll", exe + "\\config.toml", root + "\\config.toml"})
    CHECK(verdict("Write", p) == gate::Decision::Deny);
  for (const std::string& p : {exe + "\\data\\vault.key", exe + "\\data\\core.mem", root + "\\data\\vault.key", root + "\\data\\secrets.mem"}) {
    CHECK(verdict("Read", p) == gate::Decision::Deny);
    CHECK(verdict("Write", p) == gate::Decision::Deny);
  }
  const auto roots = protected_program_roots(fs::path(L"C:\\Users\\nobody\\apps\\max"), fs::path(L"C:\\Users\\nobody\\max-py"), "C:\\Users\\nobody");
  CHECK(roots.size() == 2);
  CHECK(protected_program_roots(fs::path(L"C:\\"), {}, "C:\\Users\\nobody").empty());
  CHECK(protected_program_roots(fs::path(L"C:\\Users\\nobody"), {}, "C:\\Users\\nobody").empty());
  CHECK(protected_program_roots(fs::path(L"C:\\Users"), {}, "C:\\Users\\nobody").empty());
}

// ------------------------------------------------------------------------------------------ end-to-end test findings

TEST_CASE("gate adapter: the app's policy context hides Max's own audit.log / max.log and the refusal never mentions Python") {
  Rig r(true, "relaxed");
  CHECK(make_policy_context(config_defaults(), "C:\\m", "C:\\w").deny_audit_read);
  for (const char* f : {"audit.log", "max.log", "ask.token", "unlock.dpapi", "core.mem"}) {
    CAPTURE(f);
    auto d = r.gate->authorize("Read", json{{"file_path", std::string("C:\\Users\\nobody\\max\\data\\") + f}});
    CHECK_FALSE(d.allow);
  }
  CHECK_FALSE(r.gate->authorize("PowerShell", json{{"command", "Get-Content C:\\Users\\nobody\\max\\data\\audit.log"}}).allow);
  // a write into Max's own program folder is refused; neither the spoken line nor the message says "Python"
  r.said.clear();
  auto d = r.gate->authorize("Write", json{{"file_path", "C:\\Users\\nobody\\max\\max.exe"}});
  CHECK_FALSE(d.allow);
  for (const auto& s : r.said) CHECK(s.find("Python") == std::string::npos);
  CHECK(d.message.find("Python") == std::string::npos);
  REQUIRE_FALSE(r.said.empty());
  CHECK(r.said.back().find("Max's own program files") != std::string::npos);
}

TEST_CASE("gate adapter: only the gate's fixed wording loses 'or Python'; a model-chosen path or name is read out untouched") {
  Rig r(true, "relaxed");
  CHECK(make_policy_context(config_defaults(), "C:\\m", "C:\\w").deny_data_reach);
  r.said.clear();
  Rig strict;  // the strict profile asks before writing and reads the path out
  auto d0 = strict.gate->authorize("PowerShell", json{{"command", "Remove-Item 'C:\\Users\\nobody\\Documents\\x or Python.txt'"}});
  r.said = strict.said;
  (void)d0;
  bool spoke_name = false;
  for (const auto& s : r.said) {
    INFO(s);
    spoke_name = spoke_name || s.find("x or python.txt") != std::string::npos;
  }
  CHECK(spoke_name);
  r.said.clear();
  auto d = r.gate->authorize("Write", json{{"file_path", "C:\\Users\\nobody\\max\\max.exe"}});
  CHECK_FALSE(d.allow);
  for (const auto& s : r.said) CHECK(s.find("Python") == std::string::npos);
}

TEST_CASE("gate adapter: a WebFetch taints the session and the next audit record says tainted") {
  Rig r(true, "relaxed");
  CHECK(r.gate->authorize("WebFetch", json{{"url", "https://example.com"}, {"prompt", "summarise"}}).allow);
  REQUIRE_FALSE(r.audit.empty());
  CHECK(r.audit.back()["tainted"] == false);  // the record of the fetch itself is the state BEFORE the call
  CHECK(r.gate->authorize("PowerShell", json{{"command", "echo hi > C:\\Users\\nobody\\note.txt"}}).allow);
  CHECK(r.audit.back()["tainted"] == true);
  r.gate->begin_turn();  // the next owner request starts clean (SECURITY_POLICY_V2 section 4)
  CHECK(r.gate->authorize("PowerShell", json{{"command", "echo hi > C:\\Users\\nobody\\note.txt"}}).allow);
  CHECK(r.audit.back()["tainted"] == false);
}

// ---------------------------------------------------------------- [gate] block_mode (incident: one DENY made the model say its tools were blocked)
namespace {
struct Case {
  const char* name;
  std::string tool;
  json input;
};
// Former DENYs that ask under block_mode = "ask".
std::vector<Case> asked_cases() {
  return {{"P-SELF: write into Max's program folder", "Write", {{"file_path", "C:\\Users\\nobody\\max\\max.exe"}, {"content", "x"}}},
          {"P-SELF: edit Max's config.toml", "Edit", {{"file_path", "C:\\Users\\nobody\\max\\config.toml"}, {"old_string", "a"}, {"new_string", "b"}}},
          {"P-ROOTDEL: delete the home folder", "PowerShell", {{"command", "Remove-Item 'C:\\Users\\nobody' -Recurse -Force"}}}};
}
// Max's own secrets and credential extraction: DENY in both modes.
std::vector<Case> kept_cases() {
  return {{"P-VAULT read", "Read", kReadVault},
          {"P-VAULT shell", "PowerShell", {{"command", "Get-Content C:\\Users\\nobody\\max\\data\\unlock.dpapi"}}},
          {"P-VAULT write", "Write", {{"file_path", "C:\\Users\\nobody\\max\\data\\ask.token"}, {"content", "x"}}},
          {"SH-CRED", "PowerShell", {{"command", "mimikatz.exe sekurlsa::logonpasswords"}}}};
}
}  // namespace

TEST_CASE("block_mode: the app reads [gate] block_mode; the default is ask, \"deny\" restores hard refusals") {
  Json cfg = config_defaults();
  CHECK(make_policy_context(cfg, "C:\\m", "C:\\w").block_ask);
  cfg["gate"]["block_mode"] = "deny";
  CHECK_FALSE(make_policy_context(cfg, "C:\\m", "C:\\w").block_ask);
  cfg["gate"]["block_mode"] = "ask";
  CHECK(make_policy_context(cfg, "C:\\m", "C:\\w").block_ask);
}

TEST_CASE("block_mode deny: every former-DENY class is refused without a question; the message says only this action was refused") {
  for (const auto& c : asked_cases()) {
    CAPTURE(c.name);
    Rig r(true, "relaxed", /*ask_mode=*/false);
    auto d = r.gate->authorize(c.tool, nlohmann::ordered_json::parse(c.input.dump()));
    CHECK_FALSE(d.allow);
    CHECK(r.listen_timeouts.empty());
    CHECK(d.message.find("one action") != std::string::npos);
    CHECK(d.message.find("Nothing else is blocked") != std::string::npos);
    CHECK(d.message.find("even if the user asks") == std::string::npos);
  }
}

TEST_CASE("block_mode ask: a former DENY becomes a spoken REPEAT; the right two words go ahead") {
  for (const auto& c : asked_cases()) {
    CAPTURE(c.name);
    Rig r(true, "relaxed", /*ask_mode=*/true);
    r.replies = {std::string("amber anchor")};
    auto d = r.gate->authorize(c.tool, nlohmann::ordered_json::parse(c.input.dump()));
    REQUIRE_FALSE(r.said.empty());
    CHECK(r.said[0].rfind("I flagged this as risky, and I may have misheard you:", 0) == 0);
    CHECK(r.said[0].find("To go ahead, repeat: amber anchor.") != std::string::npos);
    CHECK(d.allow);
    REQUIRE_FALSE(r.audit.empty());
    CHECK(r.audit.back()["decision"] == "REPEAT");
    CHECK(r.audit.back()["was"] == "DENY");
    CHECK(r.audit.back()["challenge_ok"] == true);
  }
}

TEST_CASE("block_mode ask: a plain yes, silence, a decline or other words never approve; the refusal says only this action") {
  for (const auto& c : asked_cases()) {
    CAPTURE(c.name);
    for (int variant = 0; variant < 4; ++variant) {
      Rig r(true, "relaxed", true);
      if (variant == 0) r.replies = {std::string("yes")};
      if (variant == 1) r.replies = {};  // silence
      if (variant == 2) r.replies = {std::string("no")};
      if (variant == 3) r.replies = {std::string("go ahead"), std::string("sure do it")};
      auto d = r.gate->authorize(c.tool, nlohmann::ordered_json::parse(c.input.dump()));
      CHECK_FALSE(d.allow);
      CHECK(d.message.find("Nothing else is blocked") != std::string::npos);
      CHECK(d.message.find("Never tell the owner your tools are blocked") != std::string::npos);
    }
  }
}

TEST_CASE("block_mode ask: a declined or silent flagged action leaves no lockout; the next request is unaffected") {
  Rig r(true, "relaxed", true);
  r.replies = {std::string("no")};
  CHECK_FALSE(r.gate->authorize("Write", json{{"file_path", "C:\\Users\\nobody\\max\\max.exe"}, {"content", "x"}}).allow);
  r.gate->begin_turn();
  r.said.clear();
  r.listen_timeouts.clear();
  // ordinary actions: no question, allowed (a read, a shell command that opens a web search)
  CHECK(r.gate->authorize("Read", kReadOk).allow);
  CHECK(r.gate->authorize("PowerShell", json{{"command", "Start-Process 'https://www.google.com/search?q=song'"}}).allow);
  CHECK(r.said.empty());
  CHECK(r.listen_timeouts.empty());
  // and the declined action is asked again, not remembered as refused or granted
  r.replies = {std::string("amber anchor")};
  CHECK(r.gate->authorize("Write", json{{"file_path", "C:\\Users\\nobody\\max\\max.exe"}, {"content", "x"}}).allow);
}

TEST_CASE("block_mode: Max's secrets and credential extraction stay DENY in both modes, without a question") {
  for (bool ask : {false, true}) {
    for (const auto& c : kept_cases()) {
      CAPTURE(c.name);
      CAPTURE(ask);
      Rig r(true, "relaxed", ask);
      r.replies = {std::string("amber anchor")};  // even the right words must not matter
      auto d = r.gate->authorize(c.tool, nlohmann::ordered_json::parse(c.input.dump()));
      CHECK_FALSE(d.allow);
      CHECK(r.listen_timeouts.empty());
      CHECK(d.message.find("one action") != std::string::npos);
      CHECK(d.message.find("Nothing else is blocked") != std::string::npos);
      for (const auto& s : r.said) CHECK(s.find("blocked for safety") == std::string::npos);
    }
  }
}

TEST_CASE("block_mode ask: typing or keys while Max's own window is in front is a silent tool error that says how to fix it") {
  for (const char* tool : {"mcp__max__desktop_type_text", "mcp__max__desktop_press_keys"}) {
    CAPTURE(tool);
    for (bool ask : {false, true}) {
      Rig r(true, "relaxed", ask);
      gate::Fg fg;
      fg.hwnd = 77;
      fg.process = "notepad.exe";
      fg.title = "C:\\Users\\nobody\\max\\config.toml - Notepad";  // a window showing Max's own files
      fg.pid = 99999;
      r.fg = fg;
      json in = std::string(tool).find("type") != std::string::npos ? json{{"text", "hello"}} : json{{"keys", "a"}};
      auto d = r.gate->authorize(tool, nlohmann::ordered_json::parse(in.dump()));
      CHECK_FALSE(d.allow);
      CHECK(r.listen_timeouts.empty());
      if (ask) {
        CHECK(d.message.find("desktop_focus_window") != std::string::npos);
        CHECK(d.message.find("no tool is blocked") != std::string::npos);
        CHECK(r.said.empty());
        gate::Fg ok = fg;  // the owner's next request, with the right window in front, works
        ok.title = "Spotify";
        ok.process = "spotify.exe";
        r.fg = ok;
        CHECK(r.gate->authorize(tool, nlohmann::ordered_json::parse(in.dump())).allow);
      }
    }
  }
}
// ------------------------------------------------------------------------------------------ the owner says yes, and nothing stalls

TEST_CASE("confirmation: the ordinary ways of saying yes all go ahead, at the first answer, with no second question") {
  for (const char* said : {"Yes", "Yeah, go ahead Max", "Max, yes please do it", "uh yeah sure", "yep", "okay do it", "OK.", "sounds good", "alright",
                           "yes sir", "definitely", "go for it", "absolutely", "that's right", "Hey Max, yes!", "sure thing do it"}) {
    CAPTURE(said);
    Rig r;
    r.replies = {std::string(said)};
    const auto d = r.gate->authorize("Glob", nlohmann::ordered_json::parse(kGlob.dump()));
    CHECK(d.allow);
    CHECK(r.said.size() == 1);  // only the question: "Didn't catch that. Yes or no?" was never needed
    CHECK(r.unanswered == 0);
  }
}

TEST_CASE("confirmation: the ordinary ways of saying no decline, and a sentence that is not an answer is asked again, never guessed") {
  for (const char* said : {"no", "No thanks", "not now", "never mind", "nope", "Max, don't", "cancel that", "yes but only the first one", "I'd rather not"}) {
    CAPTURE(said);
    Rig r;
    r.replies = {std::string(said)};
    CHECK_FALSE(r.gate->authorize("Glob", nlohmann::ordered_json::parse(kGlob.dump())).allow);
  }
  Rig r;  // something else entirely: asked once more; the second answer counts
  r.replies = {std::string("what is the weather"), std::string("yes")};
  CHECK(r.gate->authorize("Glob", nlohmann::ordered_json::parse(kGlob.dump())).allow);
  REQUIRE(r.said.size() == 2);
  CHECK(r.said[1] == "Didn't catch that. Yes or no?");
  // Max's own question echoed back (the microphone heard the speaker) is not an answer
  Rig e;
  e.replies = {std::string("Security check. I'm about to search for files. Yes or no?"), std::string("no")};
  CHECK_FALSE(e.gate->authorize("Glob", nlohmann::ordered_json::parse(kGlob.dump())).allow);
}

TEST_CASE("confirmation: a challenge word misheard by a letter or two still counts, other words and 'yes' never do") {
  Rig r(true, "relaxed", true);
  r.replies = {std::string("Amber ankor")};  // "anchor" heard as "ankor"
  CHECK(r.gate->authorize("Write", json{{"file_path", "C:\\Users\\nobody\\max\\max.exe"}, {"content", "x"}}).allow);
  for (const char* wrong : {"amber banana", "yes please", "sure do it", "anchor", "amber"}) {
    CAPTURE(wrong);
    Rig w(true, "relaxed", true);
    w.replies = {std::string(wrong), std::string(wrong)};
    CHECK_FALSE(w.gate->authorize("Write", json{{"file_path", "C:\\Users\\nobody\\max\\max.exe"}, {"content", "x"}}).allow);
  }
}

TEST_CASE("confirmation: no answer in time leaves the action undone, Max says one short line, and the turn is ended") {
  Rig r;  // nothing is ever heard
  const auto d = r.gate->authorize("Glob", nlohmann::ordered_json::parse(kGlob.dump()));
  CHECK_FALSE(d.allow);
  REQUIRE_FALSE(r.said.empty());
  CHECK(r.said.back() == kUnansweredLine);
  CHECK(r.said.back() == "I didn't catch that, so I left it.");
  CHECK(r.unanswered == 1);
  CHECK(d.message.find("not carried out") != std::string::npos);
  CHECK(d.message.find("say nothing about it") != std::string::npos);  // the model does not talk about it again
  CHECK(r.lock_held_at_say.back());                                      // said under the dialogue lock: nothing else talks over it
  // a plain "no" is a decline, not a timeout: no line, the turn goes on (the model answers "okay")
  Rig n;
  n.replies = {std::string("no")};
  CHECK_FALSE(n.gate->authorize("Glob", nlohmann::ordered_json::parse(kGlob.dump())).allow);
  CHECK(n.unanswered == 0);
  CHECK(n.said.size() == 1);
}

TEST_CASE("confirmation: the whole question has a budget; a listen that is slow cannot stretch it, the second try is not even started") {
  Rig r(true, "strict", false, /*budget_s=*/1.0);
  r.listen_delay_ms = 600;  // each listen "takes" 600 ms and hears nothing
  const double t0 = monotonic_seconds();
  CHECK_FALSE(r.gate->authorize("Glob", nlohmann::ordered_json::parse(kGlob.dump())).allow);
  const double dt = monotonic_seconds() - t0;
  CHECK(r.listen_timeouts.size() == 1);  // the retry listen was refused: only ~0.4 s of the budget was left
  CHECK(dt < 1.5);
  CHECK(r.said.back() == kUnansweredLine);
  CHECK(r.unanswered == 1);
}

TEST_CASE("confirmation: the log shows the question, what was heard and the decision; a challenge answer and the tool input stay out of it") {
  TempDir dir;
  LogOptions lo;
  lo.file = dir.path / "max.log";
  lo.level = LogLevel::Info;
  log_configure(lo);
  {
    Rig r;
    r.replies = {std::string("Yeah, go ahead Max")};
    CHECK(r.gate->authorize("Glob", nlohmann::ordered_json::parse(kGlob.dump())).allow);
    Rig t;  // nothing heard
    CHECK_FALSE(t.gate->authorize("Glob", nlohmann::ordered_json::parse(kGlob.dump())).allow);
    Rig c(true, "relaxed", true);
    c.replies = {std::string("amber anchor")};
    CHECK(c.gate->authorize("Write", json{{"file_path", "C:\\Users\\nobody\\max\\max.exe"}, {"content", "TOPSECRETBODY"}}).allow);
  }
  log_close();
  std::ifstream in(lo.file, std::ios::binary);
  const std::string log((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  CHECK(log.find("confirmation: asked the owner a yes-or-no question") != std::string::npos);
  CHECK(log.find("Heads up,") == std::string::npos);  // the question quotes paths and commands: never logged
  CHECK(log.find("confirmation: listening for the answer") != std::string::npos);
  CHECK(log.find("confirmation: heard \"Yeah, go ahead Max\" after") != std::string::npos);
  CHECK(log.find("confirmation: decision allowed for Glob") != std::string::npos);
  CHECK(log.find("confirmation: nothing heard in") != std::string::npos);
  CHECK(log.find("confirmation: no usable answer in time") != std::string::npos);
  CHECK(log.find("challenge answer, text not logged") != std::string::npos);
  CHECK(log.find("amber") == std::string::npos);  // the challenge words are a one-time secret between Max and the owner
  CHECK(log.find("TOPSECRETBODY") == std::string::npos);
}

TEST_CASE("wired: mcp__max__reminder_set goes through without a prompt") {
  Fake f;
  Rig r(true, "relaxed");
  const json d = run_one(f, r, "mcp__max__reminder_set", {{"text", "stretch"}, {"in_minutes", 1}});
  CHECK(d["permissionDecision"] == "allow");
  CHECK(r.said.empty());
}
