// max_fake_claude: a scripted stand-in for claude.exe that replays recorded stream-json lines, so the protocol handling
// of maxbrain is tested offline.  Used only by max_brain_tests.
//
//   MAX_FAKE_SCRIPT   path of the script: a JSON array of steps, or {"spawns": [[steps...], [steps...]]} (one array per
//                     spawn, selected by the counter in MAX_FAKE_COUNTER)
//   MAX_FAKE_LOG      file that receives one JSON line per input line plus a header line with argv / env / pid
//   MAX_FAKE_COUNTER  counter file (number of spawns so far)
// Steps: {"expect": "type[:subtype]", "save": "var"}      read lines until one of that type arrives (request_id -> var)
//        {"send": {...}}                                    write one line; strings equal to "$var" become the saved id
//        {"sleep_ms": n} {"exit": code} {"stall": true}     {"spawn_child": true} starts "--sleep" child of this exe
// The program also understands "--sleep" (just sleeps) for the process-tree test.
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#include <shellapi.h>

#include <fstream>
#include <iostream>
#include <map>
#include <string>

#include <nlohmann/json.hpp>

using nlohmann::json;

static std::ofstream g_log;

static void log_line(const json& j) {
  if (g_log) g_log << j.dump() << "\n" << std::flush;
}

static bool read_line(std::string& out) {
  out.clear();
  int c;
  while ((c = std::fgetc(stdin)) != EOF) {
    if (c == '\n') return true;
    out.push_back(static_cast<char>(c));
  }
  return !out.empty();
}

static json substitute(const json& j, const std::map<std::string, std::string>& vars) {
  if (j.is_string()) {
    const std::string s = j.get<std::string>();
    if (!s.empty() && s[0] == '$') {
      auto it = vars.find(s.substr(1));
      if (it != vars.end()) return it->second;
    }
    return j;
  }
  if (j.is_array()) {
    json a = json::array();
    for (const auto& x : j) a.push_back(substitute(x, vars));
    return a;
  }
  if (j.is_object()) {
    json o = json::object();
    for (auto it = j.begin(); it != j.end(); ++it) o[it.key()] = substitute(it.value(), vars);
    return o;
  }
  return j;
}

static std::string env(const char* name) {
  char buf[4096];
  DWORD n = GetEnvironmentVariableA(name, buf, sizeof buf);
  return (n > 0 && n < sizeof buf) ? std::string(buf, n) : std::string();
}

