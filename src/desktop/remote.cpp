#include "desktop/remote.hpp"

#include <windows.h>

#include <cmath>
#include <cstring>
#include <stdexcept>

namespace max::desktop {

using nlohmann::json;

namespace {

constexpr int kLeftDown = 0x0002, kLeftUp = 0x0004, kRightDown = 0x0008, kRightUp = 0x0010, kMidDown = 0x0020, kMidUp = 0x0040,
              kWheel = 0x0800, kHWheel = 0x1000, kNotch = 120;
constexpr size_t kMaxEvents = 64, kMaxText = 500;
constexpr int kMaxCombo = 4;

[[noreturn]] void bad(size_t i, const char* what) { throw std::invalid_argument("event " + std::to_string(i) + ": " + what); }

double coord(const json& e, const char* name, size_t i, const char* msg) {
  const auto it = e.find(name);
  if (it == e.end() || !it->is_number()) bad(i, msg);
  const double v = it->get<double>();
  if (!std::isfinite(v)) bad(i, msg);
  return v < 0 ? 0 : (v > 1 ? 1 : v);
}

int button_of(const json& e, size_t i) {
  const auto it = e.find("b");
  if (it == e.end()) return 0;
  if (it->is_string()) {
    const auto& s = it->get_ref<const std::string&>();
    if (s == "left") return 0;
    if (s == "right") return 1;
    if (s == "middle") return 2;
  }
  bad(i, "b must be left, right or middle");
}

int notches(const json& e, const char* name, size_t i, const char* msg) {
  const auto it = e.find(name);
  if (it == e.end()) return 0;
  if (!it->is_number()) bad(i, msg);
  const double v = it->get<double>();
  if (!std::isfinite(v) || v < -15 || v > 15) bad(i, msg);
  return static_cast<int>(std::lround(v * kNotch));  // wheel units: a finger drag scrolls smoothly in 1/120 steps
}

RemoteOp pos(RemoteOp::K k, double x, double y, int b = 0) {
  RemoteOp o;
  o.k = k;
  o.x = x;
  o.y = y;
  o.button = b;
  return o;
}

}  // namespace

std::vector<RemoteOp> parse_remote_events(const json& events) {
  if (!events.is_array() || events.empty() || events.size() > kMaxEvents) throw std::invalid_argument("events must be a list of 1 to 64");
  std::vector<RemoteOp> out;
  for (size_t i = 0; i < events.size(); ++i) {
    const json& e = events[i];
    if (!e.is_object()) bad(i, "must be an object");
    const auto t = e.find("t");
    if (t == e.end() || !t->is_string()) bad(i, "t must be a string");
    const std::string& type = t->get_ref<const std::string&>();
    if (type == "move") {
      out.push_back(pos(RemoteOp::Move, coord(e, "x", i, "x must be a number"), coord(e, "y", i, "y must be a number")));
    } else if (type == "click" || type == "down" || type == "up") {
      const double x = coord(e, "x", i, "x must be a number"), y = coord(e, "y", i, "y must be a number");
      const int b = button_of(e, i);
      out.push_back(pos(RemoteOp::Move, x, y));
      if (type == "click") {
        int n = 1;
        if (const auto it = e.find("n"); it != e.end()) {
          if (!it->is_number_integer() || (it->get<int64_t>() != 1 && it->get<int64_t>() != 2)) bad(i, "n must be 1 or 2");
          n = static_cast<int>(it->get<int64_t>());
        }
        for (int k = 0; k < n; ++k) {
          out.push_back(pos(RemoteOp::Down, x, y, b));
          out.push_back(pos(RemoteOp::Up, x, y, b));
        }
      } else {
        out.push_back(pos(type == "down" ? RemoteOp::Down : RemoteOp::Up, x, y, b));
      }
    } else if (type == "scroll") {
      const double x = coord(e, "x", i, "x must be a number"), y = coord(e, "y", i, "y must be a number");
      const int dy = notches(e, "dy", i, "dy must be a number from -15 to 15"), dx = notches(e, "dx", i, "dx must be a number from -15 to 15");
      out.push_back(pos(RemoteOp::Move, x, y));
      if (dy) { auto o = pos(RemoteOp::Wheel, x, y); o.amount = dy; out.push_back(o); }
      if (dx) { auto o = pos(RemoteOp::HWheel, x, y); o.amount = dx; out.push_back(o); }
    } else if (type == "key") {
      const auto it = e.find("keys");
      if (it == e.end() || !it->is_string()) bad(i, "keys must be a string");
      std::vector<std::vector<int>> seq;
      try {
        seq = parse_key_sequence(*it);
      } catch (const std::invalid_argument&) {
        bad(i, "keys not recognised");
      }
      if (seq.size() != 1 || static_cast<int>(seq[0].size()) > kMaxCombo) bad(i, "keys must be one combination of at most 4 keys");
      RemoteOp o;
      o.k = RemoteOp::Keys;
      o.keys = combo_events(seq[0]);
      out.push_back(std::move(o));
    } else if (type == "text") {
      const auto it = e.find("s");
      if (it == e.end() || !it->is_string()) bad(i, "s must be a string");
      const std::string& s = it->get_ref<const std::string&>();
      const size_t n = cp_length(s);
      if (n < 1 || n > kMaxText) bad(i, "s must be 1 to 500 characters");
      for (unsigned char c : s)
        if ((c < 0x20 && c != '\n' && c != '\t') || c == 0x7F) bad(i, "s has a control character");
      RemoteOp o;
      o.k = RemoteOp::Text;
      o.text = s;
      out.push_back(std::move(o));
    } else {
      bad(i, "unknown event type");
    }
  }
  return out;
}

namespace {
struct BtnFlags { int down, up; };
BtnFlags flags_of(int b) {
  return b == 1 ? BtnFlags{kRightDown, kRightUp} : b == 2 ? BtnFlags{kMidDown, kMidUp} : BtnFlags{kLeftDown, kLeftUp};
}
}  // namespace

RemoteSendResult send_remote_ops(const std::vector<RemoteOp>& ops, RemoteInputBackend& be, std::array<bool, 3>& held) {
  RemoteSendResult r;
  if (!be.input_desktop_is_default()) { r.code = "secure_desktop"; return r; }
  try {
    for (const auto& op : ops) {
      switch (op.k) {
        case RemoteOp::Move: be.mouse(op.x, op.y, 0, 0); break;
        case RemoteOp::Down: be.mouse(op.x, op.y, flags_of(op.button).down, 0); held[static_cast<size_t>(op.button)] = true; break;
        case RemoteOp::Up: be.mouse(op.x, op.y, flags_of(op.button).up, 0); held[static_cast<size_t>(op.button)] = false; break;
        case RemoteOp::Wheel: be.mouse(op.x, op.y, kWheel, -op.amount); break;
        case RemoteOp::HWheel: be.mouse(op.x, op.y, kHWheel, op.amount); break;
        case RemoteOp::Keys: be.keys(op.keys); break;
        case RemoteOp::Text: {
          bool first = true;
          for (const auto& chunk : text_chunks(op.text)) {
            if (!first && !be.input_desktop_is_default()) { r.code = "secure_desktop"; return r; }
            first = false;
            be.keys(chunk);
          }
          break;
        }
      }
      ++r.sent;
    }
  } catch (const OsError&) {
    r.code = "blocked";
    return r;
  }
  r.ok = true;
  return r;
}

void release_held(RemoteInputBackend& be, std::array<bool, 3>& held) {
  for (int b = 0; b < 3; ++b) {
    if (!held[static_cast<size_t>(b)]) continue;
    held[static_cast<size_t>(b)] = false;
    try {
      be.mouse(-1, -1, flags_of(b).up, 0);  // negative = stay where the cursor is
    } catch (const OsError&) {
    }
  }
}

int norm_to_pixel(double n, int extent) {
  if (extent < 1) return 0;
  const double p = std::floor((std::isfinite(n) ? n : 0.0) * extent);
  return p < 0 ? 0 : (p > extent - 1 ? extent - 1 : static_cast<int>(p));
}

int norm_to_abs(double n, int extent) {
  if (extent < 1) return 0;
  const long long px = norm_to_pixel(n, extent);
  const long long a = ((2 * px + 1) * 65536 + extent) / (2LL * extent);  // (px + 0.5) * 65536 / extent, rounded
  return static_cast<int>(a > 65535 ? 65535 : a);
}

int norm_to_abs_in(double n, int shown_origin, int shown_extent, int world_origin, int world_extent) {
  if (shown_extent < 1 || world_extent < 1) return 0;
  const long long px = static_cast<long long>(shown_origin) - world_origin + norm_to_pixel(n, shown_extent);  // pixel inside the world
  const long long inside = px < 0 ? 0 : (px > world_extent - 1 ? world_extent - 1 : px);
  const long long a = ((2 * inside + 1) * 65536 + world_extent) / (2LL * world_extent);
  return static_cast<int>(a > 65535 ? 65535 : a);
}

int abs_to_pixel(int a, int extent) { return static_cast<int>(static_cast<long long>(a) * extent / 65536); }

namespace {
/// This thread sees physical pixels (the same scope the grabber uses), then goes back to what it was.
struct DpiScope {
  DPI_AWARENESS_CONTEXT old;
  DpiScope() : old(SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2)) {}
  DpiScope(const DpiScope&) = delete;
  DpiScope& operator=(const DpiScope&) = delete;
  ~DpiScope() {
    if (old) SetThreadDpiAwarenessContext(old);
  }
};

/// Cheap change detector (8 bytes per step, ~3 ms for a two-monitor desktop); not a security hash.
uint64_t pixel_hash(const std::vector<uint8_t>& px, uint64_t salt) {
  uint64_t h = 0xcbf29ce484222325ull ^ salt * 0x9E3779B97F4A7C15ull;
  size_t i = 0;
  for (; i + 8 <= px.size(); i += 8) {
    uint64_t w;
    std::memcpy(&w, px.data() + i, 8);
    h = (h ^ w) * 0x100000001b3ull;
    h ^= h >> 29;
  }
  for (; i < px.size(); ++i) h = (h ^ px[i]) * 0x100000001b3ull;
  return h ? h : 1;
}
}  // namespace

