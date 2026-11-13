// Native Windows backend for the desktop tools: window list, focus, input injection, clipboard, Core Audio volume,
// ShellExecute launcher.  Windows SDK only.  Every handle / COM object is held by an RAII guard.
#include <windows.h>

#include <dwmapi.h>
#include <endpointvolume.h>
#include <mmdeviceapi.h>
#include <shellapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <map>
#include <set>
#include <thread>

#include "core/log.hpp"
#include "desktop/desktop.hpp"
#include "desktop/hosted.hpp"

namespace max::desktop {

using Microsoft::WRL::ComPtr;

namespace {

std::string narrow(const wchar_t* w, size_t n) {
  if (n == 0) return {};
  int m = WideCharToMultiByte(CP_UTF8, 0, w, static_cast<int>(n), nullptr, 0, nullptr, nullptr);
  std::string out(static_cast<size_t>(m), '\0');
  WideCharToMultiByte(CP_UTF8, 0, w, static_cast<int>(n), out.data(), m, nullptr, nullptr);
  return out;
}
std::string narrow(const std::wstring& w) { return narrow(w.data(), w.size()); }
std::wstring widen(const std::string& s) {
  if (s.empty()) return {};
  int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
  std::wstring w(static_cast<size_t>(n), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
  return w;
}

struct HandleGuard {
  HANDLE h = nullptr;
  explicit HandleGuard(HANDLE x) : h(x) {}
  HandleGuard(const HandleGuard&) = delete;
  HandleGuard& operator=(const HandleGuard&) = delete;
  ~HandleGuard() {
    if (h) CloseHandle(h);
  }
};

/// Per-call COM apartment (the tool handlers run on arbitrary worker threads).
struct ComScope {
  bool owned = false;
  ComScope() {
    HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    owned = SUCCEEDED(hr);  // S_OK or S_FALSE both need a matching CoUninitialize; RPC_E_CHANGED_MODE does not
  }
  ComScope(const ComScope&) = delete;
  ComScope& operator=(const ComScope&) = delete;
  ~ComScope() {
    if (owned) CoUninitialize();
  }
};

std::string process_name(DWORD pid) {
  HandleGuard h(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
  if (!h.h) return {};
  wchar_t buf[520];
  DWORD size = 520;
  if (!QueryFullProcessImageNameW(h.h, 0, buf, &size)) return {};
  std::wstring p(buf, size);
  size_t slash = p.find_last_of(L"\\/");
  if (slash != std::wstring::npos) p.erase(0, slash + 1);
  CharLowerBuffW(p.data(), static_cast<DWORD>(p.size()));
  return narrow(p);
}

/// process_name() with a per-enumeration cache keyed by pid.
std::string process_name_cached(std::map<DWORD, std::string>& cache, DWORD pid) {
  auto it = cache.find(pid);
  if (it == cache.end()) it = cache.emplace(pid, process_name(pid)).first;
  return it->second;
}

std::string window_title(HWND hwnd) {
  int n = GetWindowTextLengthW(hwnd);
  if (n <= 0) return {};
  std::wstring b(static_cast<size_t>(n) + 1, L'\0');
  int got = GetWindowTextW(hwnd, b.data(), n + 1);
  return narrow(b.data(), static_cast<size_t>(std::max(0, got)));
}

std::string window_class(HWND hwnd) {
  wchar_t b[256];
  int got = GetClassNameW(hwnd, b, 256);
  return narrow(b, static_cast<size_t>(std::max(0, got)));
}

std::string system_message(DWORD code) {
  wchar_t* buf = nullptr;
  DWORD n = FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, code, 0,
                           reinterpret_cast<LPWSTR>(&buf), 0, nullptr);
  std::string s = n ? narrow(buf, n) : "error " + std::to_string(code);
  if (buf) LocalFree(buf);
  while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == ' ' || s.back() == '.')) s.pop_back();
  return s;
}

class Win32Backend final : public Backend {
 public:
  std::vector<Win> windows() override {
    struct Ctx {
      std::vector<Win> found;
      HWND fg;
      std::map<DWORD, std::string> names;
    } ctx{{}, GetForegroundWindow(), {}};
    EnumWindows(
        [](HWND hwnd, LPARAM lp) -> BOOL {
          auto& c = *reinterpret_cast<Ctx*>(lp);
          try {
            if (!IsWindowVisible(hwnd)) return TRUE;
            std::string title = window_title(hwnd);
            if (title.empty()) return TRUE;
            const LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
            const bool appwindow = (ex & WS_EX_APPWINDOW) != 0;
            if ((ex & WS_EX_TOOLWINDOW) && !appwindow) return TRUE;
            if (GetWindow(hwnd, GW_OWNER) && !appwindow) return TRUE;
            int cloaked = 0;
            if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof cloaked)) && cloaked) return TRUE;
            DWORD frame_pid = 0;
            GetWindowThreadProcessId(hwnd, &frame_pid);
            // UWP apps: report the app's own process, not ApplicationFrameHost.exe (see hosted.hpp)
            const std::string frame_name = process_name_cached(c.names, frame_pid);
            const DWORD pid = hosted::content_pid(hwnd, frame_pid, hosted::is_frame_host_exe(frame_name));
            auto it = c.names.find(pid);
            if (it == c.names.end()) it = c.names.emplace(pid, process_name(pid)).first;
            Win w;
            w.hwnd = static_cast<int64_t>(reinterpret_cast<intptr_t>(hwnd));
            w.title = std::move(title);
            w.process = it->second;
            w.pid = pid;
            w.foreground = hwnd == c.fg;
            w.minimized = IsIconic(hwnd) != FALSE;
            w.maximized = IsZoomed(hwnd) != FALSE;
            c.found.push_back(std::move(w));
          } catch (...) {  // skip one odd window, keep enumerating
          }
          return TRUE;
        },
        reinterpret_cast<LPARAM>(&ctx));
    return std::move(ctx.found);
  }

  std::optional<Foreground> foreground() override { return foreground_info(); }

  void restore(int64_t hwnd) override { ShowWindow(h(hwnd), SW_RESTORE); }

  void raise_window(int64_t hwnd) override {
    HWND target = h(hwnd);
    AllowSetForegroundWindow(ASFW_ANY);
    HWND fg = GetForegroundWindow();
    const DWORD cur = GetCurrentThreadId();
    std::set<DWORD> ids;
    for (DWORD t : {fg ? GetWindowThreadProcessId(fg, nullptr) : 0, GetWindowThreadProcessId(target, nullptr)})
      if (t && t != cur) ids.insert(t);
    std::vector<DWORD> attached;
    for (DWORD t : ids)
      if (AttachThreadInput(cur, t, TRUE)) attached.push_back(t);
    BringWindowToTop(target);
    SetForegroundWindow(target);
    for (DWORD t : attached) AttachThreadInput(cur, t, FALSE);
    if (GetForegroundWindow() != target) {
      send({{0x12, 0, 0}, {0x12, 0, KEYUP}});  // synthetic Alt tap: unlocks SetForegroundWindow
      SetForegroundWindow(target);
    }
    if (GetForegroundWindow() != target) SwitchToThisWindow(target, TRUE);
  }

  void send(const std::vector<KeyEvent>& events) override {
    if (events.empty()) return;
    std::vector<INPUT> in(events.size());
    for (size_t i = 0; i < events.size(); ++i) {
      in[i] = INPUT{};
      in[i].type = INPUT_KEYBOARD;
      in[i].ki.wVk = static_cast<WORD>(events[i].vk);
      in[i].ki.wScan = static_cast<WORD>(events[i].scan);
      in[i].ki.dwFlags = static_cast<DWORD>(events[i].flags);
    }
    const UINT sent = SendInput(static_cast<UINT>(in.size()), in.data(), sizeof(INPUT));
    if (sent != in.size())
      throw OsError("Windows accepted " + std::to_string(sent) + " of " + std::to_string(in.size()) +
                    " input events (blocked by a higher-privilege window?)");
  }

  void close(int64_t hwnd) override { PostMessageW(h(hwnd), WM_CLOSE, 0, 0); }
  void show(int64_t hwnd, int cmd) override { ShowWindow(h(hwnd), cmd); }
  int64_t now_ms() override { return static_cast<int64_t>(GetTickCount64()); }
  void sleep_ms(int ms) override { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

 private:
  static HWND h(int64_t v) { return reinterpret_cast<HWND>(static_cast<intptr_t>(v)); }
};

