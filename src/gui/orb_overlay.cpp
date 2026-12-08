#include "gui/orb_overlay.hpp"

#include <shellscalingapi.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <vector>

#include "core/log.hpp"
#include "core/util.hpp"
#include "gui/orb_draw.hpp"

namespace max::gui {

namespace {

constexpr UINT_PTR kTimer = 1;
constexpr float kMaxWidthDip = 1100.0f;  // the overlay strip (fully transparent where nothing is drawn)
constexpr float kHeightDip = 190.0f;
constexpr float kOrbR = 24.0f;
constexpr float kEdgeToCentre = 66.0f;   // orb centre from the screen edge, when fully in
constexpr float kSlideDip = 120.0f;      // how far the orb travels from beyond the edge
constexpr float kGap = 14.0f;            // orb edge to subtitle pill (the orb sits flush left of it)
constexpr float kPadX = 16.0f, kPadY = 10.0f;
constexpr float kSubMaxW = 520.0f;
constexpr float kSubMaxH = 2 * 20.0f;    // two lines, then an ellipsis
constexpr double kInS = 0.38, kOutS = 0.26, kReducedFadeS = 0.12;
constexpr double kFading = -2.0;         // sub_clear_at_: the subtitle is fading out

D2D1_COLOR_F col(Rgba c, float a = 1.0f) { return D2D1::ColorF(c.r, c.g, c.b, c.a * a); }
Rgba mix(Rgba a, Rgba b, float t) { return Rgba{a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t, a.a + (b.a - a.a) * t}; }
float ease_out_quint(float p) { return 1.0f - std::pow(1.0f - p, 5.0f); }              // slide in
float ease_in_out(float p) { return p < 0.5f ? 4.0f * p * p * p : 1.0f - std::pow(-2.0f * p + 2.0f, 3.0f) / 2.0f; }  // slide out
Rgba sys_color(int index) {
  const COLORREF c = GetSysColor(index);
  return Rgba{GetRValue(c) / 255.0f, GetGValue(c) / 255.0f, GetBValue(c) / 255.0f, 1.0f};
}

const wchar_t* kClass = L"MaxOrbOverlay";

}  // namespace

// ---------------------------------------------------------------- logic

OrbPlan plan_for_state(const std::string& state, const std::string& detail) {
  OrbPlan p;
  if (state == "listening") {
    p.show = true;
    p.sub = OrbPlan::Sub::Clear;  // the owner is talking: Max's last words go away
  } else if (state == "thinking") {
    p.show = true;
    p.sub = OrbPlan::Sub::ClearLater;  // between two sentences of one reply the subtitle stays a moment
  } else if (state == "speaking") {
    p.show = true;
    if (!detail.empty()) {
      p.sub = OrbPlan::Sub::Set;
      p.subtitle = detail;
    }
  } else if (state == "confirming") {
    p.show = true;
    if (!detail.empty() && detail != "Listening for your answer") {
      p.sub = OrbPlan::Sub::Set;
      p.subtitle = detail;
      p.amber = true;
    }
  } else {
    // idle (the conversation is over), stopped, locked, starting, error ...: slide away
    p.show = false;
    p.hide_after_s = state == "idle" ? 0.6 : 0.0;
  }
  return p;
}

OrbEdge parse_orb_edge(const std::string& s) {
  std::string low;
  for (char c : s) low.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  return low == "top" ? OrbEdge::Top : OrbEdge::Bottom;
}

// ---------------------------------------------------------------- window

OrbOverlay::~OrbOverlay() {
  if (hwnd_) {
    KillTimer(hwnd_, kTimer);
    SetWindowLongPtrW(hwnd_, GWLP_USERDATA, 0);
    DestroyWindow(hwnd_);
  }
  free_bitmap();
}

bool OrbOverlay::create(HINSTANCE hinst, OrbEdge edge, bool dark) {
  hinst_ = hinst;
  edge_ = edge;
  set_dark(dark);
  if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, d2d_.GetAddressOf()))) return false;
  const D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
      D2D1_RENDER_TARGET_TYPE_DEFAULT, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 0, 0,
      D2D1_RENDER_TARGET_USAGE_NONE, D2D1_FEATURE_LEVEL_DEFAULT);
  if (FAILED(d2d_->CreateDCRenderTarget(&props, &rt_))) return false;
  rt_->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);  // no ClearType on transparent pixels
  if (FAILED(rt_->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), &brush_))) return false;
  D2D1_STROKE_STYLE_PROPERTIES sp{};
  sp.startCap = sp.endCap = D2D1_CAP_STYLE_ROUND;
  sp.dashCap = D2D1_CAP_STYLE_FLAT;
  sp.lineJoin = D2D1_LINE_JOIN_ROUND;
  sp.miterLimit = 10.0f;
  if (FAILED(d2d_->CreateStrokeStyle(sp, nullptr, 0, &round_))) return false;
  sp.startCap = sp.endCap = D2D1_CAP_STYLE_FLAT;
  sp.dashStyle = D2D1_DASH_STYLE_SOLID;
  if (FAILED(d2d_->CreateStrokeStyle(sp, nullptr, 0, &flat_))) flat_.Reset();
  const float dashes[2] = {1.3f, 4.0f};  // confirming: the slowly turning dashed ring
  sp.dashStyle = D2D1_DASH_STYLE_CUSTOM;
  sp.startCap = sp.endCap = D2D1_CAP_STYLE_FLAT;
  d2d_->CreateStrokeStyle(sp, dashes, 2, &dash_);

  if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), reinterpret_cast<IUnknown**>(dwrite_.GetAddressOf()))))
    return false;
  for (const wchar_t* family : {L"Segoe UI Variable Text", L"Segoe UI"}) {
    if (SUCCEEDED(dwrite_->CreateTextFormat(family, nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                            14.0f, L"en-us", &font_)))
      break;
  }
  if (!font_) return false;
  font_->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
  font_->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_UNIFORM, 20.0f, 16.0f);
  ComPtr<IDWriteInlineObject> ellipsis;
  if (SUCCEEDED(dwrite_->CreateEllipsisTrimmingSign(font_.Get(), &ellipsis))) {
    DWRITE_TRIMMING trim{DWRITE_TRIMMING_GRANULARITY_WORD, 0, 0};
    font_->SetTrimming(&trim, ellipsis.Get());
  }

  WNDCLASSEXW wc{};
  wc.cbSize = sizeof wc;
  wc.lpfnWndProc = thunk;
  wc.hInstance = hinst;
  wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
  wc.lpszClassName = kClass;
  if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return false;
  // Layered + transparent: clicks and the mouse go to whatever is underneath.  No-activate + tool window: never focused,
  // never on the taskbar or in Alt+Tab.  Topmost: above normal windows while it is shown.
  const DWORD ex = WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_TOPMOST;
  hwnd_ = CreateWindowExW(ex, kClass, L"Max orb", WS_POPUP, 0, 0, 1, 1, nullptr, nullptr, hinst, this);
  if (!hwnd_) {
    log_warn("gui", "orb overlay window could not be made ({})", GetLastError());
    return false;
  }
  log_info("gui", "orb overlay ready ({} edge)", edge_ == OrbEdge::Top ? "top" : "bottom");
  return true;
}

