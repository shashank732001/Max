#include "gui/orb_overlay.hpp"

#include <shellscalingapi.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <vector>

#include "core/log.hpp"
#include "core/util.hpp"

namespace max::gui {

namespace {

constexpr double kTau = 6.283185307179586;
constexpr UINT_PTR kTimer = 1;
constexpr float kMaxWidthDip = 1100.0f;  // the overlay strip (fully transparent where nothing is drawn)
constexpr float kHeightDip = 190.0f;
constexpr float kOrbR = 24.0f;
constexpr float kEdgeToCentre = 66.0f;   // orb centre from the screen edge, when fully in
constexpr float kSlideDip = 120.0f;      // how far the orb travels from beyond the edge
constexpr float kGap = 24.0f;            // orb edge to subtitle pill
constexpr float kPadX = 16.0f, kPadY = 10.0f;
constexpr float kSubMaxW = 520.0f;
constexpr float kSubMaxH = 4 * 20.5f;    // four lines, then an ellipsis
constexpr double kInS = 0.38, kOutS = 0.26, kReducedFadeS = 0.12;
constexpr double kFading = -2.0;         // sub_clear_at_: the subtitle is fading out

D2D1_COLOR_F col(Rgba c, float a = 1.0f) { return D2D1::ColorF(c.r, c.g, c.b, c.a * a); }
Rgba mix(Rgba a, Rgba b, float t) { return Rgba{a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t, a.a + (b.a - a.a) * t}; }
float ease_out(float p) { return 1.0f - (1.0f - p) * (1.0f - p) * (1.0f - p); }  // ripples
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
  const float dashes[2] = {1.3f, 4.0f};  // confirming: the slowly turning dashed ring
  sp.dashStyle = D2D1_DASH_STYLE_CUSTOM;
  sp.startCap = sp.endCap = D2D1_CAP_STYLE_FLAT;
  d2d_->CreateStrokeStyle(sp, dashes, 2, &dash_);
  make_glow_mask();

  if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), reinterpret_cast<IUnknown**>(dwrite_.GetAddressOf()))))
    return false;
  for (const wchar_t* family : {L"Segoe UI Variable Text", L"Segoe UI"}) {
    if (SUCCEEDED(dwrite_->CreateTextFormat(family, nullptr, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                            15.5f, L"en-us", &font_)))
      break;
  }
  if (!font_) return false;
  font_->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
  font_->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_UNIFORM, 20.5f, 16.0f);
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

// One 256 x 256 A8 mask, alpha (1 - smoothstep(r))^1.5; every glow is this mask tinted by the brush.  Missing: the old gradient glow.
void OrbOverlay::make_glow_mask() {
  glow_mask_.Reset();
  if (!rt_) return;
  constexpr int n = 256;
  std::vector<unsigned char> px(static_cast<std::size_t>(n) * n);
  for (int y = 0; y < n; ++y) {
    for (int x = 0; x < n; ++x) {
      const float d = std::min(1.0f, std::hypot(static_cast<float>(x) + 0.5f - n / 2.0f, static_cast<float>(y) + 0.5f - n / 2.0f) / (n / 2.0f));
      const float sm = d * d * (3.0f - 2.0f * d);
      px[static_cast<std::size_t>(y) * n + x] = static_cast<unsigned char>(255.0f * std::pow(1.0f - sm, 1.5f) + 0.5f);
    }
  }
  const D2D1_BITMAP_PROPERTIES bp = D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
  rt_->CreateBitmap(D2D1::SizeU(n, n), px.data(), n, bp, &glow_mask_);
}