class Win32Volume final : public VolumeBackend {
 public:
  std::pair<int, bool> get() override {
    std::pair<int, bool> out{0, false};
    with_endpoint([&](IAudioEndpointVolume& ep) {
      float level = 0;
      BOOL muted = FALSE;
      check(ep.GetMasterVolumeLevelScalar(&level));
      check(ep.GetMute(&muted));
      out = {static_cast<int>(std::nearbyint(static_cast<double>(level) * 100.0)), muted != FALSE};
    });
    return out;
  }
  void set_level(int percent) override {
    with_endpoint([&](IAudioEndpointVolume& ep) { check(ep.SetMasterVolumeLevelScalar(static_cast<float>(percent) / 100.0f, nullptr)); });
  }
  void set_mute(bool mute) override {
    with_endpoint([&](IAudioEndpointVolume& ep) { check(ep.SetMute(mute ? TRUE : FALSE, nullptr)); });
  }

 private:
  static void check(HRESULT hr) {
    if (FAILED(hr)) throw OsError("audio endpoint call failed (0x" + std::to_string(static_cast<unsigned long>(hr)) + ")");
  }
  template <class F>
  static void with_endpoint(F&& fn) {
    ComScope com;
    ComPtr<IMMDeviceEnumerator> en;
    check(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en)));
    ComPtr<IMMDevice> dev;
    check(en->GetDefaultAudioEndpoint(eRender, eMultimedia, &dev));
    ComPtr<IAudioEndpointVolume> ep;
    check(dev->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(ep.GetAddressOf())));
    fn(*ep.Get());
  }
};