DesktopRect virtual_desktop_rect() {
  DpiScope dpi;
  return {GetSystemMetrics(SM_XVIRTUALSCREEN), GetSystemMetrics(SM_YVIRTUALSCREEN), GetSystemMetrics(SM_CXVIRTUALSCREEN), GetSystemMetrics(SM_CYVIRTUALSCREEN)};
}

DesktopRect primary_monitor_rect() {
  DpiScope dpi;
  const POINT origin{0, 0};
  const HMONITOR mon = MonitorFromPoint(origin, MONITOR_DEFAULTTOPRIMARY);
  MONITORINFO mi{};
  mi.cbSize = sizeof mi;
  if (!mon || !GetMonitorInfoW(mon, &mi)) return {};
  return {mi.rcMonitor.left, mi.rcMonitor.top, static_cast<int>(mi.rcMonitor.right - mi.rcMonitor.left), static_cast<int>(mi.rcMonitor.bottom - mi.rcMonitor.top)};
}

std::optional<RemoteFrame> remote_frame(int max_edge, std::string& code, const Grabber& g, const JpegEncoder& e, uint64_t if_etag) {
  if (!g && !make_win32_remote_input()->input_desktop_is_default()) { code = "secure_desktop"; return std::nullopt; }
  try {
    const Grabber grab = g ? g : make_win32_grabber();
    GrabResult gr = grab("primary");
    if (!gr.image) gr = grab("primary");  // one retry: a resolution or DPI change mid-grab fails the copy once, the next read is right
    if (!gr.image) { code = "capture"; return std::nullopt; }
    const auto [w, h] = scaled_size(gr.image->width, gr.image->height, max_edge);
    RemoteFrame f;
    f.w = w;
    f.h = h;
    f.rect = {gr.image->left, gr.image->top, gr.image->width, gr.image->height};
    // The salt covers the requested size and the captured rect, so another resolution or monitor never answers "unchanged".
    const uint64_t salt = (static_cast<uint64_t>(max_edge) << 48) ^ (static_cast<uint64_t>(static_cast<uint32_t>(gr.image->width)) << 32) ^
                          (static_cast<uint64_t>(static_cast<uint32_t>(gr.image->height)) << 16) ^ static_cast<uint32_t>(gr.image->left * 31 + gr.image->top);
    f.etag = pixel_hash(gr.image->bgra, salt);
    if (if_etag && if_etag == f.etag) {
      f.same = true;
      return f;
    }
    f.jpeg = (e ? e : make_wic_jpeg_encoder(0.72f, true))(*gr.image, w, h);
    return f;
  } catch (const std::exception&) {
    code = "capture";
    return std::nullopt;
  }
}

