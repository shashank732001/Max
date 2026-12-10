#include "gui/max_window.hpp"

#include <dwmapi.h>
#include <winreg.h>

#include <algorithm>
#include <cctype>
#include <cwchar>
#include <ctime>
#include <deque>
#include <future>
#include <optional>

#include "app/phone_remote.hpp"
#include "audio/duck.hpp"
#include "app/setup.hpp"
#include "core/log.hpp"
#include "core/util.hpp"
#include "core/wake_log.hpp"
#include "gui/autostart.hpp"
#include "gui/demo.hpp"
#include "gui/gui_resource.h"
#include "gui/pair_dialog.hpp"
#include "gui/prompt_dialog.hpp"

#ifndef DWMWA_SYSTEMBACKDROP_TYPE
#define DWMWA_SYSTEMBACKDROP_TYPE 38
#endif
#ifndef DWMWA_WINDOW_CORNER_PREFERENCE
#define DWMWA_WINDOW_CORNER_PREFERENCE 33
#endif
#ifndef DWMSBT_MAINWINDOW
#define DWMSBT_MAINWINDOW 2
#endif
#ifndef DWMSBT_NONE
#define DWMSBT_NONE 1
#endif
#ifndef DWMSBT_TRANSIENTWINDOW
#define DWMSBT_TRANSIENTWINDOW 3
#endif
#ifndef DWMWA_BORDER_COLOR
#define DWMWA_BORDER_COLOR 34
#endif
#ifndef DWMWA_CAPTION_COLOR
#define DWMWA_CAPTION_COLOR 35
#endif
#ifndef DWMWA_TEXT_COLOR
#define DWMWA_TEXT_COLOR 36
#endif
#ifndef DWMWA_COLOR_DEFAULT
#define DWMWA_COLOR_DEFAULT 0xFFFFFFFF
#endif
#ifndef DWMWCP_ROUND
#define DWMWCP_ROUND 2
#endif

namespace max::gui {

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

namespace {

constexpr UINT kWmEvents = WM_APP + 1;   // the worker queued events
constexpr UINT kWmQuitNow = WM_APP + 2;  // finish Quit (the worker has been told to stop)
constexpr UINT kWmTray = WM_APP + 3;     // notification-area callback
constexpr UINT_PTR kTimerAnim = 1;       // 16 / 33 ms from Renderer::next_frame_ms, only while something moves
constexpr UINT_PTR kTimerPause = 2;      // the tray pause ends: Start listening again
constexpr UINT_PTR kTimerRemote = 3;     // 1 s: phone control banner and tray state
constexpr UINT kTrayId = 1;
constexpr int kRemoteHotkeyId = 0x4D59;  // stop phone control
constexpr int kHotkeyId = 0x4D58;  // push-to-talk (RegisterHotKey id)
constexpr UINT kCmdOpen = 1001;
constexpr UINT kCmdToggle = 1002;
constexpr UINT kCmdAutostart = 1003;
constexpr UINT kCmdQuit = 1004;
constexpr UINT kCmdWakeLog = 1005;
constexpr UINT kCmdPair = 1006;
constexpr UINT kCmdPause30 = 1007;
constexpr UINT kCmdPause60 = 1008;
constexpr UINT kCmdPin = 1009;
constexpr UINT kCmdEndRemote = 1010;
constexpr UINT kCmdAllowRemote = 1011;
constexpr int kLogicalW = 380;
constexpr int kLogicalH = 560;
constexpr DWORD kWindowStyle = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
constexpr DWORD kQuitWaitMs = 20000;

void post_event(UiQueue& q, HWND h, UiEvent e) {
  q.push(std::move(e));
  if (h) PostMessageW(h, kWmEvents, 0, 0);
}

template <std::size_t N>
void copy_truncated(wchar_t (&dst)[N], const std::wstring& src) {
  const std::size_t n = std::min(N - 1, src.size());
  std::copy_n(src.data(), n, dst);
  dst[n] = L'\0';
}

/// Light or dark apps, as Windows says (AppsUseLightTheme); dark when unknown.
bool read_system_dark() {
  DWORD light = 1;
  DWORD size = sizeof light;
  if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize", L"AppsUseLightTheme",
                   RRF_RT_REG_DWORD, nullptr, &light, &size) != ERROR_SUCCESS)
    return true;
  return light == 0;
}

enum class Backdrop { None, Mica, Acrylic };

/// What the user asked Windows for: animation effects, high contrast, transparency effects.
RenderPrefs read_prefs() {
  RenderPrefs p;
  HIGHCONTRASTW hc{};
  hc.cbSize = sizeof hc;
  p.high_contrast = SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof hc, &hc, 0) && (hc.dwFlags & HCF_HIGHCONTRASTON) != 0;
  BOOL anim = TRUE;
  if (SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &anim, 0)) p.reduced_motion = anim == FALSE;
  DWORD transparency = 1;
  DWORD size = sizeof transparency;
  RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize", L"EnableTransparency", RRF_RT_REG_DWORD,
               nullptr, &transparency, &size);
  p.glass = transparency != 0 && !p.high_contrast;  // refined by apply_backdrop when Windows refuses a backdrop
  return p;
}