class Win32Clipboard final : public ClipboardBackend {
 public:
  std::string get() override {
    Open open;
    HANDLE hd = GetClipboardData(CF_UNICODETEXT);
    if (!hd) return {};
    auto* p = static_cast<const wchar_t*>(GlobalLock(hd));
    if (!p) return {};
    std::string s = narrow(p, wcsnlen(p, GlobalSize(hd) / sizeof(wchar_t)));
    GlobalUnlock(hd);
    return s;
  }
  void set(const std::string& utf8) override {
    const std::wstring w = widen(utf8);
    const size_t bytes = (w.size() + 1) * sizeof(wchar_t);
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (!mem) throw OsError("out of memory");
    void* p = GlobalLock(mem);
    if (!p) {
      GlobalFree(mem);
      throw OsError("out of memory");
    }
    memcpy(p, w.c_str(), bytes);
    GlobalUnlock(mem);
    try {
      Open open;
      EmptyClipboard();
      if (!SetClipboardData(CF_UNICODETEXT, mem)) throw OsError("could not set the clipboard");
    } catch (...) {
      GlobalFree(mem);
      throw;
    }
  }

 private:
  struct Open {  // another program may hold the clipboard for a moment
    Open() {
      for (int i = 0; i < 20; ++i) {
        if (OpenClipboard(nullptr)) return;
        Sleep(50);
      }
      throw OsError("the clipboard is busy");
    }
    ~Open() { CloseClipboard(); }
    Open(const Open&) = delete;
    Open& operator=(const Open&) = delete;
  };
};

}  // namespace

std::optional<Foreground> foreground_info() {
  try {
    HWND hwnd = GetForegroundWindow();
    if (!hwnd) return std::nullopt;
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    const bool frame_host = hosted::is_frame_host_exe(process_name(pid));
    pid = hosted::content_pid(hwnd, pid, frame_host);
    Foreground fg;
    fg.hwnd = static_cast<int64_t>(reinterpret_cast<intptr_t>(hwnd));
    fg.pid = pid;
    fg.process = process_name(pid);
    fg.title = window_title(hwnd);
    fg.cls = window_class(hwnd);
    return fg;
  } catch (const std::exception&) {
    max::log_warn("desktop", "foreground_info failed");
    return std::nullopt;
  }
}

Opener make_win32_opener() {
  return [](const std::string& target, const std::optional<std::string>& args) -> std::optional<std::string> {
    ComScope com;
    const std::wstring file = widen(target), params = args ? widen(*args) : std::wstring();
    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof sei;
    sei.fMask = SEE_MASK_FLAG_NO_UI | SEE_MASK_NOASYNC;
    sei.lpVerb = L"open";
    sei.lpFile = file.c_str();
    sei.lpParameters = args ? params.c_str() : nullptr;
    sei.nShow = SW_SHOWNORMAL;
    SetLastError(0);
    if (ShellExecuteExW(&sei)) return std::nullopt;
    if (args) return "Windows could not start it (code " + std::to_string(reinterpret_cast<intptr_t>(sei.hInstApp)) + ")";
    return system_message(GetLastError());
  };
}

std::shared_ptr<Backend> make_win32_backend() { return std::make_shared<Win32Backend>(); }
std::shared_ptr<VolumeBackend> make_win32_volume() { return std::make_shared<Win32Volume>(); }
std::shared_ptr<ClipboardBackend> make_win32_clipboard() { return std::make_shared<Win32Clipboard>(); }

}  // namespace max::desktop
