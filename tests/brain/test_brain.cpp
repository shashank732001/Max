// Offline tests of maxbrain against the scripted fake CLI (max_fake_claude): protocol handling, gate fail-closed, in-process
// MCP tools, streaming, interruption, timeouts, reconnect/resume, process-tree kill.  No network, no real claude.exe.
#include <doctest/doctest.h>

#include <atomic>
#include <chrono>
#include <fstream>
#include <thread>

#include "brain/authorizer.hpp"
#include "brain/brain.hpp"
#include "brain/persona.hpp"
#include "brain/persona_text.hpp"
#include "core/util.hpp"
#include "memory/memory.hpp"
#include "testutil.hpp"

using namespace max;
using namespace max::brain;
using maxtest::TempDir;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

// ------------------------------------------------------------------------------------------ script helpers

json expect(const std::string& what, const std::string& save = {}) {
  json s = {{"expect", what}};
  if (!save.empty()) s["save"] = save;
  return s;
}
json send(json j) { return json{{"send", std::move(j)}}; }

json handshake(bool hooks_applied = true, bool supported = true) {
  return json::array({expect("control_request:initialize", "init"),
                      send({{"type", "control_response"},
                            {"response", {{"subtype", "success"},
                                          {"request_id", "$init"},
                                          {"response", {{"hook_on_failure_supported", supported}, {"hooks_applied", hooks_applied}}}}}})});
}
json cat(json a, const json& b) {
  for (const auto& x : b) a.push_back(x);
  return a;
}
json sys_init(const std::string& source = "none") {
  return send({{"type", "system"}, {"subtype", "init"}, {"apiKeySource", source}, {"model", "fake"}, {"tools", json::array()}, {"session_id", "sess-1"}});
}
json stream_text(const std::vector<std::string>& pieces) {
  json steps = json::array();
  auto ev = [&](json e) { steps.push_back(send({{"type", "stream_event"}, {"event", std::move(e)}, {"session_id", "sess-1"}, {"parent_tool_use_id", nullptr}, {"uuid", "u"}})); };
  ev({{"type", "message_start"}});
  ev({{"type", "content_block_start"}, {"index", 0}, {"content_block", {{"type", "text"}, {"text", ""}}}});
  std::string all;
  for (const auto& p : pieces) {
    ev({{"type", "content_block_delta"}, {"index", 0}, {"delta", {{"type", "text_delta"}, {"text", p}}}});
    all += p;
  }
  ev({{"type", "content_block_stop"}, {"index", 0}});
  steps.push_back(send({{"type", "assistant"}, {"message", {{"role", "assistant"}, {"model", "fake"}, {"content", json::array({{{"type", "text"}, {"text", all}}})}}}, {"parent_tool_use_id", nullptr}, {"session_id", "sess-1"}}));
  return steps;
}
json result_ok(const std::string& sid = "sess-1") {
  return send({{"type", "result"}, {"subtype", "success"}, {"is_error", false}, {"duration_ms", 1}, {"duration_api_ms", 1}, {"num_turns", 1},
               {"result", "ok"}, {"session_id", sid}, {"terminal_reason", "completed"}});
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
  void set(const json& steps) {
    std::ofstream(script, std::ios::binary) << steps.dump();
  }
  BrainConfig config() const {
    BrainConfig c;
    c.cli_path = fs::path(FAKE_CLAUDE_PATH);
    c.cwd = cwd;
    c.system_prompt_override = "test prompt";
    c.auto_model = false;  // the scripted fake CLI knows nothing of model switching; tests that need it turn it on
    c.effort = "low";
    c.turn_timeout_s = 20;
    c.extra_env = {{"MAX_FAKE_SCRIPT", script.string()}, {"MAX_FAKE_LOG", log.string()}, {"MAX_FAKE_COUNTER", counter.string()}};
    return c;
  }
  std::vector<json> lines() const {
    std::vector<json> out;
    std::ifstream in(log, std::ios::binary);
    for (std::string l; std::getline(in, l);) {
      json j = json::parse(l, nullptr, false);
      if (!j.is_discarded()) out.push_back(j);
    }
    return out;
  }
  // The control_response the C++ side sent for CLI request `id`.
  json response_for(const std::string& id) const {
    for (const auto& l : lines())
      if (l.contains("in") && l["in"].value("type", "") == "control_response" && l["in"]["response"].value("request_id", "") == id)
        return l["in"]["response"];
    return json();
  }
  std::vector<json> hellos() const {
    std::vector<json> out;
    for (const auto& l : lines())
      if (l.contains("hello")) out.push_back(l["hello"]);
    return out;
  }
  bool has_type(const std::string& type) const {
    for (const auto& l : lines())
      if (l.contains("in") && l["in"].value("type", "") == type) return true;
    return false;
  }
};

std::vector<std::string> ask_all(Brain& b, const std::string& text, TurnResult* out = nullptr) {
  std::vector<std::string> v;
  TurnResult r = b.ask(text, [&](const std::string& s) { v.push_back(s); });
  if (out) *out = r;
  return v;
}

struct LambdaAuth final : Authorizer {
  std::function<AuthDecision(const std::string&, const json&)> fn;
  std::string home;
  explicit LambdaAuth(std::function<AuthDecision(const std::string&, const json&)> f, std::string h = {}) : fn(std::move(f)), home(std::move(h)) {}
  AuthDecision authorize(const std::string& n, const nlohmann::ordered_json& i) override { return fn(n, json(i)); }
  std::string home_dir() const override { return home; }
};

bool process_gone(DWORD pid) {
  HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, pid);
  if (!h) return true;
  bool gone = WaitForSingleObject(h, 3000) == WAIT_OBJECT_0;
  CloseHandle(h);
  return gone;
}

std::shared_ptr<Authorizer> deny_all() { return std::make_shared<DenyAll>(); }

}  // namespace

// ------------------------------------------------------------------------------------------ pure functions

TEST_CASE("brain: pin_command, safe_tools, resolve_cwd, spoken errors") {
  CHECK(pin_command("Bash", "ls -la", "C:\\Users\\me") == "cd 'C:/Users/me' && ls -la");
  CHECK(pin_command("bash", "ls", "C:\\Users\\o'brien") == "cd 'C:/Users/o'\\''brien' && ls");
  CHECK(pin_command("PowerShell", "Get-Date", "C:\\Users\\o'brien") == "Set-Location -LiteralPath 'C:\\Users\\o''brien'; Get-Date");
  CHECK(pin_command("PowerShell", "Set-Location -LiteralPath 'C:\\h'; dir", "C:\\h") == "Set-Location -LiteralPath 'C:\\h'; dir");

  CHECK(safe_tools({"Bash", "Read"}).size() == 2);
  for (const char* bad : {"Task", "agent", "mcp__x__y", "Computer", "BrowserUse", "ScreenShot", "chrome_devtools", "Mouse", "KEYBOARD"})
    CHECK_THROWS_AS(safe_tools({"Bash", bad}), ConfigRefused);

  BrainConfig c;
  c.max_root = "C:\\Users\\me\\max";
  c.cwd = "C:\\Users\\me\\max\\data";
  CHECK_THROWS_AS(resolve_cwd(c), ConfigRefused);
  c.cwd = "C:\\Users\\me\\max";
  CHECK_THROWS_AS(resolve_cwd(c), ConfigRefused);
  c.cwd = "C:\\Users\\me\\maxwell";
  CHECK(resolve_cwd(c) == fs::path("C:\\Users\\me\\maxwell"));
  // forward-slash paths (a sibling folder of the config root) are normalised to the Windows form, and inside-the-root is still refused
  c.cwd = "C:/Users/me/sibling";
  CHECK(resolve_cwd(c).wstring() == LR"(C:\Users\me\sibling)");
  c.cwd = "C:/Users/me/max/data";
  CHECK_THROWS_AS(resolve_cwd(c), ConfigRefused);
  c.cwd = "C:/Users/me/max/../other/./x";
  CHECK(resolve_cwd(c).wstring() == LR"(C:\Users\me\other\x)");
  c.cwd.clear();
  CHECK_FALSE(resolve_cwd(c).empty());  // the user's home

  CHECK(spoken_for_kind("authentication_failed", std::nullopt, "") == kMsgNotLoggedIn);
  CHECK(spoken_for_kind("", 401, "") == kMsgNotLoggedIn);
  CHECK(spoken_for_kind("", std::nullopt, "Not logged in - Please run /login") == kMsgNotLoggedIn);
  CHECK(spoken_for_kind("rate_limit", std::nullopt, "") == kMsgRateLimit);
  CHECK(spoken_for_kind("", 429, "") == kMsgRateLimit);
  CHECK(spoken_for_kind("", std::nullopt, "You hit your usage limit") == kMsgRateLimit);
  CHECK(spoken_for_kind("billing_error", std::nullopt, "") == kMsgBilling);
  CHECK(spoken_for_kind("", 503, "") == kMsgServer);
  CHECK(spoken_for_kind("", std::nullopt, "weird") == kMsgGeneric);
}

