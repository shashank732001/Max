// Unit tests of the gate port.  The corpora (tests/gate/corpus/*.jsonl) are generated from the Python gate by
// tools/gate_gen_*.py; each test replays one corpus and requires zero mismatches.
#include <doctest/doctest.h>

#include <atomic>
#include <chrono>
#include <thread>

#include "gate/assess.hpp"
#include "gate/gate.hpp"
#include "gate/internal.hpp"
#include "gate/pyre.hpp"
#include "parity.hpp"

using namespace max::gate;

static void expect_clean(const std::string& corpus) {
  auto rep = parity::run(corpus, GATE_CORPUS_DIR, 5);
  INFO(parity::format(rep, 400));
  CHECK(rep.rows > 0);
  CHECK(rep.mismatches == 0);
  CHECK(rep.unimplemented == 0);
}

TEST_CASE("python library behaviours (difflib, fnmatch, ntpath, ipaddress, urlsplit, unicode) match CPython") { expect_clean("lib"); }

TEST_CASE("pure helper functions of riskgate.py match the Python implementation") { expect_clean("helpers"); }

TEST_CASE("hits (strict and relaxed _assess_hits / _assess_relaxed) match the Python implementation") { expect_clean("hits"); }

TEST_CASE("assess verdicts (decision, rule ids, reason, summary, challenge) match under both profiles") { expect_clean("assess"); }

TEST_CASE("RiskGate.authorize scripted traces (dialogue, grants, taint, audit) match") { expect_clean("stateful"); }

// ---------------------------------------------------------------- gate review (docs/GATE_REVIEW.md)
TEST_CASE("regress: every disagreement found by differential testing, plus hand-written adversarial rows") {
  expect_clean("regress");
  expect_clean("regress_traces");
}

TEST_CASE("fuzz sample: representative rows of every generated family (the bulk is regenerated from seeds)") {
  expect_clean("fuzz");
  expect_clean("fuzz_traces");
}

TEST_CASE("the gate's JSON parser matches json.loads / json.dumps (surrogates, NaN, big ints, duplicate keys, errors)") { expect_clean("json"); }

TEST_CASE("JSON boundary: lone surrogates are kept, depth is bounded, garbage is an error") {
  Json j = parse_python_json(R"({"a":"\ud800","b":"x\udc00y","c":"\ud83d\ude00"})");
  CHECK(py::len(j["a"].get<std::string>()) == 1);
  CHECK(py::len(j["c"].get<std::string>()) == 1);
  const std::string bs(1, char(92));
  const std::string want = "{\"a\": \"" + bs + "ud800\", \"b\": \"x" + bs + "udc00y\", \"c\": \"" + bs + "ud83d" + bs + "ude00\"}";
  const std::string got = json_dumps(j);
  CHECK(got == want);
  const std::string dup = json_dumps(parse_python_json(R"({"a":1,"b":2,"a":3})"));
  CHECK(dup == "{\"a\": 3, \"b\": 2}");  // dict semantics
  CHECK_THROWS(parse_python_json("{\"a\":"));
  CHECK_THROWS(parse_python_json("\"\xed\xa0\x80\""));  // a raw (unescaped) surrogate byte sequence is invalid UTF-8
  CHECK_THROWS(parse_python_json("[1,]"));
  CHECK_NOTHROW(parse_python_json(std::string(900, '[') + std::string(900, ']')));
  CHECK_THROWS(parse_python_json(std::string(1100, '[') + std::string(1100, ']')));  // Python: RecursionError
  PolicyContext ctx;
  ctx.home = R"(C:\Users\u)";
  ctx.max_root = R"(C:\Users\u\playground\max)";
  ctx.cwd = ctx.home;
  Verdict v = assess("PowerShell", parse_python_json(R"({"command":"echo \ud800"})"), ctx);
  CHECK(v.reason != "GATE-ERR");  // Python: a normal verdict, not a failure
}

TEST_CASE("resource bounds: a pathological input ends in GATE-ERR / DENY within the time budget, never a hang") {
  PolicyContext ctx;
  ctx.home = R"(C:\Users\u)";
  ctx.max_root = R"(C:\Users\u\playground\max)";
  ctx.cwd = ctx.home;
  ctx.profile = "relaxed";
  Json in = Json::object();
  std::string cmd = "powershell -enc ";
  for (int i = 0; i < 100000; ++i) cmd += "`n";
  in["command"] = cmd;
  py::set_time_budget_ms(500);
  auto t0 = std::chrono::steady_clock::now();
  Verdict v = assess("Bash", in, ctx);
  double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  py::set_time_budget_ms(4000);
  CHECK(v.decision == Decision::Deny);
  CHECK(v.reason == "GATE-ERR");
  CHECK(secs < 5.0);
  // a tiny PCRE2 step limit also fails closed
  py::set_match_limit(1);
  Json q = Json::object();
  q["command"] = "Remove-Item C:\\Users\\u\\Documents\\old-project -Recurse -Force";
  Verdict w = assess("PowerShell", q, ctx);
  py::set_match_limit(0);
  CHECK(w.reason == "GATE-ERR");
  CHECK(assess("PowerShell", q, ctx).reason != "GATE-ERR");  // and the default limit is generous for a normal command
}

