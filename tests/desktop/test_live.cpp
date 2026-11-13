// Live checks on this machine.  Opt-in: set MAX_DESKTOP_LIVE=1.  They launch their own Notepad, type a short harmless
// string into it only, and close/kill only the process they started.  Screenshots are taken in memory and only their
// dimensions and byte size are reported.  Clipboard text is restored afterwards.
#include <doctest/doctest.h>

#include <windows.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <set>
#include <thread>

#include "desktop/desktop.hpp"

using nlohmann::json;
using namespace max::desktop;

namespace {

bool live_enabled() {
  const char* v = std::getenv("MAX_DESKTOP_LIVE");
  return v && std::string(v) == "1";
}

double ms_since(std::chrono::steady_clock::time_point t0) {
  return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
}

/// True when the clipboard holds nothing or only text (so replacing it and restoring the text loses nothing).
bool clipboard_is_text_only() {
  bool open = false;
  for (int i = 0; i < 20 && !open; ++i) {
    open = OpenClipboard(nullptr) != FALSE;
    if (!open) Sleep(50);
  }
  if (!open) return false;
  bool only_text = true;
  for (UINT f = EnumClipboardFormats(0); f != 0; f = EnumClipboardFormats(f))
    if (f != CF_TEXT && f != CF_OEMTEXT && f != CF_UNICODETEXT && f != CF_LOCALE) only_text = false;
  CloseClipboard();
  return only_text;
}

void kill_pid(int64_t pid) {
  HANDLE h = OpenProcess(PROCESS_TERMINATE, FALSE, static_cast<DWORD>(pid));
  if (h) {
    TerminateProcess(h, 1);
    CloseHandle(h);
  }
}

}  // namespace

TEST_CASE("live: foreground_info has the gate's Fg fields") {
  if (!live_enabled()) return;
  auto fg = foreground_info();
  if (fg) {
    CHECK(fg->hwnd != 0);
    CHECK(fg->pid != 0);
    CHECK(fg->process == fg->process);
    std::string lower = fg->process;
    for (char& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    CHECK(lower == fg->process);
    CHECK(!fg->cls.empty());
  }
}

TEST_CASE("live: list windows, volume round trip, screenshot size, latency") {
  if (!live_enabled()) return;
  auto be = make_win32_backend();
  auto wins = be->windows();
  CHECK(!wins.empty());
  int fgs = 0;
  for (const auto& w : wins) {
    CHECK(w.hwnd != 0);
    CHECK(!w.title.empty());
    fgs += w.foreground;
  }
  CHECK(fgs <= 1);

  auto vol = make_win32_volume();
  auto [level, muted] = vol->get();
  CHECK(level >= 0);
  CHECK(level <= 100);
  vol->set_level(level);
  CHECK(vol->get() == std::make_pair(level, muted));

  // tools through the registry, timing each
  max::brain::SimpleToolRegistry reg;
  register_desktop_tools(reg);
  auto t0 = std::chrono::steady_clock::now();
  constexpr int N = 20;
  for (int i = 0; i < N; ++i) CHECK(!reg.call("desktop_list_windows", json::object()).is_error);
  const double list_ms = ms_since(t0) / N;

  // focus: re-focus the window that is already in front (no visible change)
  int64_t front = 0;
  for (const auto& w : be->windows())
    if (w.foreground) front = w.hwnd;
  double focus_ms = 0;
  if (front) {
    t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < 10; ++i) CHECK(!reg.call("desktop_focus_window", {{"handle", std::to_string(front)}}).is_error);
    focus_ms = ms_since(t0) / 10;
  }

  t0 = std::chrono::steady_clock::now();
  auto shot = reg.call("desktop_screenshot", json::object());
  const double shot_first_ms = ms_since(t0);
  CHECK(!shot.is_error);
  REQUIRE(shot.images.size() == 1);
  t0 = std::chrono::steady_clock::now();
  for (int i = 0; i < 5; ++i) CHECK(reg.call("desktop_screenshot", json::object()).images.size() == 1);
  const double shot_ms = ms_since(t0) / 5;
  std::cout << "[live] screenshot text: " << shot.text << "; jpeg " << shot.images[0].data_base64.size() * 3 / 4 << " bytes\n";
  std::cout << "[live] latency ms: list_windows " << list_ms << ", focus(already in front) " << focus_ms << ", screenshot first "
            << shot_first_ms << ", screenshot avg " << shot_ms << "\n";
}