void OrbOverlay::set_dark(bool dark) {
  dark_ = dark;
  pal_ = palette_for(dark);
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

void OrbOverlay::glow(float cx, float cy, float r, Rgba c) {
  if (glow_mask_) {
    set_color(c);
    const D2D1_RECT_F dest = D2D1::RectF(cx - r, cy - r, cx + r, cy + r);
    rt_->FillOpacityMask(glow_mask_.Get(), brush_.Get(), D2D1_OPACITY_MASK_CONTENT_GRAPHICS, &dest, nullptr);
    return;
  }
  const D2D1_GRADIENT_STOP stops[2] = {{0.0f, col(c)}, {1.0f, col(c, 0.0f)}};
  if (ComPtr<ID2D1RadialGradientBrush> radial_brush = radial(cx, cy, r, stops, 2)) rt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r), radial_brush.Get());
}

ComPtr<ID2D1RadialGradientBrush> OrbOverlay::radial(float cx, float cy, float r, const D2D1_GRADIENT_STOP* stops, UINT32 n) {
  ComPtr<ID2D1GradientStopCollection> coll;
  ComPtr<ID2D1RadialGradientBrush> out;
  if (FAILED(rt_->CreateGradientStopCollection(stops, n, D2D1_GAMMA_2_2, D2D1_EXTEND_MODE_CLAMP, &coll))) return nullptr;
  if (FAILED(rt_->CreateRadialGradientBrush(D2D1::RadialGradientBrushProperties(D2D1::Point2F(cx, cy), D2D1::Point2F(0, 0), r, r), coll.Get(), &out)))
    return nullptr;
  return out;
}

ComPtr<ID2D1LinearGradientBrush> OrbOverlay::linear(float x0, float y0, float x1, float y1, Rgba from, Rgba to) {
  const D2D1_GRADIENT_STOP stops[2] = {{0.0f, col(from)}, {1.0f, col(to)}};
  ComPtr<ID2D1GradientStopCollection> coll;
  ComPtr<ID2D1LinearGradientBrush> out;
  if (FAILED(rt_->CreateGradientStopCollection(stops, 2, D2D1_GAMMA_2_2, D2D1_EXTEND_MODE_CLAMP, &coll))) return nullptr;
  if (FAILED(rt_->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(D2D1::Point2F(x0, y0), D2D1::Point2F(x1, y1)), coll.Get(), &out)))
    return nullptr;
  return out;
}

ComPtr<ID2D1PathGeometry> OrbOverlay::arc(float cx, float cy, float r, float a0_deg, float a1_deg) {
  ComPtr<ID2D1PathGeometry> g;
  if (FAILED(d2d_->CreatePathGeometry(&g))) return nullptr;
  ComPtr<ID2D1GeometrySink> sink;
  if (FAILED(g->Open(&sink))) return nullptr;
  auto pt = [&](float deg) {
    const double a = deg * kTau / 360.0;
    return D2D1::Point2F(cx + r * static_cast<float>(std::cos(a)), cy + r * static_cast<float>(std::sin(a)));
  };
  sink->BeginFigure(pt(a0_deg), D2D1_FIGURE_BEGIN_HOLLOW);
  sink->AddArc(D2D1::ArcSegment(pt(a1_deg), D2D1::SizeF(r, r), 0.0f, D2D1_SWEEP_DIRECTION_CLOCKWISE,
                                (a1_deg - a0_deg) > 180.0f ? D2D1_ARC_SIZE_LARGE : D2D1_ARC_SIZE_SMALL));
  sink->EndFigure(D2D1_FIGURE_END_OPEN);
  sink->Close();
  return g;
}