LRESULT CALLBACK OrbOverlay::thunk(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
  OrbOverlay* self = nullptr;
  if (msg == WM_NCCREATE) {
    self = static_cast<OrbOverlay*>(reinterpret_cast<const CREATESTRUCTW*>(lp)->lpCreateParams);
    SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    if (self) self->hwnd_ = h;
  } else {
    self = reinterpret_cast<OrbOverlay*>(GetWindowLongPtrW(h, GWLP_USERDATA));
  }
  if (!self) return DefWindowProcW(h, msg, wp, lp);
  try {
    return self->handle(msg, wp, lp);
  } catch (const std::exception& e) {
    log_error("gui", "orb overlay: {}", e.what());
    return 0;
  }
}

LRESULT OrbOverlay::handle(UINT msg, WPARAM wp, LPARAM lp) {
  switch (msg) {
    case WM_NCHITTEST:
      return HTTRANSPARENT;
    case WM_MOUSEACTIVATE:
      return MA_NOACTIVATEANDEAT;
    case WM_TIMER:
      if (wp == kTimer) tick();
      return 0;
    case WM_DISPLAYCHANGE:
    case WM_DPICHANGED:
      if (shown_) place();
      return 0;
    default:
      break;
  }
  return DefWindowProcW(hwnd_, msg, wp, lp);
}

double OrbOverlay::now_s() const { return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0_).count(); }

void OrbOverlay::free_bitmap() {
  if (mem_dc_) {
    if (old_bmp_) SelectObject(mem_dc_, old_bmp_);
    DeleteDC(mem_dc_);
  }
  if (dib_) DeleteObject(dib_);
  mem_dc_ = nullptr;
  dib_ = nullptr;
  old_bmp_ = nullptr;
}