TEST_CASE("live: Notepad launch, focus, type, minimise/restore, clipboard, close") {
  if (!live_enabled()) return;
  auto be = make_win32_backend();
  std::set<int64_t> before_hwnds, before_pids;
  for (const auto& w : be->windows())
    if (w.process == "notepad.exe") {
      before_hwnds.insert(w.hwnd);
      before_pids.insert(w.pid);
    }

  std::optional<Win> mine;
  int64_t front_hwnd = 0;
  auto fg0 = foreground_info();
  if (fg0) front_hwnd = fg0->hwnd;
  (void)front_hwnd;

  // the gate's approval is simulated with the window we are about to type into
  std::atomic<int64_t> approved_hwnd{0};
  DesktopDeps deps;
  deps.approved = [&](const std::string&, const json&) -> std::optional<intptr_t> {
    return approved_hwnd.load() ? std::optional<intptr_t>(static_cast<intptr_t>(approved_hwnd.load())) : std::nullopt;
  };
  max::brain::SimpleToolRegistry reg;
  register_desktop_tools(reg, deps);

  auto opened = reg.call("desktop_open_app", {{"target", "notepad"}});
  CHECK(!opened.is_error);
  CHECK(opened.text.rfind("Opened 'notepad'.", 0) == 0);
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
  while (!mine && std::chrono::steady_clock::now() < deadline) {
    for (const auto& w : be->windows())
      if (w.process == "notepad.exe" && !before_hwnds.count(w.hwnd)) {
        mine = w;
        break;
      }
    if (!mine) std::this_thread::sleep_for(std::chrono::milliseconds(300));
  }
  REQUIRE_MESSAGE(mine.has_value(), "no new Notepad window appeared");
  const int64_t hwnd = mine->hwnd;
  const bool own_process = !before_pids.count(mine->pid);
  CHECK_MESSAGE(own_process, "Notepad reused an existing process; not touching the owner's windows");

  auto cleanup = [&] {
    be->close(hwnd);
    std::this_thread::sleep_for(std::chrono::milliseconds(1000));
    bool still = false;
    for (const auto& w : be->windows()) still |= w.hwnd == hwnd;
    // only a Notepad process this test started (never one that already existed: it may hold the owner's tabs)
    if (still && own_process) kill_pid(mine->pid);
  };

  try {
    auto r = reg.call("desktop_focus_window", {{"handle", std::to_string(hwnd)}});
    CHECK_MESSAGE(!r.is_error, r.text);
    auto fg = foreground_info();
    REQUIRE(fg.has_value());
    CHECK(fg->hwnd == hwnd);

    approved_hwnd = hwnd;
    r = reg.call("desktop_type_text", {{"text", "Max desktop test 123"}});
    CHECK_MESSAGE(!r.is_error, r.text);
    CHECK(r.text == "Typed 20 characters.");
    std::this_thread::sleep_for(std::chrono::milliseconds(400));
    fg = foreground_info();
    CHECK((fg && fg->hwnd == hwnd));

    r = reg.call("desktop_window_state", {{"handle", std::to_string(hwnd)}, {"state", "minimize"}});
    CHECK_MESSAGE(!r.is_error, r.text);
    r = reg.call("desktop_window_state", {{"handle", std::to_string(hwnd)}, {"state", "restore"}});
    CHECK_MESSAGE(!r.is_error, r.text);
    r = reg.call("desktop_focus_window", {{"handle", std::to_string(hwnd)}});
    CHECK_MESSAGE(!r.is_error, r.text);

    if (clipboard_is_text_only()) {
      auto clip = make_win32_clipboard();
      const std::string previous = clip->get();
      auto set = reg.call("desktop_clipboard", {{"text", "Max clipboard test \xE2\x82\xAC"}});
      CHECK(set.text == "Clipboard set (19 characters).");
      auto got = reg.call("desktop_clipboard", json::object());
      CHECK(got.text == "Clipboard text (19 characters):\nMax clipboard test \xE2\x82\xAC");
      clip->set(previous);
      CHECK(clip->get() == previous);
    } else {
      // read-only: only the length is reported, never the content
      std::cout << "[live] clipboard holds rich data; set/restore skipped to avoid losing it; read-only get: "
                << cp_length(make_win32_clipboard()->get()) << " characters\n";
    }

    // a stale approval is refused and nothing is typed
    approved_hwnd = hwnd + 12345;
    r = reg.call("desktop_press_keys", {{"keys", "a"}});
    CHECK(r.is_error);
    CHECK(r.text.find("foreground window changed") != std::string::npos);

    approved_hwnd = hwnd;
    r = reg.call("desktop_press_keys", {{"keys", "ctrl+a delete"}});
    CHECK_MESSAGE(!r.is_error, r.text);
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    approved_hwnd = 0;
  } catch (...) {
    cleanup();
    throw;
  }
  auto closed = reg.call("desktop_close_window", {{"handle", std::to_string(hwnd)}});
  std::cout << "[live] close: " << closed.text << "\n";
  if (closed.is_error) cleanup();
  bool gone = true;
  for (const auto& w : be->windows()) gone &= w.hwnd != hwnd;
  CHECK(gone);
}