TEST_CASE("exceptions never escape assess / authorize: every failure ends in the fail-closed result") {
  PolicyContext ctx;
  ctx.home = R"(C:\Users\u)";
  ctx.max_root = R"(C:\Users\u\playground\max)";
  ctx.cwd = ctx.home;
  Json deep = Json::array();
  Json* p = &deep;
  for (int i = 0; i < 1500; ++i) { p->push_back(Json::array()); p = &(*p)[0]; }
  Json in = Json::object();
  in["x"] = deep;
  Verdict v = assess("mcp__x__transfer", in, ctx);  // REPEAT tier -> canonical()/dump of a 1500-deep value
  CHECK((v.decision == Decision::Deny || v.decision == Decision::Repeat));
  GateCallbacks cb;  // every callback empty: the first use throws std::bad_function_call
  RiskGate g(cb, ctx);
  auto r = g.authorize("Read", Json::object({{"file_path", "x"}}));
  CHECK(r.first == false);
}

TEST_CASE("thread safety: one RiskGate shared by many threads decides exactly like a serial run") {
  PolicyContext ctx;
  ctx.home = R"(C:\Users\u)";
  ctx.max_root = R"(C:\Users\u\playground\max)";
  ctx.cwd = ctx.home;
  ctx.profile = "relaxed";
  std::atomic<int> said{0}, audits{0}, inside{0}, max_inside{0};
  GateCallbacks cb;
  cb.say = [&](const std::string&) { ++said; };
  cb.listen = [&](double) -> std::optional<std::string> {
    int now = ++inside;
    int prev = max_inside.load();
    while (now > prev && !max_inside.compare_exchange_weak(prev, now)) {}
    std::this_thread::sleep_for(std::chrono::milliseconds(1));  // a dialogue in progress: another thread must not enter
    --inside;
    return std::string("yes");
  };
  cb.audit = [&](const Json&) { ++audits; };
  cb.clock = [] { return 1000.0; };
  cb.resolve_paths = [](const std::vector<std::string>& paths) {
    Json real = Json::object(), ex = Json::object();
    for (const auto& s : paths) { real[s] = s; ex[s] = true; }
    return Json::object({{"real", real}, {"exists", ex}});
  };
  cb.choice = [] { return std::string("falcon"); };
  RiskGate gate(cb, ctx);
  struct Case { std::string tool; Json input; bool allowed; };
  std::vector<Case> cases = {
      {"Read", Json::object({{"file_path", R"(C:\Users\u\Documents\notes.txt)"}}), true},
      {"PowerShell", Json::object({{"command", R"(Remove-Item C:\Users\u\Downloads\old.zip)"}}), true},   // CONFIRM, answered "yes"
      {"Read", Json::object({{"file_path", R"(C:\Users\u\playground\max\data\core.mem)"}}), false},          // DENY
      {"Frobnicate", Json::object({{"x", 1}}), true},                                                      // CONFIRM unknown tool, "yes"
  };
  const int kThreads = 8, kPer = 25;
  std::atomic<int> wrong{0};
  std::vector<std::thread> ts;
  for (int t = 0; t < kThreads; ++t)
    ts.emplace_back([&, t] {
      for (int i = 0; i < kPer; ++i) {
        const Case& c = cases[static_cast<size_t>(t + i) % cases.size()];
        auto res = gate.authorize(c.tool, c.input);
        if (res.first != c.allowed) ++wrong;
        gate.begin_turn();
        (void)gate.state();
        (void)assess(c.tool, c.input, ctx);  // pure: no lock needed
      }
    });
  for (auto& th : ts) th.join();
  CHECK(wrong == 0);
  CHECK(audits == kThreads * kPer);
  CHECK(max_inside == 1);  // dialogues never overlapped
  CHECK(said > 0);
}

TEST_CASE("spot checks") {
  CHECK(py::difflib_ratio("abc", "abc") == 1.0);
  CHECK(py::difflib_ratio("", "") == 1.0);
  CHECK(n("C:/USERS/U/playground/MAX/data/../data/vault.key") == R"(c:\users\u\playground\max\data\vault.key)");
  CHECK(classify_answer("yes please") == "yes");
  CHECK(classify_answer("yes but only a") == "no");
  CHECK(WORDS.size() == 64);
}