bool OrbOverlay::place() {
  // The primary monitor's work area (above the taskbar, or below the top edge), at that monitor's DPI.
  const POINT origin{0, 0};
  HMONITOR mon = MonitorFromPoint(origin, MONITOR_DEFAULTTOPRIMARY);
  MONITORINFO mi{};
  mi.cbSize = sizeof mi;
  if (!GetMonitorInfoW(mon, &mi)) return false;
  UINT dx = 96, dy = 96;
  if (FAILED(GetDpiForMonitor(mon, MDT_EFFECTIVE_DPI, &dx, &dy))) dx = GetDpiForSystem();
  dpi_ = dx;
  const RECT& wa = mi.rcWork;
  const float scale = static_cast<float>(dpi_) / 96.0f;
  const int work_w = wa.right - wa.left;
  const int w = std::min(work_w, static_cast<int>(kMaxWidthDip * scale));
  const int h = static_cast<int>(kHeightDip * scale);
  const POINT pos{wa.left + (work_w - w) / 2, edge_ == OrbEdge::Top ? wa.top : wa.bottom - h};
  pos_ = pos;
  if (mem_dc_ && w == size_.cx && h == size_.cy) return true;
  free_bitmap();
  HDC screen = GetDC(nullptr);
  mem_dc_ = CreateCompatibleDC(screen);
  ReleaseDC(nullptr, screen);
  BITMAPINFO bi{};
  bi.bmiHeader.biSize = sizeof bi.bmiHeader;
  bi.bmiHeader.biWidth = w;
  bi.bmiHeader.biHeight = -h;  // top-down
  bi.bmiHeader.biPlanes = 1;
  bi.bmiHeader.biBitCount = 32;
  bi.bmiHeader.biCompression = BI_RGB;
  void* bits = nullptr;
  dib_ = CreateDIBSection(mem_dc_, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
  if (!dib_) {
    free_bitmap();
    return false;
  }
  old_bmp_ = SelectObject(mem_dc_, dib_);
  size_ = SIZE{w, h};
  width_dip_ = static_cast<float>(w) / scale;
  height_dip_ = static_cast<float>(h) / scale;
  const RECT rc{0, 0, w, h};
  if (FAILED(rt_->BindDC(mem_dc_, &rc))) return false;
  rt_->SetDpi(static_cast<float>(dpi_), static_cast<float>(dpi_));
  return true;
}

void OrbOverlay::set_prefs(bool reduced_motion, bool high_contrast) {
  if (reduced_ == reduced_motion && hc_ == high_contrast) return;
  reduced_ = reduced_motion;
  hc_ = high_contrast;
  if (shown_) start_anim();  // repaint (and keep ticking) in the new mode
}

void OrbOverlay::set_dark(bool dark) {
  dark_ = dark;
  pal_ = palette_for(dark);
  pill_ = palette_for(true);  // the subtitle pill is ink in both themes: it must read on any wallpaper
}

void OrbOverlay::set_subtitle(const std::string& text, bool amber) {
  subtitle_ = text;
  sub_amber_ = amber;
  sub_layout_.Reset();
  sub_w_ = sub_h_ = 0;
  if (text.empty() || !dwrite_) return;
  const std::wstring ws = widen(text);
  if (FAILED(dwrite_->CreateTextLayout(ws.c_str(), static_cast<UINT32>(ws.size()), font_.Get(), kSubMaxW, kSubMaxH, &sub_layout_))) return;
  DWRITE_TEXT_METRICS m{};
  if (SUCCEEDED(sub_layout_->GetMetrics(&m))) {
    sub_w_ = std::min(kSubMaxW, m.width);
    sub_h_ = std::min(kSubMaxH, m.height);
  }
  sub_layout_->SetMaxWidth(sub_w_ + 1.0f);
}

void OrbOverlay::on_state(const std::string& state, const std::string& detail) {
  if (!hwnd_) return;
  const OrbPlan p = plan_for_state(state, detail);
  const double now = now_s();
  if (p.show) {
    const Presence target = presence_for(state);
    if (!shown_) {  // appearing: start from this state's look, no cross-fade from the last conversation
      for (int i = 0; i < 7; ++i) weight_[i] = i == static_cast<int>(target.orb) ? 1.0f : 0.0f;
      tone_set_ = false;
    }
    presence_ = target;
    want_ = true;
    hide_at_ = -1;
  } else if (want_ && hide_at_ < 0) {
    hide_at_ = now + p.hide_after_s;
  }
  switch (p.sub) {
    case OrbPlan::Sub::Set:
      set_subtitle(p.subtitle, p.amber);
      sub_clear_at_ = -1;
      break;
    case OrbPlan::Sub::Clear:
      if (!subtitle_.empty() && sub_clear_at_ != kFading) sub_clear_at_ = now;
      break;
    case OrbPlan::Sub::ClearLater:
      if (!subtitle_.empty() && sub_clear_at_ == -1) sub_clear_at_ = now + 1.6;
      break;
    case OrbPlan::Sub::Keep:
      break;
  }
  if (want_ || shown_) start_anim();
}

void OrbOverlay::dismiss() {
  if (!want_) return;
  want_ = false;
  hide_at_ = -1;
  start_anim();
}

void OrbOverlay::start_anim() {
  if (!shown_) {
    if (!want_ || !place()) return;
    last_ = std::chrono::steady_clock::now();
    slide_ = 0;
    paint(now_s(), 0.0);
    ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
    SetWindowPos(hwnd_, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    shown_ = true;
  }
  if (!animating_) {
    SetTimer(hwnd_, kTimer, 16, nullptr);
    animating_ = true;
  }
}

void OrbOverlay::tick() {
  const auto now_tp = std::chrono::steady_clock::now();
  const double dt = std::min(0.1, std::chrono::duration<double>(now_tp - last_).count());
  last_ = now_tp;
  const double now = now_s();
  if (hide_at_ >= 0 && now >= hide_at_) {
    want_ = false;
    hide_at_ = -1;
  }
  if (sub_clear_at_ >= 0 && now >= sub_clear_at_) sub_clear_at_ = kFading;
  const double in_s = reduced_ ? kReducedFadeS : kInS, out_s = reduced_ ? kReducedFadeS : kOutS;
  slide_ = static_cast<float>(want_ ? std::min(1.0, slide_ + dt / in_s) : std::max(0.0, slide_ - dt / out_s));
  const bool sub_on = !subtitle_.empty() && sub_clear_at_ != kFading && want_;
  sub_alpha_ = static_cast<float>(sub_on ? std::min(1.0, sub_alpha_ + dt * 5.0) : std::max(0.0, sub_alpha_ - dt * 5.0));
  if (sub_clear_at_ == kFading && sub_alpha_ <= 0.0f) {
    sub_clear_at_ = -1;
    set_subtitle({}, false);
  }

  if (!want_ && slide_ <= 0.0f) {  // gone: hide and stop the clock
    KillTimer(hwnd_, kTimer);
    animating_ = false;
    ShowWindow(hwnd_, SW_HIDE);
    shown_ = false;
    sub_alpha_ = 0;
    shift_ = 0;
    sub_clear_at_ = -1;
    set_subtitle({}, false);
    return;
  }
  paint(now, dt);
  if (reduced_ && settled()) {
    KillTimer(hwnd_, kTimer);
    animating_ = false;
  }
}

// ---------------------------------------------------------------- drawing

void OrbOverlay::set_color(Rgba c, float alpha) { brush_->SetColor(col(c, alpha)); }

void OrbOverlay::fill_circle(float cx, float cy, float r, Rgba c) {
  set_color(c);
  rt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r), brush_.Get());
}