/// Acrylic (default) or Mica behind the whole window, rounded corners, dark caption, DWM caption / border colours.  Without a
/// backdrop (high contrast, transparency off, or Windows refuses both) it returns None and the window paints solid.
Backdrop apply_backdrop(HWND h, bool dark, const RenderPrefs& prefs, const std::string& want) {
  const BOOL d = dark ? TRUE : FALSE;
  DwmSetWindowAttribute(h, DWMWA_USE_IMMERSIVE_DARK_MODE, &d, sizeof d);
  const int corner = DWMWCP_ROUND;
  DwmSetWindowAttribute(h, static_cast<DWMWINDOWATTRIBUTE>(DWMWA_WINDOW_CORNER_PREFERENCE), &corner, sizeof corner);
  const auto attr = static_cast<DWMWINDOWATTRIBUTE>(DWMWA_SYSTEMBACKDROP_TYPE);
  auto try_type = [&](int type) {
    if (FAILED(DwmSetWindowAttribute(h, attr, &type, sizeof type))) return false;
    int now = 0;
    return SUCCEEDED(DwmGetWindowAttribute(h, attr, &now, sizeof now)) && now == type;
  };
  Backdrop got = Backdrop::None;
  if (!prefs.high_contrast && prefs.glass) {
    if (want != "mica" && try_type(DWMSBT_TRANSIENTWINDOW)) got = Backdrop::Acrylic;
    else if (try_type(DWMSBT_MAINWINDOW)) got = Backdrop::Mica;
  }
  if (got != Backdrop::None) {
    const MARGINS all{-1, -1, -1, -1};
    if (FAILED(DwmExtendFrameIntoClientArea(h, &all))) got = Backdrop::None;
  }
  if (got == Backdrop::None) {
    const int none = DWMSBT_NONE;
    DwmSetWindowAttribute(h, attr, &none, sizeof none);
  }
  // Glass: the default caption shows the same backdrop.  Otherwise the caption is the opaque window colour.
  const COLORREF def = DWMWA_COLOR_DEFAULT;
  const COLORREF caption = got != Backdrop::None ? def : (dark ? RGB(11, 13, 23) : RGB(238, 240, 247));
  const COLORREF text = prefs.high_contrast ? def : (dark ? RGB(242, 244, 250) : RGB(23, 25, 35));
  const COLORREF border = prefs.high_contrast ? def : (dark ? RGB(44, 48, 71) : RGB(205, 210, 227));
  DwmSetWindowAttribute(h, DWMWA_CAPTION_COLOR, &caption, sizeof caption);
  DwmSetWindowAttribute(h, DWMWA_TEXT_COLOR, &text, sizeof text);
  DwmSetWindowAttribute(h, DWMWA_BORDER_COLOR, &border, sizeof border);
  return got;
}

}  // namespace

// The prompts the app asks (on the worker thread) are answered on the UI thread through a queue and a modal dialog.
class GuiPrompts final : public app::Prompts {
 public:
  GuiPrompts(UiQueue& queue, HWND hwnd, std::atomic<bool>& shutting_down) : queue_(queue), hwnd_(hwnd), shutting_(shutting_down) {}

  std::string ask_secret(const std::string& prompt) override { return ask(prompt, true); }
  std::string ask_visible(const std::string& prompt) override { return ask(prompt, false); }
  void tell(const std::string& line) override {
    UiEvent e;
    e.kind = EventKind::Line;
    e.text = line;
    e.line_kind = LineKind::System;
    post_event(queue_, hwnd_, std::move(e));
  }

 private:
  /// Cancelled: a passphrase prompt throws the runner's StartupAbort (exit code 130, "cancelled"); other prompts give "".
  std::string ask(const std::string& prompt, bool secret) {
    const bool passphrase = is_passphrase_prompt(prompt);
    if (shutting_.load()) {
      if (passphrase) throw app::StartupAbort(130, "cancelled");
      return {};
    }
    auto req = std::make_shared<PromptRequest>();
    req->prompt = prompt;
    req->secret = secret;
    std::future<PromptAnswer> answer = req->answer.get_future();
    UiEvent e;
    e.kind = EventKind::Prompt;
    e.prompt = std::move(req);
    post_event(queue_, hwnd_, std::move(e));
    PromptAnswer a = answer.get();
    if (a.cancelled) {
      if (passphrase) throw app::StartupAbort(130, "cancelled");
      return {};
    }
    return std::move(a.text);
  }

  UiQueue& queue_;
  HWND hwnd_;
  std::atomic<bool>& shutting_;
};

MaxWindow::MaxWindow(Options options) : opts_(std::move(options)) {}

MaxWindow::~MaxWindow() {
  // Icons are shared resources (LR_SHARED): nothing to destroy.  A worker still running is stopped first.
  if (worker_.joinable()) {
    demo_stop_ = true;
    if (runner_) runner_->request_stop();
    worker_.join();
  }
}