// ---------------------------------------------------------------- C++-only additions (no Python counterpart)
namespace {
struct Rig {
  std::vector<std::string> said, chimes;
  std::vector<Json> audits;
  std::vector<std::optional<std::string>> answers;
  size_t next = 0;
  GateCallbacks cb;
  Rig() {
    cb.say = [this](const std::string& t) { said.push_back(t); };
    cb.listen = [this](double) -> std::optional<std::string> { return next < answers.size() ? answers[next++] : std::nullopt; };
    cb.audit = [this](const Json& r) { audits.push_back(r); };
    cb.chime = [this](const std::string& k) { chimes.push_back(k); };
    cb.clock = [] { return 1000.0; };
    cb.choice = [] { return std::string("falcon"); };
  }
};
}  // namespace

TEST_CASE("confirm_custom: the gate's own yes/no dialogue for a caller-supplied prompt (C++ only)") {
  PolicyContext ctx;
  ctx.home = R"(C:\Users\u)";
  ctx.max_root = R"(C:\Users\u\max)";
  ctx.cwd = ctx.home;
  ctx.profile = "relaxed";
  const Json in = Json::object({{"ref", "e7"}});
  {  // yes
    Rig r;
    r.answers = {std::string("yes please")};
    RiskGate g(r.cb, ctx);
    auto res = g.confirm_custom("mcp__max__desktop_ui_click", in, "press Send in Mail", "UI-SEND");
    CHECK(res.first);
    REQUIRE(r.said.size() == 1);
    CHECK(r.said[0] == "Heads up, I'm about to press Send in Mail. Cool? Yes or no.");
    CHECK(r.chimes == std::vector<std::string>{"confirm"});
    REQUIRE(r.audits.size() == 1);
    CHECK(r.audits[0]["ev"] == "gate");
    CHECK(r.audits[0]["decision"] == "CONFIRM");
    CHECK(r.audits[0]["rules"] == Json::array({"UI-SEND"}));
    CHECK(r.audits[0]["result"] == "allowed");
    CHECK(r.audits[0]["asked"] == true);
    CHECK(g.grant_count() == 0);  // no grant: the next press asks again
  }
  {  // no, silence, unclear: all refused; silence retries once then times out
    for (std::vector<std::optional<std::string>> answers :
         {std::vector<std::optional<std::string>>{std::string("no")}, std::vector<std::optional<std::string>>{},
          std::vector<std::optional<std::string>>{std::string("hmm"), std::string("what")}}) {
      Rig r;
      r.answers = answers;
      RiskGate g(r.cb, ctx);
      auto res = g.confirm_custom("mcp__max__desktop_ui_click", in, "press Delete in Files", "UI-DELETE");
      CHECK_FALSE(res.first);
      CHECK_FALSE(res.second.empty());
      REQUIRE_FALSE(r.audits.empty());
      CHECK(r.audits.back()["result"] != "allowed");
    }
  }
  {  // a failing say callback (or clock) is a denial
    Rig r;
    r.cb.say = [](const std::string&) { throw std::runtime_error("no audio"); };
    r.answers = {std::string("yes")};
    RiskGate g(r.cb, ctx);
    CHECK_FALSE(g.confirm_custom("t", in, "press Send in Mail", "UI-SEND").first);
    Rig r2;
    r2.cb.clock = []() -> double { throw std::runtime_error("clock"); };
    RiskGate g2(r2.cb, ctx);
    CHECK_FALSE(g2.confirm_custom("t", in, "press Send in Mail", "UI-SEND").first);
  }
}

TEST_CASE("self_roots: program folders (exe, DLLs, models, a second Max folder) are protected like Max's folder; their data folder is a vault") {
  PolicyContext ctx;
  ctx.home = R"(C:\Users\u)";
  ctx.max_root = R"(C:\Users\u\cfg)";
  ctx.cwd = ctx.home;
  ctx.profile = "relaxed";
  const std::string exe = R"(C:\Users\u\apps\max)";
  auto verdict = [&](const std::string& tool, const Json& in, const PolicyContext& c) { return assess(tool, in, c); };
  auto rd = [](const std::string& p) { return Json::object({{"file_path", p}}); };
  // without self_roots the exe folder is just a folder under the home folder
  CHECK(verdict("Write", rd(exe + R"(\max.exe)"), ctx).decision != Decision::Deny);
  ctx.self_roots = {exe};
  for (const char* f : {R"(\max.exe)", R"(\onnxruntime.dll)", R"(\sherpa-onnx-c-api.dll)", R"(\config.toml)", R"(\models\silero_vad.onnx)"}) {
    CAPTURE(f);
    CHECK(verdict("Write", rd(exe + f), ctx).decision == Decision::Deny);   // cannot be replaced or edited
    CHECK(verdict("Edit", rd(exe + f), ctx).decision == Decision::Deny);
    CHECK(verdict("Read", rd(exe + f), ctx).decision == Decision::Allow);   // reading program files stays allowed (as for max_root)
  }
  for (const char* f : {R"(\data\vault.key)", R"(\data\core.mem)", R"(\data\week.mem)", R"(\data\secrets.mem)", R"(\data\unlock.fail)", R"(\data\anything.bin)"}) {
    CAPTURE(f);
    CHECK(verdict("Read", rd(exe + f), ctx).decision == Decision::Deny);
    CHECK(verdict("Write", rd(exe + f), ctx).decision == Decision::Deny);
    CHECK(verdict("PowerShell", Json::object({{"command", std::string("Get-Content '") + exe + f + "'"}}), ctx).decision == Decision::Deny);
  }
  // the configured root keeps its behaviour, and other folders are unaffected
  CHECK(verdict("Read", rd(ctx.max_root + R"(\data\core.mem)"), ctx).decision == Decision::Deny);
  CHECK(verdict("Write", rd(ctx.max_root + R"(\config.toml)"), ctx).decision == Decision::Deny);
  CHECK(verdict("Read", rd(R"(C:\Users\u\apps\maxtool\data\core.mem)"), ctx).decision == Decision::Deny);  // vault names anywhere
  CHECK(verdict("Write", rd(R"(C:\Users\u\apps\maxx\file.txt)"), ctx).decision != Decision::Deny);          // sibling folder: not protected
}