TEST_CASE("brain: persona and system prompt are identical to the Python ones") {
  auto corpus = maxtest::load_json(maxtest::source_dir() / "tests/corpus/brain_persona_corpus.json");
  // The corpus pins everything after the persona text; the persona itself (speaking rules) is now maintained here.
  const std::string old_persona = corpus["persona"].get<std::string>();
  for (const auto& c : corpus["cases"]) {
    const std::string expected = c["prompt"].get<std::string>();
    REQUIRE(expected.compare(0, old_persona.size(), old_persona) == 0);
    CHECK(build_system_prompt(c["ctx"], c["home"], corpus["now_text"], c["user"]) == std::string(kPersona) + expected.substr(old_persona.size()));
  }
  CHECK(now_text().find(" (") != std::string::npos);
}

TEST_CASE("brain: the command line matches what the Python SDK builds for brain.py's options") {
  Fake f;
  BrainConfig cfg = f.config();
  cfg.max_turns = 30;
  Brain b(cfg, deny_all(), nullptr);
  auto a = b.build_args(std::nullopt);
  const std::vector<std::string> expected_head = {"--output-format", "stream-json", "--verbose", "--system-prompt", "test prompt", "--tools",
                                                  "Bash,PowerShell,Read,Write,Edit,MultiEdit,NotebookEdit,Glob,Grep,WebSearch,WebFetch,TodoWrite",
                                                  "--max-turns", "30", "--disallowedTools", "Task,Agent", "--model", "claude-sonnet-5-5",
                                                  "--permission-prompt-tool", "stdio", "--permission-mode", "default", "--mcp-config"};
  REQUIRE(a.size() > expected_head.size());
  for (size_t i = 0; i < expected_head.size(); ++i) CHECK(a[i] == expected_head[i]);
  CHECK(json::parse(a[expected_head.size()]) == json::parse(R"({"mcpServers":{"max":{"type":"sdk","name":"max"}}})"));
  const std::vector<std::string> tail(a.begin() + static_cast<long>(expected_head.size()) + 1, a.end());
  CHECK(tail == std::vector<std::string>{"--include-partial-messages", "--strict-mcp-config", "--setting-sources=", "--thinking", "disabled",
                                         "--effort", "low", "--input-format", "stream-json", "--no-session-persistence"});
  auto r = b.build_args(std::string("sess-9"));
  CHECK(std::find(r.begin(), r.end(), "--resume=sess-9") != r.end());
  auto env = b.build_env();
  CHECK(env["ANTHROPIC_API_KEY"].empty());
  CHECK(env["ANTHROPIC_AUTH_TOKEN"].empty());
  CHECK(env["CLAUDE_BASH_MAINTAIN_PROJECT_WORKING_DIR"] == "1");
  // never a permissive mode, never pre-approved tools
  for (const auto& s : a) {
    CHECK(s != "bypassPermissions");
    CHECK(s != "--allowedTools");
    CHECK(s != "--dangerously-skip-permissions");
  }
}

// ------------------------------------------------------------------------------------------ streaming turns

TEST_CASE("brain: a plain question streams complete sentences, captures the session id and sends a verbatim user turn") {
  Fake f;
  f.set(cat(cat(cat(handshake(), json::array({expect("user"), sys_init()})), stream_text({"Hello the", "re. How are", " you? Fine", " thanks."})),
            json::array({result_ok("sess-42")})));
  Brain b(f.config(), deny_all(), nullptr);
  b.start();
  TurnResult r;
  auto sentences = ask_all(b, "  what is up  ", &r);
  CHECK(sentences == std::vector<std::string>{"Hello there.", "How are you?", "Fine thanks."});
  CHECK_FALSE(r.failed);
  CHECK(r.timing.first_sentence > 0);
  CHECK(r.timing.done >= r.timing.first_sentence);
  CHECK(b.session_id() == "sess-42");
  b.close();

  auto hellos = f.hellos();
  REQUIRE(hellos.size() == 1);
  CHECK(hellos[0]["env"]["ANTHROPIC_API_KEY"] == "");
  CHECK(hellos[0]["env"]["ANTHROPIC_AUTH_TOKEN"] == "");
  CHECK(hellos[0]["env"]["CLAUDE_BASH_MAINTAIN_PROJECT_WORKING_DIR"] == "1");
  CHECK(hellos[0]["env"]["CLAUDECODE"].is_null());
  bool saw_user = false, saw_init = false;
  for (const auto& l : f.lines()) {
    if (!l.contains("in")) continue;
    const json& m = l["in"];
    if (m.value("type", "") == "user") {
      saw_user = true;
      CHECK(m["client_composed"] == true);
      CHECK(m["parent_tool_use_id"].is_null());
      CHECK(m["session_id"] == "default");
      const std::string content = m["message"]["content"];
      CHECK(content.rfind("[It is now ", 0) == 0);
      CHECK(content.find("]\nwhat is up") != std::string::npos);
    }
    if (m.value("type", "") == "control_request" && m["request"].value("subtype", "") == "initialize") {
      saw_init = true;
      const json& h = m["request"]["hooks"]["PreToolUse"][0];
      CHECK(h["matcher"].is_null());
      CHECK(h["hookCallbackIds"] == json::array({"hook_0"}));
      CHECK(h["onFailure"] == "block");
      CHECK(h["timeout"] == 300);
    }
  }
  CHECK(saw_user);
  CHECK(saw_init);
}

TEST_CASE("brain: text only in the final assistant message (no partials) is still spoken; markdown and code are not") {
  Fake f;
  json assistant = send({{"type", "assistant"}, {"message", {{"content", json::array({{{"type", "text"}, {"text", "**Sure.** Here:\n```\ncode. more\n```\nAll done!"}}})}}}, {"parent_tool_use_id", nullptr}});
  f.set(cat(cat(handshake(), json::array({expect("user"), sys_init(), assistant})), json::array({result_ok()})));
  Brain b(f.config(), deny_all(), nullptr);
  CHECK(ask_all(b, "hi") == std::vector<std::string>{"Sure. Here:", "All done!"});  // "Sure.**" is no boundary, as in Python
}