bool MaxWindow::create(bool show_window_now) {
  t0_ = Clock::now();
  last_frame_ = t0_;
  dpi_ = GetDpiForSystem();
  dark_ = read_system_dark();
  msg_show_ = RegisterWindowMessageW(L"MaxApp.Show.v1");
  msg_taskbar_ = RegisterWindowMessageW(L"TaskbarCreated");

  const std::wstring cls = main_window_class_name();
  WNDCLASSEXW wc{};
  wc.cbSize = sizeof wc;
  wc.lpfnWndProc = thunk;
  wc.hInstance = opts_.hinst;
  wc.hIcon = LoadIconW(opts_.hinst, MAKEINTRESOURCEW(IDI_MAX_APP));
  wc.hIconSm = wc.hIcon;
  wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
  wc.lpszClassName = cls.c_str();
  if (!RegisterClassExW(&wc)) {
    log_error("gui", "RegisterClassEx failed ({})", GetLastError());
    return false;
  }

  RECT rc{0, 0, MulDiv(kLogicalW, static_cast<int>(dpi_), 96), MulDiv(kLogicalH, static_cast<int>(dpi_), 96)};
  AdjustWindowRectExForDpi(&rc, kWindowStyle, FALSE, 0, dpi_);
  RECT work{};
  SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
  const int w = rc.right - rc.left;
  const int h = rc.bottom - rc.top;
  hwnd_ = CreateWindowExW(0, cls.c_str(), L"Max", kWindowStyle, work.right - w - 16, work.bottom - h - 16, w, h, nullptr, nullptr,
                          opts_.hinst, this);
  if (!hwnd_) {
    log_error("gui", "CreateWindowEx failed ({})", GetLastError());
    return false;
  }

  RECT client{};
  GetClientRect(hwnd_, &client);
  if (!renderer_.create(hwnd_, dpi_, client.right, client.bottom)) {
    log_error("gui", "Direct2D / DirectComposition could not be set up");
    message_box("Max could not draw its window on this PC (Direct2D and DirectComposition are needed).");
    return false;
  }
  if (!view_.create()) {
    log_error("gui", "DirectWrite could not be set up");
    message_box("Max could not set up its text drawing (DirectWrite).");
    return false;
  }
  view_.set_dark(dark_);
  apply_prefs();
  view_.set_state(state_);
  view_.set_running(false, false);
  view_.set_autostart(!opts_.startup_dir.empty() && startup_enabled(opts_.startup_dir));
  prompts_ = std::make_unique<GuiPrompts>(queue_, hwnd_, shutting_down_);
  add_tray();
  register_hotkey();
  if (opts_.cfg.is_object() && opts_.cfg.contains("phone") && opts_.cfg["phone"].is_object() &&
      opts_.cfg["phone"].value("enabled", false) && opts_.cfg["phone"].value("remote_control", false)) {
    const auto& ph = opts_.cfg["phone"];
    remote_hotkey_spec_ = ph.contains("remote_stop_hotkey") && ph["remote_stop_hotkey"].is_string() ? ph["remote_stop_hotkey"].get<std::string>()
                                                                                                    : "ctrl+alt+shift+x";
    if (const auto hk = parse_hotkey(remote_hotkey_spec_); hk && RegisterHotKey(hwnd_, kRemoteHotkeyId, hk->mods | MOD_NOREPEAT, hk->vk))
      remote_hotkey_on_ = true;
    else if (!remote_hotkey_spec_.empty())
      log_warn("gui", "could not register the phone control stop hotkey {}", remote_hotkey_spec_);
    SetTimer(hwnd_, kTimerRemote, 1000, nullptr);
  }
  log_info("gui", "window ready ({} dpi, {} theme)", dpi_, dark_ ? "dark" : "light");

  // [ui] orb_position = "bottom" | "top": where the conversation orb slides in.  Without the overlay Max still runs (tray only).
  std::string edge = "bottom";
  if (opts_.cfg.is_object() && opts_.cfg.contains("ui") && opts_.cfg["ui"].is_object() && opts_.cfg["ui"].contains("orb_position") &&
      opts_.cfg["ui"]["orb_position"].is_string())
    edge = opts_.cfg["ui"]["orb_position"].get<std::string>();
  overlay_.set_prefs(prefs_.reduced_motion, prefs_.high_contrast);
  if (!overlay_.create(opts_.hinst, parse_orb_edge(edge), dark_)) log_warn("gui", "the orb overlay is not available; Max runs in the tray only");

  // The window never opens by itself: Max starts at once and lives in the tray (click the icon to open the window).
  if (show_window_now) show_window();
  else refresh_visible();
  wake_log("listen", "listening started: Max launched");
  start_max();
  return true;
}

int MaxWindow::run() {
  MSG msg{};
  while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
    TranslateMessage(&msg);
    DispatchMessageW(&msg);
  }
  return static_cast<int>(msg.wParam);
}

LRESULT CALLBACK MaxWindow::thunk(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
  MaxWindow* self = nullptr;
  if (msg == WM_NCCREATE) {
    const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lp);
    self = static_cast<MaxWindow*>(cs->lpCreateParams);
    SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    if (self) self->hwnd_ = h;
  } else {
    self = reinterpret_cast<MaxWindow*>(GetWindowLongPtrW(h, GWLP_USERDATA));
  }
  if (!self) return DefWindowProcW(h, msg, wp, lp);
  return self->dispatch(msg, wp, lp);
}

LRESULT MaxWindow::dispatch(UINT msg, WPARAM wp, LPARAM lp) {
  try {
    return handle(msg, wp, lp);
  } catch (const std::exception& e) {
    log_error("gui", "unexpected error in the window: {}", e.what());
    message_box(std::string("Max hit an unexpected error: ") + e.what() + ". Details are in the log.");
  } catch (...) {
    log_error("gui", "unexpected error in the window (not a std exception)");
    message_box("Max hit an unexpected error. Details are in the log.");
  }
  return 0;
}

