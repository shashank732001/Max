// The MaxApp window: Win32 window, DWM backdrop, tray icon, the worker thread that runs AppRunner (or the demo) and the
// bridge that answers its prompts.  Everything here runs on the UI thread except the worker, which only pushes events
// into the queue and posts a message.
#pragma once
#include <windows.h>
#include <shellapi.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>

#include "app/runner.hpp"
#include "core/config.hpp"
#include "gui/gui_logic.hpp"
#include "gui/orb_overlay.hpp"
#include "gui/remote_banner.hpp"
#include "gui/renderer.hpp"
#include "gui/view.hpp"

namespace max::gui {

class GuiPrompts;

class MaxWindow {
 public:
  struct Options {
    HINSTANCE hinst = nullptr;
    CliOptions cli;
    Json cfg;
    std::filesystem::path config_path;  // the config.toml in use (or where it should be)
    std::filesystem::path exe;          // MaxApp.exe
    std::filesystem::path startup_dir;  // empty: Start with Windows is unavailable
  };

  explicit MaxWindow(Options options);
  ~MaxWindow();
  MaxWindow(const MaxWindow&) = delete;
  MaxWindow& operator=(const MaxWindow&) = delete;

  /// Window, backdrop, drawing, orb overlay and tray icon, then Max is started.  The window stays hidden (it opens only from
  /// the tray icon) unless `show_window_now` (--demo without --minimized).  False when the window cannot be made (already logged).
  bool create(bool show_window_now);
  /// The message loop; returns when Quit has finished.
  int run();

 private:
  static LRESULT CALLBACK thunk(HWND h, UINT msg, WPARAM wp, LPARAM lp);
  LRESULT dispatch(UINT msg, WPARAM wp, LPARAM lp);
  LRESULT handle(UINT msg, WPARAM wp, LPARAM lp);

  // events from the worker
  void drain_events();
  void handle_event(UiEvent& e);
  void show_prompt(const std::shared_ptr<PromptRequest>& req);
  void on_state(const std::string& state, const std::string& detail);
  void on_finished(int code);
  void add_line(LineKind kind, const std::string& text);
  void post_to_ui(UiEvent e);
  void worker_main();

  // actions
  void action(Hit h);
  void toggle_run();
  void start_max();
  void stop_max();
  void pause_listening(UINT minutes);
  void cancel_pause();
  void resume_after_pause();
  void quit();
  void finish_quit();
  void toggle_autostart();
  void open_settings_file();
  void open_wake_log();
  void pair_phone();
  void forget_phones();
  void set_control_pin();
  void poll_remote();  // 1 s timer: banner, tray text
  void show_window();
  void hide_window();
  void refresh_visible();
  void refresh_view();
  void message_box(const std::string& text);
  void notify(const std::string& text);

  // window and drawing
  void paint_now();
  void update_timer();
  void apply_theme();
  void apply_prefs();
  bool system_dark() const;
  float to_logical(int px) const { return static_cast<float>(px) * 96.0f / static_cast<float>(dpi_); }

  // tray
  NOTIFYICONDATAW tray_data();
  void add_tray();
  void update_tray();
  void remove_tray();
  void balloon(const std::string& title, const std::string& text);
  HICON tray_icon(TrayIcon which);
  void show_tray_menu();

  Options opts_;
  HWND hwnd_ = nullptr;
  bool hotkey_on_ = false;
  bool remote_hotkey_on_ = false;
  bool remote_active_ = false, remote_stopped_ = false;
  std::string remote_holder_, remote_hotkey_spec_;
  RemoteBanner banner_;
  void register_hotkey();
  UINT dpi_ = 96;
  bool visible_ = false;
  bool dark_ = true;
  RenderPrefs prefs_;
  int timer_ms_ = 0;  // the running animation timer period; 0 none
  bool tray_added_ = false;
  bool mouse_tracking_ = false;
  bool running_ = false;
  bool stopping_ = false;
  std::int64_t pause_until_ = 0;  // Unix seconds the tray pause ends; 0 when not paused (not persisted)
  bool quitting_ = false;
  std::string state_ = "stopped";
  int modal_depth_ = 0;
  UINT msg_show_ = 0;
  UINT msg_taskbar_ = 0;
  HICON tray_icons_[6] = {};
  bool has_last_line_ = false;
  LineKind last_kind_ = LineKind::System;
  std::string last_text_;

  View view_;
  Renderer renderer_;
  OrbOverlay overlay_;  // the click-through orb shown during a conversation (the window itself opens only from the tray)
  UiQueue queue_;
  std::atomic<bool> shutting_down_{false};
  std::atomic<bool> demo_stop_{false};
  std::unique_ptr<GuiPrompts> prompts_;
  std::unique_ptr<app::AppRunner> runner_;
  std::thread worker_;
  std::chrono::steady_clock::time_point t0_;
  std::chrono::steady_clock::time_point last_frame_;
};

}  // namespace max::gui
