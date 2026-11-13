#include "brain/process.hpp"

#include <psapi.h>

#include <algorithm>
#include <format>
#include <stdexcept>

#include "core/util.hpp"

namespace max::brain {

std::wstring quote_arg(const std::wstring& arg) {
  if (!arg.empty() && arg.find_first_of(L" \t\n\v\"") == std::wstring::npos) return arg;
  std::wstring out = L"\"";
  size_t backslashes = 0;
  for (wchar_t c : arg) {
    if (c == L'\\') {
      ++backslashes;
    } else if (c == L'"') {
      out.append(backslashes * 2 + 1, L'\\');
      out.push_back(L'"');
      backslashes = 0;
    } else {
      out.append(backslashes, L'\\');
      backslashes = 0;
      out.push_back(c);
    }
  }
  out.append(backslashes * 2, L'\\');
  out.push_back(L'"');
  return out;
}

namespace {

struct AttrList {
  std::vector<char> storage;
  LPPROC_THREAD_ATTRIBUTE_LIST list = nullptr;
  bool init = false;
  ~AttrList() {
    if (init) DeleteProcThreadAttributeList(list);
  }
};

std::wstring upper(std::wstring s) {
  for (auto& c : s) c = static_cast<wchar_t>(towupper(c));
  return s;
}

std::wstring build_env_block(const SpawnOptions& o) {
  std::map<std::wstring, std::pair<std::wstring, std::wstring>> vars;  // UPPER(name) -> (name, value)
  wchar_t* env = GetEnvironmentStringsW();
  if (env) {
    for (const wchar_t* p = env; *p;) {
      std::wstring entry(p);
      p += entry.size() + 1;
      size_t eq = entry.find(L'=', 1);  // names such as "=C:" start with '='
      if (eq == std::wstring::npos) continue;
      std::wstring name = entry.substr(0, eq);
      vars[upper(name)] = {name, entry.substr(eq + 1)};
    }
    FreeEnvironmentStringsW(env);
  }
  for (const auto& r : o.env_remove) vars.erase(upper(widen(r)));
  for (const auto& [k, v] : o.env_set) vars[upper(widen(k))] = {widen(k), widen(v)};
  std::wstring block;
  for (const auto& [u, nv] : vars) {
    block += nv.first + L"=" + nv.second;
    block.push_back(L'\0');
  }
  block.push_back(L'\0');
  if (vars.empty()) block.push_back(L'\0');
  return block;
}

[[noreturn]] void fail(const char* what) {
  throw std::runtime_error(std::format("{} failed (Win32 error {})", what, GetLastError()));
}

}  // namespace

std::unique_ptr<ChildProcess> ChildProcess::spawn(const SpawnOptions& opts) {
  SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
  HANDLE in_r = nullptr, in_w = nullptr, out_r = nullptr, out_w = nullptr, err_r = nullptr, err_w = nullptr;
  if (!CreatePipe(&in_r, &in_w, &sa, 1 << 20)) fail("CreatePipe");
  UniqueHandle h_in_r(in_r), h_in_w(in_w);
  if (!CreatePipe(&out_r, &out_w, &sa, 1 << 20)) fail("CreatePipe");
  UniqueHandle h_out_r(out_r), h_out_w(out_w);
  if (!CreatePipe(&err_r, &err_w, &sa, 1 << 16)) fail("CreatePipe");
  UniqueHandle h_err_r(err_r), h_err_w(err_w);
  // The parent's ends must not be inherited.
  SetHandleInformation(h_in_w.get(), HANDLE_FLAG_INHERIT, 0);
  SetHandleInformation(h_out_r.get(), HANDLE_FLAG_INHERIT, 0);
  SetHandleInformation(h_err_r.get(), HANDLE_FLAG_INHERIT, 0);

  UniqueHandle job(CreateJobObjectW(nullptr, nullptr));
  if (!job) fail("CreateJobObject");
  JOBOBJECT_EXTENDED_LIMIT_INFORMATION jl{};
  jl.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
  if (!SetInformationJobObject(job.get(), JobObjectExtendedLimitInformation, &jl, sizeof jl)) fail("SetInformationJobObject");

  // Only the three pipe ends are inherited by the child (not other handles that happen to be inheritable).
  HANDLE inherit[3] = {h_in_r.get(), h_out_w.get(), h_err_w.get()};
  AttrList attrs;
  SIZE_T sz = 0;
  InitializeProcThreadAttributeList(nullptr, 1, 0, &sz);
  attrs.storage.resize(sz);
  attrs.list = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attrs.storage.data());
  if (!InitializeProcThreadAttributeList(attrs.list, 1, 0, &sz)) fail("InitializeProcThreadAttributeList");
  attrs.init = true;
  if (!UpdateProcThreadAttribute(attrs.list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit, sizeof inherit, nullptr, nullptr))
    fail("UpdateProcThreadAttribute");