LRESULT MaxWindow::handle(UINT msg, WPARAM wp, LPARAM lp) {
  if (msg_show_ != 0 && msg == msg_show_) {  // a second launch: the window still opens only from the tray
    balloon("Max is already running", "Click the Max icon in the notification area to open the window.");
    return 0;
  }
  if (msg_taskbar_ != 0 && msg == msg_taskbar_) {  // Explorer restarted: the icon must be added again
    tray_added_ = false;
    add_tray();
    return 0;
  }
  auto mouse_x = [&] { return to_logical(static_cast<short>(LOWORD(lp))); };
  auto mouse_y = [&] { return to_logical(static_cast<short>(HIWORD(lp))); };
  switch (msg) {
    case kWmEvents:
      drain_events();
      return 0;
    case kWmQuitNow:
      finish_quit();
      return 0;
    case kWmTray:
      switch (LOWORD(lp)) {
        case WM_LBUTTONUP:
          show_window();
          break;
        case WM_RBUTTONUP:
        case WM_CONTEXTMENU:
          show_tray_menu();
          break;
        default:
          break;
      }
      return 0;
    case WM_COMMAND:
      switch (LOWORD(wp)) {
        case kCmdOpen:
          show_window();
          break;
        case kCmdToggle:
          toggle_run();
          break;
        case kCmdPause30:
          pause_listening(30);
          break;
        case kCmdPause60:
          pause_listening(60);
          break;
        case kCmdWakeLog:
          open_wake_log();
          break;
        case kCmdPair:
          pair_phone();
          break;
        case kCmdPin:
          set_control_pin();
          break;
        case kCmdEndRemote:
          if (runner_) runner_->phone_remote_stop_on_pc();
          poll_remote();
          break;
        // kCmdAllowRemote is not handled here: any process can post WM_COMMAND, and this one re-enables what the owner killed.
        case kCmdAutostart:
          toggle_autostart();
          break;
        case kCmdQuit:
          quit();
          break;
        default:
          break;
      }
      return 0;
    case WM_PAINT: {
      PAINTSTRUCT ps{};
      BeginPaint(hwnd_, &ps);
      EndPaint(hwnd_, &ps);
      paint_now();
      return 0;
    }
    case WM_ERASEBKGND:
      return 1;
    case WM_TIMER:
      if (wp == kTimerAnim) {
        paint_now();
        update_timer();
      } else if (wp == kTimerRemote) {
        poll_remote();
      } else if (wp == kTimerPause) {
        KillTimer(hwnd_, kTimerPause);
        resume_after_pause();
      }
      return 0;
    case WM_KEYDOWN:
      if (wp == VK_ESCAPE && view_.popover) {
        view_.set_popover(false);
        paint_now();
        update_timer();
      }
      return 0;
    case WM_SIZE:
      refresh_visible();
      if (static_cast<UINT>(wp) != SIZE_MINIMIZED) renderer_.resize(static_cast<int>(LOWORD(lp)), static_cast<int>(HIWORD(lp)), dpi_);
      return 0;
    case WM_SHOWWINDOW:
      refresh_visible();
      return 0;
    case WM_CLOSE:  // the X hides Max to the tray; Quit ends it
      hide_window();
      return 0;
    case WM_DPICHANGED: {
      dpi_ = static_cast<UINT>(HIWORD(wp));
      const auto* s = reinterpret_cast<const RECT*>(lp);
      SetWindowPos(hwnd_, nullptr, s->left, s->top, s->right - s->left, s->bottom - s->top, SWP_NOZORDER | SWP_NOACTIVATE);
      return 0;
    }
    case WM_MOUSEMOVE: {
      if (!mouse_tracking_) {
        TRACKMOUSEEVENT tme{};
        tme.cbSize = sizeof tme;
        tme.dwFlags = TME_LEAVE;
        tme.hwndTrack = hwnd_;
        TrackMouseEvent(&tme);
        mouse_tracking_ = true;
      }
      const Hit h = view_.hit_test(mouse_x(), mouse_y());
      if (h != view_.hover) {
        view_.set_hover(h);
        paint_now();
      }
      return 0;
    }
    case WM_MOUSELEAVE:
      mouse_tracking_ = false;
      if (view_.hover != Hit::None) {
        view_.set_hover(Hit::None);
        paint_now();
      }
      return 0;
    case WM_LBUTTONDOWN:
      view_.set_pressed(view_.hit_test(mouse_x(), mouse_y()));
      SetCapture(hwnd_);
      paint_now();
      return 0;
    case WM_LBUTTONUP: {
      const Hit released = view_.hit_test(mouse_x(), mouse_y());
      const Hit pressed = view_.pressed;
      view_.set_pressed(Hit::None);
      if (GetCapture() == hwnd_) ReleaseCapture();
      if (released == pressed) action(released);
      paint_now();
      return 0;
    }
    case WM_MOUSEWHEEL: {
      const int delta = GET_WHEEL_DELTA_WPARAM(wp);
      view_.scroll_by(-static_cast<float>(delta) / 120.0f * 48.0f);
      paint_now();
      return 0;
    }
    case WM_SETTINGCHANGE:
      if (lp != 0 && std::wcscmp(reinterpret_cast<const wchar_t*>(lp), L"ImmersiveColorSet") == 0) apply_theme();
      else if (wp == SPI_SETHIGHCONTRAST || wp == SPI_SETCLIENTAREAANIMATION) apply_prefs();
      return 0;
    case WM_THEMECHANGED:
    case WM_SYSCOLORCHANGE:
      apply_prefs();
      return 0;
    case WM_POWERBROADCAST:
      // The PC went to sleep / woke up: the capture device may be gone or silent afterwards.  The microphone is reopened at once (its own
      // watchdog would notice after a few seconds).  Must answer TRUE.
      if (wp == PBT_APMSUSPEND) {
        log_info("gui", "the PC is going to sleep");
        wake_log("power", "the PC is going to sleep");
      } else if (wp == PBT_APMRESUMEAUTOMATIC || wp == PBT_APMRESUMESUSPEND) {
        log_info("gui", "the PC woke from sleep; reopening the microphone");
        wake_log("power", "the PC woke from sleep; reopening the microphone");
        if (running_ && runner_) runner_->reopen_microphone("the PC woke from sleep");
      }
      return TRUE;
    case WM_HOTKEY:
      if (wp == kRemoteHotkeyId) {
        log_info("gui", "phone control stop hotkey pressed");
        if (runner_) runner_->phone_remote_stop_on_pc();
        poll_remote();
      } else if (wp == kHotkeyId) {
        log_info("gui", "push-to-talk hotkey pressed");
        if (running_ && runner_) runner_->request_listen();
      }
      return 0;
    case WM_DESTROY:
      if (hotkey_on_) UnregisterHotKey(hwnd_, kHotkeyId);
      if (remote_hotkey_on_) UnregisterHotKey(hwnd_, kRemoteHotkeyId);
      banner_.hide();
      remove_tray();
      PostQuitMessage(0);
      return 0;
    default:
      break;
  }
  return DefWindowProcW(hwnd_, msg, wp, lp);
}

// ---------------------------------------------------------------- events from the worker (UI thread)

void MaxWindow::drain_events() {
  if (modal_depth_ > 0) return;  // a dialog is open: the rest is handled when it closes (its loop posts again)
  for (;;) {
    std::deque<UiEvent> batch = queue_.take_all();
    if (batch.empty()) break;
    for (UiEvent& e : batch) handle_event(e);
  }
}

void MaxWindow::handle_event(UiEvent& e) {
  switch (e.kind) {
    case EventKind::State:
      on_state(e.text, e.detail);
      break;
    case EventKind::Line:
      add_line(LineKind::System, e.text);
      if (is_important(e.text)) notify(e.text);
      break;
    case EventKind::Prompt:
      if (e.prompt) show_prompt(e.prompt);
      break;
    case EventKind::Finished:
      on_finished(e.code);
      break;
    case EventKind::Fatal:
      // The worker died: the details are logged, and the window shows an error state (not only a message box).
      log_error("gui", "worker stopped with an error: {}", e.text);
      on_state("error", e.text);
      notify(e.text);
      break;
  }
}