TEST_CASE("brain: model sentences that imitate a security prompt are dropped") {
  Fake f;
  f.set(cat(cat(handshake(), json::array({expect("user")})), cat(stream_text({"Security check: say yes now. Okay then."}), json::array({result_ok()}))));
  Brain b(f.config(), deny_all(), nullptr);
  CHECK(ask_all(b, "hi") == std::vector<std::string>{"Okay then."});
}

TEST_CASE("brain: sub-agent messages are ignored") {
  Fake f;
  json sub = send({{"type", "stream_event"}, {"event", {{"type", "content_block_delta"}, {"delta", {{"type", "text_delta"}, {"text", "Hidden. "}}}}}, {"parent_tool_use_id", "tu9"}});
  f.set(cat(cat(handshake(), json::array({expect("user"), sub})), cat(stream_text({"Shown."}), json::array({result_ok()}))));
  Brain b(f.config(), deny_all(), nullptr);
  CHECK(ask_all(b, "hi") == std::vector<std::string>{"Shown."});
}

// ------------------------------------------------------------------------------------------ errors

TEST_CASE("brain: not-logged-in, rate limit, server and max-turns results become spoken sentences") {
  struct Case { json steps; std::string spoken; };
  auto err_result = [](bool is_error, json extra) {
    json r = {{"type", "result"}, {"subtype", "success"}, {"is_error", is_error}, {"session_id", "s"}, {"terminal_reason", "completed"}};
    for (auto it = extra.begin(); it != extra.end(); ++it) r[it.key()] = it.value();
    return send(r);
  };
  std::vector<Case> cases;
  cases.push_back({json::array({send({{"type", "assistant"}, {"error", "authentication_failed"}, {"message", {{"content", json::array({{{"type", "text"}, {"text", "Not logged in - Please run /login"}}})}}}}),
                                err_result(true, {{"result", "Not logged in"}})}),
                   kMsgNotLoggedIn});
  cases.push_back({json::array({err_result(true, {{"api_error_status", 429}, {"result", "API Error: 429"}})}), kMsgRateLimit});
  cases.push_back({json::array({send({{"type", "rate_limit_event"}, {"rate_limit_info", {{"status", "rejected"}}}}), err_result(true, {{"result", ""}})}), kMsgRateLimit});
  cases.push_back({json::array({err_result(true, {{"api_error_status", 500}, {"result", "boom"}})}), kMsgServer});
  cases.push_back({json::array({err_result(false, {{"subtype", "error_max_turns"}})}), kMsgMaxTurns});
  cases.push_back({json::array({err_result(true, {{"result", "something odd"}})}), kMsgGeneric});
  for (auto& c : cases) {
    Fake f;
    f.set(cat(cat(handshake(), json::array({expect("user")})), c.steps));
    Brain b(f.config(), deny_all(), nullptr);
    TurnResult r;
    auto s = ask_all(b, "hi", &r);
    REQUIRE(s.size() == 1);
    CHECK(s[0] == c.spoken);
    CHECK(r.failed);
  }
}

TEST_CASE("brain: an API-key credential source is refused and the session is shut down") {
  Fake f;
  f.set(cat(cat(handshake(), json::array({expect("user"), sys_init("ANTHROPIC_API_KEY")})), stream_text({"Should not be heard."})));
  Brain b(f.config(), deny_all(), nullptr);
  TurnResult r;
  auto s = ask_all(b, "hi", &r);
  CHECK(s == std::vector<std::string>{kMsgApiKey});
  CHECK(r.failed);
  CHECK(b.session() == nullptr);
}

TEST_CASE("brain: a CLI that does not honour fail-closed hooks is refused") {
  for (auto [applied, supported] : {std::pair{true, false}, std::pair{false, true}}) {
    Fake f;
    f.set(handshake(applied, supported));
    Brain b(f.config(), deny_all(), nullptr);
    CHECK_THROWS_AS(b.start(), BrainError);
    CHECK(b.session() == nullptr);
  }
}

TEST_CASE("brain: a missing claude.exe is reported as CliNotFound") {
  SessionOptions so;
  so.cli = fs::path(L"C:/definitely/not/here/claude.exe");
  ClaudeSession session(so, deny_all(), std::make_shared<SimpleToolRegistry>());
  CHECK_THROWS_AS(session.start(), CliNotFound);
}

// ------------------------------------------------------------------------------------------ the gate

TEST_CASE("gate: hook_callback is answered through the Authorizer; DenyAll denies, AllowList allows only the memory tools") {
  Fake f;
  f.set(cat(handshake(), json::array({expect("user"), hook_request("cli_1", "Bash", {{"command", "dir"}}),
                                      expect("control_response"), hook_request("cli_2", "mcp__max__remember", {{"fact", "x"}}),
                                      expect("control_response"), hook_request("cli_3", "mcp__max__other", json::object()),
                                      expect("control_response"), result_ok()})));
  Brain b(f.config(), std::make_shared<AllowList>(), nullptr);
  ask_all(b, "hi");
  auto r1 = f.response_for("cli_1")["response"]["hookSpecificOutput"];
  auto r2 = f.response_for("cli_2")["response"]["hookSpecificOutput"];
  auto r3 = f.response_for("cli_3")["response"]["hookSpecificOutput"];
  CHECK(r1["hookEventName"] == "PreToolUse");
  CHECK(r1["permissionDecision"] == "deny");
  CHECK(r1["permissionDecisionReason"] == kMsgGateDenied);
  CHECK(r1.contains("updatedInput") == false);
  CHECK(r2["permissionDecision"] == "allow");
  CHECK(r2.contains("permissionDecisionReason") == false);
  CHECK(r3["permissionDecision"] == "deny");
  CHECK(f.response_for("cli_1")["subtype"] == "success");
  CHECK_FALSE(AllowList().authorize("mcp__max__forget_all", nlohmann::ordered_json::object()).allow);  // nobody to confirm with: never

  // DenyAll
  Fake g;
  g.set(cat(handshake(), json::array({expect("user"), hook_request("cli_1", "mcp__max__recall", json::object()), expect("control_response"), result_ok()})));
  Brain b2(g.config(), deny_all(), nullptr);
  ask_all(b2, "hi");
  CHECK(g.response_for("cli_1")["response"]["hookSpecificOutput"]["permissionDecision"] == "deny");
}

TEST_CASE("gate: shell calls that are allowed are pinned to the home folder (exactly as brain.py does)") {
  Fake f;
  f.set(cat(handshake(), json::array({expect("user"), hook_request("cli_1", "PowerShell", {{"command", "Get-Date"}, {"timeout", 5}}),
                                      expect("control_response"), hook_request("cli_2", "Bash", {{"command", "ls -la"}}), expect("control_response"),
                                      hook_request("cli_3", "Read", {{"file_path", "C:\\x.txt"}}), expect("control_response"),
                                      hook_request("cli_4", "Bash", {{"command", "   "}}), expect("control_response"), result_ok()})));
  auto auth = std::make_shared<LambdaAuth>([](const std::string&, const json&) { return AuthDecision{true, "", std::nullopt}; }, "C:\\Users\\o'brien");
  Brain b(f.config(), auth, nullptr);
  ask_all(b, "hi");
  auto out = [&](const char* id) { return f.response_for(id)["response"]["hookSpecificOutput"]; };
  CHECK(out("cli_1")["updatedInput"] == json({{"command", "Set-Location -LiteralPath 'C:\\Users\\o''brien'; Get-Date"}, {"timeout", 5}}));
  CHECK(out("cli_2")["updatedInput"] == json({{"command", "cd 'C:/Users/o'\\''brien' && ls -la"}}));
  CHECK(out("cli_3").contains("updatedInput") == false);
  CHECK(out("cli_4").contains("updatedInput") == false);
  CHECK(out("cli_4")["permissionDecision"] == "allow");
}

