// maxdesktop: the ten in-process desktop tools (port of maxbot/desktop.py).  The model sees them as mcp__max__desktop_*.
//
//  * Pure logic (key parsing, window matching, volume clamping, argument validation, result texts) lives behind the
//    Backend / VolumeBackend / ClipboardBackend interfaces so it can be tested against Python-made fixtures with fakes.
//  * win32_*.cpp are the native implementations (Windows SDK only).
//  * Safety contract (same as Python): type_text / press_keys re-read the foreground window right before injecting input
//    and refuse when it is not the window the gate approved (DesktopDeps::approved); type_text re-checks every 40
//    characters.  Typed text, clipboard contents and screenshot data are never logged.  Tools never throw.
#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "brain/tools.hpp"

namespace max::desktop {

class UiBackend;  // ui_automation.hpp

inline constexpr int MAX_TYPE_CHARS = 4000;
inline constexpr int TYPE_CHUNK = 40;
inline constexpr int MAX_IMAGE_EDGE = 1568;
inline constexpr int KEYUP = 0x0002, EXTENDED = 0x0001, UNICODE_FLAG = 0x0004;

/// One visible top-level window.  `process` is the lower-cased exe name ("" when unknown).
struct Win {
  int64_t hwnd = 0;
  std::string title;
  std::string process;
  int64_t pid = 0;
  bool foreground = false;
  bool minimized = false;
  bool maximized = false;
};

/// The foreground window, same fields as max::gate::Fg (src/gate/types.hpp), so the app layer can convert 1:1.
struct Foreground {
  int64_t hwnd = 0;
  std::string process, title, cls;
  int64_t pid = 0;
};

/// (virtual key, scan code or UTF-16 unit, flags KEYUP|EXTENDED|UNICODE_FLAG) - the same triples as the Python.
struct KeyEvent {
  int vk = 0;
  int scan = 0;
  int flags = 0;
  bool operator==(const KeyEvent&) const = default;
};

/// Raised by backends for OS-level failures (the tool wrapper reports "failed (OSError)" like the Python).
struct OsError : std::runtime_error {
  using std::runtime_error::runtime_error;
};

class Backend {
 public:
  virtual ~Backend() = default;
  virtual std::vector<Win> windows() = 0;
  virtual std::optional<Foreground> foreground() = 0;
  virtual void restore(int64_t hwnd) = 0;
  virtual void raise_window(int64_t hwnd) = 0;
  virtual void send(const std::vector<KeyEvent>& events) = 0;  // throws OsError when Windows refuses
  virtual void close(int64_t hwnd) = 0;
  virtual void show(int64_t hwnd, int cmd) = 0;  // SW_MINIMIZE 6, SW_MAXIMIZE 3, SW_RESTORE 9
  /// Monotonic clock and sleep (a test backend advances a virtual clock so waits cost nothing).
  virtual int64_t now_ms() = 0;
  virtual void sleep_ms(int ms) = 0;
};

class VolumeBackend {
 public:
  virtual ~VolumeBackend() = default;
  virtual std::pair<int, bool> get() = 0;  // percent 0-100, muted
  virtual void set_level(int percent) = 0;
  virtual void set_mute(bool mute) = 0;
};

class ClipboardBackend {
 public:
  virtual ~ClipboardBackend() = default;
  virtual std::string get() = 0;  // UTF-8, "" when there is no text
  virtual void set(const std::string& utf8) = 0;
};

/// Top-down 32-bit BGRX pixels.
struct Bitmap {
  int width = 0, height = 0;
  int left = 0, top = 0;  // where the top-left pixel sits on the virtual desktop (physical pixels; negative left of the primary monitor)
  std::vector<uint8_t> bgra;
};
struct GrabResult {
  std::optional<Bitmap> image;
  std::string error;
};
using Grabber = std::function<GrabResult(const std::string& mode)>;  // mode: "screen" (whole virtual desktop) | "primary" (primary monitor, the phone remote) | "foreground"
/// Resize to (w, h) and encode as JPEG quality 85.
using JpegEncoder = std::function<std::vector<uint8_t>(const Bitmap&, int w, int h)>;
/// Launch a program / URL / ms-settings: link.  Returns an error text or nullopt.
using Opener = std::function<std::optional<std::string>(const std::string& target, const std::optional<std::string>& args)>;

struct DesktopDeps {
  /// Live foreground window; empty = the backend's own (GetForegroundWindow).
  std::function<std::optional<Foreground>()> foreground;
  /// The hwnd the gate saw when it allowed this exact call (tool name is "mcp__max__desktop_<x>").  Empty = nothing to
  /// compare against (the tools then type/press into whatever is in front, like Python without `approved`).
  std::function<std::optional<intptr_t>(const std::string& tool_name, const nlohmann::json& input)> approved;
  // Test seams; null = the real Windows implementation.
  std::shared_ptr<Backend> backend;
  std::shared_ptr<VolumeBackend> volume;
  std::shared_ptr<ClipboardBackend> clipboard;
  std::shared_ptr<UiBackend> ui;  // UI Automation (desktop_ui_*); null = the Windows implementation
  Opener opener;
  Grabber grabber;
  JpegEncoder encoder;
};

/// Registers desktop_list_windows, desktop_focus_window, desktop_open_app, desktop_press_keys, desktop_type_text,
/// desktop_set_volume, desktop_screenshot, desktop_close_window, desktop_window_state, desktop_clipboard, and the
/// UI Automation tools desktop_ui_tree, desktop_ui_find, desktop_ui_click, desktop_ui_set_text, desktop_ui_read, desktop_ui_select.
void register_desktop_tools(max::brain::SimpleToolRegistry& registry, DesktopDeps deps = {});

/// The current foreground window (hwnd, process, title, class, pid) or nullopt.
std::optional<Foreground> foreground_info();

// ------------------------------------------------------------------ pure logic (exposed for tests)

struct Outcome {
  bool ok = false;
  std::string text;
  std::vector<max::brain::ToolImage> images;
};

/// 0-100 integer; throws std::invalid_argument for anything that is not a finite number.
int clamp_volume(const nlohmann::json& level);
/// By handle id (JSON number or string, base-0 integer syntax) or case-insensitive title / process substring.
std::pair<std::optional<Win>, std::string> match_window(const std::vector<Win>& wins, const std::optional<std::string>& query,
                                                        const nlohmann::json& handle = nullptr);
int resolve_key(const std::string& token);  // throws std::invalid_argument
std::vector<std::vector<int>> parse_key_sequence(const nlohmann::json& spec);  // throws std::invalid_argument
std::vector<KeyEvent> combo_events(const std::vector<int>& vks);
std::vector<std::vector<KeyEvent>> text_chunks(const std::string& utf8, int size = TYPE_CHUNK);
std::pair<int, int> scaled_size(int w, int h, int edge = MAX_IMAGE_EDGE);

Outcome do_list(Backend& be);
Outcome do_focus(Backend& be, const nlohmann::json& handle, const nlohmann::json& title);
Outcome do_close(Backend& be, const nlohmann::json& handle, const nlohmann::json& title);
Outcome do_window_state(Backend& be, const nlohmann::json& handle, const nlohmann::json& title, const nlohmann::json& state);
Outcome do_clipboard(ClipboardBackend& clip, const nlohmann::json& text);
Outcome do_keys(Backend& be, const nlohmann::json& keys, std::optional<int64_t> expected);
Outcome do_type(Backend& be, const nlohmann::json& text, std::optional<int64_t> expected);
Outcome do_open(const Opener& opener, const nlohmann::json& target, const nlohmann::json& args, Backend* be);
Outcome do_volume(VolumeBackend& vol, const nlohmann::json& level, const nlohmann::json& mute);
Outcome do_screenshot(const Grabber& grab, const JpegEncoder& encode, const nlohmann::json& target);

// Python-compatible string helpers (code-point lengths, str.lower()/strip()).
size_t cp_length(const std::string& utf8);
std::string cp_prefix(const std::string& utf8, size_t n);

// ------------------------------------------------------------------ native pieces (win32_*.cpp)
std::shared_ptr<Backend> make_win32_backend();
std::shared_ptr<VolumeBackend> make_win32_volume();
std::shared_ptr<ClipboardBackend> make_win32_clipboard();
Opener make_win32_opener();
Grabber make_win32_grabber();
/// `fast` = the Fant scaler (several times quicker than cubic; the phone Remote screen uses it with a lower quality).
JpegEncoder make_wic_jpeg_encoder(float quality = 0.85f, bool fast = false);
std::string base64_encode(const std::vector<uint8_t>& bytes);

}  // namespace max::desktop