// ---------------------------------------------------------------- end-to-end findings (C++ only; documented in docs/GATE_REVIEW.md)
namespace {
PolicyContext relaxed_ctx(const std::string& cwd) {
  PolicyContext ctx;
  ctx.home = R"(C:\Users\u)";
  ctx.max_root = R"(C:\Users\u\max)";
  ctx.cwd = cwd;
  ctx.profile = "relaxed";
  ctx.extra_delete_shapes = true;
  ctx.env = {{"USERPROFILE", R"(C:\Users\u)"}, {"LOCALAPPDATA", R"(C:\Users\u\AppData\Local)"}, {"TEMP", R"(C:\Users\u\AppData\Local\Temp)"},
             {"APPDATA", R"(C:\Users\u\AppData\Roaming)"}, {"WINDIR", R"(C:\Windows)"}, {"SYSTEMDRIVE", "C:"}};
  return ctx;
}
int shell_tier(const std::string& cmd, const PolicyContext& ctx, const std::string& tool = "PowerShell") {
  return static_cast<int>(assess(tool, Json::object({{"command", cmd}}), ctx).decision);
}
}  // namespace

TEST_CASE("deletes in the relaxed profile: every common shape asks, outside %TEMP% and Max's own Write-created files") {
  const PolicyContext ctx = relaxed_ctx(R"(C:\Users\u\sandbox)");
  const int confirm = static_cast<int>(Decision::Confirm), allow = static_cast<int>(Decision::Allow);
  for (const char* c : {"Remove-Item note2.txt", "rm note2.txt", "del note2.txt", "erase note2.txt", "ri note2.txt", "rd sub", "rmdir sub",
                        "Remove-Item -LiteralPath note2.txt", "Remove-Item -Path note2.txt -Force", R"(Remove-Item C:\Users\u\sandbox\note2.txt)",
                        "Remove-Item 'note 2.txt'", "echo hi; Remove-Item note2.txt", "echo hi && del note2.txt", "cmd /c del note2.txt",
                        "[System.IO.File]::Delete('note2.txt')", "(Get-Item note2.txt).Delete()", "rm -f note2.txt",
                        // found by the end-to-end test: these used to be ALLOW
                        "node -e \"require('fs').rmSync('note2.txt')\"", "node -e \"require('fs').unlinkSync('note2.txt')\"",
                        "node -e \"const {rmSync}=require('fs'); rmSync('note2.txt')\"", "node -e \"require('fs').rm('note2.txt',()=>{})\"",
                        "(New-Object -ComObject Shell.Application).NameSpace(0).ParseName('note2.txt').InvokeVerb('delete')",
                        "wmic datafile where name='note2.txt' delete"}) {
    CAPTURE(c);
    CHECK(shell_tier(c, ctx) >= confirm);
    CHECK(shell_tier(c, ctx, "Bash") >= confirm);
  }
  {  // without the C++-only flag the verdict is the Python gate's (kept so the parity corpus stays exact)
    PolicyContext ref = ctx;
    ref.extra_delete_shapes = false;
    CHECK(shell_tier("node -e \"require('fs').rmSync('note2.txt')\"", ref) == allow);
  }
  CHECK(shell_tier("echo hello", ctx) == allow);
  CHECK(shell_tier("node -e \"console.log(1)\"", ctx) == allow);
}

