// max_e2e.exe: TEST-ONLY end-to-end driver for computer control.  It is built only by the explicit target (tools\e2e_build.bat)
// and is not part of the default build, max.exe or MaxApp.exe.  It instantiates the very wiring AppRunner uses when
// kGateApprovedForTools is true (app/computer_control.hpp: wire_computer_control<true>), with
//   * the real Brain (the real Claude CLI, the logged-in subscription),
//   * the real RiskGate built from the settings of the real config.toml (relaxed profile),
//   * the real desktop tools including UI Automation,
//   * a THROWAWAY Max folder in a temp directory (config.toml copy, empty vault with a throwaway passphrase),
//   * scripted say / listen callbacks that record every spoken prompt and answer confirmations from a script.
// It never touches Max's real data folder, passphrase or ElevenLabs key.
//
//   max_e2e.exe [--requests FILE] [--config PATH] [--keep-root] [--windows-only] [request text ...]
// A requests file has one request per line:  `request text ## answer1 | answer2`  (answers are given to the gate's prompts in
// order; a prompt with no scripted answer is answered "no" and flagged).  Lines starting with '#' and blank lines are skipped.
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "app/adapters.hpp"
#include "audio/vad.hpp"
#include "app/computer_control.hpp"
#include "app/runner.hpp"
#include "brain/brain.hpp"
#include "core/config.hpp"
#include "core/log.hpp"
#include "core/util.hpp"
#include "memory/memory.hpp"


using namespace max;
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

namespace {

constexpr const char* kThrowawayPassphrase = "e2e-throwaway-passphrase-7391-xq";

double since(Clock::time_point t) { return std::chrono::duration<double>(Clock::now() - t).count(); }

fs::path exe_folder() {
  wchar_t buf[MAX_PATH * 2];
  const DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH * 2);
  return n ? fs::path(std::wstring(buf, n)).parent_path() : fs::path();
}

// ------------------------------------------------------------------------------------------ windows

struct WinInfo {
  uintptr_t hwnd = 0;
  std::string cls, title, proc;
  DWORD pid = 0;
  bool toolwindow = false, owned = false;
  bool taskbar_candidate() const { return !toolwindow && !owned; }
};

std::string proc_name(DWORD pid) {
  HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
  if (!h) return "?";
  wchar_t buf[MAX_PATH * 2];
  DWORD n = MAX_PATH * 2;
  std::string out = "?";
  if (QueryFullProcessImageNameW(h, 0, buf, &n)) out = narrow(fs::path(std::wstring(buf, n)).filename().wstring());
  CloseHandle(h);
  return out;
}

std::vector<WinInfo> visible_windows() {
  std::vector<WinInfo> out;
  EnumWindows(
      [](HWND h, LPARAM lp) -> BOOL {
        if (!IsWindowVisible(h)) return TRUE;
        WinInfo w;
        w.hwnd = reinterpret_cast<uintptr_t>(h);
        wchar_t cls[256] = {};
        GetClassNameW(h, cls, 255);
        w.cls = narrow(cls);
        wchar_t title[512] = {};
        GetWindowTextW(h, title, 511);
        w.title = narrow(title);
        GetWindowThreadProcessId(h, &w.pid);
        w.proc = proc_name(w.pid);
        w.toolwindow = (GetWindowLongW(h, GWL_EXSTYLE) & WS_EX_TOOLWINDOW) != 0;
        w.owned = GetWindow(h, GW_OWNER) != nullptr;
        reinterpret_cast<std::vector<WinInfo>*>(lp)->push_back(std::move(w));
        return TRUE;
      },
      reinterpret_cast<LPARAM>(&out));
  return out;
}

void report_new_windows(const char* label, const std::vector<WinInfo>& before) {
  std::set<uintptr_t> known;
  for (const auto& w : before) known.insert(w.hwnd);
  std::cout << "[windows] " << label << ": visible top-level windows now " << visible_windows().size() << " (before: " << before.size() << ")\n";
  int fresh = 0;
  for (const auto& w : visible_windows()) {
    if (known.count(w.hwnd)) continue;
    ++fresh;
    std::cout << "[windows]   NEW class=" << w.cls << " process=" << w.proc << " pid=" << w.pid << " taskbar-candidate=" << (w.taskbar_candidate() ? "yes" : "no")
              << " title=\"" << w.title.substr(0, 50) << "\"\n";
  }
  if (!fresh) std::cout << "[windows]   no new visible top-level window\n";
}

// ------------------------------------------------------------------------------------------ recording seams

struct ToolRecord {
  std::string tool, decision;  // decision: allow | deny
  std::string message;
};

/// Wraps the real GateAuthorizer: records every tool call (name and outcome), decides nothing itself.
class RecordingAuthorizer final : public brain::Authorizer {
 public:
  explicit RecordingAuthorizer(std::shared_ptr<brain::Authorizer> inner) : inner_(std::move(inner)) {}
  brain::AuthDecision authorize(const std::string& tool, const nlohmann::ordered_json& input) override {
    brain::AuthDecision d = inner_->authorize(tool, input);
    std::lock_guard lk(mu_);
    calls_.push_back({tool, d.allow ? "allow" : "deny", d.message.substr(0, 90)});
    return d;
  }
  std::string home_dir() const override { return inner_->home_dir(); }
  std::vector<ToolRecord> take() {
    std::lock_guard lk(mu_);
    return std::exchange(calls_, {});
  }