// The same orb as the main window (renderer.cpp), scaled to radius `base`, every colour multiplied by `a`.  Reduced motion: no
// breathing, one static ripple ring, the thinking arc fixed with an opacity swell, speaking bars frozen, confirming still.
// High contrast: a flat disk with a 2 px outline and the state shown by a glyph.
void OrbOverlay::draw_orb(float cx, float cy, float base, double t, float a) {
  const float s = base / 40.0f;
  const float w_sleep = weight_[0], w_listen = weight_[1], w_think = weight_[2], w_speak = weight_[3], w_confirm = weight_[4];
  const bool mot = !reduced_;
  auto wave_ = [&](double x) { return static_cast<float>(0.5 + 0.5 * std::sin(kTau * x)); };
  const float breath = mot ? wave_(t / 4.0) : 0.5f;
  const float pulse = mot ? wave_(t / 1.4) : 0.5f;
  const float beat = mot ? wave_(t / 0.9) : 0.5f;
  const float r = base * (1.0f + 0.025f * breath * w_sleep + 0.05f * pulse * w_listen + 0.02f * beat * w_speak);
  const Rgba tone = tone_;
  const Rgba glyph = hc_ ? sys_color(COLOR_WINDOW) : Rgba{1, 1, 1, 1};
  const Rgba ring = hc_ ? sys_color(COLOR_WINDOWTEXT) : tone;
  const D2D1_POINT_2F centre = D2D1::Point2F(cx, cy);

  if (hc_) {
    fill_circle(cx, cy, r, Rgba{sys_color(COLOR_HOTLIGHT).r, sys_color(COLOR_HOTLIGHT).g, sys_color(COLOR_HOTLIGHT).b, a});
    stroke_circle(cx, cy, r, Rgba{ring.r, ring.g, ring.b, a}, 2.0f);
  } else {
    glow(cx, cy, r * 2.3f, Rgba{tone.r, tone.g, tone.b, (0.22f + 0.08f * breath + 0.18f * w_listen) * a});
  }

  if (w_listen > 0.01f) {
    if (mot) {
      for (int k = 0; k < 2; ++k) {
        const float f = static_cast<float>(std::fmod(t / 1.6 + 0.5 * k, 1.0));
        stroke_circle(cx, cy, r + 34.0f * s * ease_out(f), Rgba{ring.r, ring.g, ring.b, (1.0f - f) * 0.5f * w_listen * a}, 1.5f);
      }
    } else {
      stroke_circle(cx, cy, r + 10.0f * s, Rgba{ring.r, ring.g, ring.b, 0.35f * w_listen * a}, 1.5f);
    }
  }
  if (w_think > 0.01f) {
    const float rr = r + 9.0f * s;
    stroke_circle(cx, cy, rr, Rgba{ring.r, ring.g, ring.b, 0.15f * w_think * a}, 1.0f);
    const float ink_a = w_think * a;
    auto seg = [&](float a0, float a1, float alpha) {
      if (ComPtr<ID2D1PathGeometry> g = arc(cx, cy, rr, a0, a1)) {
        set_color(hc_ ? ring : Rgba{1, 1, 1, 1}, alpha * ink_a);
        rt_->DrawGeometry(g.Get(), brush_.Get(), 2.5f * std::max(s, 0.8f), round_.Get());
      }
    };
    if (mot) {  // a comet: bright head, two fading segments behind it
      const float h = static_cast<float>(std::fmod(t * 360.0 / 1.2, 360.0));
      seg(h - 105.0f, h - 70.0f, 0.2f);
      seg(h - 70.0f, h, 0.5f);
      seg(h, h + 110.0f, 1.0f);
    } else {
      seg(0.0f, 270.0f, 0.7f + 0.3f * wave_(t / 1.2));
    }
  }

  if (!hc_) {
    const Rgba hi = mix(tone, Rgba{1, 1, 1, 1}, 0.45f);
    const Rgba lo = mix(tone, Rgba{0, 0, 0, 1}, 0.30f);
    const D2D1_ELLIPSE disc = D2D1::Ellipse(centre, r, r);
    const D2D1_GRADIENT_STOP stops[3] = {{0.0f, col(hi, a)}, {0.6f, col(tone, a)}, {1.0f, col(lo, a)}};
    if (ComPtr<ID2D1RadialGradientBrush> b = radial(cx - r * 0.25f, cy - r * 0.3f, r * 1.3f, stops, 3)) rt_->FillEllipse(disc, b.Get());
    const Rgba violet = mix(tone, Rgba{0x7B / 255.0f, 0x4F / 255.0f, 0xE0 / 255.0f, 1.0f}, 0.35f);  // hue shift, lower right
    const D2D1_GRADIENT_STOP vs[2] = {{0.0f, col(violet, 0.45f * a)}, {1.0f, col(violet, 0.0f)}};
    if (ComPtr<ID2D1RadialGradientBrush> b = radial(cx + r * 0.45f, cy + r * 0.5f, r, vs, 2)) rt_->FillEllipse(disc, b.Get());
    const D2D1_GRADIENT_STOP bs[2] = {{0.0f, col(Rgba{1, 1, 1, 1}, 0.12f * a)}, {1.0f, col(Rgba{1, 1, 1, 1}, 0.0f)}};
    if (ComPtr<ID2D1RadialGradientBrush> b = radial(cx, cy + r * 0.7f, r * 0.55f, bs, 2)) rt_->FillEllipse(disc, b.Get());
    // specular highlight; it circles slowly while thinking
    const float orbit = mot ? static_cast<float>(kTau * t / 3.2) : 0.0f;
    const float sx = cx - r * 0.30f + 0.18f * r * w_think * std::cos(orbit), sy = cy - r * 0.38f + 0.18f * r * w_think * std::sin(orbit);
    const D2D1_GRADIENT_STOP ss[2] = {{0.0f, col(Rgba{1, 1, 1, 1}, 0.55f * a)}, {1.0f, col(Rgba{1, 1, 1, 1}, 0.0f)}};
    if (ComPtr<ID2D1RadialGradientBrush> b = radial(sx, sy, r * 0.34f, ss, 2)) rt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(sx, sy), r * 0.34f, r * 0.34f), b.Get());
    if (ComPtr<ID2D1LinearGradientBrush> b = linear(cx, cy - r, cx, cy + r, Rgba{1, 1, 1, 0.45f * a}, Rgba{1, 1, 1, 0.0f}))
      rt_->DrawEllipse(disc, b.Get(), 1.0f);
  }

  if (w_confirm > 0.01f) {
    const float ring_a = mot ? 0.45f + 0.55f * wave_(t / 1.8) : 0.8f;
    stroke_circle(cx, cy, r + 10.0f * s, Rgba{ring.r, ring.g, ring.b, ring_a * w_confirm * a}, 2.0f);
    if (dash_) {
      if (mot) rt_->SetTransform(D2D1::Matrix3x2F::Rotation(static_cast<float>(std::fmod(t * 360.0 / 12.0, 360.0)), centre));
      set_color(Rgba{ring.r, ring.g, ring.b, 0.6f * w_confirm * a});
      rt_->DrawEllipse(D2D1::Ellipse(centre, r + 16.0f * s, r + 16.0f * s), brush_.Get(), 1.5f, dash_.Get());
      rt_->SetTransform(D2D1::Matrix3x2F::Identity());
    }
  }
  if (w_speak > 0.01f) {
    const double ts = mot ? t : 1.0;  // reduced: bars frozen at one stored shape
    for (int i = 0; i < 7; ++i) {
      const float wave = static_cast<float>(std::fabs(std::sin(ts * (5.0 + 1.9 * i) + i * 1.7)));
      const float h = std::max(2.8f, base * 0.95f * (0.22f + 0.78f * wave) * w_speak);
      const float x = cx + static_cast<float>(i - 3) * 5.4f - 1.4f;
      set_color(glyph, 0.94f * w_speak * a);
      rt_->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(x, cy - h / 2, x + 2.8f, cy + h / 2), 1.4f, 1.4f), brush_.Get());
    }
  }
  if (w_confirm > 0.01f) {
    for (int i = 0; i < 5; ++i) fill_circle(cx + static_cast<float>(i - 2) * 7.0f, cy, 1.8f, Rgba{glyph.r, glyph.g, glyph.b, 0.7f * w_confirm * a});
  }
}