TEST_CASE("gate: any Authorizer error or timeout is a denial (fail closed)") {
  Fake f;
  f.set(cat(handshake(), json::array({expect("user"), hook_request("cli_1", "Bash", {{"command", "dir"}}), expect("control_response"),
                                      hook_request("cli_2", "Bash", {{"command", "slow"}}), expect("control_response"), result_ok()})));
  auto auth = std::make_shared<LambdaAuth>([](const std::string&, const json& in) -> AuthDecision {
    if (in["command"] == "dir") throw std::runtime_error("gate bug");
    std::this_thread::sleep_for(std::chrono::seconds(3));
    return AuthDecision{true, "", std::nullopt};
  });
  BrainConfig c = f.config();
  c.gate_timeout_s = 0.4;
  Brain b(c, auth, nullptr);
  ask_all(b, "hi");
  auto d1 = f.response_for("cli_1")["response"]["hookSpecificOutput"];
  auto d2 = f.response_for("cli_2")["response"]["hookSpecificOutput"];
  CHECK(d1["permissionDecision"] == "deny");
  CHECK(d1["permissionDecisionReason"] == kMsgGateError);
  CHECK(d2["permissionDecision"] == "deny");
  CHECK(d2["permissionDecisionReason"] == kMsgGateError);
}

TEST_CASE("gate: can_use_tool goes through the same Authorizer") {
  Fake f;
  auto can_use = [](const std::string& id, const std::string& tool, json input) {
    return send({{"type", "control_request"}, {"request_id", id}, {"request", {{"subtype", "can_use_tool"}, {"tool_name", tool}, {"input", std::move(input)}, {"tool_use_id", "t"}}}});
  };
  f.set(cat(handshake(), json::array({expect("user"), can_use("cli_1", "Bash", {{"command", "dir"}}), expect("control_response"),
                                      can_use("cli_2", "Write", {{"file_path", "a"}}), expect("control_response"),
                                      can_use("cli_3", "Bash", {{"command", "dir"}}), expect("control_response"), result_ok()})));
  int calls = 0;
  auto auth = std::make_shared<LambdaAuth>([&](const std::string& n, const json&) -> AuthDecision {
    int k = ++calls;
    if (k == 3) throw std::runtime_error("boom");
    return n == "Bash" ? AuthDecision{true, "", std::nullopt} : AuthDecision{false, "No writing.", std::nullopt};
  }, "C:\\h");
  Brain b(f.config(), auth, nullptr);
  ask_all(b, "hi");
  auto r1 = f.response_for("cli_1")["response"];
  CHECK(r1["behavior"] == "allow");
  CHECK(r1["updatedInput"] == json({{"command", "cd 'C:/h' && dir"}}));
  auto r2 = f.response_for("cli_2")["response"];
  CHECK(r2["behavior"] == "deny");
  CHECK(r2["message"] == "No writing.");
  auto r3 = f.response_for("cli_3")["response"];
  CHECK(r3["behavior"] == "deny");
  CHECK(r3["message"] == kMsgGateError);
}

TEST_CASE("gate: unknown hook ids and request kinds are answered with errors, never with an allow") {
  Fake f;
  json bad_hook = send({{"type", "control_request"}, {"request_id", "cli_1"}, {"request", {{"subtype", "hook_callback"}, {"callback_id", "hook_9"}, {"input", json::object()}}}});
  json bad_kind = send({{"type", "control_request"}, {"request_id", "cli_2"}, {"request", {{"subtype", "mystery"}}}});
  f.set(cat(handshake(), json::array({expect("user"), bad_hook, expect("control_response"), bad_kind, expect("control_response"), result_ok()})));
  Brain b(f.config(), std::make_shared<LambdaAuth>([](const std::string&, const json&) { return AuthDecision{true, "", std::nullopt}; }), nullptr);
  ask_all(b, "hi");
  CHECK(f.response_for("cli_1")["subtype"] == "error");
  CHECK(f.response_for("cli_2")["subtype"] == "error");
}

TEST_CASE("gate: model speech is held while an authorization is pending") {
  Fake f;
  f.set(cat(cat(handshake(), json::array({expect("user"), hook_request("cli_1", "Bash", {{"command", "dir"}})})),
            cat(stream_text({"Spoken after the gate."}), json::array({result_ok(), expect("control_response")}))));
  using Clock = std::chrono::steady_clock;
  std::atomic<long long> gate_done_us{0};
  auto auth = std::make_shared<LambdaAuth>([&](const std::string&, const json&) {
    std::this_thread::sleep_for(std::chrono::milliseconds(600));
    gate_done_us = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now().time_since_epoch()).count();
    return AuthDecision{false, "no", std::nullopt};
  });
  Brain b(f.config(), auth, nullptr);
  long long spoke_us = 0;
  b.ask("hi", [&](const std::string&) { spoke_us = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now().time_since_epoch()).count(); });
  CHECK(gate_done_us.load() > 0);
  CHECK(spoke_us >= gate_done_us.load());
}

// ------------------------------------------------------------------------------------------ in-process MCP server