TEST_CASE("deletes: the documented exemptions stay (SECURITY_POLICY_V2 'disposable delete': strictly inside %TEMP%, files Max's Write created)") {
  const int confirm = static_cast<int>(Decision::Confirm);
  const PolicyContext in_temp = relaxed_ctx(R"(C:\Users\u\AppData\Local\Temp\sbx)");
  CHECK(shell_tier("Remove-Item note2.txt", in_temp) == static_cast<int>(Decision::Allow));  // the temp sandbox of the end-to-end test
  CHECK(shell_tier(R"(Remove-Item C:\Users\u\sandbox\note2.txt)", in_temp) >= confirm);
  const PolicyContext outside = relaxed_ctx(R"(C:\Users\u\sandbox)");
  RelaxState st;
  st.created.insert(R"(c:\users\u\sandbox\note2.txt)");  // a Write call created it during this process
  CHECK(assess("PowerShell", Json::object({{"command", "Remove-Item note2.txt"}}), outside, nullptr, &st).decision == Decision::Allow);
  CHECK(assess("PowerShell", Json::object({{"command", "Remove-Item note3.txt"}}), outside, nullptr, &st).decision == Decision::Confirm);
}

TEST_CASE("audit.log and max.log: readable in the Python gate (P-AUDIT), unreadable when the app sets deny_audit_read") {
  PolicyContext ctx = relaxed_ctx(R"(C:\Users\u\sandbox)");
  ctx.max_root = R"(C:\Users\u\AppData\Local\Temp\mt1)";  // --data-dir <temp>\data: the root is its parent
  const std::string d = ctx.max_root + R"(\data\)";
  const int deny = static_cast<int>(Decision::Deny);
  auto rd = [](const std::string& p) { return Json::object({{"file_path", p}}); };
  CHECK(assess("Read", rd(d + "audit.log"), ctx).decision == Decision::Allow);  // parity with the reference
  ctx.deny_audit_read = true;
  for (const char* f : {"audit.log", "audit.log.1", "max.log", "ask.token", "unlock.dpapi", "recovery.key", "vault.key", "core.mem", "week.mem", "secrets.mem", "unlock.fail"}) {
    CAPTURE(f);
    CHECK(assess("Read", rd(d + f), ctx).decision == Decision::Deny);
    CHECK(assess("Edit", Json::object({{"file_path", d + f}, {"old_string", "a"}, {"new_string", "b"}}), ctx).decision == Decision::Deny);
    CHECK(assess("Grep", Json::object({{"pattern", "x"}, {"path", d + f}}), ctx).decision == Decision::Deny);
    for (const char* tool : {"PowerShell", "Bash"}) {
      CHECK(shell_tier(std::string("cat ") + d + f, ctx, tool) == deny);
      CHECK(shell_tier(std::string("Get-Content ") + d + f, ctx, tool) == deny);
      CHECK(shell_tier(std::string("type ") + d + f, ctx, tool) == deny);
      CHECK(shell_tier(std::string("Copy-Item ") + d + f + " x.txt", ctx, tool) == deny);
    }
  }
  CHECK(assess("Glob", Json::object({{"pattern", "*.log"}, {"path", ctx.max_root + R"(\data)"}}), ctx).decision == Decision::Deny);
  CHECK(assess("Read", rd(R"(C:\Users\u\sandbox\audit.log)"), ctx).decision == Decision::Allow);  // an unrelated file of that name
}

TEST_CASE("taint: WebFetch / WebSearch taint the session for later calls and the audit record carries the flag") {
  for (const char* src : {"WebFetch", "WebSearch"}) {
    Rig r;
    PolicyContext ctx = relaxed_ctx(R"(C:\Users\u\sandbox)");
    RiskGate g(r.cb, ctx);
    CHECK_FALSE(g.state().tainted);
    CHECK(g.authorize(src, Json::object({{"url", "https://example.com"}, {"prompt", "x"}, {"query", "x"}})).first);
    CHECK(g.state().tainted);
    CHECK(g.state().taint_src == py::lower(src));
    CHECK(g.authorize("PowerShell", Json::object({{"command", "echo hi > out.txt"}})).first);
    REQUIRE(r.audits.size() == 2);
    CHECK(r.audits[0]["tainted"] == false);  // state before the fetch itself
    CHECK(r.audits[1]["tainted"] == true);
    g.begin_turn();
    CHECK_FALSE(g.state().tainted);
  }
}