void OrbOverlay::paint(double t, double dt) {
  if (!rt_ || !mem_dc_) return;
  // cross-fade between orb animations and colours (about 250 ms; 120 ms when animation is off)
  const float k = static_cast<float>(1.0 - std::exp(-dt * (reduced_ ? 25.0 : 9.0)));
  const int target = static_cast<int>(presence_.orb);
  for (int i = 0; i < 7; ++i) weight_[i] += ((i == target ? 1.0f : 0.0f) - weight_[i]) * k;
  const Rgba goal = pal_.tone[static_cast<int>(presence_.tone)][dark_ ? 0 : 1];
  if (!tone_set_) {
    tone_ = goal;
    tone_set_ = true;
  }
  tone_ = mix(tone_, goal, k);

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
    const float rad = std::min(20.0f, ph / 2);
    const D2D1_RECT_F box = D2D1::RectF(x, cy - ph / 2, x + pill_w, cy + ph / 2);
    const D2D1_ROUNDED_RECT pill = D2D1::RoundedRect(box, rad, rad);
    Rgba ink = sub_amber_ ? pal_.amber : pal_.fg;
    if (hc_) {  // opaque, system colours, 2 px edge, no glass
      set_color(sys_color(COLOR_WINDOW), sa);
      rt_->FillRoundedRectangle(pill, brush_.Get());
      set_color(sys_color(COLOR_WINDOWTEXT), sa);
      rt_->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(box.left + 1, box.top + 1, box.right - 1, box.bottom - 1), rad, rad), brush_.Get(), 2.0f);
      ink = sys_color(COLOR_WINDOWTEXT);
    } else {
      const Rgba shadow = dark_ ? Rgba{0, 0, 0, 1} : Rgba{0.10f, 0.125f, 0.25f, 1};
      const struct { float grow, alpha; } layers[3] = {{12.0f, 0.03f}, {6.0f, 0.06f}, {2.0f, 0.10f}};
      for (const auto& l : layers) {
        set_color(shadow, l.alpha * sa);
        rt_->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(box.left - l.grow, box.top - l.grow + 4.0f, box.right + l.grow, box.bottom + l.grow + 4.0f),
                                                    rad + l.grow, rad + l.grow),
                                  brush_.Get());
      }
      const Rgba bg = dark_ ? Rgba{0x0F / 255.0f, 0x11 / 255.0f, 0x19 / 255.0f, 0.84f} : Rgba{0xFB / 255.0f, 0xFB / 255.0f, 0xFE / 255.0f, 0.90f};
      set_color(bg, sa);
      rt_->FillRoundedRectangle(pill, brush_.Get());
      const float sheen_a = (dark_ ? 0.10f : 0.55f) * sa;
      if (ComPtr<ID2D1LinearGradientBrush> b = linear(x, box.top, x, box.top + ph * 0.4f, Rgba{1, 1, 1, sheen_a}, Rgba{1, 1, 1, 0.0f}))
        rt_->FillRoundedRectangle(pill, b.Get());
      const Rgba et = pal_.edge_top, eb = pal_.edge_bot;
      if (ComPtr<ID2D1LinearGradientBrush> b = linear(x, box.top, x, box.bottom, Rgba{et.r, et.g, et.b, et.a * sa}, Rgba{eb.r, eb.g, eb.b, eb.a * sa}))
        rt_->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(box.left + 0.5f, box.top + 0.5f, box.right - 0.5f, box.bottom - 0.5f), rad, rad), b.Get(), 1.0f);
    }
    set_color(ink, sa);
    rt_->DrawTextLayout(D2D1::Point2F(x + kPadX, cy - sub_h_ / 2), sub_layout_.Get(), brush_.Get());
  }
  const HRESULT hr = rt_->EndDraw();
  if (hr == D2DERR_RECREATE_TARGET) {  // the device went away: bind again for the next frame; the mask is rebuilt
    const RECT rc{0, 0, size_.cx, size_.cy};
    rt_->BindDC(mem_dc_, &rc);
    make_glow_mask();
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