void OrbOverlay::stroke_circle(float cx, float cy, float r, Rgba c, float width) {
  set_color(c);
  rt_->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r), brush_.Get(), width, round_.Get());
}

// The same orb as the main window (orb_draw.hpp), scaled to radius `base`, everything multiplied by `a`.  High contrast: a flat disk
// with a 2 px outline and the state shown by a glyph.
void OrbOverlay::draw_orb(float cx, float cy, float base, double t, float a) {
  if (hc_) {
    const Rgba hot = sys_color(COLOR_HOTLIGHT), text = sys_color(COLOR_WINDOWTEXT), win = sys_color(COLOR_WINDOW);
    fill_circle(cx, cy, base, Rgba{hot.r, hot.g, hot.b, a});
    stroke_circle(cx, cy, base, Rgba{text.r, text.g, text.b, a}, 2.0f);
    const Rgba ink{win.r, win.g, win.b, a};
    switch (presence_.orb) {
      case Orb::Listen: stroke_circle(cx, cy, base * 0.45f, ink, 2.0f); break;
      case Orb::Think: stroke_circle(cx, cy, base * 0.45f, Rgba{win.r, win.g, win.b, a * 0.5f}, 2.0f); break;
      case Orb::Speak:
        for (int i = 0; i < 3; ++i) {
          const float h = base * (i == 1 ? 0.9f : 0.5f), x = cx + static_cast<float>(i - 1) * 0.3f * base;
          set_color(ink);
          rt_->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(x - 1.6f, cy - h / 2, x + 1.6f, cy + h / 2), 1.6f, 1.6f), brush_.Get());
        }
        break;
      case Orb::Confirm:
        for (int i = 0; i < 3; ++i) fill_circle(cx + static_cast<float>(i - 1) * 0.3f * base, cy, 2.2f, ink);
        break;
      case Orb::Locked:
      case Orb::Error: {
        const float d = base * 0.4f;
        set_color(ink);
        rt_->DrawLine(D2D1::Point2F(cx - d, cy - d), D2D1::Point2F(cx + d, cy + d), brush_.Get(), 2.5f, round_.Get());
        rt_->DrawLine(D2D1::Point2F(cx + d, cy - d), D2D1::Point2F(cx - d, cy + d), brush_.Get(), 2.5f, round_.Get());
        break;
      }
      default: fill_circle(cx, cy, 3.0f, ink); break;
    }
    return;
  }
  orbdraw::Look look;
  look.cx = cx;
  look.cy = cy;
  look.radius = base;
  look.t = t;
  look.alpha = a;
  look.w_sleep = weight_[0];
  look.w_listen = weight_[1];
  look.w_think = weight_[2];
  look.w_speak = weight_[3];
  look.w_confirm = weight_[4];
  look.w_flat = weight_[5] + weight_[6];
  look.tone = tone_;
  look.hi = shade_[0];
  look.body = shade_[1];
  look.rim = shade_[2];
  look.ink = pal_.orb_ink;
  look.dark = dark_;
  look.reduced = reduced_;
  orbdraw::Tools tools;
  tools.factory = d2d_.Get();
  tools.rt = rt_.Get();
  tools.brush = brush_.Get();
  tools.round = round_.Get();
  tools.flat = flat_.Get();
  tools.dashed = dash_.Get();
  orbdraw::draw(tools, look);
}