void MaxWindow::show_prompt(const std::shared_ptr<PromptRequest>& req) {
  PromptAnswer answer;
  if (quitting_) {
    answer.cancelled = true;
    req->answer.set_value(std::move(answer));
    return;
  }
  std::string text;
  log_info("gui", "passphrase or answer requested");  // the dialog shows itself in front; the main window stays as it is
  ++modal_depth_;
  EnableWindow(hwnd_, FALSE);
  const bool ok = run_prompt_dialog(opts_.hinst, dpi_, dark_, req->prompt, req->secret, text);
  EnableWindow(hwnd_, TRUE);
  --modal_depth_;
  if (ok) {
    answer.text = std::move(text);
  } else {
    answer.cancelled = true;
    if (is_passphrase_prompt(req->prompt)) {
      wake_log("listen", "listening stopped: the passphrase prompt was cancelled");
      stop_max();  // the runner ends the run as cancelled
    }
  }
  wipe_string(text);  // whatever is left of the buffer (the value itself now belongs to the worker)
  req->answer.set_value(std::move(answer));
  if (quitting_) PostMessageW(hwnd_, kWmQuitNow, 0, 0);
}

void MaxWindow::on_state(const std::string& state, const std::string& detail) {
  state_ = state;
  log_info("gui", "state {}", state);
  view_.set_state(state);
  view_.set_running(running_, stopping_);
  if (state == "confirming" && !detail.empty()) view_.set_banner_prompt(detail);
  for (const Line& l : conversation_lines(state, detail)) add_line(l.kind, l.text);
  update_tray();
  overlay_.on_state(state, detail);  // the orb (and the subtitle while Max speaks); it slides away when the conversation ends
  paint_now();
  update_timer();
}

void MaxWindow::on_finished(int code) {
  log_info("gui", "Max run ended (code {})", code);
  wake_log("listen", "Max's run ended (code {}){}", code, quitting_ ? "" : "; Max is not listening until Start listening");
  if (worker_.joinable()) worker_.join();
  runner_.reset();
  running_ = false;
  stopping_ = false;
  overlay_.dismiss();
  if (!quitting_) refresh_view();
}

void MaxWindow::add_line(LineKind kind, const std::string& text) {
  if (has_last_line_ && last_kind_ == kind && last_text_ == text) return;
  has_last_line_ = true;
  last_kind_ = kind;
  last_text_ = text;
  view_.add_line(kind, text);
}

void MaxWindow::post_to_ui(UiEvent e) { post_event(queue_, hwnd_, std::move(e)); }

void MaxWindow::worker_main() {
  int code = -1;
  try {
    if (opts_.cli.demo) {
      code = run_demo([this](const std::string& s, const std::string& d) {
        UiEvent e;
        e.kind = EventKind::State;
        e.text = s;
        e.detail = d;
        post_to_ui(std::move(e));
      }, *prompts_, demo_stop_);
    } else {
      code = runner_->run();
    }
  } catch (const std::exception& e) {
    log_error("gui", "unexpected error in Max: {}", e.what());
    UiEvent f;
    f.kind = EventKind::Fatal;
    f.text = std::string("Max stopped unexpectedly: ") + e.what() + ". The details are in the log.";
    post_to_ui(std::move(f));
  } catch (...) {
    log_error("gui", "unexpected error in Max (not a std exception)");
    UiEvent f;
    f.kind = EventKind::Fatal;
    f.text = "Max stopped unexpectedly. The details are in the log.";
    post_to_ui(std::move(f));
  }
  UiEvent fin;
  fin.kind = EventKind::Finished;
  fin.code = code;
  post_to_ui(std::move(fin));
}

// ---------------------------------------------------------------- actions (UI thread)

void MaxWindow::action(Hit h) {
  switch (h) {
    case Hit::Start:
      toggle_run();
      break;
    case Hit::Settings:
      view_.set_popover(!view_.popover);
      update_timer();
      break;
    case Hit::Quit:
      quit();
      break;
    case Hit::Toggle:
      toggle_autostart();
      break;
    case Hit::WakeLog:
      open_wake_log();
      break;
    case Hit::OpenSettings:
      open_settings_file();
      break;
    case Hit::PairPhone:
      pair_phone();
      break;
    case Hit::ForgetPhones:
      forget_phones();
      break;
    case Hit::Popover:
      break;
    case Hit::Card:
    case Hit::None:
      if (view_.popover) view_.set_popover(false);
      update_timer();
      break;
  }
}

void MaxWindow::toggle_run() {
  if (running_) {
    wake_log("listen", "listening stopped: Stop listening pressed (tray menu or window)");
    stop_max();
  } else {
    wake_log("listen", "listening started: Start listening pressed (tray menu or window)");
    start_max();
  }
}

// [app] hotkey = "ctrl+alt+m": a global push-to-talk key.  Pressing it makes Max listen at once, with no wake word.  "" turns it off.
void MaxWindow::register_hotkey() {
  std::string spec = "ctrl+alt+m";
  if (opts_.cfg.is_object() && opts_.cfg.contains("app") && opts_.cfg["app"].is_object() && opts_.cfg["app"].contains("hotkey") &&
      opts_.cfg["app"]["hotkey"].is_string())
    spec = opts_.cfg["app"]["hotkey"].get<std::string>();
  if (spec.empty()) return;
  const auto hk = parse_hotkey(spec);
  if (!hk) {
    log_warn("gui", "[app] hotkey \"{}\" is not understood (use e.g. \"ctrl+alt+m\"); no push-to-talk key", spec);
    return;
  }
  if (RegisterHotKey(hwnd_, kHotkeyId, hk->mods | MOD_NOREPEAT, hk->vk)) {
    hotkey_on_ = true;
    log_info("gui", "push-to-talk hotkey {} registered", spec);
  } else {
    log_warn("gui", "could not register the push-to-talk hotkey {} (another program uses it? error {})", spec, GetLastError());
  }
}

// Tray pause: Stop listening now and Start listening again when the timer fires.  Not saved: a restart clears it.  A reminder
// that came due during the pause is handled at the next start by the grace rule in the reminders engine.
void MaxWindow::pause_listening(UINT minutes) {
  if (!running_ || quitting_) return;
  wake_log("listen", "listening paused for {} minutes (tray menu)", minutes);
  pause_until_ = static_cast<std::int64_t>(std::time(nullptr)) + static_cast<std::int64_t>(minutes) * 60;
  stop_max();
  SetTimer(hwnd_, kTimerPause, minutes * 60u * 1000u, nullptr);
}

