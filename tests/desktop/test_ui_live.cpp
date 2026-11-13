// Live UI Automation checks on this machine.  Opt-in: MAX_DESKTOP_LIVE=1.  They start their own Notepad and Calculator, act on
// them only through the desktop_ui_* tools (desktop_open_app starts the program; desktop_press_keys sends the one Escape that
// closes a menu; desktop_close_window / desktop_screenshot are used for closing and for timing), and close or kill only the
// processes they started.  Element text is printed only for these test windows.
#include <doctest/doctest.h>

#include <windows.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <set>
#include <sstream>
#include <string>
#include <thread>

#include "desktop/desktop.hpp"
#include "desktop/ui_automation.hpp"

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

void kill_pid(int64_t pid) {
  HANDLE h = OpenProcess(PROCESS_TERMINATE, FALSE, static_cast<DWORD>(pid));
  if (h) {
    TerminateProcess(h, 1);
    CloseHandle(h);
  }
}

/// The first reference id on the first line after the header of a find / tree text ("  e12 Button ..." -> "e12").
std::string first_ref(const std::string& text) {
  const size_t nl = text.find('\n');
  if (nl == std::string::npos) return "";
  std::istringstream in(text.substr(nl + 1));
  std::string tok;
  in >> tok;
  return tok;
}

/// Waits for a top-level window of one of these programs whose title is `title` and that was not there before.
std::optional<Win> wait_new_window(Backend& be, const std::set<int64_t>& before, const std::string& title,
                                   const std::set<std::string>& procs) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
  while (std::chrono::steady_clock::now() < deadline) {
    for (const auto& w : be.windows())
      if (!before.count(w.hwnd) && w.title == title && (procs.empty() || procs.count(w.process))) return w;
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
  }
  return std::nullopt;
}

/// UWP apps: the frame is listed first and the app's own process only once its content window exists.  Waits for that.
bool wait_content_process(Backend& be, int64_t hwnd, std::chrono::seconds limit) {
  const auto deadline = std::chrono::steady_clock::now() + limit;
  while (std::chrono::steady_clock::now() < deadline) {
    for (const auto& w : be.windows())
      if (w.hwnd == hwnd && w.process != "applicationframehost.exe") return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
  }
  return false;
}

void print_windows(Backend& be) {
  for (const auto& w : be.windows()) std::cout << "[live-ui]   window '" << w.title << "' " << w.process << " pid " << w.pid << "\n";
}

struct Harness {
  std::atomic<int64_t> approved{0};
  max::brain::SimpleToolRegistry reg;
  Harness() {
    DesktopDeps deps;
    deps.approved = [this](const std::string&, const json&) -> std::optional<intptr_t> {
      const int64_t h = approved.load();
      return h ? std::optional<intptr_t>(static_cast<intptr_t>(h)) : std::nullopt;
    };
    register_desktop_tools(reg, deps);
  }
  /// Calls a tool, prints the tool name, the result text and the time, and returns the result.
  max::brain::ToolResult call(const char* tool, const json& args, bool show = true) {
    const auto t0 = std::chrono::steady_clock::now();
    auto r = reg.call(tool, args);
    const double ms = ms_since(t0);
    if (show) std::cout << "[live-ui] " << tool << " (" << ms << " ms): " << (r.is_error ? "ERROR " : "") << r.text << "\n";
    return r;
  }
};

}  // namespace

