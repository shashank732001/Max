// Phone remote control: validated mouse/key/text events from the phone, injected with SendInput, plus a JPEG frame of the
// PRIMARY monitor.  Nothing here logs, stores or echoes coordinates, keys, text or pixels; errors are static strings.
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
  double x = 0, y = 0;  // normalized [0,1] over the primary monitor
  int button = 0;       // 0 L, 1 R, 2 M
  int amount = 0;       // wheel units, 120 = one notch, any size from 1 (Wheel: positive scrolls the content down)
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

// ---- Pointer geometry.  The phone sends a point as [0,1] over the picture; the picture is the PRIMARY monitor in PHYSICAL pixels.
// SendInput ABSOLUTE|VIRTUALDESK takes 0..65535 over the whole virtual desktop, so a primary-monitor pixel is shifted by the primary's
// offset inside the virtual desktop (negative-origin monitors left of / above the primary) and then rounded exactly.
struct DesktopRect {
  int x = 0, y = 0, w = 0, h = 0;  // top-left (negative left of / above the primary monitor) and size
};
/// The pixel (0-based, from the rect origin) that [0,1] means: floor(n*extent), kept inside 0..extent-1.
int norm_to_pixel(double n, int extent);
/// The SendInput absolute value (0..65535) that lands on the CENTRE of that pixel (right under either 65535 or 65536 scaling).
int norm_to_abs(double n, int extent);
/// What Windows makes of an absolute value: floor(a * extent / 65536).  For tests.
int abs_to_pixel(int a, int extent);
/// One axis of a point [0,1] over `shown` (a rect inside `world`, both given as origin + extent in the same physical pixels): the absolute
/// value (0..65535) that lands on the centre of that pixel of `world`.  `shown` == `world` is norm_to_abs.
int norm_to_abs_in(double n, int shown_origin, int shown_extent, int world_origin, int world_extent);
/// The whole virtual desktop in physical pixels, read in a per-monitor-DPI-aware thread scope exactly like the grabber (so it matches the
/// captured picture whatever the host exe's own DPI awareness is).  Zero size on failure.
DesktopRect virtual_desktop_rect();
/// The primary monitor (the one holding (0,0)) in physical pixels, same scope.  Read afresh on every call so a resolution or DPI change is
/// picked up.  Zero size on failure.
DesktopRect primary_monitor_rect();

struct RemoteFrame {
  std::vector<uint8_t> jpeg;  // empty when `same`
  int w = 0, h = 0;           // the JPEG's size
  DesktopRect rect;           // what was captured: the primary monitor (w x h scaled from rect.w x rect.h)
  uint64_t etag = 0;          // hash of the captured pixels and the requested size; never 0
  bool same = false;          // the pixels match `if_etag`: nothing was encoded
};
/// code on failure: "secure_desktop" | "capture".  Empty g/e = the real grabber/encoder (and the real desktop check).
/// `if_etag` (0 = none) is the etag of the picture the phone already shows: an unchanged desktop is answered without encoding.
std::optional<RemoteFrame> remote_frame(int max_edge, std::string& code, const Grabber& g = {}, const JpegEncoder& e = {}, uint64_t if_etag = 0);

std::shared_ptr<RemoteInputBackend> make_win32_remote_input();
bool lock_workstation();

}  // namespace max::desktop