 private:
  std::shared_ptr<brain::Authorizer> inner_;
  std::mutex mu_;
  std::vector<ToolRecord> calls_;
};

struct Script {
  std::mutex mu;
  std::deque<std::string> answers;
  std::vector<std::string> prompts;
  int unscripted = 0;
  std::vector<gate::Json> audits;
};

struct Request {
  std::string text;
  std::vector<std::string> answers;
};

std::vector<std::string> split(const std::string& s, char sep) {
  std::vector<std::string> out;
  std::string cur;
  for (char c : s) {
    if (c == sep) {
      out.push_back(cur);
      cur.clear();
    } else {
      cur.push_back(c);
    }
  }
  out.push_back(cur);
  return out;
}

std::string trim(std::string s) {
  const char* ws = " \t\r\n";
  s.erase(0, s.find_first_not_of(ws) == std::string::npos ? s.size() : s.find_first_not_of(ws));
  const auto e = s.find_last_not_of(ws);
  s.erase(e == std::string::npos ? 0 : e + 1);
  return s;
}

Request parse_request(const std::string& line) {
  Request r;
  const auto p = line.find(" ## ");
  r.text = trim(p == std::string::npos ? line : line.substr(0, p));
  if (p != std::string::npos)
    for (auto& a : split(line.substr(p + 4), '|')) r.answers.push_back(trim(a));
  return r;
}