void OrbOverlay::paint(double t, double dt) {
  if (!rt_ || !mem_dc_) return;
  // cross-fade between orb animations and colours (about 250 ms; 120 ms when animation is off)
  const float k = static_cast<float>(1.0 - std::exp(-dt * (reduced_ ? 25.0 : 9.0)));
  const int target = static_cast<int>(presence_.orb);
  for (int i = 0; i < 7; ++i) weight_[i] += ((i == target ? 1.0f : 0.0f) - weight_[i]) * k;
  const Rgba goal = pal_.tone[static_cast<int>(presence_.tone)][dark_ ? 0 : 1];
  const Rgba* stops = pal_.orb[static_cast<int>(presence_.tone)];
  if (!tone_set_) {
    tone_ = goal;
    for (int i = 0; i < 3; ++i) shade_[i] = stops[i];
    tone_set_ = true;
  }
  tone_ = mix(tone_, goal, k);
  for (int i = 0; i < 3; ++i) shade_[i] = mix(shade_[i], stops[i], k);

  // slide in: ease-out-quint; slide out: ease-in-out (faster).  Reduced motion: no travel, only a fade.
  const float e = reduced_ ? slide_ : (want_ ? ease_out_quint(slide_) : ease_in_out(slide_));
  const float alpha = reduced_ ? slide_ : std::min(1.0f, e * 1.4f);
  const float off = reduced_ ? 0.0f : (1.0f - e) * kSlideDip * (edge_ == OrbEdge::Top ? -1.0f : 1.0f);
  const float cy = (edge_ == OrbEdge::Top ? kEdgeToCentre : height_dip_ - kEdgeToCentre) + off;
  // The orb moves left to make room for the subtitle, so orb and subtitle stay centred together.  While the subtitle fades
  // out the orb stays put, then glides back to the centre.
  const float pill_w = sub_w_ + 2 * kPadX;
  const bool sub_on = !subtitle_.empty() && sub_clear_at_ != kFading && want_;
  const float goal_shift = sub_on ? -(kGap + pill_w) / 2.0f : (sub_alpha_ > 0.01f ? shift_ : 0.0f);
  if (!shown_ || dt == 0.0) shift_ = goal_shift;
  shift_ += (goal_shift - shift_) * k;
  const float cx = width_dip_ / 2.0f + shift_;

  rt_->BeginDraw();
  rt_->Clear(D2D1::ColorF(0, 0, 0, 0));
  draw_orb(cx, cy, kOrbR, t, alpha);

  const float sa = sub_alpha_ * alpha;
  if (sub_layout_ && sa > 0.005f) {
    const float x = cx + kOrbR + kGap;
    const float ph = sub_h_ + 2 * kPadY;
    const float rad = std::min(12.0f, ph / 2);
    const float rise = reduced_ ? 0.0f : (1.0f - ease_out_quint(sa)) * 8.0f;  // the pill rises 8 dip as it fades in (~200 ms)
    const D2D1_RECT_F box = D2D1::RectF(x, cy - ph / 2 + rise, x + pill_w, cy + ph / 2 + rise);
    const D2D1_ROUNDED_RECT pill = D2D1::RoundedRect(box, rad, rad);
    Rgba ink = sub_amber_ ? pill_.amber : pill_.fg;
    if (hc_) {  // opaque, system colours, 2 px edge, no glass
      set_color(sys_color(COLOR_WINDOW), sa);
      rt_->FillRoundedRectangle(pill, brush_.Get());
      set_color(sys_color(COLOR_WINDOWTEXT), sa);
      rt_->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(box.left + 1, box.top + 1, box.right - 1, box.bottom - 1), rad, rad), brush_.Get(), 2.0f);
      ink = sys_color(COLOR_WINDOWTEXT);
    } else {
      const Rgba bg = Rgba{pill_.bg.r, pill_.bg.g, pill_.bg.b, 0.92f};  // ink at 92 %
      set_color(bg, sa);
      rt_->FillRoundedRectangle(pill, brush_.Get());
      const Rgba et = pill_.edge_top;
      set_color(Rgba{et.r, et.g, et.b, et.a}, sa);
      rt_->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(box.left + 0.5f, box.top + 0.5f, box.right - 0.5f, box.bottom - 0.5f), rad, rad), brush_.Get(), 1.0f);
    }
    set_color(ink, sa);
    rt_->DrawTextLayout(D2D1::Point2F(x + kPadX, cy - sub_h_ / 2 + rise), sub_layout_.Get(), brush_.Get());
  }
  const HRESULT hr = rt_->EndDraw();
  if (FAILED(hr) && hr != D2DERR_RECREATE_TARGET) log_warn("gui", "orb overlay: draw failed (0x{:08x})", static_cast<unsigned>(hr));
  if (hr == D2DERR_RECREATE_TARGET) {  // the device went away: bind again for the next frame
    const RECT rc{0, 0, size_.cx, size_.cy};
    rt_->BindDC(mem_dc_, &rc);
    }
  present();
}

