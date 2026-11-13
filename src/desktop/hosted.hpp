// Windows 10/11 UWP apps (Calculator, Settings, ...) are shown in a top-level window owned by ApplicationFrameHost.exe.
// Their content is a child window of class "Windows.UI.Core.CoreWindow" that belongs to the app's own process.  These
// helpers find that child so the UI tools read the real content and report the real app process.
#pragma once
#include <windows.h>

#include <string>
#include <vector>

namespace max::desktop::hosted {

inline constexpr wchar_t kCoreWindowClass[] = L"Windows.UI.Core.CoreWindow";

/// Every CoreWindow child (at any depth) of a top-level window; empty for classic windows.
inline std::vector<HWND> core_windows(HWND top) {
  std::vector<HWND> out;
  if (!top) return out;
  EnumChildWindows(
      top,
      [](HWND h, LPARAM lp) -> BOOL {
        wchar_t cls[64] = {};
        if (GetClassNameW(h, cls, 64) > 0 && lstrcmpW(cls, kCoreWindowClass) == 0)
          reinterpret_cast<std::vector<HWND>*>(lp)->push_back(h);
        return TRUE;
      },
      reinterpret_cast<LPARAM>(&out));
  return out;
}

/// The process that owns the content of a top-level window: the CoreWindow's process when the window is hosted by
/// ApplicationFrameHost (`frame_pid`), otherwise `frame_pid` itself.  `is_frame_host` tells the caller a host was seen.
inline DWORD content_pid(HWND top, DWORD frame_pid, bool is_frame_host) {
  if (!is_frame_host) return frame_pid;
  for (HWND core : core_windows(top)) {
    DWORD pid = 0;
    GetWindowThreadProcessId(core, &pid);
    if (pid && pid != frame_pid) return pid;
  }
  return frame_pid;
}

/// True for the Windows process that hosts UWP app frames.
inline bool is_frame_host_exe(const std::string& lower_exe_name) { return lower_exe_name == "applicationframehost.exe"; }

}  // namespace max::desktop::hosted