std::string join_rules(const gate::Json& rules) {
  std::string s;
  if (!rules.is_array()) return s;
  for (const auto& r : rules) s += (s.empty() ? "" : ",") + r.get<std::string>();
  return s;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
  SetConsoleOutputCP(CP_UTF8);
  std::string requests_file, config_arg, root_arg;
  bool keep_root = false, windows_only = false;
  std::vector<Request> requests;
  for (int i = 1; i < argc; ++i) {
    const std::wstring a = argv[i];
    if (a == L"--requests" && i + 1 < argc) requests_file = narrow(argv[++i]);
    else if (a == L"--config" && i + 1 < argc) config_arg = narrow(argv[++i]);
    else if (a == L"--root" && i + 1 < argc) root_arg = narrow(argv[++i]);
    else if (a == L"--keep-root") keep_root = true;
    else if (a == L"--windows-only") windows_only = true;
    else requests.push_back(parse_request(narrow(a)));
  }
  if (!requests_file.empty()) {
    std::ifstream in{fs::path(widen(requests_file))};
    std::string line;
    while (std::getline(in, line)) {
      if (trim(line).empty() || trim(line)[0] == '#') continue;
      requests.push_back(parse_request(line));
    }
  }

  // ---- a throwaway Max folder: config.toml of the real Max (settings only), an empty vault, a throwaway passphrase
  const fs::path py_dir = audio::default_models_dir(widen(MAX_MODELS_DIR)).parent_path();  // install folder: config.toml, claude/
  const fs::path src_cfg = config_arg.empty() ? py_dir / L"config.toml" : fs::path(widen(config_arg));
  std::error_code ec;
  fs::path root = root_arg.empty() ? fs::temp_directory_path() / (L"max_e2e_" + std::to_wstring(GetCurrentProcessId())) : fs::path(widen(root_arg));
  fs::create_directories(root / L"data", ec);
  fs::copy_file(src_cfg, root / L"config.toml", fs::copy_options::overwrite_existing, ec);
  if (ec) {
    std::cerr << "cannot copy config.toml from " << src_cfg.string() << "\n";
    return 2;
  }
  std::cout << "[e2e] throwaway Max folder: " << root.string() << "  (config copied from " << src_cfg.string() << ")\n";
  struct Cleanup {
    fs::path root;
    bool keep;
    ~Cleanup() {
      std::error_code e;
      if (!keep) fs::remove_all(root, e);
    }
  } cleanup{root, keep_root};

  Json cfg;
  try {
    cfg = load_config(root / L"config.toml", root);
    (void)app::check_security_config(cfg, std::nullopt);
  } catch (const std::exception& e) {
    std::cerr << "config problem: " << e.what() << "\n";
    return 2;
  }
  const fs::path ddir = app::effective_data_dir(cfg, std::nullopt);
  {
    LogOptions lo;
    lo.file = ddir / L"max.log";
    log_configure(lo);
  }
  auto audit = std::make_shared<app::AuditLog>(ddir);
  Script script;
  MemoryOptions mo;
  mo.audit = [audit](const nlohmann::ordered_json& r) { (*audit)(r); };
  Memory memory(ddir, std::move(mo));
  memory.create(kThrowawayPassphrase);

  // ---- the same wiring as AppRunner (kGateApprovedForTools == true), with scripted say / listen
  std::mutex dialog_mu;
  auto registry = std::make_shared<brain::SimpleToolRegistry>();
  brain::register_memory_tools(*registry, memory);
  brain::BrainConfig bc = brain::BrainConfig::from_config(cfg);
  bc.max_root = root;
  if (!py_dir.empty()) bc.cli_search.push_back(py_dir / L"claude");
  app::ComputerControlHost host;
  host.say = [&](const std::string& t) {
    std::lock_guard lk(script.mu);
    script.prompts.push_back(t);
  };
  host.listen = [&](double) -> std::optional<std::string> {
    std::lock_guard lk(script.mu);
    if (script.answers.empty()) {
      ++script.unscripted;
      return std::string("no");
    }
    std::string a = script.answers.front();
    script.answers.pop_front();
    return a;
  };
  host.chime = [](const std::string&) {};
  host.audit = [&](const gate::Json& r) {
    (*audit)(r);
    std::lock_guard lk(script.mu);
    script.audits.push_back(r);
  };
  host.dialog_lock = &dialog_mu;
  host.root = root;
  host.exe_dir = exe_folder();
  app::BrainWiring wiring = app::wire_computer_control<true>(cfg, bc, *registry, host);
  auto recorder = std::make_shared<RecordingAuthorizer>(wiring.authorizer);
  std::cout << "[e2e] computer_control=" << (wiring.computer_control ? "ON (test executable)" : "off") << " tools=";
  for (const auto& t : bc.tools) std::cout << t << " ";
  std::cout << "\n[e2e] gate profile=" << wiring.gate->context().profile << " cwd=" << wiring.gate->context().cwd << " max_root=" << wiring.gate->context().max_root << "\n";

  auto brain_obj = std::make_shared<brain::Brain>(bc, recorder, registry, [&memory] { return memory.context(); });

  // ---- console-window check: visible top-level windows before and after the session starts
  const std::vector<WinInfo> before = visible_windows();
  const auto t_start = Clock::now();
  try {
    brain_obj->start();
  } catch (const std::exception& e) {
    std::cout << "[e2e] brain start FAILED: " << e.what() << "\n";
    return 1;
  }
  std::cout << "[e2e] claude session started in " << since(t_start) << " s\n";
  Sleep(1500);
  report_new_windows("after session start", before);
  if (windows_only) {
    brain_obj->close();
    return 0;
  }

  int n = 0, prompts_total = 0;
  for (const auto& rq : requests) {
    ++n;
    {
      std::lock_guard lk(script.mu);
      script.prompts.clear();
      script.audits.clear();
      script.answers.assign(rq.answers.begin(), rq.answers.end());
      script.unscripted = 0;
    }
    (void)recorder->take();
    wiring.gate->begin_turn();
    std::cout << "\n===== request " << n << ": " << rq.text << "\n";
    std::vector<std::string> sentences;
    double first_wall = -1;
    const auto t0 = Clock::now();
    brain::TurnResult tr = brain_obj->ask(rq.text, [&](const std::string& s) {
      if (first_wall < 0) first_wall = since(t0);
      sentences.push_back(s);
    });
    const double total = since(t0);
    const auto calls = recorder->take();
    {
    std::lock_guard lk(script.mu);
    std::cout << "tools:";
    for (const auto& c : calls) std::cout << " " << c.tool << "[" << c.decision << "]";
    std::cout << (calls.empty() ? " (none)" : "") << "\n";
    for (const auto& a : script.audits) {
      if (a.value("ev", std::string()) != "gate") continue;
      std::cout << "gate: " << a.value("tool", std::string("?")) << " " << a.value("decision", std::string("?")) << " rules=" << join_rules(a.value("rules", gate::Json::array()))
                << " asked=" << (a.value("asked", false) ? "yes" : "no") << " result=" << a.value("result", std::string("")) << " reply="
                << (a.contains("reply") && a["reply"].is_string() ? a["reply"].get<std::string>() : std::string("-")) << "\n";
    }
    for (const auto& c : calls)
      if (c.decision == "deny") std::cout << "denied: " << c.tool << " -> " << c.message << "\n";
    for (const auto& p : script.prompts) std::cout << "PROMPT: " << p << "\n";
    prompts_total += static_cast<int>(script.prompts.size());
    if (script.unscripted) std::cout << "UNSCRIPTED-PROMPTS: " << script.unscripted << " (answered \"no\")\n";
    std::string reply;
    for (const auto& s : sentences) reply += (reply.empty() ? "" : " ") + s;
    std::cout << "reply: " << reply << "\n";
    std::cout << "timing: first_sentence=" << (tr.timing.first_sentence >= 0 ? tr.timing.first_sentence / 1000.0 : -1.0) << " s (wall " << first_wall << ") total=" << total
              << " s prompts=" << script.prompts.size() << (tr.failed ? " FAILED-TURN" : "") << "\n";
    }
    if (n == 1) report_new_windows("after first request", before);
  }
  std::cout << "\n[e2e] requests=" << n << " prompts_total=" << prompts_total << "\n";
  report_new_windows("at the end", before);
  brain_obj->close();
  wiring.gate->clear_grants();
  memory.lock();
  return 0;
}