int main(int argc, char** argv) {
  _setmode(_fileno(stdout), _O_BINARY);
  _setmode(_fileno(stdin), _O_BINARY);
  (void)argv;
  if (argc > 1 && std::string(argv[1]) == "--sleep") {
    Sleep(120000);
    return 0;
  }
  const std::string log_path = env("MAX_FAKE_LOG");
  if (!log_path.empty()) g_log.open(log_path, std::ios::app | std::ios::binary);

  int spawn_index = 0;
  const std::string counter = env("MAX_FAKE_COUNTER");
  if (!counter.empty()) {
    std::ifstream in(counter);
    if (in) in >> spawn_index;
    std::ofstream out(counter, std::ios::trunc);
    out << spawn_index + 1;
  }
  json args = json::array();
  {
    int wargc = 0;
    wchar_t** wargv = CommandLineToArgvW(GetCommandLineW(), &wargc);
    for (int i = 1; i < wargc; ++i) {
      int n = WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, nullptr, 0, nullptr, nullptr);
      std::string u(static_cast<size_t>(n > 0 ? n - 1 : 0), ' ');
      if (n > 1) WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, u.data(), n, nullptr, nullptr);
      args.push_back(u);
    }
    LocalFree(wargv);
  }
  json envj = json::object();
  for (const char* k : {"ANTHROPIC_API_KEY", "ANTHROPIC_AUTH_TOKEN", "CLAUDE_BASH_MAINTAIN_PROJECT_WORKING_DIR", "CLAUDE_CODE_ENTRYPOINT", "CLAUDECODE"}) {
    char buf[256];
    DWORD n = GetEnvironmentVariableA(k, buf, sizeof buf);
    envj[k] = n == 0 && GetLastError() == ERROR_ENVVAR_NOT_FOUND ? json(nullptr) : json(std::string(buf, n < sizeof buf ? n : 0));
  }
  char cwd[MAX_PATH];
  GetCurrentDirectoryA(MAX_PATH, cwd);
  log_line({{"hello", {{"pid", GetCurrentProcessId()}, {"spawn", spawn_index}, {"argv", args}, {"env", envj}, {"cwd", cwd}}}});

  // One-shot mode (Brain::summarize): --print.  Log the stdin text, answer with MAX_FAKE_PRINT_OUT, exit.
  for (const auto& a : args)
    if (a == "--print") {
      std::string all, chunk;
      char buf[4096];
      size_t n;
      while ((n = std::fread(buf, 1, sizeof buf, stdin)) > 0) all.append(buf, n);
      log_line({{"print_in", all}});
      const std::string out = env("MAX_FAKE_PRINT_OUT");
      std::fwrite(out.data(), 1, out.size(), stdout);
      std::fflush(stdout);
      return 0;
    }

  std::ifstream sf(env("MAX_FAKE_SCRIPT"), std::ios::binary);
  json script = json::parse(sf, nullptr, false);
  json steps = script.is_object() ? script["spawns"][static_cast<size_t>(spawn_index)] : script;
  std::map<std::string, std::string> vars;
  for (const auto& step : steps) {
    if (step.contains("expect")) {
      const std::string want = step["expect"];
      const std::string want_type = want.substr(0, want.find(':'));
      const std::string want_sub = want.find(':') == std::string::npos ? "" : want.substr(want.find(':') + 1);
      std::string line;
      for (;;) {
        if (!read_line(line)) {
          log_line({{"eof_before", want}});
          return 0;
        }
        json j = json::parse(line, nullptr, false);
        log_line({{"in", j.is_discarded() ? json(line) : j}, {"raw", line}});  // raw: the exact bytes (key order)
        if (j.is_discarded()) continue;
        std::string type = j.value("type", ""), sub;
        if (type == "control_request") sub = j["request"].value("subtype", "");
        if (type == want_type && (want_sub.empty() || sub == want_sub)) {
          if (step.contains("save")) vars[step["save"]] = j.value("request_id", "");
          break;
        }
      }
    } else if (step.contains("send_raw")) {
      // raw JSON text, written exactly as given (key order and spacing are kept; used to test the CLI's own key order)
      std::string out = step["send_raw"].get<std::string>() + "\n";
      std::fwrite(out.data(), 1, out.size(), stdout);
      std::fflush(stdout);
    } else if (step.contains("send")) {
      std::string out = substitute(step["send"], vars).dump() + "\n";
      std::fwrite(out.data(), 1, out.size(), stdout);
      std::fflush(stdout);
    } else if (step.contains("sleep_ms")) {
      Sleep(step["sleep_ms"].get<DWORD>());
    } else if (step.contains("exit")) {
      return step["exit"].get<int>();
    } else if (step.contains("stall")) {
      Sleep(INFINITE);
    } else if (step.contains("spawn_child")) {
      char self[MAX_PATH];
      GetModuleFileNameA(nullptr, self, MAX_PATH);
      std::string cmd = std::string("\"") + self + "\" --sleep";
      STARTUPINFOA si{};
      si.cb = sizeof si;
      PROCESS_INFORMATION pi{};
      if (CreateProcessA(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        log_line({{"child_pid", pi.dwProcessId}});
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
      }
    }
  }
  // End of script: keep reading (and logging) until the parent closes stdin.
  std::string line;
  while (read_line(line)) {
    json j = json::parse(line, nullptr, false);
    log_line({{"in", j.is_discarded() ? json(line) : j}, {"raw", line}});
  }
  log_line({{"stdin_closed", true}});
  return 0;
}