namespace {

class Win32RemoteInput final : public RemoteInputBackend {
 public:
  void mouse(double nx, double ny, int flags, int data) override {
    if (nx < 0 || ny < 0) { nx = last_x_; ny = last_y_; }
    last_x_ = nx;
    last_y_ = ny;
    DpiScope dpi;  // the picture is the physical primary monitor; so is the pointer, whatever this exe's manifest says
    const DesktopRect r = virtual_desktop_rect();  // read afresh: ABSOLUTE|VIRTUALDESK normalises over this
    const DesktopRect p = primary_monitor_rect();
    if (r.w < 1 || r.h < 1 || p.w < 1 || p.h < 1) throw OsError("Windows gave no screen size");
    INPUT in{};
    in.type = INPUT_MOUSE;
    in.mi.dx = static_cast<LONG>(norm_to_abs_in(nx, p.x, p.w, r.x, r.w));
    in.mi.dy = static_cast<LONG>(norm_to_abs_in(ny, p.y, p.h, r.y, r.h));
    in.mi.dwFlags = static_cast<DWORD>(MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK | MOUSEEVENTF_MOVE | flags);
    in.mi.mouseData = static_cast<DWORD>(data);
    if (SendInput(1, &in, sizeof(INPUT)) != 1) throw OsError("Windows refused the mouse input");
  }