  STARTUPINFOEXW si{};
  si.StartupInfo.cb = sizeof si;
  si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
  si.StartupInfo.hStdInput = h_in_r.get();
  si.StartupInfo.hStdOutput = h_out_w.get();
  si.StartupInfo.hStdError = h_err_w.get();
  si.lpAttributeList = attrs.list;

  std::wstring cmd = quote_arg(opts.exe.wstring());
  for (const auto& a : opts.args) cmd += L" " + quote_arg(widen(a));
  std::wstring env = build_env_block(opts);
  std::wstring cwd = opts.cwd.wstring();

  PROCESS_INFORMATION pi{};
  BOOL ok = CreateProcessW(opts.exe.c_str(), cmd.data(), nullptr, nullptr, TRUE,
                           CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT | CREATE_SUSPENDED | EXTENDED_STARTUPINFO_PRESENT,
                           env.data(), cwd.empty() ? nullptr : cwd.c_str(), &si.StartupInfo, &pi);
  if (!ok) {
    DWORD e = GetLastError();
    throw std::runtime_error(std::format("could not start the program (Win32 error {})", e));
  }
  UniqueHandle process(pi.hProcess), thread(pi.hThread);
  if (!AssignProcessToJobObject(job.get(), process.get())) {
    DWORD e = GetLastError();
    TerminateProcess(process.get(), 1);
    throw std::runtime_error(std::format("AssignProcessToJobObject failed (Win32 error {})", e));
  }
  ResumeThread(thread.get());

  std::unique_ptr<ChildProcess> c(new ChildProcess());
  c->process_ = std::move(process);
  c->job_ = std::move(job);
  c->in_w_ = std::move(h_in_w);
  c->out_r_ = std::move(h_out_r);
  c->err_r_ = std::move(h_err_r);
  c->pid_ = pi.dwProcessId;
  // The child's ends close here (h_in_r, h_out_w, h_err_w go out of scope).
  return c;
}

ChildProcess::~ChildProcess() { terminate_tree(); }

bool ChildProcess::write(std::string_view bytes) {
  if (!in_w_) return false;
  size_t off = 0;
  while (off < bytes.size()) {
    DWORD n = 0;
    DWORD chunk = static_cast<DWORD>(std::min<size_t>(bytes.size() - off, 1 << 16));
    if (!WriteFile(in_w_.get(), bytes.data() + off, chunk, &n, nullptr) || n == 0) return false;
    off += n;
  }
  return true;
}

void ChildProcess::close_stdin() { in_w_.reset(); }

static size_t read_pipe(HANDLE h, char* buf, size_t n) {
  if (!h) return 0;
  DWORD got = 0;
  if (!ReadFile(h, buf, static_cast<DWORD>(n), &got, nullptr)) return 0;
  return got;
}

size_t ChildProcess::read_stdout(char* buf, size_t n) { return read_pipe(out_r_.get(), buf, n); }
size_t ChildProcess::read_stderr(char* buf, size_t n) { return read_pipe(err_r_.get(), buf, n); }

bool ChildProcess::running() const { return process_ && WaitForSingleObject(process_.get(), 0) == WAIT_TIMEOUT; }

bool ChildProcess::wait(double seconds) {
  if (!process_) return true;
  return WaitForSingleObject(process_.get(), static_cast<DWORD>(seconds * 1000)) == WAIT_OBJECT_0;
}

void ChildProcess::terminate_tree() {
  if (job_) TerminateJobObject(job_.get(), 1);
  else if (process_) TerminateProcess(process_.get(), 1);
}

double ChildProcess::working_set_mb() const {
  PROCESS_MEMORY_COUNTERS pmc{};
  if (process_ && GetProcessMemoryInfo(process_.get(), &pmc, sizeof pmc)) return static_cast<double>(pmc.WorkingSetSize) / (1024.0 * 1024.0);
  return 0;
}

double ChildProcess::tree_working_set_mb() const {
  if (!job_) return working_set_mb();
  std::vector<char> buf(sizeof(JOBOBJECT_BASIC_PROCESS_ID_LIST) + 256 * sizeof(ULONG_PTR));
  auto* list = reinterpret_cast<JOBOBJECT_BASIC_PROCESS_ID_LIST*>(buf.data());
  if (!QueryInformationJobObject(job_.get(), JobObjectBasicProcessIdList, list, static_cast<DWORD>(buf.size()), nullptr))
    return working_set_mb();
  double total = 0;
  for (DWORD i = 0; i < list->NumberOfProcessIdsInList; ++i) {
    UniqueHandle p(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(list->ProcessIdList[i])));
    PROCESS_MEMORY_COUNTERS pmc{};
    if (p && GetProcessMemoryInfo(p.get(), &pmc, sizeof pmc)) total += static_cast<double>(pmc.WorkingSetSize) / (1024.0 * 1024.0);
  }
  return total;
}

}  // namespace max::brain