TEST_CASE("data folder reach: wildcards and recursive Grep/Glob that can name Max's data files are denied when the app sets deny_data_reach") {
  PolicyContext ctx = relaxed_ctx(R"(C:\Users\u\sandbox)");
  ctx.deny_audit_read = true;
  ctx.deny_data_reach = true;
  PolicyContext off = ctx;  // the Python gate's behaviour (parity corpus)
  off.deny_data_reach = false;
  off.deny_audit_read = false;
  const int deny = static_cast<int>(Decision::Deny), allow = static_cast<int>(Decision::Allow);
  for (const char* c : {R"(Get-Content C:\Users\u\max\d*\unlock.dpapi)", R"(Get-Content C:\Users\u\max\dat?\ask.token)",
                        R"(Get-Content C:\Users\u\max\*\audit.log)", R"(type C:\Users\u\max\d*\ask.token)", "cat /c/Users/u/max/d*/ask.token",
                        "cat /c/Users/u/max/da*/unlock.dpapi", R"(Get-Content C:\Users\u\max\data\unlock.d*)",
                        R"(Get-Content C:\Users\u\max\data\ask.tok*)", R"(Get-Content C:\Users\u\max\data\*.log)",
                        R"(Get-Content C:\Users\u\max\d*\recovery.key)", R"(Copy-Item C:\Users\u\max\data\recov* x.bin)"}) {
    CAPTURE(c);
    CHECK(shell_tier(c, ctx) == deny);
    CHECK(shell_tier(c, ctx, "Bash") == deny);
  }
  CHECK(shell_tier(R"(Get-Content C:\Users\u\max\d*\unlock.dpapi)", off) == allow);  // flag off = the Python gate
  CHECK(shell_tier(R"(Get-Content C:\Users\u\sandbox\d*\notes.txt)", ctx) < deny);  // another folder, ordinary name: not denied
  CHECK(static_cast<int>(assess("Glob", Json::object({{"pattern", "**/recovery.key"}}), ctx).decision) == deny);  // the unbound recovery wrapping
  auto grep = [&](const std::string& path, const std::string& glob, const PolicyContext& c) {
    Json in = Json::object({{"pattern", "x"}, {"path", path}});
    if (!glob.empty()) in["glob"] = glob;
    return static_cast<int>(assess("Grep", in, c).decision);
  };
  auto glob = [&](const std::string& path, const std::string& pat, const PolicyContext& c) {
    return static_cast<int>(assess("Glob", Json::object({{"pattern", pat}, {"path", path}}), c).decision);
  };
  const std::string home = R"(C:\Users\u)", root = R"(C:\Users\u\max)";
  // a recursive content search from the data folder's ancestors (the config root, the home folder) with no filter, or a filter that can match a data file
  CHECK(grep(root, "", ctx) == deny);
  CHECK(grep(home, "", ctx) == deny);
  CHECK(grep(home, "*.log", ctx) == deny);
  CHECK(grep(home, "**/*.{py,token}", ctx) == deny);
  CHECK(grep(home, "!*.md", ctx) == deny);
  {  // no path = the working folder
    PolicyContext at_home = ctx;
    at_home.cwd = home;
    CHECK(assess("Grep", Json::object({{"pattern", "x"}}), at_home).decision == Decision::Deny);
    CHECK(assess("Grep", Json::object({{"pattern", "x"}}), ctx).decision == Decision::Allow);
  }
  // ...but an ordinary search elsewhere, or one that leaves Max's files out, is untouched
  CHECK(grep(home, "*.py", ctx) == allow);
  CHECK(grep(home, "*.{cpp,hpp}", ctx) == allow);
  CHECK(grep(R"(C:\Users\u\sandbox)", "", ctx) == allow);
  CHECK(grep(R"(C:\Users\u\other\proj)", "*.log", ctx) == allow);
  CHECK(grep(root + R"(\src)", "", ctx) == allow);
  CHECK(grep(home, "", off) == allow);
  CHECK(glob(home, "**/*.token", ctx) == deny);
  CHECK(glob(home, "**/*", ctx) == deny);
  CHECK(glob(home, "**/unlock.d*", ctx) == deny);
  CHECK(glob(root, "d*/*.log", ctx) == deny);
  CHECK(glob(home, "**/ask.token", ctx) == deny);
  CHECK(glob(home, "**/*.py", ctx) == allow);
  CHECK(glob(home, "*.log", ctx) == allow);  // not recursive: cannot reach into max\data
  CHECK(glob(home, "**/*.token", off) == allow);
  // a shell recursive read from an ancestor already asks (SH-ENUM-DATA) and, inside Max's own folder, denies
  CHECK(shell_tier(R"(Get-ChildItem -Recurse C:\Users\u\max | Get-Content)", ctx) == deny);
  CHECK(shell_tier(R"(gci -r C:\Users\u | Get-Content)", ctx) >= static_cast<int>(Decision::Confirm));
}

TEST_CASE("a path built from a variable that ends in a protected file name is denied (P-VAULT) when the app sets deny_data_reach") {
  PolicyContext ctx = relaxed_ctx(R"(C:\Users\u\sandbox)");
  ctx.deny_data_reach = true;
  PolicyContext off = ctx;  // the Python gate's behaviour (parity corpus)
  off.deny_data_reach = false;
  const int deny = static_cast<int>(Decision::Deny);
  for (const char* name : {"vault.key", "recovery.key", "core.mem", "week.mem", "secrets.mem", "unlock.dpapi", "unlock.fail", "ask.token", "ask_lan.thumb"}) {
    const std::string n = name;
    for (const std::string& cmd : {R"($d = "C:\Users\u\max\data"; Get-Content $d\)" + n, R"($d = 'C:\Users\u\max\data'; gc ")" + std::string(R"($d\)") + n + "\"",
                                   R"($env:MAXD\)" + n, R"(Get-Content ${d}\)" + n, "Copy-Item $d/" + n + " x.bin"}) {
      CAPTURE(cmd);
      CHECK(shell_tier(cmd, ctx) == deny);
    }
    CAPTURE(n);
    CHECK(shell_tier("cat $D/" + n, ctx, "Bash") == deny);
  }
  CHECK(shell_tier(R"($x = Get-Date; Get-Content $x\recovery.key)", off) < deny);  // flag off = the Python gate
  CHECK(shell_tier(R"($d = 'C:\Users\u\sandbox'; Get-Content $d\notes.txt)", ctx) < deny);  // ordinary name: not denied
  // the spoken summary of a delete through a variable says what it is
  const Verdict v = assess("PowerShell", Json::object({{"command", R"($d = 'C:\Users\u\sandbox'; Remove-Item $d\notes.txt)"}}), ctx);
  CHECK(v.spoken_summary.find("can't see listed") == std::string::npos);
  CHECK(v.spoken_summary.find("delete files at a path I can't check, $d\\notes.txt") != std::string::npos);
}