  void keys(const std::vector<KeyEvent>& events) override {
    if (events.empty()) return;
    std::vector<INPUT> in(events.size());
    for (size_t i = 0; i < events.size(); ++i) {
      in[i] = INPUT{};
      in[i].type = INPUT_KEYBOARD;
      in[i].ki.wVk = static_cast<WORD>(events[i].vk);
      in[i].ki.wScan = static_cast<WORD>(events[i].scan);
      in[i].ki.dwFlags = static_cast<DWORD>(events[i].flags);
    }
    if (SendInput(static_cast<UINT>(in.size()), in.data(), sizeof(INPUT)) != in.size()) throw OsError("Windows refused the key input");
  }

  bool input_desktop_is_default() override {
    HDESK d = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
    if (!d) return false;
    wchar_t name[64] = {};
    DWORD need = 0;
    const BOOL ok = GetUserObjectInformationW(d, UOI_NAME, name, sizeof name, &need);
    CloseDesktop(d);
    return ok && std::wstring(name) == L"Default";
  }

 private:
  double last_x_ = 0, last_y_ = 0;  // the backend is used by one session at a time
};

}  // namespace

std::shared_ptr<RemoteInputBackend> make_win32_remote_input() { return std::make_shared<Win32RemoteInput>(); }

bool lock_workstation() { return LockWorkStation() != 0; }

}  // namespace max::desktop