void MaxWindow::cancel_pause() {
  pause_until_ = 0;
  if (hwnd_) KillTimer(hwnd_, kTimerPause);
}

void MaxWindow::resume_after_pause() {
  if (quitting_ || pause_until_ == 0) return;
  if (running_) {  // the worker is still stopping (start_max refuses while it runs): look again shortly
    SetTimer(hwnd_, kTimerPause, 1000, nullptr);
    return;
  }
  pause_until_ = 0;
  wake_log("listen", "listening started: the pause ended");
  start_max();
}

void MaxWindow::start_max() {
  cancel_pause();
  if (running_ || quitting_) return;
  if (worker_.joinable()) worker_.join();
  demo_stop_ = false;
  try {
    if (!opts_.cli.demo) {
      app::RunOptions ro;
      ro.prompts = prompts_.get();
      ro.print_status = false;
      ro.data_dir = opts_.cli.data_dir;
      ro.on_state = [this](const std::string& s, const std::string& d) {
        UiEvent e;
        e.kind = EventKind::State;
        e.text = s;
        e.detail = d;
        post_to_ui(std::move(e));
      };
      runner_ = std::make_unique<app::AppRunner>(opts_.cfg, std::move(ro));
    }
    running_ = true;
    stopping_ = false;
    worker_ = std::thread([this] { worker_main(); });
  } catch (const std::exception& e) {
    log_error("gui", "could not start Max: {}", e.what());
    running_ = false;
    runner_.reset();
    message_box(std::string("Max could not be started: ") + e.what());
  }
  refresh_view();
}

void MaxWindow::stop_max() {
  if (!running_ || stopping_) return;
  stopping_ = true;
  log_info("gui", "stop requested");
  if (opts_.cli.demo) demo_stop_ = true;
  else if (runner_) runner_->request_stop();
  refresh_view();
}

void MaxWindow::quit() {
  if (quitting_) return;
  quitting_ = true;
  shutting_down_ = true;
  log_info("gui", "quit requested");
  wake_log("listen", "listening stopped: Quit");
  cancel_pause();
  cancel_open_prompt_dialog();
  cancel_open_pair_dialog();
  for (UiEvent& e : queue_.take_all()) {
    if (e.kind == EventKind::Prompt && e.prompt) e.prompt->answer.set_value(PromptAnswer{true, {}});
  }
  if (running_) stop_max();
  PostMessageW(hwnd_, kWmQuitNow, 0, 0);
}

void MaxWindow::finish_quit() {
  if (modal_depth_ > 0) return;  // a prompt is still closing; show_prompt posts this again
  if (worker_.joinable()) {
    const DWORD waited = WaitForSingleObject(static_cast<HANDLE>(worker_.native_handle()), kQuitWaitMs);
    if (waited == WAIT_OBJECT_0) {
      worker_.join();
    } else {
      log_warn("gui", "Max did not stop within {} s; leaving anyway", kQuitWaitMs / 1000);
      worker_.detach();
      if (runner_) runner_.release();  // the detached thread may still use it: the process is ending
    }
  }
  runner_.reset();
  running_ = false;
  log_info("gui", "Max quit");
  remove_tray();
  audio::MediaDucker::restore_all_registered();  // a detached worker may have left the owner's media lowered or paused
  DestroyWindow(hwnd_);
}

void MaxWindow::toggle_autostart() {
  if (opts_.startup_dir.empty()) {
    message_box("Start with Windows is not available: there is no Startup folder for this account.");
    return;
  }
  try {
    if (startup_enabled(opts_.startup_dir)) startup_disable(opts_.startup_dir);
    else startup_enable(opts_.startup_dir, opts_.exe);
  } catch (const std::exception& e) {
    log_error("gui", "Start with Windows: {}", e.what());
    message_box(std::string("Start with Windows could not be changed: ") + e.what());
  }
  view_.set_autostart(startup_enabled(opts_.startup_dir));
  update_tray();
  paint_now();
}