TEST_CASE("mcp: initialize, tools/list and tools/call (remember / forget / recall) over mcp_message") {
  TempDir md;
  MemoryOptions mo;
  mo.clock = [] { return LocalTime{2026, 11, 13, 9, 0}; };
  mo.vault.kdf = KdfParams{1024, 1, 1};
  mo.vault.use_dpapi = false;
  mo.vault.allow_weak_kdf_for_tests = true;
  Memory mem(md.path, std::move(mo));
  mem.create("throwaway passphrase 123");
  auto reg = std::make_shared<SimpleToolRegistry>();
  register_memory_tools(*reg, mem);

  auto mcp = [](const std::string& id, json message, const std::string& server = "max") {
    return send({{"type", "control_request"}, {"request_id", id}, {"request", {{"subtype", "mcp_message"}, {"server_name", server}, {"message", std::move(message)}}}});
  };
  auto rpc = [](int id, const std::string& method, json params = json::object()) {
    return json{{"jsonrpc", "2.0"}, {"id", id}, {"method", method}, {"params", std::move(params)}};
  };
  Fake f;
  f.set(cat(handshake(), json::array({expect("user"),
      mcp("m1", rpc(1, "initialize", {{"protocolVersion", "2025-06-18"}, {"capabilities", json::object()}, {"clientInfo", {{"name", "claude-code"}, {"version", "2"}}}})), expect("control_response"),
      mcp("m2", {{"jsonrpc", "2.0"}, {"method", "notifications/initialized"}}), expect("control_response"),
      mcp("m3", rpc(2, "tools/list")), expect("control_response"),
      mcp("m4", rpc(3, "tools/call", {{"name", "remember"}, {"arguments", {{"fact", "my test colour is teal"}, {"category", "preferences"}}}})), expect("control_response"),
      mcp("m5", rpc(4, "tools/call", {{"name", "recall"}, {"arguments", json::object()}})), expect("control_response"),
      mcp("m6", rpc(5, "tools/call", {{"name", "forget"}, {"arguments", {{"fact_id", "c1"}}}})), expect("control_response"),
      mcp("m7", rpc(6, "tools/call", {{"name", "remember"}, {"arguments", {{"fact", "   "}}}})), expect("control_response"),
      mcp("m8", rpc(7, "tools/call", {{"name", "nosuch"}, {"arguments", json::object()}})), expect("control_response"),
      mcp("m9", rpc(8, "tools/list"), "other"), expect("control_response"),
      mcp("m10", rpc(9, "resources/list")), expect("control_response"),
      mcp("m11", rpc(10, "ping")), expect("control_response"),
      result_ok()})));
  // The memory tools are served even with DenyAll: the gate decides in the hook, the MCP server just executes.
  Brain b(f.config(), deny_all(), reg);
  ask_all(b, "hi");
  auto mr = [&](const char* id) { return f.response_for(id)["response"]["mcp_response"]; };
  CHECK(mr("m1")["id"] == 1);
  CHECK(mr("m1")["result"]["protocolVersion"] == "2025-06-18");
  CHECK(mr("m1")["result"]["serverInfo"]["name"] == "max");
  CHECK(mr("m1")["result"]["capabilities"].contains("tools"));
  CHECK(mr("m2") == json({{"jsonrpc", "2.0"}, {"result", json::object()}}));
  auto tools = mr("m3")["result"]["tools"];
  REQUIRE(tools.size() == 4);
  CHECK(tools[0]["name"] == "remember");
  CHECK(tools[0]["inputSchema"]["required"] == json::array({"fact"}));
  CHECK(tools[1]["name"] == "forget");
  CHECK(tools[2]["name"] == "forget_all");
  CHECK(tools[3]["name"] == "recall");
  CHECK(mr("m4")["result"]["content"][0]["text"] == "Saved (id c1).");
  CHECK(mr("m4")["result"]["isError"] == false);
  CHECK(mr("m5")["result"]["content"][0]["text"].get<std::string>().find("my test colour is teal") != std::string::npos);
  CHECK(mr("m6")["result"]["content"][0]["text"] == "Forgotten.");
  CHECK(mem.facts().empty());
  CHECK(mr("m7")["result"]["isError"] == true);
  CHECK(mr("m8")["result"]["isError"] == true);
  CHECK(mr("m9")["error"]["code"] == -32601);
  CHECK(mr("m9")["error"]["message"] == "Server 'other' not found");
  CHECK(mr("m10")["error"]["code"] == -32601);
  CHECK(mr("m11")["result"] == json::object());
}

TEST_CASE("tools: remember stores through scrub and reports memory-full / secret-only refusals") {
  TempDir md;
  MemoryOptions mo;
  mo.vault.kdf = KdfParams{1024, 1, 1};
  mo.vault.use_dpapi = false;
  mo.vault.allow_weak_kdf_for_tests = true;
  Memory mem(md.path, std::move(mo));
  mem.create("throwaway passphrase 123");
  SimpleToolRegistry reg;
  register_memory_tools(reg, mem);
  std::string lorem;
  for (int i = 0; i < 20; ++i) lorem += "lorem ipsum ";
  auto r = reg.call("remember", {{"fact", "key sk-ant-api03-ABCDEFGHIJKLMNOPQRSTUV0123456789 here"}});
  CHECK_FALSE(r.is_error);
  CHECK(mem.facts()[0].text.find("sk-ant") == std::string::npos);
  r = reg.call("remember", {{"fact", "sk-ant-api03-ABCDEFGHIJKLMNOPQRSTUV0123456789"}});
  CHECK(r.is_error);
  CHECK(r.text.find("Refused") == 0);
  for (int i = 0; i < 90; ++i) reg.call("remember", {{"fact", "fact " + std::to_string(i) + " " + lorem}});
  r = reg.call("remember", {{"fact", "one more " + lorem}});
  CHECK(r.is_error);
  CHECK(r.text.find("Core memory is full") == 0);
  CHECK(reg.call("forget", {{"fact_id", "zzz"}}).text == "No fact with that id.");
  CHECK(reg.call("nope", json::object()).is_error);
}

// ------------------------------------------------------------------------------------------ interrupt, timeout, reconnect

TEST_CASE("turns: interrupt mid-reply sends the control request and the turn ends quietly") {
  Fake f;
  f.set(cat(cat(handshake(), json::array({expect("user")})),
            cat(json::array({send({{"type", "stream_event"}, {"event", {{"type", "message_start"}}}, {"parent_tool_use_id", nullptr}}),
                             send({{"type", "stream_event"}, {"event", {{"type", "content_block_start"}, {"content_block", {{"type", "text"}}}}}, {"parent_tool_use_id", nullptr}}),
                             send({{"type", "stream_event"}, {"event", {{"type", "content_block_delta"}, {"delta", {{"type", "text_delta"}, {"text", "First sentence. Second sen"}}}}}, {"parent_tool_use_id", nullptr}})}),
                json::array({expect("control_request:interrupt", "int"),
                             send({{"type", "control_response"}, {"response", {{"subtype", "success"}, {"request_id", "$int"}, {"response", json::object()}}}}),
                             send({{"type", "result"}, {"subtype", "error_during_execution"}, {"is_error", true}, {"session_id", "s"}, {"terminal_reason", "aborted_streaming"}, {"result", ""}})}))));
  Brain b(f.config(), deny_all(), nullptr);
  std::vector<std::string> got;
  TurnResult r = b.ask("tell me a story", [&](const std::string& s) {
    got.push_back(s);
    b.interrupt();
  });
  CHECK(got == std::vector<std::string>{"First sentence."});
  CHECK(r.interrupted);
  CHECK_FALSE(r.failed);
  CHECK(f.has_type("control_request"));
}

TEST_CASE("turns: a per-turn timeout interrupts the CLI and speaks the timeout sentence") {
  Fake f;
  f.set(cat(handshake(), json::array({expect("user"), expect("control_request:interrupt"),
                                      send({{"type", "result"}, {"subtype", "error_during_execution"}, {"is_error", true}, {"session_id", "s"}, {"terminal_reason", "aborted_streaming"}, {"result", ""}})})));
  BrainConfig c = f.config();
  c.turn_timeout_s = 0.6;
  Brain b(c, deny_all(), nullptr);
  TurnResult r;
  auto s = ask_all(b, "hi", &r);
  CHECK(s == std::vector<std::string>{kMsgTimeout});
  CHECK(r.failed);
}

TEST_CASE("turns: a dead CLI is reconnected once, resuming the captured session id") {
  Fake f;
  json spawn0 = cat(cat(handshake(), json::array({expect("user")})), cat(stream_text({"First answer."}), json::array({result_ok("sess-A"), expect("user"), json{{"exit", 1}}})));
  json spawn1 = cat(cat(handshake(), json::array({expect("user")})), cat(stream_text({"Recovered."}), json::array({result_ok("sess-A")})));
  f.set(json{{"spawns", json::array({spawn0, spawn1})}});
  Brain b(f.config(), deny_all(), nullptr);
  CHECK(ask_all(b, "one") == std::vector<std::string>{"First answer."});
  CHECK(b.session_id() == "sess-A");
  TurnResult r;
  CHECK(ask_all(b, "two", &r) == std::vector<std::string>{"Recovered."});
  CHECK_FALSE(r.failed);
  b.close();
  auto hellos = f.hellos();
  REQUIRE(hellos.size() == 2);
  auto has_arg = [](const json& h, const std::string& a) {
    for (const auto& x : h["argv"])
      if (x == a) return true;
    return false;
  };
  CHECK_FALSE(has_arg(hellos[0], "--resume=sess-A"));
  CHECK(has_arg(hellos[1], "--resume=sess-A"));
}