TEST_CASE("live ui: Notepad - tree, set text, read back, open and close a menu, clear, close") {
  if (!live_enabled()) return;
  auto be = make_win32_backend();
  std::set<int64_t> before;
  for (const auto& w : be->windows()) before.insert(w.hwnd);

  Harness h;
  auto opened = h.call("desktop_open_app", {{"target", "notepad"}});
  REQUIRE_MESSAGE(!opened.is_error, opened.text);
  auto win = wait_new_window(*be, before, "Untitled - Notepad", {"notepad.exe"});
  if (!win) win = wait_new_window(*be, before, "Notepad", {"notepad.exe"});
  REQUIRE_MESSAGE(win.has_value(), "no new Notepad window appeared");
  const int64_t hwnd = win->hwnd;
  const int64_t pid = win->pid;
  h.approved = hwnd;
  auto cleanup = [&] {
    h.call("desktop_close_window", {{"handle", std::to_string(hwnd)}}, false);
    std::this_thread::sleep_for(std::chrono::milliseconds(800));
    for (const auto& w : be->windows())
      if (w.hwnd == hwnd) kill_pid(pid);  // still open: it is the Notepad this test started
  };
  try {
    h.call("desktop_focus_window", {{"handle", std::to_string(hwnd)}}, false);

    const std::string handle = std::to_string(hwnd);
    auto tree = h.call("desktop_ui_tree", {{"window", handle}, {"depth", 8}});
    CHECK_MESSAGE(!tree.is_error, tree.text);

    auto found = h.call("desktop_ui_find", {{"control_type", "Edit"}, {"window", handle}});
    CHECK_MESSAGE(!found.is_error, found.text);
    const std::string edit = first_ref(found.text);
    REQUIRE_MESSAGE(!edit.empty(), "no editor found");

    auto set = h.call("desktop_ui_set_text", {{"ref", edit}, {"text", "Max UI test 42"}});
    CHECK_MESSAGE(!set.is_error, set.text);
    auto read = h.call("desktop_ui_read", {{"ref", edit}});
    CHECK_MESSAGE(read.text.find("Max UI test 42") != std::string::npos, read.text);

    // open the Edit menu by name, then close it with Escape (the one key press in this test)
    h.approved = hwnd;
    auto menu = h.call("desktop_ui_click", {{"name", "Edit"}, {"window", handle}});
    std::cout << "[live-ui] Edit menu click: " << (menu.is_error ? "refused / not found" : "opened") << "\n";
    if (!menu.is_error) {
      auto esc = h.reg.call("desktop_press_keys", {{"keys", "esc"}});
      CHECK_MESSAGE(!esc.is_error, esc.text);
      std::this_thread::sleep_for(std::chrono::milliseconds(300));
    }

    // timing: the same editor read by a screenshot of the window
    double shot_ms = 0;
    for (int i = 0; i < 3; ++i) {
      const auto t0 = std::chrono::steady_clock::now();
      (void)h.reg.call("desktop_screenshot", {{"target", "foreground"}});
      shot_ms += ms_since(t0);
    }
    std::cout << "[live-ui] screenshot (foreground) average " << shot_ms / 3 << " ms\n";

    // clear the text with the same reference and check it
    auto clear = h.call("desktop_ui_set_text", {{"ref", edit}, {"text", ""}});
    CHECK_MESSAGE(!clear.is_error, clear.text);
    auto after = h.call("desktop_ui_read", {{"ref", edit}});
    CHECK_MESSAGE(after.text.find("Max UI test 42") == std::string::npos, after.text);
  } catch (...) {
    cleanup();
    throw;
  }
  cleanup();
  bool gone = true;
  for (const auto& w : be->windows()) gone = gone && w.hwnd != hwnd;
  CHECK_MESSAGE(gone, "Notepad is still open");
}