void MaxWindow::open_settings_file() {
  fs::path p = opts_.config_path;
  if (p.empty()) p = opts_.exe.parent_path() / L"config.toml";
  std::error_code ec;
  if (!fs::is_regular_file(p, ec)) {
    message_box("No settings file was found at " + narrow(p.wstring()) + ".");
    return;
  }
  ShellExecuteW(hwnd_, L"open", p.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

// The wake log (data\wake.log) in Notepad: what the wake path did, to see why Max did not wake.
void MaxWindow::open_wake_log() {
  fs::path p = wake_log_path();
  if (p.empty()) {
    try {
      p = (opts_.cli.data_dir ? *opts_.cli.data_dir : data_dir(opts_.cfg)) / L"wake.log";
    } catch (const std::exception&) {
    }
  }
  std::error_code ec;
  if (p.empty() || !fs::is_regular_file(p, ec)) {
    message_box(wake_log_enabled_in(opts_.cfg) ? "There is no wake log yet; it is written while Max listens."
                                               : "The wake log is off ([wake] log = false in config.toml).");
    return;
  }
  const std::wstring arg = L"\"" + p.wstring() + L"\"";
  const auto r = reinterpret_cast<INT_PTR>(ShellExecuteW(hwnd_, L"open", L"notepad.exe", arg.c_str(), nullptr, SW_SHOWNORMAL));
  if (r <= 32) {
    log_warn("gui", "could not open the wake log in Notepad (error {})", r);
    ShellExecuteW(hwnd_, L"open", p.c_str(), nullptr, nullptr, SW_SHOWNORMAL);  // whatever opens .log files
  }
}

// Banner and tray text follow the phone control session; the kill is a PC-side stop (refuses new starts until "Allow phone control again").
void MaxWindow::poll_remote() {
  ask::RemoteStatus st;
  if (runner_ && running_) st = runner_->phone_remote_status();
  const bool changed = st.active != remote_active_ || st.holder != remote_holder_ || st.stopped_on_pc != remote_stopped_;
  remote_active_ = st.active;
  remote_stopped_ = st.stopped_on_pc;
  remote_holder_ = st.holder;
  if (!changed) return;
  if (remote_active_) {
    const std::string stop = remote_hotkey_spec_.empty() ? "End phone control in the Max tray menu" : "press " + remote_hotkey_spec_ + " to stop";
    banner_.show(opts_.hinst, "Phone control: " + remote_holder_ + " - " + stop);
  } else {
    banner_.hide();
  }
  update_tray();
}

// "Phone control PIN...": two masked prompts; the PIN is only ever set here, on the PC.
void MaxWindow::set_control_pin() {
  if (!runner_ || !running_) {
    message_box("Start Max first (Start listening), with enabled = true under [phone] in config.toml.");
    return;
  }
  std::string a, b;
  ++modal_depth_;
  EnableWindow(hwnd_, FALSE);
  bool ok = run_prompt_dialog(opts_.hinst, dpi_, dark_, "New phone control PIN (6-12 digits)", true, a);
  if (ok) ok = run_prompt_dialog(opts_.hinst, dpi_, dark_, "Type the PIN again", true, b);
  EnableWindow(hwnd_, TRUE);
  --modal_depth_;
  std::string msg;
  if (ok) msg = (a == b && runner_->phone_set_control_pin(a)) ? "Phone control PIN set." : "The PINs did not match, or are not 6-12 digits. Nothing changed.";
  SecureZeroMemory(a.data(), a.size());
  SecureZeroMemory(b.data(), b.size());
  if (!msg.empty()) message_box(msg);
}

// "Pair a phone": the running Max makes the code (and knows the addresses); without it there is nothing to pair with.
void MaxWindow::pair_phone() {
  if (quitting_ || modal_depth_ > 0) return;
  PairFetch fetch = [this] {
    if (runner_ && running_) return runner_->phone_pair();
    app::PhonePairInfo i;
    i.message = "Start Max first (Start listening), with enabled = true under [phone] in config.toml.";
    return i;
  };
  log_info("gui", "pair a phone opened");
  ++modal_depth_;
  EnableWindow(hwnd_, FALSE);
  run_pair_dialog(opts_.hinst, dpi_, dark_, fetch);
  EnableWindow(hwnd_, TRUE);
  --modal_depth_;
  if (quitting_) PostMessageW(hwnd_, kWmQuitNow, 0, 0);
  else if (visible_) SetForegroundWindow(hwnd_);
  PostMessageW(hwnd_, kWmEvents, 0, 0);  // whatever Max reported while the sheet was open
}

void MaxWindow::forget_phones() {
  if (quitting_ || modal_depth_ > 0) return;
  ++modal_depth_;
  const int ask = MessageBoxW(hwnd_, L"Forget every paired phone? Each one needs a new code to connect again.", L"Max", MB_YESNO | MB_ICONQUESTION);
  --modal_depth_;
  if (ask != IDYES) return;
  int n = -1;
  if (runner_ && running_) n = runner_->phone_forget();
  if (n < 0) {
    try {
      n = static_cast<int>(app::forget_paired_phones(opts_.cli.data_dir ? *opts_.cli.data_dir : data_dir(opts_.cfg)));
    } catch (const std::exception& e) {
      log_warn("gui", "forget paired phones: {}", e.what());
      message_box("The paired phones could not be forgotten.");
      return;
    }
  }
  log_info("gui", "paired phones forgotten ({})", n);
  ++modal_depth_;
  MessageBoxW(hwnd_, widen(n == 0 ? "No phone was paired." : "Forgot " + std::to_string(n) + (n == 1 ? " paired phone." : " paired phones.")).c_str(), L"Max",
              MB_OK | MB_ICONINFORMATION);
  --modal_depth_;
  PostMessageW(hwnd_, kWmEvents, 0, 0);
}

void MaxWindow::show_window() {
  ShowWindow(hwnd_, IsIconic(hwnd_) ? SW_RESTORE : SW_SHOW);
  SetForegroundWindow(hwnd_);
  refresh_visible();
  paint_now();
}

void MaxWindow::hide_window() {
  ShowWindow(hwnd_, SW_HIDE);
  refresh_visible();
}

void MaxWindow::refresh_visible() {
  visible_ = IsWindowVisible(hwnd_) != FALSE && !IsIconic(hwnd_);
  update_timer();
}

void MaxWindow::refresh_view() {
  view_.set_running(running_, stopping_);
  update_tray();
  paint_now();
  update_timer();
}

void MaxWindow::notify(const std::string& text) {
  // A problem to read: a message box over the window when it is open; otherwise a notification from the tray icon, so no
  // window pops up by itself.  Without a tray icon there is nowhere else to say it.
  if (visible_ || !tray_added_) message_box(text);
  else balloon("Max", text);
}

void MaxWindow::message_box(const std::string& text) {
  ++modal_depth_;
  MessageBoxW(hwnd_, widen(text).c_str(), L"Max", MB_OK | MB_ICONWARNING);
  --modal_depth_;
}

// ---------------------------------------------------------------- drawing and theme

void MaxWindow::paint_now() {
  if (!visible_ || !renderer_.ready()) return;
  const auto now = Clock::now();
  const double t = std::chrono::duration<double>(now - t0_).count();
  const double dt = std::min(0.1, std::chrono::duration<double>(now - last_frame_).count());
  last_frame_ = now;
  renderer_.paint(view_, t, dt);
}

void MaxWindow::update_timer() {
  if (!hwnd_) return;
  const int ms = visible_ && renderer_.ready() ? renderer_.next_frame_ms(view_) : 0;
  if (ms == timer_ms_) return;
  timer_ms_ = ms;
  if (ms > 0) SetTimer(hwnd_, kTimerAnim, static_cast<UINT>(ms), nullptr);
  else KillTimer(hwnd_, kTimerAnim);
}

void MaxWindow::apply_theme() {
  dark_ = read_system_dark();
  view_.set_dark(dark_);
  overlay_.set_dark(dark_);
  apply_prefs();
}

// Re-reads what Windows says (animation, high contrast, transparency) and applies backdrop, caption and render preferences together.
void MaxWindow::apply_prefs() {
  if (!hwnd_) return;
  prefs_ = read_prefs();
  std::string want = "acrylic";
  if (opts_.cfg.is_object() && opts_.cfg.contains("ui") && opts_.cfg["ui"].is_object() && opts_.cfg["ui"].contains("backdrop") &&
      opts_.cfg["ui"]["backdrop"].is_string())
    want = opts_.cfg["ui"]["backdrop"].get<std::string>();
  for (char& c : want) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  const Backdrop b = apply_backdrop(hwnd_, dark_, prefs_, want);
  prefs_.glass = b != Backdrop::None;
  prefs_.acrylic = b == Backdrop::Acrylic;
  view_.set_prefs(prefs_);
  overlay_.set_prefs(prefs_.reduced_motion, prefs_.high_contrast);
  renderer_.set_opaque_background(!prefs_.glass);
  log_info("gui", "backdrop {}, reduced motion {}, high contrast {}", b == Backdrop::Acrylic ? "Acrylic" : b == Backdrop::Mica ? "Mica" : "solid",
           prefs_.reduced_motion ? "on" : "off", prefs_.high_contrast ? "on" : "off");
  paint_now();
  update_timer();
}

// ---------------------------------------------------------------- tray

NOTIFYICONDATAW MaxWindow::tray_data() {
  NOTIFYICONDATAW nid{};
  nid.cbSize = sizeof nid;
  nid.hWnd = hwnd_;
  nid.uID = kTrayId;
  nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
  nid.uCallbackMessage = kWmTray;
  nid.hIcon = tray_icon(tray_icon_for(state_));
  copy_truncated(nid.szTip, widen(remote_active_ ? "Max - phone is controlling this PC" : tray_tooltip(state_)));
  return nid;
}

void MaxWindow::add_tray() {
  NOTIFYICONDATAW nid = tray_data();
  tray_added_ = Shell_NotifyIconW(NIM_ADD, &nid) != FALSE;
  if (!tray_added_) {
    log_warn("gui", "the notification-area icon could not be added");
    return;
  }
  NOTIFYICONIDENTIFIER id{};
  id.cbSize = sizeof id;
  id.hWnd = hwnd_;
  id.uID = kTrayId;
  RECT r{};
  if (Shell_NotifyIconGetRect(&id, &r) == S_OK)
    log_info("gui", "tray icon added at {},{} {}x{}", r.left, r.top, r.right - r.left, r.bottom - r.top);
  else
    log_info("gui", "tray icon added");
}

void MaxWindow::update_tray() {
  if (!tray_added_) {
    add_tray();
    return;
  }
  NOTIFYICONDATAW nid = tray_data();
  Shell_NotifyIconW(NIM_MODIFY, &nid);
}

void MaxWindow::remove_tray() {
  if (!tray_added_) return;
  NOTIFYICONDATAW nid = tray_data();
  Shell_NotifyIconW(NIM_DELETE, &nid);
  tray_added_ = false;
}

void MaxWindow::balloon(const std::string& title, const std::string& text) {
  if (!tray_added_) return;
  NOTIFYICONDATAW nid = tray_data();
  nid.uFlags |= NIF_INFO;
  nid.dwInfoFlags = NIIF_INFO;
  copy_truncated(nid.szInfoTitle, widen(title));
  copy_truncated(nid.szInfo, widen(text));
  Shell_NotifyIconW(NIM_MODIFY, &nid);
}

HICON MaxWindow::tray_icon(TrayIcon which) {
  const int idx = static_cast<int>(which);
  if (idx < 0 || idx >= 6) return nullptr;
  if (!tray_icons_[idx]) {
    static const int ids[6] = {IDI_TRAY_IDLE, IDI_TRAY_LISTENING, IDI_TRAY_BUSY, IDI_TRAY_CONFIRM, IDI_TRAY_OFF, IDI_TRAY_ERROR};
    tray_icons_[idx] = static_cast<HICON>(LoadImageW(opts_.hinst, MAKEINTRESOURCEW(ids[idx]), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON),
                                                     GetSystemMetrics(SM_CYSMICON), LR_SHARED));
  }
  return tray_icons_[idx];
}

void MaxWindow::show_tray_menu() {
  HMENU menu = CreatePopupMenu();
  if (!menu) return;
  AppendMenuW(menu, MF_STRING, kCmdOpen, L"Open Max");
  std::wstring toggle_text = L"Start listening";
  if (running_) toggle_text = L"Stop listening";
  else if (pause_until_ != 0) toggle_text = widen(pause_label(pause_until_, static_cast<std::int64_t>(std::time(nullptr))));
  AppendMenuW(menu, MF_STRING, kCmdToggle, toggle_text.c_str());
  if (running_) {
    AppendMenuW(menu, MF_STRING, kCmdPause30, L"Pause for 30 minutes");
    AppendMenuW(menu, MF_STRING, kCmdPause60, L"Pause for 1 hour");
  }
  AppendMenuW(menu, MF_STRING | (view_.autostart ? MF_CHECKED : 0u), kCmdAutostart, L"Start with Windows");
  AppendMenuW(menu, MF_STRING, kCmdWakeLog, L"Wake log");
  AppendMenuW(menu, MF_STRING, kCmdPair, L"Pair a phone");
  AppendMenuW(menu, MF_STRING, kCmdPin, L"Phone control PIN...");
  if (remote_active_) AppendMenuW(menu, MF_STRING, kCmdEndRemote, L"End phone control");
  else if (remote_stopped_) AppendMenuW(menu, MF_STRING, kCmdAllowRemote, L"Allow phone control again");
  AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(menu, MF_STRING, kCmdQuit, L"Quit");
  POINT pt{};
  GetCursorPos(&pt);
  SetForegroundWindow(hwnd_);  // the classic tray-menu fix: otherwise the menu does not go away
  const UINT cmd = TrackPopupMenu(menu, TPM_RIGHTBUTTON | TPM_RETURNCMD | TPM_NONOTIFY, pt.x, pt.y, 0, hwnd_, nullptr);
  DestroyMenu(menu);
  if (cmd == kCmdAllowRemote) {  // dispatched directly: only a pick from this menu may re-enable phone control
    if (runner_) runner_->phone_remote_allow_again();
    poll_remote();
  } else if (cmd != 0) {
    PostMessageW(hwnd_, WM_COMMAND, cmd, 0);
  }
  PostMessageW(hwnd_, WM_NULL, 0, 0);
}

}  // namespace max::gui