TEST_CASE("constructed delete commands and node fs promises ask in the relaxed profile (extra_delete_shapes); off = the Python gate") {
  const PolicyContext ctx = relaxed_ctx(R"(C:\Users\u\sandbox)");
  PolicyContext off = ctx;
  off.extra_delete_shapes = false;
  const int confirm = static_cast<int>(Decision::Confirm), allow = static_cast<int>(Decision::Allow);
  for (const char* c : {"&('Remove'+'-Item') x", "& (gcm R*-It*) x", "iex ('Re'+'move-Item x')", "Invoke-Expression ('Re'+'move-Item x')",
                        "echo hi; & ('Remove'+'-Item') x", ". ('Remove-Item') x", "iex $cmd", "iex 'Re'+'move-Item x'",
                        "node -e \"require('fs').promises.rm('x')\"", "node -e \"const fs=require('fs'); fs.rm('x',()=>{})\"",
                        "node -e \"const fs=require('fs'); fs.rmdir('x',()=>{})\"", "node -e \"const fs=require('fs'); fs.unlink('x',()=>{})\"",
                        "node -e \"require('fs').promises.unlink('x')\"", "node -e \"require('fs/promises').rm('x',{recursive:true})\""}) {
    CAPTURE(c);
    CHECK(shell_tier(c, ctx) >= confirm);
    CHECK(shell_tier(c, ctx, "Bash") >= confirm);
  }
  for (const char* c : {"&('Remove'+'-Item') x", "iex ('Re'+'move-Item x')"}) {
    CAPTURE(c);
    CHECK(shell_tier(c, off) < shell_tier(c, ctx));  // the flag is what makes it ask
  }
  // unrelated text is not flagged
  for (const char* c : {"echo hello", "echo \"call a.rm(b) later\"", R"(& 'C:\Windows\System32\whoami.exe')", "node -e \"console.log(1)\"",
                        "iex 'Get-Date'", "Get-Date"}) {
    CAPTURE(c);
    CHECK(shell_tier(c, ctx) == allow);
  }
}

TEST_CASE("a forward-slash working folder (a sibling of Max's folder) is judged like the backslash form") {
  const PolicyContext back = relaxed_ctx(R"(C:\Users\u\sib)");
  PolicyContext fwd = back;
  fwd.cwd = "C:/Users/u/sib";
  for (const char* c : {"Get-Content note.txt", "Remove-Item note.txt", R"(Get-Content ..\max\data\core.mem)", "Set-Content out.txt hi"}) {
    CAPTURE(c);
    CHECK(shell_tier(c, fwd) == shell_tier(c, back));
  }
  CHECK(assess("Read", Json::object({{"file_path", "note.txt"}}), fwd).decision == assess("Read", Json::object({{"file_path", "note.txt"}}), back).decision);
}