TEST_CASE("turns: giving up after one reconnect speaks the reconnect-failed sentence") {
  Fake f;
  json spawn = cat(handshake(), json::array({expect("user"), json{{"exit", 1}}}));
  f.set(json{{"spawns", json::array({spawn, spawn, spawn})}});
  Brain b(f.config(), deny_all(), nullptr);
  TurnResult r;
  auto s = ask_all(b, "hi", &r);
  CHECK(s == std::vector<std::string>{kMsgReconnectFailed});
  CHECK(r.failed);
}

// ------------------------------------------------------------------------------------------ process handling

TEST_CASE("process: closing the brain kills the CLI and everything it started") {
  Fake f;
  f.set(cat(handshake(), json::array({json{{"spawn_child", true}}, expect("user"), json{{"stall", true}}})));
  Brain b(f.config(), deny_all(), nullptr);
  b.start();
  DWORD cli_pid = b.session()->process()->pid();
  b.close();
  CHECK(process_gone(cli_pid));
  DWORD child = 0;
  for (const auto& l : f.lines())
    if (l.contains("child_pid")) child = l["child_pid"];
  REQUIRE(child != 0);
  CHECK(process_gone(child));
}

TEST_CASE("process: arguments reach the child exactly (spaces, quotes, backslashes, newlines, unicode)") {
  Fake f;
  f.set(handshake());
  BrainConfig c = f.config();
  const std::string prompt = "say \"hi\" there\nnew line \xc3\xa9 \xf0\x9f\x98\x80 trailing\\";
  c.system_prompt_override = prompt;
  Brain b(c, deny_all(), nullptr);
  b.start();
  b.close();
  auto hellos = f.hellos();
  REQUIRE(hellos.size() == 1);
  CHECK(hellos[0]["argv"][4] == prompt);
  CHECK(quote_arg(L"plain") == L"plain");
  CHECK(quote_arg(L"a b") == L"\"a b\"");
  CHECK(quote_arg(L"say \"hi\"") == L"\"say \\\"hi\\\"\"");
  CHECK(quote_arg(L"C:\\dir with space\\") == L"\"C:\\dir with space\\\\\"");
  CHECK(quote_arg(L"") == L"\"\"");
}

TEST_CASE("brain: summarize is a one-shot, tool-less, cheap-model CLI run (rollover summarizer)") {
  Fake f;
  f.set(json::array());
  BrainConfig c = f.config();
  c.cheap_model = "cheap-test-model";
  c.extra_env["MAX_FAKE_PRINT_OUT"] = "Owner likes tea. Booked dentist.\n";
  Brain b(c, std::make_shared<DenyAll>(), std::make_shared<SimpleToolRegistry>());
  CHECK(b.summarize("08:00 owner: I like tea") == "Owner likes tea. Booked dentist.");
  auto hellos = f.hellos();
  REQUIRE(hellos.size() == 1);
  std::string joined;
  for (const auto& a : hellos[0]["argv"]) joined += a.get<std::string>() + "|";
  CHECK(joined.find("--print|") != std::string::npos);
  CHECK(joined.find("--tools||--max-turns|1|") != std::string::npos);
  CHECK(joined.find("--model|cheap-test-model|") != std::string::npos);
  CHECK(joined.find("stream-json") == std::string::npos);
  CHECK(hellos[0]["env"]["ANTHROPIC_API_KEY"] == "");
  bool saw_in = false;
  for (const auto& l : f.lines())
    if (l.contains("print_in")) saw_in = l["print_in"].get<std::string>() == "Compress this log:\n\n08:00 owner: I like tea";
  CHECK(saw_in);
  // empty answer = failure (the app then leaves the raw days)
  c.extra_env["MAX_FAKE_PRINT_OUT"] = "  ";
  Brain b2(c, std::make_shared<DenyAll>(), std::make_shared<SimpleToolRegistry>());
  CHECK_THROWS(b2.summarize("x"));
}

// ------------------------------------------------------------------------------------------ concise replies and speculative holds

namespace {
// One API message streamed the way the CLI does: text, then optionally a tool call, then message_stop.
json stream_message(const std::string& text, bool tool) {
  json steps = json::array();
  auto ev = [&](json e) { steps.push_back(send({{"type", "stream_event"}, {"event", std::move(e)}, {"session_id", "sess-1"}, {"parent_tool_use_id", nullptr}, {"uuid", "u"}})); };
  ev({{"type", "message_start"}});
  ev({{"type", "content_block_start"}, {"index", 0}, {"content_block", {{"type", "text"}, {"text", ""}}}});
  ev({{"type", "content_block_delta"}, {"index", 0}, {"delta", {{"type", "text_delta"}, {"text", text}}}});
  ev({{"type", "content_block_stop"}, {"index", 0}});
  if (tool) {
    ev({{"type", "content_block_start"}, {"index", 1}, {"content_block", {{"type", "tool_use"}, {"id", "tu1"}, {"name", "Bash"}, {"input", json::object()}}}});
    ev({{"type", "content_block_stop"}, {"index", 1}});
  }
  ev({{"type", "message_delta"}, {"delta", {{"stop_reason", tool ? "tool_use" : "end_turn"}}}});
  ev({{"type", "message_stop"}});
  return steps;
}
}  // namespace

TEST_CASE("brain: speak_progress = false speaks only the last message of a turn; true speaks text between tool calls too") {
  for (const bool progress : {false, true}) {
    Fake f;
    f.set(cat(cat(cat(handshake(), json::array({expect("user"), sys_init()})), stream_message("Let me look at that first.", true)),
              cat(stream_message("Done.", false), json::array({result_ok()}))));
    BrainConfig c = f.config();
    c.speak_progress = progress;
    Brain b(c, deny_all(), nullptr);
    const auto said = ask_all(b, "open youtube");
    if (progress) CHECK(said == std::vector<std::string>{"Let me look at that first.", "Done."});
    else CHECK(said == std::vector<std::string>{"Done."});
  }
}

TEST_CASE("brain: the reply to an action turn is cut to its first sentence, but not an answer, a failure or a question") {
  struct C {
    const char* ask;
    const char* final_text;
    std::vector<std::string> want;
  };
  const C cases[] = {
      {"create a file called a on my desktop", "Done. I created the file in Documents. Then I renamed it.", {"Done."}},
      {"open notepad then close it", "Opened it. I closed it again. Anything else?", {"Opened it.", "I closed it again.", "Anything else?"}},
      {"list the files on my desktop", "You have a. You have b. You have c.", {"You have a.", "You have b.", "You have c."}},
      {"delete the file", "I couldn't do that. It was blocked. Sorry.", {"I couldn't do that.", "It was blocked.", "Sorry."}},
  };
  for (const auto& c : cases) {
    Fake f;
    f.set(cat(cat(cat(handshake(), json::array({expect("user"), sys_init()})), stream_message("Checking.", true)),
              cat(stream_message(c.final_text, false), json::array({result_ok()}))));
    BrainConfig bc = f.config();
    bc.speak_progress = false;
    Brain b(bc, deny_all(), nullptr);
    CAPTURE(c.ask);
    CHECK(ask_all(b, c.ask) == c.want);
  }
}