TEST_CASE("live ui: Calculator - click Two, Plus, Three, Equals by name and read the result") {
  if (!live_enabled()) return;
  auto be = make_win32_backend();
  std::set<int64_t> before;
  for (const auto& w : be->windows()) before.insert(w.hwnd);

  Harness h;
  auto opened = h.call("desktop_open_app", {{"target", "calc"}});
  REQUIRE_MESSAGE(!opened.is_error, opened.text);
  auto win = wait_new_window(*be, before, "Calculator", {"calculatorapp.exe", "calc.exe", "applicationframehost.exe"});
  REQUIRE_MESSAGE(win.has_value(), "no new Calculator window appeared");
  const int64_t hwnd = win->hwnd;
  const bool content = wait_content_process(*be, hwnd, std::chrono::seconds(20));
  std::cout << "[live-ui] Calculator content process found: " << (content ? "yes" : "no") << "\n";
  if (!content) print_windows(*be);
  const int64_t pid = win->pid;
  h.approved = hwnd;
  const std::string handle = std::to_string(hwnd);
  auto cleanup = [&] {
    h.call("desktop_close_window", {{"handle", handle}}, false);
    std::this_thread::sleep_for(std::chrono::milliseconds(800));
    // UWP apps keep their process after the window closes: stop the process this test started
    kill_pid(pid);
  };
  try {
    auto tree = h.call("desktop_ui_tree", {{"window", handle}, {"depth", 12}});
    CHECK_MESSAGE(!tree.is_error, tree.text);

    double click_total = 0;
    for (const char* name : {"Two", "Plus", "Three", "Equals"}) {
      const auto t0 = std::chrono::steady_clock::now();
      auto r = h.call("desktop_ui_click", {{"name", name}, {"window", handle}});
      click_total += ms_since(t0);
      CHECK_MESSAGE(!r.is_error, r.text);
    }
    std::cout << "[live-ui] four clicks in total " << click_total << " ms\n";

    auto shown = h.call("desktop_ui_find", {{"name", "Display is"}, {"window", handle}});
    CHECK_MESSAGE(!shown.is_error, shown.text);
    const std::string display = first_ref(shown.text);
    REQUIRE_MESSAGE(!display.empty(), "no display found");
    auto result = h.call("desktop_ui_read", {{"ref", display}, {"property", "name"}});
    CHECK_MESSAGE(result.text.find("5") != std::string::npos, result.text);

    // timing: a tree read and a single click, against a screenshot
    const auto t0 = std::chrono::steady_clock::now();
    (void)h.call("desktop_ui_tree", {{"window", handle}, {"depth", 12}}, false);
    const double tree_ms = ms_since(t0);
    const auto t1 = std::chrono::steady_clock::now();
    (void)h.call("desktop_ui_click", {{"name", "Clear"}, {"window", handle}}, false);
    const double click_ms = ms_since(t1);
    const auto t2 = std::chrono::steady_clock::now();
    (void)h.reg.call("desktop_screenshot", {{"target", "foreground"}});
    const double shot_ms = ms_since(t2);
    std::cout << "[live-ui] timing: ui_tree " << tree_ms << " ms, ui_click " << click_ms << " ms, screenshot " << shot_ms << " ms\n";
  } catch (...) {
    cleanup();
    throw;
  }
  cleanup();
}

TEST_CASE("live ui: Settings (UWP, hosted by ApplicationFrameHost) - tree returns named controls of the page") {
  if (!live_enabled()) return;
  auto be = make_win32_backend();
  std::set<int64_t> before;
  for (const auto& w : be->windows()) before.insert(w.hwnd);

  Harness h;
  auto opened = h.call("desktop_open_app", {{"target", "ms-settings:sound"}});
  REQUIRE_MESSAGE(!opened.is_error, opened.text);
  auto win = wait_new_window(*be, before, "Settings", {"systemsettings.exe", "applicationframehost.exe"});
  if (!win) print_windows(*be);
  REQUIRE_MESSAGE(win.has_value(), "no new Settings window appeared");
  const int64_t hwnd = win->hwnd;
  const bool content = wait_content_process(*be, hwnd, std::chrono::seconds(20));
  std::cout << "[live-ui] Settings content process found: " << (content ? "yes" : "no") << "\n";
  if (!content) print_windows(*be);
  const int64_t pid = win->pid;
  h.approved = hwnd;
  const std::string handle = std::to_string(hwnd);
  auto cleanup = [&] {
    h.call("desktop_close_window", {{"handle", handle}}, false);
    std::this_thread::sleep_for(std::chrono::milliseconds(800));
    // UWP apps keep their process after the window closes: stop the process this test started
    kill_pid(pid);
  };
  try {
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));  // let the page load
    auto tree = h.call("desktop_ui_tree", {{"window", handle}, {"depth", 12}}, false);
    CHECK_MESSAGE(!tree.is_error, tree.text);
    size_t lines = 0, named = 0;
    std::istringstream in(tree.text);
    for (std::string line; std::getline(in, line);) {
      ++lines;
      const size_t q = line.find('"');  // names are printed in double quotes; "" means no name
      if (q != std::string::npos && line.compare(q, 2, "\"\"") != 0) ++named;
    }
    std::cout << "[live-ui] Settings tree: " << lines << " lines, " << named << " lines with a quoted name\n";
    CHECK_MESSAGE(lines > 15, tree.text);
    CHECK_MESSAGE(named > 5, tree.text);
  } catch (...) {
    cleanup();
    throw;
  }
  cleanup();
}