// Reduced motion: nothing moves any more, so the timer can stop until the next state report.
bool OrbOverlay::settled() const {
  if (hide_at_ >= 0 || sub_clear_at_ != -1) return false;
  if (want_ ? slide_ < 1.0f : slide_ > 0.0f) return false;
  const bool sub_on = !subtitle_.empty() && want_;
  if (sub_alpha_ != (sub_on ? 1.0f : 0.0f)) return false;
  if (presence_.orb == Orb::Think) return false;  // the opacity swell
  const int target = static_cast<int>(presence_.orb);
  for (int i = 0; i < 7; ++i)
    if (std::fabs((i == target ? 1.0f : 0.0f) - weight_[i]) > 0.01f) return false;
  const Rgba goal = pal_.tone[static_cast<int>(presence_.tone)][dark_ ? 0 : 1];
  if (std::fabs(goal.r - tone_.r) + std::fabs(goal.g - tone_.g) + std::fabs(goal.b - tone_.b) > 0.01f) return false;
  const Rgba* stops = pal_.orb[static_cast<int>(presence_.tone)];
  for (int i = 0; i < 3; ++i)
    if (std::fabs(shade_[i].r - stops[i].r) + std::fabs(shade_[i].g - stops[i].g) + std::fabs(shade_[i].b - stops[i].b) > 0.01f) return false;
  const float want_shift = sub_on ? -(kGap + sub_w_ + 2 * kPadX) / 2.0f : 0.0f;
  return std::fabs(want_shift - shift_) < 0.1f;
}

void OrbOverlay::present() {
  HDC screen = GetDC(nullptr);
  POINT src{0, 0};
  BLENDFUNCTION blend{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
  UpdateLayeredWindow(hwnd_, screen, &pos_, &size_, mem_dc_, &src, 0, &blend, ULW_ALPHA);
  ReleaseDC(nullptr, screen);
}

}  // namespace max::gui