TEST_CASE("brain: tool requests wait while held, then go through the authorizer; a denied hold never reaches it") {
  for (const bool release : {true, false}) {
    Fake f;
    f.set(cat(handshake(), json::array({expect("user"), hook_request("cli_1", "Bash", {{"command", "dir"}}), expect("control_response"), result_ok()})));
    std::atomic<int> auth_calls{0};
    auto auth = std::make_shared<LambdaAuth>([&](const std::string&, const json&) {
      ++auth_calls;
      return AuthDecision{true, "", std::nullopt};
    });
    Brain b(f.config(), auth, nullptr);
    b.hold_tools();
    std::thread t([&] { ask_all(b, "hi"); });
    std::this_thread::sleep_for(std::chrono::milliseconds(700));
    CHECK(auth_calls.load() == 0);  // held: not asked, not run
    CHECK(f.response_for("cli_1").is_null());
    if (release) b.release_tools();
    else b.deny_held_tools();
    t.join();
    const auto out = f.response_for("cli_1")["response"]["hookSpecificOutput"];
    if (release) {
      CHECK(auth_calls.load() == 1);
      CHECK(out["permissionDecision"] == "allow");
    } else {
      CHECK(auth_calls.load() == 0);
      CHECK(out["permissionDecision"] == "deny");
    }
    b.release_tools();
  }
}

// ------------------------------------------------------------------------------------------ automatic model switching

namespace {
json set_model_ok(const std::string& var) {
  return send({{"type", "control_response"}, {"response", {{"subtype", "success"}, {"request_id", "$" + var}, {"response", json::object()}}}});
}
std::vector<std::string> set_model_requests(const Fake& f) {
  std::vector<std::string> v;
  for (const auto& l : f.lines())
    if (l.contains("in") && l["in"].value("type", "") == "control_request" && l["in"]["request"].value("subtype", "") == "set_model")
      v.push_back(l["in"]["request"].value("model", ""));
  return v;
}
}  // namespace

TEST_CASE("brain: auto_model starts on the standard model and the router switches the same session before the turn") {
  Fake f;
  BrainConfig cfg = f.config();
  cfg.auto_model = true;
  cfg.warm_models = false;  // the scripted CLI expects exactly the set_model requests each test lists
  f.set(cat(cat(cat(handshake(), json::array({expect("control_request:set_model", "sm"), set_model_ok("sm"), expect("user"), sys_init()})),
                 stream_text({"It is noon."})),
            json::array({result_ok()})));
  Brain b(cfg, deny_all(), nullptr);
  b.start();
  const auto args = b.build_args(std::nullopt);
  REQUIRE(std::find(args.begin(), args.end(), "--model") != args.end());
  CHECK(*(std::find(args.begin(), args.end(), "--model") + 1) == "claude-sonnet-5-5");
  CHECK(std::find(args.begin(), args.end(), "--system-prompt")[1].find("think_harder") != std::string::npos);
  TurnResult r;
  auto s = ask_all(b, "what time is it", &r);  // light: the session was started on Sonnet
  CHECK(s == std::vector<std::string>{"It is noon."});
  CHECK(r.tier == "light");
  CHECK(r.model == "fake");
  CHECK(b.current_model() == "claude-haiku-5-5");
  b.close();
  CHECK(set_model_requests(f) == std::vector<std::string>{"claude-haiku-5-5"});
  CHECK(f.hellos().size() == 1);  // one process: no restart
}

TEST_CASE("brain: think_harder switches the running turn up, says One moment, and needs no confirmation from the authorizer") {
  Fake f;
  BrainConfig cfg = f.config();
  cfg.auto_model = true;
  cfg.warm_models = false;  // the scripted CLI expects exactly the set_model requests each test lists
  auto mcp_call = [](const std::string& id, json args) {
    return send({{"type", "control_request"}, {"request_id", id},
                 {"request", {{"subtype", "mcp_message"}, {"server_name", "max"},
                              {"message", {{"jsonrpc", "2.0"}, {"id", 7}, {"method", "tools/call"},
                                           {"params", {{"name", "think_harder"}, {"arguments", std::move(args)}}}}}}}});
  };
  json steps = cat(handshake(), json::array({expect("control_request:set_model", "sm1"), set_model_ok("sm1"), expect("user"), sys_init(),
                                             mcp_call("m1", {{"level", "deep"}, {"reason", "needs research"}}),
                                             expect("control_request:set_model", "sm2"), set_model_ok("sm2"), expect("control_response")}));
  f.set(cat(cat(steps, stream_text({"Here is the answer."})), json::array({result_ok()})));
  bool asked = false;
  Brain b(cfg, std::make_shared<LambdaAuth>([&](const std::string&, const json&) { asked = true; return AuthDecision{false, "no", std::nullopt}; }), nullptr);
  b.start();
  TurnResult r;
  auto s = ask_all(b, "what time is it", &r);
  REQUIRE(s.size() == 2);
  CHECK(s[0] == "One moment.");
  CHECK(s[1] == "Here is the answer.");
  CHECK(r.escalations == 1);
  CHECK(r.tier == "deep");
  CHECK(b.current_model() == "claude-opus-5-5");
  CHECK_FALSE(asked);
  b.close();
  CHECK(set_model_requests(f) == std::vector<std::string>{"claude-haiku-5-5", "claude-opus-5-5"});
  bool ok = false;
  for (const auto& l : f.lines())
    if (l.contains("in") && l["in"].value("type", "") == "control_response" && l["in"]["response"].value("request_id", "") == "m1") {
      const json& mr = l["in"]["response"]["response"]["mcp_response"]["result"];
      ok = mr["isError"] == false && mr["content"][0]["text"].get<std::string>().find("stronger model") != std::string::npos;
    }
  CHECK(ok);
}

TEST_CASE("brain: think_harder outside a turn or to a bad level does nothing") {
  Fake f;
  BrainConfig cfg = f.config();
  cfg.auto_model = true;
  cfg.warm_models = false;  // the scripted CLI expects exactly the set_model requests each test lists
  Brain b(cfg, deny_all(), nullptr);
  CHECK(b.escalate("deep").is_error);
  CHECK(b.escalate("light").is_error);
  CHECK(b.escalate("bogus").is_error);
  CHECK(b.model_for(Tier::Deep) == "claude-opus-5-5");
}

TEST_CASE("brain: a quick-answer request is capped at two sentences, adds a note for the model and refuses think_harder") {
  Fake f;
  BrainConfig cfg = f.config();
  cfg.auto_model = true;
  cfg.warm_models = false;  // the scripted CLI expects exactly the set_model requests each test lists
  cfg.speak_progress = false;
  f.set(cat(cat(cat(handshake(), json::array({expect("control_request:set_model", "sm"), set_model_ok("sm"), expect("user"), sys_init()})),
                 stream_message("One. Two. Three. Four.", false)),
            json::array({result_ok()})));
  Brain b(cfg, deny_all(), nullptr);
  b.start();
  TurnResult r;
  CHECK(ask_all(b, "quick answer: explain quantum entanglement in depth", &r) == std::vector<std::string>{"One.", "Two."});
  CHECK(r.tier == "light");
  bool noted = false;
  for (const auto& l : f.lines())
    if (l.contains("in") && l["in"].value("type", "") == "user") noted = l.dump().find("do not call think_harder") != std::string::npos;
  CHECK(noted);
  b.close();
}

