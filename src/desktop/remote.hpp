// Phone remote control: validated mouse/key/text events from the phone, injected with SendInput, plus a JPEG frame of the
// whole virtual desktop.  Nothing here logs, stores or echoes coordinates, keys, text or pixels; errors are static strings.
#pragma once
#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "desktop/desktop.hpp"

namespace max::desktop {

struct RemoteOp {
  enum K { Move, Down, Up, Wheel, HWheel, Keys, Text } k = Move;
  double x = 0, y = 0;  // normalized [0,1] over the whole virtual desktop
  int button = 0;       // 0 L, 1 R, 2 M
  int amount = 0;       // wheel notches (Wheel: positive scrolls the content down)
  std::vector<KeyEvent> keys;
  std::string text;     // Text: sent with text_chunks (\n = Enter, \t = Tab)
};

/// Throws std::invalid_argument with a STATIC message ("event 3: x must be a number"), never echoing values.
/// A click or scroll expands into Move + Down/Up / Wheel ops.  1..64 events.
std::vector<RemoteOp> parse_remote_events(const nlohmann::json& events);

class RemoteInputBackend {
 public:
  virtual ~RemoteInputBackend() = default;
  /// Moves to (nx, ny) in [0,1] (ABSOLUTE|VIRTUALDESK|MOVE) (a negative nx or ny means: stay at the last position) and adds `flags` (MOUSEEVENTF_*_DOWN/UP/WHEEL/HWHEEL) with `data`.
  virtual void mouse(double nx, double ny, int flags, int data) = 0;
  virtual void keys(const std::vector<KeyEvent>&) = 0;  // throws OsError on a short SendInput
  virtual bool input_desktop_is_default() = 0;
};

struct RemoteSendResult {
  bool ok = false;
  std::string code;  // "secure_desktop" | "blocked"
  int sent = 0;      // ops fully sent
};
RemoteSendResult send_remote_ops(const std::vector<RemoteOp>&, RemoteInputBackend&, std::array<bool, 3>& held_buttons);
/// Releases every held button (session end).
void release_held(RemoteInputBackend&, std::array<bool, 3>& held_buttons);

struct RemoteFrame {
  std::vector<uint8_t> jpeg;
  int w = 0, h = 0;
};
/// code on failure: "secure_desktop" | "capture".  Empty g/e = the real grabber/encoder (and the real desktop check).
std::optional<RemoteFrame> remote_frame(int max_edge, std::string& code, const Grabber& g = {}, const JpegEncoder& e = {});

std::shared_ptr<RemoteInputBackend> make_win32_remote_input();
bool lock_workstation();

}  // namespace max::desktop