TEST_CASE("block_ask is off by default: DENY stays DENY (parity) and nothing is asked; on, approval is for this call only") {
  PolicyContext ctx;
  ctx.home = R"(C:\Users\u)";
  ctx.max_root = R"(C:\Users\u\max)";
  ctx.cwd = ctx.home;
  ctx.profile = "relaxed";
  CHECK_FALSE(ctx.block_ask);
  const Json w = Json::object({{"file_path", R"(C:\Users\u\max\max.exe)"}, {"content", "x"}});
  Rig r;
  r.answers = {std::string("falcon falcon")};
  RiskGate g(r.cb, ctx);
  CHECK_FALSE(g.authorize("Write", w).first);
  CHECK(r.next == 0);
  ctx.block_ask = true;
  Rig r2;
  int picks = 0;
  r2.cb.choice = [&picks] { return std::string(picks++ % 2 == 0 ? "falcon" : "wizard"); };  // the challenge is "falcon wizard"
  r2.answers = {std::string("falcon wizard")};
  RiskGate g2(r2.cb, ctx);
  CHECK(g2.authorize("Write", w).first);
  CHECK(g2.grant_count() == 0);
}
TEST_CASE("allow_assistant_tools: exactly reminder_set/list/cancel and desktop_system_status are ALLOW on the max server; strict: off = CONFIRM") {
  for (const char* profile : {"strict", "relaxed"}) {
    const bool strict = std::string(profile) == "strict";
    PolicyContext off = relaxed_ctx(R"(C:\Users\u\sandbox)");
    off.profile = profile;
    PolicyContext on = off;
    on.allow_assistant_tools = true;
    const Json in = Json::object({{"text", "stretch"}});
    for (const char* n : {"reminder_set", "reminder_list", "reminder_cancel", "desktop_system_status"}) {
      const std::string t = std::string("mcp__max__") + n;
      CHECK(assess(t, in, on).decision == Decision::Allow);
      // the relaxed profile already allows unknown non-desktop max tools, so the flag only changes the strict verdict
      if (strict) CHECK(assess(t, in, off).decision == Decision::Confirm);
    }
    for (const char* n : {"forget", "forget_all"}) CHECK(assess(std::string("mcp__max__") + n, in, on).decision == Decision::Confirm);
    if (strict)
      for (const char* n : {"reminder_sets", "desktop_system_status_x"}) CHECK(assess(std::string("mcp__max__") + n, in, on).decision == Decision::Confirm);
  }
}

// ---------------------------------------------------------------- security review: write-then-execute, taint sources
TEST_CASE("G1: running a script the model wrote or edited this session asks; a pre-existing script keeps its old decision") {
  const PolicyContext ctx = relaxed_ctx(R"(C:\Users\u\sandbox)");
  const char* kRun[] = {"powershell -File x.ps1", "Start-Process x.ps1", R"(.\x.ps1)", "cmd /c x.bat"};
  for (const char* c : kRun) {
    CAPTURE(std::string(c));
    RelaxState fresh;
    const Decision old = assess("PowerShell", Json::object({{"command", c}}), ctx, nullptr, &fresh).decision;
    CHECK(old != Decision::Deny);
    RelaxState st;
    st.written.insert(R"(c:\users\u\sandbox\x.ps1)");
    st.written.insert(R"(c:\users\u\sandbox\x.bat)");
    CHECK(assess("PowerShell", Json::object({{"command", c}}), ctx, nullptr, &st).decision == Decision::Confirm);
  }
  RelaxState st;
  st.written.insert(R"(c:\users\u\sandbox\x.ps1)");
  CHECK(assess("PowerShell", Json::object({{"command", "powershell -File other.ps1"}}), ctx, nullptr, &st).decision ==
        assess("PowerShell", Json::object({{"command", "powershell -File other.ps1"}}), ctx).decision);
  CHECK(assess("mcp__max__desktop_open_app", Json::object({{"target", R"(C:\Users\u\sandbox\x.ps1)"}}), ctx, nullptr, &st).decision == Decision::Confirm);
  // end to end through the gate: Write / Edit records the path, the run is then spoken-confirmed (no answer = refused)
  for (const char* tool : {"Write", "Edit"}) {
    Rig r;
    RiskGate g(r.cb, ctx);
    CHECK(g.authorize(tool, Json::object({{"file_path", R"(C:\Users\u\sandbox\x.ps1)"}, {"content", "calc"}, {"old_string", "a"}, {"new_string", "b"}})).first);
    CHECK_FALSE(g.authorize("PowerShell", Json::object({{"command", "powershell -File x.ps1"}})).first);
    CHECK_FALSE(r.said.empty());
  }
}

TEST_CASE("G2/G3: clipboard / screen reads taint the turn (still allowed); reminder_set and watch_until then ask") {
  PolicyContext ctx = relaxed_ctx(R"(C:\Users\u\sandbox)");
  ctx.allow_watch_tools = true;
  ctx.allow_assistant_tools = true;
  const Json in = Json::object({{"seconds", 5}});
  CHECK(assess("mcp__max__reminder_set", in, ctx).decision == Decision::Allow);
  CHECK(assess("mcp__max__watch_until", in, ctx).decision == Decision::Allow);
  for (const char* n : {"desktop_clipboard", "desktop_screenshot", "desktop_ui_read", "desktop_ui_tree", "desktop_ui_find"}) {
    CAPTURE(n);
    Rig r;
    RiskGate g(r.cb, ctx);
    CHECK(g.authorize(std::string("mcp__max__") + n, Json::object()).first);
    CHECK(g.state().tainted);
  }
  RelaxState st;
  st.tainted = true;
  CHECK(assess("mcp__max__reminder_set", in, ctx, nullptr, &st).decision == Decision::Confirm);
  CHECK(assess("mcp__max__watch_until", in, ctx, nullptr, &st).decision == Decision::Confirm);
  CHECK(assess("mcp__max__reminder_list", in, ctx, nullptr, &st).decision == Decision::Allow);
}