TEST_CASE("brain: think_harder is refused during a quick-answer turn") {
  Fake f;
  BrainConfig cfg = f.config();
  cfg.auto_model = true;
  cfg.warm_models = false;  // the scripted CLI expects exactly the set_model requests each test lists
  const json call = send({{"type", "control_request"}, {"request_id", "m1"},
                          {"request", {{"subtype", "mcp_message"}, {"server_name", "max"},
                                       {"message", {{"jsonrpc", "2.0"}, {"id", 7}, {"method", "tools/call"},
                                                    {"params", {{"name", "think_harder"}, {"arguments", {{"level", "deep"}, {"reason", "depth"}}}}}}}}}});
  json steps = cat(handshake(), json::array({expect("control_request:set_model", "sm1"), set_model_ok("sm1"), expect("user"), sys_init(), call,
                                             expect("control_response")}));
  f.set(cat(cat(steps, stream_text({"Entangled particles share a state."})), json::array({result_ok()})));
  Brain b(cfg, deny_all(), nullptr);
  b.start();
  TurnResult r;
  CHECK(ask_all(b, "quick answer: explain quantum entanglement in depth", &r) == std::vector<std::string>{"Entangled particles share a state."});
  CHECK(r.escalations == 0);
  CHECK(r.tier == "light");
  b.close();
  CHECK(set_model_requests(f) == std::vector<std::string>{"claude-haiku-5-5"});
}

TEST_CASE("brain: auto_model appends a one-line length reminder to the request: brief by default, summary-and-offer for deep") {
  const struct {
    const char* ask;
    const char* needle;
  } cases[] = {{"what time is it", "one to three short sentences"}, {"research the history of tea", "at most seven short sentences"}};
  for (const auto& c : cases) {
    Fake f;
    BrainConfig cfg = f.config();
    cfg.auto_model = true;
    cfg.warm_models = false;  // the scripted CLI expects exactly the set_model requests each test lists
    f.set(cat(cat(cat(handshake(), json::array({expect("control_request:set_model", "sm"), set_model_ok("sm"), expect("user"), sys_init()})),
                   stream_text({"Fine."})),
              json::array({result_ok()})));
    Brain b(cfg, deny_all(), nullptr);
    b.start();
    ask_all(b, c.ask);
    bool noted = false;
    for (const auto& l : f.lines())
      if (l.contains("in") && l["in"].value("type", "") == "user") noted = l.dump().find(c.needle) != std::string::npos;
    CAPTURE(c.ask);
    CHECK(noted);
    b.close();
  }
}

TEST_CASE("brain: [brain] auto_model keys, tier models and effort come from the config; auto mode treats the legacy effort low as unset") {
  auto cfg = nlohmann::json::parse(R"({"brain":{"model":"claude-sonnet-5-5","effort":"low","auto_model":true,"deep_model":"d"}})");
  BrainConfig c = BrainConfig::from_config(cfg);
  CHECK(c.auto_model);
  CHECK(c.effort == "medium");
  CHECK(c.deep_model == "d");
  CHECK(c.light_model == "claude-haiku-5-5");
  cfg["brain"]["auto_model"] = false;
  c = BrainConfig::from_config(cfg);
  CHECK_FALSE(c.auto_model);
  CHECK(c.effort == "low");
  CHECK(c.model == "claude-sonnet-5-5");
  CHECK(BrainConfig::from_config(nlohmann::json::object()).auto_model);
}

// ------------------------------------------------------------------------------------------ latency: warm-up and provisional sentences

TEST_CASE("brain: a fresh auto_model session starts on the light model, warms every tier once, and the first light turn needs no switch") {
  Fake f;
  BrainConfig cfg = f.config();
  cfg.auto_model = true;  // warm_models is on by default
  json steps = handshake();
  for (const char* v : {"s1", "s2", "s3"})
    for (const auto& st : json::array({expect("control_request:set_model", v), set_model_ok(v)})) steps.push_back(st);
  f.set(cat(cat(cat(steps, json::array({expect("user"), sys_init()})), stream_text({"It is noon."})), json::array({result_ok()})));
  Brain b(cfg, deny_all(), nullptr);
  b.start();
  const auto args = b.build_args(std::nullopt);
  REQUIRE(std::find(args.begin(), args.end(), "--model") != args.end());
  CHECK(*(std::find(args.begin(), args.end(), "--model") + 1) == "claude-haiku-5-5");
  for (int i = 0; i < 400 && set_model_requests(f).size() < 3; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
  CHECK(set_model_requests(f) == std::vector<std::string>{"claude-sonnet-5-5", "claude-opus-5-5", "claude-haiku-5-5"});
  for (int i = 0; i < 100 && b.current_model() != "claude-haiku-5-5"; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
  TurnResult r;
  const auto s = ask_all(b, "what time is it", &r);  // light: already on the light model
  CHECK(s == std::vector<std::string>{"It is noon."});
  CHECK(r.tier == "light");
  CHECK(r.timing.switch_ms < 0);  // no set_model before the request
  b.close();
  CHECK(set_model_requests(f).size() == 3);
}

TEST_CASE("brain: warm_models = false keeps the old start (standard model, no warm-up requests)") {
  Fake f;
  BrainConfig cfg = f.config();
  cfg.auto_model = true;
  cfg.warm_models = false;
  f.set(cat(handshake(), json::array({expect("user"), sys_init()})));
  Brain b(cfg, deny_all(), nullptr);
  b.start();
  const auto args = b.build_args(std::nullopt);
  CHECK(*(std::find(args.begin(), args.end(), "--model") + 1) == "claude-sonnet-5-5");
  std::this_thread::sleep_for(std::chrono::milliseconds(150));
  CHECK(set_model_requests(f).empty());
  b.close();
}

TEST_CASE("brain: provisional sentences are offered while the message is still open, cancelled when a tool call follows, and the final answer is unchanged") {
  for (const bool tool : {false, true}) {
    Fake f;
    BrainConfig cfg = f.config();
    cfg.speak_progress = false;
    cfg.spec_tts = true;
    json steps = cat(cat(handshake(), json::array({expect("user"), sys_init()})), stream_message("Opening it now.", tool));
    if (tool) steps = cat(steps, stream_message("Done.", false));
    f.set(cat(steps, json::array({result_ok()})));
    Brain b(cfg, deny_all(), nullptr);
    std::mutex mu;
    std::vector<std::string> provisional;
    int cancels = 0;
    b.set_provisional([&](const std::string& s) { std::lock_guard lk(mu); provisional.push_back(s); },
                      [&] { std::lock_guard lk(mu); ++cancels; });
    TurnResult r;
    const auto said = ask_all(b, "open it", &r);
    std::lock_guard lk(mu);
    CAPTURE(tool);
    REQUIRE_FALSE(provisional.empty());
    CHECK(provisional.front() == "Opening it now.");  // known as soon as the sentence is complete
    CHECK(cancels == (tool ? 1 : 0));                  // a tool call in the same message: the sentence is never spoken
    CHECK(said == (tool ? std::vector<std::string>{"Done."} : std::vector<std::string>{"Opening it now."}));
    if (tool) CHECK(provisional.size() == 2);  // the final message's "Done." is offered too, and spoken
  }
}

TEST_CASE("brain: spec_tts = false never offers provisional sentences") {
  Fake f;
  BrainConfig cfg = f.config();
  cfg.speak_progress = false;
  cfg.spec_tts = false;
  f.set(cat(cat(cat(handshake(), json::array({expect("user"), sys_init()})), stream_message("Fine.", false)), json::array({result_ok()})));
  Brain b(cfg, deny_all(), nullptr);
  int calls = 0;
  b.set_provisional([&](const std::string&) { ++calls; }, [&] { ++calls; });
  CHECK(ask_all(b, "hi") == std::vector<std::string>{"Fine."});
  CHECK(calls == 0);
}
