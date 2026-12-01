// MaxOrbPreview.exe: plays a scripted conversation through the orb overlay (no microphone, no vault, no Max instance lock),
// then exits.  For trying the look and the slide in/out:  MaxOrbPreview.exe [top|bottom] [light|dark]
#include <windows.h>
#include <shellapi.h>

#include <iterator>
#include <string>

#include "gui/orb_overlay.hpp"

namespace {

struct Step {
  DWORD at_ms;
  const char* state;
  const char* detail;
};

constexpr Step kScript[] = {
    {300, "listening", "what's the weather like today"},
    {2300, "thinking", ""},
    {3600, "speaking", "It's sunny, around twenty-two degrees, with a light breeze this afternoon, so it should be a lovely evening for a long walk by the river."},
    {6400, "thinking", ""},
    {6700, "speaking", "Perfect weather for a walk."},
    {8600, "listening", ""},
    {11000, "idle", ""},
    {13000, "listening", "open notepad and type my draft"},
    {14500, "thinking", ""},
    {15500, "confirming", "Open Notepad and type the draft?"},
    {18000, "confirming", "Listening for your answer"},
    {19500, "speaking", "Done."},
    {21000, "idle", ""},
};
constexpr DWORD kEndMs = 23500;

}  // namespace

int APIENTRY wWinMain(HINSTANCE hinst, HINSTANCE, LPWSTR, int) {
  int argc = 0;
  LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
  max::gui::OrbEdge edge = max::gui::OrbEdge::Bottom;
  bool dark = true;
  for (int i = 1; argv && i < argc; ++i) {
    const std::wstring a = argv[i];
    if (a == L"top") edge = max::gui::OrbEdge::Top;
    if (a == L"light") dark = false;
  }
  if (argv) LocalFree(argv);

  max::gui::OrbOverlay orb;
  if (!orb.create(hinst, edge, dark)) return 1;
  const DWORD t0 = GetTickCount();
  size_t next = 0;
  MSG msg{};
  SetTimer(nullptr, 0, 20, nullptr);
  while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
    const DWORD now = GetTickCount() - t0;
    while (next < std::size(kScript) && now >= kScript[next].at_ms) {
      orb.on_state(kScript[next].state, kScript[next].detail);
      ++next;
    }
    if (now >= kEndMs) break;
    TranslateMessage(&msg);
    DispatchMessageW(&msg);
  }
  return 0;
}
