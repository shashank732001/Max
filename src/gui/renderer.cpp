#include "gui/renderer.hpp"

#include <d2d1_1helper.h>

#include <algorithm>
#include <cmath>
#include <vector>

#include "core/log.hpp"
#include "core/util.hpp"

namespace max::gui {

namespace {

constexpr double kTau = 6.283185307179586;
constexpr float kOrbX = 190.0f;   // orb centre (logical pixels)
constexpr float kOrbY = 88.0f;
constexpr float kOrbR = 40.0f;
constexpr float kLabelY = 193.0f; // centre of the state line
constexpr float kBarDivider = 477.5f;
constexpr float kPanelSlide = 340.0f;  // the panel's travel (from x = 380 to its resting x = 40)
constexpr wchar_t kGlyphSettings = 0xE713, kGlyphPower = 0xE7E8, kGlyphClose = 0xE711, kGlyphChevron = 0xE76C,
                  kGlyphPlay = 0xE768, kGlyphStop = 0xE71A;

D2D1_COLOR_F col(Rgba c, float alpha_scale = 1.0f) { return D2D1::ColorF(c.r, c.g, c.b, c.a * alpha_scale); }

Rgba mix(Rgba a, Rgba b, float t) {
  return Rgba{a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t, a.a + (b.a - a.a) * t};
}

Rgba with_alpha(Rgba c, float a) { return Rgba{c.r, c.g, c.b, a}; }

Box inflate(const Box& b, float d) { return Box{b.x - d, b.y - d, b.w + 2 * d, b.h + 2 * d}; }

float clamp01(float v) { return std::clamp(v, 0.0f, 1.0f); }

/// CSS cubic-bezier(x1, y1, x2, y2) easing of x in 0..1.
float bezier(float x1, float y1, float x2, float y2, float x) {
  if (x <= 0.0f) return 0.0f;
  if (x >= 1.0f) return 1.0f;
  auto coord = [](float a, float b, float t) { return 3 * (1 - t) * (1 - t) * t * a + 3 * (1 - t) * t * t * b + t * t * t; };
  auto slope = [](float a, float b, float t) { return 3 * (1 - t) * (1 - t) * a + 6 * (1 - t) * t * (b - a) + 3 * t * t * (1 - b); };
  float t = x;
  for (int i = 0; i < 6; ++i) {
    const float d = slope(x1, x2, t);
    if (std::fabs(d) < 1e-5f) break;
    t = clamp01(t - (coord(x1, x2, t) - x) / d);
  }
  return coord(y1, y2, t);
}
float ease_out(float x) { return bezier(0.22f, 1.0f, 0.36f, 1.0f, x); }
float ease_in_out(float x) { return bezier(0.65f, 0.0f, 0.35f, 1.0f, x); }

float osc(double t, double period) { return 0.5f + 0.5f * static_cast<float>(std::sin(kTau * t / period)); }

}  // namespace

bool Renderer::create(HWND hwnd, UINT dpi, int width_px, int height_px) {
  hwnd_ = hwnd;
  width_px_ = width_px;
  height_px_ = height_px;
  dpi_ = dpi;
  HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
                                 D3D11_SDK_VERSION, &d3d_, nullptr, nullptr);
  if (FAILED(hr))
    hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
                           D3D11_SDK_VERSION, &d3d_, nullptr, nullptr);
  if (FAILED(hr) || FAILED(d3d_.As(&dxgi_))) return false;

  if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1), nullptr,
                               reinterpret_cast<void**>(d2d_.GetAddressOf()))))
    return false;
  if (FAILED(d2d_->CreateDevice(dxgi_.Get(), &d2d_device_))) return false;
  if (FAILED(d2d_device_->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &dc_))) return false;
  dc_->SetDpi(static_cast<float>(dpi_), static_cast<float>(dpi_));
  if (FAILED(dc_->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), &brush_))) return false;

  D2D1_STROKE_STYLE_PROPERTIES sp{};
  sp.startCap = D2D1_CAP_STYLE_ROUND;
  sp.endCap = D2D1_CAP_STYLE_ROUND;
  sp.dashCap = D2D1_CAP_STYLE_FLAT;
  sp.lineJoin = D2D1_LINE_JOIN_ROUND;
  sp.miterLimit = 10.0f;
  sp.dashStyle = D2D1_DASH_STYLE_SOLID;
  if (FAILED(d2d_->CreateStrokeStyle(sp, nullptr, 0, &round_))) return false;
  // dash lengths are in stroke widths: with a 1.5 DIP stroke, 1.4 / 4 give a 2 DIP dash and a 6 DIP gap
  sp.dashStyle = D2D1_DASH_STYLE_CUSTOM;
  const float dashes[2] = {1.4f, 4.0f};
  if (FAILED(d2d_->CreateStrokeStyle(sp, dashes, 2, &dashed_))) dashed_.Reset();

  // DirectComposition over a premultiplied-alpha swap chain: the unpainted pixels let the window backdrop show.
  ComPtr<IDXGIAdapter> adapter;
  ComPtr<IDXGIFactory2> factory;
  if (FAILED(dxgi_->GetAdapter(&adapter)) || FAILED(adapter->GetParent(IID_PPV_ARGS(&factory)))) return false;
  DXGI_SWAP_CHAIN_DESC1 desc{};
  desc.Width = static_cast<UINT>(std::max(1, width_px));
  desc.Height = static_cast<UINT>(std::max(1, height_px));
  desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  desc.SampleDesc.Count = 1;
  desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
  desc.BufferCount = 2;
  desc.Scaling = DXGI_SCALING_STRETCH;
  desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
  desc.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
  if (FAILED(factory->CreateSwapChainForComposition(dxgi_.Get(), &desc, nullptr, &swap_))) return false;
  if (FAILED(DCompositionCreateDevice(dxgi_.Get(), __uuidof(IDCompositionDevice), reinterpret_cast<void**>(comp_.GetAddressOf()))))
    return false;
  if (FAILED(comp_->CreateTargetForHwnd(hwnd, TRUE, &target_))) return false;
  if (FAILED(comp_->CreateVisual(&visual_))) return false;
  if (FAILED(visual_->SetContent(swap_.Get()))) return false;
  if (FAILED(target_->SetRoot(visual_.Get()))) return false;
  if (FAILED(comp_->Commit())) return false;
  return make_target();
}

bool Renderer::make_target() {
  ComPtr<IDXGISurface> surface;
  if (FAILED(swap_->GetBuffer(0, IID_PPV_ARGS(&surface)))) return false;
  const float dpi = static_cast<float>(dpi_);
  const D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
      D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
      D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), dpi, dpi);
  ComPtr<ID2D1Bitmap1> bitmap;
  if (FAILED(dc_->CreateBitmapFromDxgiSurface(surface.Get(), &props, &bitmap))) return false;
  dc_->SetTarget(bitmap.Get());
  if (!glow_mask_) make_glow_mask();
  return true;
}

void Renderer::release_all() {
  glow_mask_.Reset();
  sheen_.Reset();
  edge_.Reset();
  accent_grad_.Reset();
  user_grad_.Reset();
  rim_.Reset();
  spec_.Reset();
  bounce_.Reset();
  violet_.Reset();
  bubble_paths_.clear();
  cache_key_ = -1;
  if (dc_) dc_->SetTarget(nullptr);
  brush_.Reset();
  round_.Reset();
  dashed_.Reset();
  visual_.Reset();
  target_.Reset();
  comp_.Reset();
  swap_.Reset();
  dc_.Reset();
  d2d_device_.Reset();
  d2d_.Reset();
  dxgi_.Reset();
  d3d_.Reset();
}

void Renderer::resize(int width_px, int height_px, UINT dpi) {
  if (!ready()) return;
  width_px_ = width_px;
  height_px_ = height_px;
  dpi_ = dpi;
  dc_->SetTarget(nullptr);
  swap_->ResizeBuffers(0, static_cast<UINT>(std::max(1, width_px)), static_cast<UINT>(std::max(1, height_px)),
                       DXGI_FORMAT_UNKNOWN, 0);
  dc_->SetDpi(static_cast<float>(dpi_), static_cast<float>(dpi_));
  make_target();
}

// One 256 x 256 alpha mask for every glow: a(r) = (1 - smoothstep(0, 1, r))^1.5, tinted per use with FillOpacityMask.
void Renderer::make_glow_mask() {
  constexpr int kN = 256;
  std::vector<unsigned char> px(static_cast<std::size_t>(kN) * kN);
  for (int y = 0; y < kN; ++y) {
    for (int x = 0; x < kN; ++x) {
      const float dx = (static_cast<float>(x) + 0.5f - kN / 2) / (kN / 2), dy = (static_cast<float>(y) + 0.5f - kN / 2) / (kN / 2);
      const float r = std::sqrt(dx * dx + dy * dy);
      float a = 0.0f;
      if (r < 1.0f) a = std::pow(1.0f - r * r * (3.0f - 2.0f * r), 1.5f);
      px[static_cast<std::size_t>(y) * kN + static_cast<std::size_t>(x)] = static_cast<unsigned char>(a * 255.0f + 0.5f);
    }
  }
  const D2D1_BITMAP_PROPERTIES1 bp = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE,
                                                             D2D1::PixelFormat(DXGI_FORMAT_A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.0f, 96.0f);
  if (FAILED(dc_->CreateBitmap(D2D1::SizeU(kN, kN), px.data(), kN, &bp, &glow_mask_))) glow_mask_.Reset();
}

ComPtr<ID2D1LinearGradientBrush> Renderer::linear(Rgba a, Rgba b) {
  const D2D1_GRADIENT_STOP stops[2] = {{0.0f, col(a)}, {1.0f, col(b)}};
  ComPtr<ID2D1GradientStopCollection> coll;
  ComPtr<ID2D1LinearGradientBrush> brush;
  if (FAILED(dc_->CreateGradientStopCollection(stops, 2, D2D1_GAMMA_2_2, D2D1_EXTEND_MODE_CLAMP, &coll))) return nullptr;
  const D2D1_BRUSH_PROPERTIES* no_props = nullptr;
  const D2D1_LINEAR_GRADIENT_BRUSH_PROPERTIES lp = D2D1::LinearGradientBrushProperties(D2D1::Point2F(0, 0), D2D1::Point2F(0, 1));
  if (FAILED(dc_->CreateLinearGradientBrush(&lp, no_props, coll.Get(), brush.GetAddressOf())))
    return nullptr;
  return brush;
}

ComPtr<ID2D1RadialGradientBrush> Renderer::radial(Rgba centre, Rgba edge) {
  const D2D1_GRADIENT_STOP stops[2] = {{0.0f, col(centre)}, {1.0f, col(edge)}};
  ComPtr<ID2D1GradientStopCollection> coll;
  ComPtr<ID2D1RadialGradientBrush> brush;
  if (FAILED(dc_->CreateGradientStopCollection(stops, 2, D2D1_GAMMA_2_2, D2D1_EXTEND_MODE_CLAMP, &coll))) return nullptr;
  const D2D1_BRUSH_PROPERTIES* no_props = nullptr;
  const D2D1_RADIAL_GRADIENT_BRUSH_PROPERTIES rp = D2D1::RadialGradientBrushProperties(D2D1::Point2F(0, 0), D2D1::Point2F(0, 0), 1.0f, 1.0f);
  if (FAILED(dc_->CreateRadialGradientBrush(&rp, no_props, coll.Get(), brush.GetAddressOf())))
    return nullptr;
  return brush;
}

// Gradient brushes depend on the palette; they are rebuilt only when dark / light / glass / contrast changes.
void Renderer::ensure_cache(const View& v) {
  const int key = (v.dark ? 1 : 0) | (v.prefs.glass ? 2 : 0) | (v.prefs.high_contrast ? 4 : 0) | (v.prefs.acrylic ? 8 : 0);
  if (key == cache_key_ && sheen_) return;
  cache_key_ = key;
  const Palette& p = v.pal;
  sheen_ = linear(p.sheen, with_alpha(p.sheen, 0.0f));
  edge_ = linear(p.edge_top, p.edge_bot);
  accent_grad_ = linear(p.accent_deep, p.accent_b);
  user_grad_ = linear(p.user, p.user_b);
  rim_ = linear(p.orb_rim, with_alpha(p.orb_rim, 0.0f));
  spec_ = radial(Rgba{1, 1, 1, 0.55f}, Rgba{1, 1, 1, 0.0f});
  bounce_ = radial(Rgba{1, 1, 1, 0.12f}, Rgba{1, 1, 1, 0.0f});
  violet_ = radial(Rgba{123.0f / 255, 79.0f / 255, 224.0f / 255, 0.35f}, Rgba{123.0f / 255, 79.0f / 255, 224.0f / 255, 0.0f});
}

// ---------------------------------------------------------------------------------------------- animation

void Renderer::step_animation(const View& v, double t, double dt) {
  dt = std::clamp(dt, 0.0, 0.25);
  reduced_ = v.prefs.reduced_motion;
  const float d = static_cast<float>(dt);
  // orb cross-fade (~250 ms; 120 ms when reduced) toward the current state
  const float kw = 1.0f - std::exp(-d * (reduced_ ? 25.0f : 9.0f));
  const int target = static_cast<int>(v.presence.orb);
  for (int i = 0; i < 7; ++i) weight_[i] += ((i == target ? 1.0f : 0.0f) - weight_[i]) * kw;
  const Rgba goal = v.pal.tone[static_cast<int>(v.presence.tone)][v.dark ? 0 : 1];
  if (!tone_set_) {
    tone_ = goal;
    tone_set_ = true;
  }
  tone_ = mix(tone_, goal, kw);

  for (int i = 0; i < kHitCount; ++i) {
    const Hit h = static_cast<Hit>(i);
    const float ht = v.hover == h ? 1.0f : 0.0f, pt = v.pressed == h ? 1.0f : 0.0f;
    hover_t_[i] += (ht - hover_t_[i]) * (1.0f - std::exp(-d * (ht > hover_t_[i] ? 18.0f : 12.0f)));
    press_t_[i] += (pt - press_t_[i]) * (1.0f - std::exp(-d * 40.0f));
  }
  const float want_toggle = v.autostart ? 1.0f : 0.0f;
  if (first_frame_) toggle_t_ = want_toggle;
  toggle_t_ += std::clamp(want_toggle - toggle_t_, -d / 0.18f, d / 0.18f);
  panel_p_ = clamp01(panel_p_ + (v.popover ? d / (reduced_ ? 0.12f : 0.32f) : -d / (reduced_ ? 0.12f : 0.22f)));
  banner_p_ = v.has_banner ? clamp01(banner_p_ + d / (reduced_ ? 0.12f : 0.24f)) : 0.0f;
  if (!reduced_) drift_t_ += std::min(dt, 0.05);  // slow ambient drift; no jump after an idle gap

  // speaking bars: attack 80 ms, release 220 ms
  for (int i = 0; i < 9; ++i) {
    const float goal_bar = static_cast<float>(std::fabs(std::sin(t * (5.0 + 1.9 * i) + 1.7 * i)));
    bars_[i] += (goal_bar - bars_[i]) * (1.0f - std::exp(-d / (goal_bar > bars_[i] ? 0.08f : 0.22f)));
  }

  if (v.scroll != last_scroll_) {
    last_scroll_ = v.scroll;
    scroll_stamp_ = t;
  }
  busy_until_ = std::max(busy_until_, scroll_stamp_ + 1.2);
  last_t_ = t;
  first_frame_ = false;
}

bool Renderer::settling(const View& v) const {
  if (!tone_set_ || first_frame_) return true;
  for (int i = 0; i < kHitCount; ++i) {
    const Hit h = static_cast<Hit>(i);
    if (std::fabs(hover_t_[i] - (v.hover == h ? 1.0f : 0.0f)) > 0.004f) return true;
    if (std::fabs(press_t_[i] - (v.pressed == h ? 1.0f : 0.0f)) > 0.004f) return true;
  }
  if (std::fabs(toggle_t_ - (v.autostart ? 1.0f : 0.0f)) > 0.004f) return true;
  if (std::fabs(panel_p_ - (v.popover ? 1.0f : 0.0f)) > 0.004f) return true;
  if (std::fabs(banner_p_ - (v.has_banner ? 1.0f : 0.0f)) > 0.004f) return true;
  const int target = static_cast<int>(v.presence.orb);
  for (int i = 0; i < 7; ++i)
    if (std::fabs(weight_[i] - (i == target ? 1.0f : 0.0f)) > 0.004f) return true;
  const Rgba goal = v.pal.tone[static_cast<int>(v.presence.tone)][v.dark ? 0 : 1];
  if (std::fabs(tone_.r - goal.r) + std::fabs(tone_.g - goal.g) + std::fabs(tone_.b - goal.b) > 0.01f) return true;
  return last_t_ < busy_until_;
}

int Renderer::next_frame_ms(const View& v) const {
  int ms = 0;
  const Orb orb = v.presence.orb;
  if (settling(v)) {
    ms = 16;
  } else if (v.prefs.reduced_motion) {
    ms = orb == Orb::Think ? 33 : 0;  // reduced: only the thinking arc's slow opacity swell still moves
  } else if (orb == Orb::Listen || orb == Orb::Think || orb == Orb::Speak || orb == Orb::Confirm) {
    ms = 16;
  } else if (orb == Orb::Sleep) {
    ms = 33;
  }
  if (ms != logged_ms_) {
    logged_ms_ = ms;
    log_info("gui", "frame timer {} ms (state {}, reduced motion {})", ms, v.state, v.prefs.reduced_motion ? "on" : "off");
  }
  return ms;
}

// ---------------------------------------------------------------------------------------------- primitives

void Renderer::set_color(Rgba c) { brush_->SetColor(col(c, alpha_)); }

void Renderer::fill_rr(const Box& b, float radius, Rgba c) {
  set_color(c);
  dc_->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(b.x, b.y, b.x + b.w, b.y + b.h), radius, radius), brush_.Get());
}

void Renderer::stroke_rr(const Box& b, float radius, Rgba c, float width) {
  set_color(c);
  const float h = width / 2;
  dc_->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(b.x + h, b.y + h, b.x + b.w - h, b.y + b.h - h), radius, radius),
                            brush_.Get(), width, round_.Get());
}

void Renderer::fill_rr_b(const Box& b, float radius, ID2D1Brush* br) {
  if (!br) return;
  br->SetOpacity(alpha_);
  dc_->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(b.x, b.y, b.x + b.w, b.y + b.h), radius, radius), br);
}

void Renderer::stroke_rr_b(const Box& b, float radius, ID2D1Brush* br, float width) {
  if (!br) return;
  br->SetOpacity(alpha_);
  const float h = width / 2;
  dc_->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(b.x + h, b.y + h, b.x + b.w - h, b.y + b.h - h), radius, radius), br, width,
                            round_.Get());
}

void Renderer::fill_circle(float cx, float cy, float r, Rgba c) {
  set_color(c);
  dc_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r), brush_.Get());
}

void Renderer::stroke_circle(float cx, float cy, float r, Rgba c, float width) {
  set_color(c);
  dc_->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r), brush_.Get(), width, round_.Get());
}

void Renderer::line(float x0, float y0, float x1, float y1, Rgba c, float width) {
  set_color(c);
  dc_->DrawLine(D2D1::Point2F(x0, y0), D2D1::Point2F(x1, y1), brush_.Get(), width, round_.Get());
}

// A soft glow: the cached alpha mask tinted with `c` (its alpha is the glow's strength).  Falls back to a gradient fill.
void Renderer::glow(float cx, float cy, float r, Rgba c) {
  if (glow_mask_) {
    set_color(c);
    const D2D1_RECT_F dest = D2D1::RectF(cx - r, cy - r, cx + r, cy + r);
    dc_->SetAntialiasMode(D2D1_ANTIALIAS_MODE_ALIASED);
    dc_->FillOpacityMask(glow_mask_.Get(), brush_.Get(), &dest, nullptr);
    dc_->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    return;
  }
  const D2D1_GRADIENT_STOP stops[2] = {{0.0f, col(c, alpha_)}, {1.0f, col(c, 0.0f)}};
  ComPtr<ID2D1GradientStopCollection> coll;
  ComPtr<ID2D1RadialGradientBrush> rad;
  if (FAILED(dc_->CreateGradientStopCollection(stops, 2, D2D1_GAMMA_2_2, D2D1_EXTEND_MODE_CLAMP, &coll))) return;
  const D2D1_RADIAL_GRADIENT_BRUSH_PROPERTIES rprops = D2D1::RadialGradientBrushProperties(D2D1::Point2F(cx, cy), D2D1::Point2F(0, 0), r, r);
  const D2D1_BRUSH_PROPERTIES* no_props = nullptr;
  if (FAILED(dc_->CreateRadialGradientBrush(&rprops, no_props, coll.Get(), rad.GetAddressOf()))) return;
  dc_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r), rad.Get());
}

ComPtr<ID2D1PathGeometry> Renderer::arc(float cx, float cy, float r, float a0_deg, float a1_deg) {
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

// A bubble outline at the origin: radius 18, the speaker-side bottom corner 6.  Cached per quantised (w, h, side).
ComPtr<ID2D1PathGeometry> Renderer::bubble_path(float w, float h, bool tail_right) {
  const int qw = std::max(8, static_cast<int>(w + 0.5f)), qh = std::max(8, static_cast<int>(h + 0.5f));
  const unsigned long long key = (static_cast<unsigned long long>(qw) << 32) | (static_cast<unsigned long long>(qh) << 1) | (tail_right ? 1ull : 0ull);
  if (auto it = bubble_paths_.find(key); it != bubble_paths_.end()) return it->second;
  if (bubble_paths_.size() > 256) bubble_paths_.clear();
  const float fw = static_cast<float>(qw), fh = static_cast<float>(qh);
  const float big = std::min(18.0f, std::min(fw, fh) / 2), tail = std::min(6.0f, big);
  const float tl = big, tr = big, br = tail_right ? tail : big, bl = tail_right ? big : tail;
  ComPtr<ID2D1PathGeometry> g;
  if (FAILED(d2d_->CreatePathGeometry(&g))) return nullptr;
  ComPtr<ID2D1GeometrySink> sink;
  if (FAILED(g->Open(&sink))) return nullptr;
  auto corner = [&](float x, float y, float r) {
    sink->AddArc(D2D1::ArcSegment(D2D1::Point2F(x, y), D2D1::SizeF(r, r), 0.0f, D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
  };
  sink->BeginFigure(D2D1::Point2F(tl, 0), D2D1_FIGURE_BEGIN_FILLED);
  sink->AddLine(D2D1::Point2F(fw - tr, 0));
  corner(fw, tr, tr);
  sink->AddLine(D2D1::Point2F(fw, fh - br));
  corner(fw - br, fh, br);
  sink->AddLine(D2D1::Point2F(bl, fh));
  corner(0, fh - bl, bl);
  sink->AddLine(D2D1::Point2F(0, tl));
  corner(tl, 0, tl);
  sink->EndFigure(D2D1_FIGURE_END_CLOSED);
  sink->Close();
  bubble_paths_[key] = g;
  return g;
}

ComPtr<IDWriteTextLayout> Renderer::text(View& v, const std::string& s, IDWriteTextFormat* fmt, float w, float h, bool centred_v) {
  ComPtr<IDWriteTextLayout> lay;
  if (!v.dwrite || !fmt) return lay;
  const std::wstring ws = widen(s);
  if (FAILED(v.dwrite->CreateTextLayout(ws.c_str(), static_cast<UINT32>(ws.size()), fmt, w, h, &lay))) return nullptr;
  if (centred_v) lay->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
  return lay;
}

void Renderer::draw_text(View& v, const std::string& s, IDWriteTextFormat* fmt, const Box& b, Rgba c, bool centred_v) {
  ComPtr<IDWriteTextLayout> lay = text(v, s, fmt, b.w, b.h, centred_v);
  if (!lay) return;
  set_color(c);
  dc_->DrawTextLayout(D2D1::Point2F(b.x, b.y), lay.Get(), brush_.Get());
}

// An icon-font glyph centred in `b`.
void Renderer::draw_glyph(View& v, wchar_t glyph, const Box& b, Rgba c) {
  if (!v.fonts.icons || !v.dwrite) return;
  ComPtr<IDWriteTextLayout> lay;
  if (FAILED(v.dwrite->CreateTextLayout(&glyph, 1, v.fonts.icons.Get(), b.w, b.h, &lay))) return;
  set_color(c);
  dc_->DrawTextLayout(D2D1::Point2F(b.x, b.y), lay.Get(), brush_.Get(), D2D1_DRAW_TEXT_OPTIONS_NONE);
}

// ---------------------------------------------------------------------------------------------- glass

// Glass recipe: soft shadow (three expanding fills), tinted fill, top sheen, lit-edge hairline.  High contrast: flat, 2 px edge.
void Renderer::draw_glass(View& v, const Box& b, float radius, Kind kind, const GlassOpts& o) {
  const Palette& p = v.pal;
  const bool hc = v.prefs.high_contrast;
  const bool glass = v.prefs.glass && !hc;
  Rgba fill = kind == Kind::Card ? p.card : (kind == Kind::Panel ? p.pop : p.btn);
  if (o.fill) fill = *o.fill;
  if (hc) {
    fill_rr(b, radius, p.bg);
    stroke_rr(b, radius, p.fg, 2.0f);
    return;
  }
  if (glass) {
    const bool big = kind == Kind::Card || kind == Kind::Panel;
    const float grow[3] = {12.0f, 6.0f, 2.0f}, level[3] = {0.3f, 0.6f, 1.0f};
    const float s = big ? 1.0f : 0.5f;
    const float dx = kind == Kind::Panel ? -6.0f : 0.0f, dy = kind == Kind::Panel ? 0.0f : (big ? 4.0f : 2.0f);
    const float boost = kind == Kind::Panel ? 1.8f : 1.0f;
    for (int i = 0; i < 3; ++i) {
      Box sb = inflate(b, grow[i] * s);
      sb.x += dx;
      sb.y += dy;
      fill_rr(sb, radius + grow[i] * s, with_alpha(p.shadow, p.shadow.a * level[i] * boost));
    }
  }
  fill_rr(b, radius, fill);
  if (glass && sheen_) {
    sheen_->SetStartPoint(D2D1::Point2F(b.x, b.y));
    sheen_->SetEndPoint(D2D1::Point2F(b.x, b.y + b.h * 0.4f));
    fill_rr_b(b, radius, sheen_.Get());
  }
  if (o.edge) {
    stroke_rr(b, radius, *o.edge, 1.0f);
  } else if (edge_) {
    edge_->SetStartPoint(D2D1::Point2F(b.x, b.y));
    edge_->SetEndPoint(D2D1::Point2F(b.x, b.y + b.h));
    stroke_rr_b(b, radius, edge_.Get(), 1.0f);
  } else {
    stroke_rr(b, radius, p.edge_top, 1.0f);
  }
}

// ---------------------------------------------------------------------------------------------- orb

void Renderer::draw_orb(View& v, double t, double dt) {
  (void)dt;
  const Palette& p = v.pal;
  const bool hc = v.prefs.high_contrast, rm = reduced_;
  const float w_sleep = weight_[0], w_listen = weight_[1], w_think = weight_[2], w_speak = weight_[3], w_confirm = weight_[4];
  const float w_idle = weight_[5] + weight_[6];  // locked / error / stopped: static
  const float breath = rm ? 0.5f : osc(t, 4.0);
  const float pulse = rm ? 0.5f : osc(t, 1.4);
  const float talk = rm ? 0.5f : osc(t, 0.9);
  const float r = kOrbR * (1.0f + 0.025f * breath * w_sleep + 0.05f * pulse * w_listen + 0.02f * talk * w_speak);
  const Rgba tone = tone_;

  if (hc) {
    // flat disk, state shown by a glyph (and the label)
    fill_circle(kOrbX, kOrbY, r, p.accent_deep);
    stroke_circle(kOrbX, kOrbY, r - 1.0f, p.fg, 2.0f);
    const Rgba ink = p.on_accent;
    switch (v.presence.orb) {
      case Orb::Listen: stroke_circle(kOrbX, kOrbY, 11.0f, ink, 2.5f); break;
      case Orb::Think:
        if (ComPtr<ID2D1PathGeometry> g = arc(kOrbX, kOrbY, 13.0f, -90.0f, 180.0f)) {
          set_color(ink);
          dc_->DrawGeometry(g.Get(), brush_.Get(), 3.0f, round_.Get());
        }
        break;
      case Orb::Speak:
        for (int i = 0; i < 5; ++i) fill_rr(Box{kOrbX + static_cast<float>(i - 2) * 8.0f - 2.0f, kOrbY - (i % 2 ? 7.0f : 12.0f), 4.0f, i % 2 ? 14.0f : 24.0f}, 2.0f, ink);
        break;
      case Orb::Confirm:
        for (int i = 0; i < 3; ++i) fill_circle(kOrbX + static_cast<float>(i - 1) * 12.0f, kOrbY, 3.5f, ink);
        break;
      case Orb::Locked:
      case Orb::Error:
        line(kOrbX - 10.0f, kOrbY - 10.0f, kOrbX + 10.0f, kOrbY + 10.0f, ink, 3.5f);
        line(kOrbX + 10.0f, kOrbY - 10.0f, kOrbX - 10.0f, kOrbY + 10.0f, ink, 3.5f);
        break;
      default: fill_circle(kOrbX, kOrbY, 5.0f, ink); break;
    }
    return;
  }

  // layered glow, strength per state
  const float level = w_sleep * (0.22f + 0.08f * breath) + w_listen * 0.40f + w_think * 0.30f + w_speak * 0.32f + w_confirm * 0.36f + w_idle * 0.10f;
  glow(kOrbX, kOrbY, r * 2.5f, with_alpha(tone, level * 0.85f));
  glow(kOrbX, kOrbY, r * 1.6f, with_alpha(tone, level * 0.7f));

  if (w_listen > 0.01f) {
    if (rm) {
      stroke_circle(kOrbX, kOrbY, r + 14.0f, with_alpha(tone, 0.35f * w_listen), 1.5f);
    } else {
      for (int k = 0; k < 2; ++k) {
        const float f = static_cast<float>(std::fmod(t / 1.6 + 0.5 * k, 1.0));  // 1.6 s ease-out ripples, 0.8 s apart
        stroke_circle(kOrbX, kOrbY, r + 34.0f * ease_out(f), with_alpha(tone, 0.5f * (1.0f - f) * w_listen), 1.5f);
      }
    }
  }

  if (w_think > 0.01f) {
    const float swell = rm ? 0.7f + 0.3f * osc(t, 1.2) : 1.0f;
    const float head = rm ? 270.0f - 110.0f : static_cast<float>(std::fmod(t * 360.0 / 1.2, 360.0));  // 1.2 s linear turn
    stroke_circle(kOrbX, kOrbY, r + 9.0f, with_alpha(tone, 0.16f * w_think), 1.0f);
    struct Seg {
      float from, to, alpha;
    };
    const Seg segs[3] = {{head - 105.0f, head - 70.0f, 0.2f}, {head - 70.0f, head, 0.5f}, {head, head + 110.0f, 1.0f}};
    for (const Seg& s : segs) {
      if (ComPtr<ID2D1PathGeometry> g = arc(kOrbX, kOrbY, r + 9.0f, s.from, s.to)) {
        set_color(Rgba{1.0f, 1.0f, 1.0f, 0.9f * s.alpha * w_think * swell});
        dc_->DrawGeometry(g.Get(), brush_.Get(), 2.5f, round_.Get());
      }
    }
  }

  // the sphere: radial gradient lit from the upper left, a violet second hue on the lower right
  const Rgba hi = mix(tone, Rgba{1, 1, 1, 1}, 0.45f);
  const Rgba lo = mix(tone, Rgba{0, 0, 0, 1}, 0.30f);
  const D2D1_GRADIENT_STOP stops[3] = {{0.0f, col(hi, alpha_)}, {0.6f, col(tone, alpha_)}, {1.0f, col(lo, alpha_)}};
  const D2D1_ELLIPSE disc = D2D1::Ellipse(D2D1::Point2F(kOrbX, kOrbY), r, r);
  ComPtr<ID2D1GradientStopCollection> coll;
  if (SUCCEEDED(dc_->CreateGradientStopCollection(stops, 3, D2D1_GAMMA_2_2, D2D1_EXTEND_MODE_CLAMP, &coll))) {
    ComPtr<ID2D1RadialGradientBrush> sphere;
    const D2D1_RADIAL_GRADIENT_BRUSH_PROPERTIES sprops = D2D1::RadialGradientBrushProperties(
        D2D1::Point2F(kOrbX - r * 0.25f, kOrbY - r * 0.3f), D2D1::Point2F(0, 0), r * 1.3f, r * 1.3f);
    const D2D1_BRUSH_PROPERTIES* no_props = nullptr;
    if (SUCCEEDED(dc_->CreateRadialGradientBrush(&sprops, no_props, coll.Get(), sphere.GetAddressOf()))) dc_->FillEllipse(disc, sphere.Get());
  }
  if (violet_) {
    violet_->SetCenter(D2D1::Point2F(kOrbX + r * 0.55f, kOrbY + r * 0.55f));
    violet_->SetRadiusX(r * 1.05f);
    violet_->SetRadiusY(r * 1.05f);
    violet_->SetOpacity(alpha_);
    dc_->FillEllipse(disc, violet_.Get());
  }
  if (bounce_) {
    bounce_->SetCenter(D2D1::Point2F(kOrbX, kOrbY + r * 0.7f));
    bounce_->SetRadiusX(r * 0.7f);
    bounce_->SetRadiusY(r * 0.5f);
    bounce_->SetOpacity(alpha_);
    dc_->FillEllipse(disc, bounce_.Get());
  }
  if (spec_) {
    const float ang = static_cast<float>(kTau * t / 3.2);
    const float ox = rm ? 0.0f : 0.18f * r * std::cos(ang) * w_think, oy = rm ? 0.0f : 0.18f * r * std::sin(ang) * w_think;
    const D2D1_POINT_2F c = D2D1::Point2F(kOrbX - 0.30f * r + ox, kOrbY - 0.38f * r + oy);
    spec_->SetCenter(c);
    spec_->SetRadiusX(r * 0.34f);
    spec_->SetRadiusY(r * 0.34f);
    spec_->SetOpacity(alpha_);
    dc_->FillEllipse(D2D1::Ellipse(c, r * 0.34f, r * 0.34f), spec_.Get());
  }
  if (rim_) {
    rim_->SetStartPoint(D2D1::Point2F(kOrbX, kOrbY - r));
    rim_->SetEndPoint(D2D1::Point2F(kOrbX, kOrbY + r));
    rim_->SetOpacity(alpha_);
    dc_->DrawEllipse(disc, rim_.Get(), 1.2f, round_.Get());
  }

  if (w_confirm > 0.01f) {
    const float ring = rm ? 0.7f : 0.45f + 0.55f * (0.5f - 0.5f * std::cos(static_cast<float>(kTau * t / 1.8)));
    stroke_circle(kOrbX, kOrbY, r + 10.0f, with_alpha(tone, ring * w_confirm), 2.0f);
    if (dashed_) {
      const D2D1::Matrix3x2F keep = D2D1::Matrix3x2F::Identity();
      if (!rm) dc_->SetTransform(D2D1::Matrix3x2F::Rotation(static_cast<float>(std::fmod(t * 360.0 / 12.0, 360.0)), D2D1::Point2F(kOrbX, kOrbY)));
      set_color(with_alpha(tone, 0.8f * w_confirm));
      dc_->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(kOrbX, kOrbY), r + 17.0f, r + 17.0f), brush_.Get(), 1.5f, dashed_.Get());
      dc_->SetTransform(keep);
    }
    for (int i = 0; i < 9; ++i) fill_circle(kOrbX + static_cast<float>(i - 4) * 7.0f, kOrbY, 1.8f, Rgba{1, 1, 1, 0.55f * w_confirm});
  }

  if (w_speak > 0.01f) {
    static const float kStored[9] = {0.45f, 0.8f, 0.55f, 1.0f, 0.7f, 0.9f, 0.5f, 0.75f, 0.4f};  // reduced motion: a fixed shape
    for (int i = 0; i < 9; ++i) {
      const float amp = rm ? kStored[i] : bars_[i];
      const float h = kOrbR * 0.9f * (0.22f + 0.78f * amp) * w_speak;
      const float x = kOrbX + static_cast<float>(i - 4) * 6.2f - 1.6f;
      fill_rr(Box{x, kOrbY - std::max(3.2f, h) / 2, 3.2f, std::max(3.2f, h)}, 1.6f, Rgba{1, 1, 1, 0.92f * w_speak});
    }
  }
}

// ---------------------------------------------------------------------------------------------- conversation

void Renderer::draw_bubble(View& v, const Item& it, float y, double t) {
  const Palette& p = v.pal;
  const bool hc = v.prefs.high_contrast;
  // entrance: alpha 0 -> 1 and a 6 DIP rise in 180 ms (alpha only when reduced)
  float e = 1.0f;
  if (it.born >= 0.0) e = ease_out(clamp01(static_cast<float>((t - it.born) / (reduced_ ? 0.12 : 0.18))));
  const float rise = reduced_ ? 0.0f : 6.0f * (1.0f - e);
  y += rise;
  const float saved_alpha = alpha_;
  alpha_ = saved_alpha * e;
  if (it.kind == LineKind::System) {
    if (it.layout) {
      set_color(p.muted);
      dc_->DrawTextLayout(D2D1::Point2F(it.box.x, y), it.layout.Get(), brush_.Get());
    }
    alpha_ = saved_alpha;
    return;
  }
  const bool user = it.kind == LineKind::Heard, confirm = it.kind == LineKind::Confirm;
  Rgba fill = p.bubble, edge = p.bubble_edge, ink = p.fg;
  if (user) {
    fill = p.user;
    edge = p.user_edge;
    ink = p.on_accent;
  } else if (confirm) {
    fill = hc ? p.bg : with_alpha(p.amber, 0.14f);
    edge = hc ? p.fg : with_alpha(p.amber, 0.55f);
    ink = p.amber;
  }
  const Box bb{it.box.x, y, it.box.w, it.box.h};
  if (ComPtr<ID2D1PathGeometry> g = bubble_path(bb.w - 1.0f, bb.h - 1.0f, user)) {
    const float qh = std::max(8.0f, std::floor(bb.h - 1.0f + 0.5f));
    dc_->SetTransform(D2D1::Matrix3x2F::Translation(bb.x + 0.5f, bb.y + 0.5f));
    if (user && !hc && user_grad_) {
      user_grad_->SetStartPoint(D2D1::Point2F(0, 0));
      user_grad_->SetEndPoint(D2D1::Point2F(bb.w, 0));
      user_grad_->SetOpacity(alpha_);
      dc_->FillGeometry(g.Get(), user_grad_.Get());
    } else {
      set_color(fill);
      dc_->FillGeometry(g.Get(), brush_.Get());
    }
    if (user && v.prefs.glass && !hc && sheen_) {
      sheen_->SetStartPoint(D2D1::Point2F(0, 0));
      sheen_->SetEndPoint(D2D1::Point2F(0, qh * 0.5f));
      sheen_->SetOpacity(alpha_);
      dc_->FillGeometry(g.Get(), sheen_.Get());
    }
    if (!user && !confirm && !hc && edge_) {
      edge_->SetStartPoint(D2D1::Point2F(0, 0));
      edge_->SetEndPoint(D2D1::Point2F(0, qh));
      edge_->SetOpacity(alpha_);
      dc_->DrawGeometry(g.Get(), edge_.Get(), 1.0f, round_.Get());
    } else {
      set_color(hc ? p.fg : edge);
      dc_->DrawGeometry(g.Get(), brush_.Get(), hc ? 2.0f : 1.0f, round_.Get());
    }
    dc_->SetTransform(D2D1::Matrix3x2F::Identity());
  }
  if (it.layout) {
    set_color(ink);
    dc_->DrawTextLayout(D2D1::Point2F(bb.x + View::kBubblePadX, bb.y + View::kBubblePadY), it.layout.Get(), brush_.Get());
  }
  alpha_ = saved_alpha;
}

void Renderer::draw_banner(View& v, double t) {
  if (!v.has_banner) return;
  const Palette& p = v.pal;
  const bool hc = v.prefs.high_contrast;
  const float e = ease_out(banner_p_);
  const float saved_alpha = alpha_;
  alpha_ = saved_alpha * e;
  if (!reduced_) dc_->SetTransform(D2D1::Matrix3x2F::Translation(0.0f, 8.0f * (1.0f - e)));
  const Box& b = v.banner;
  const Rgba edge = hc ? p.fg : with_alpha(p.amber, 0.45f);
  GlassOpts o;
  o.fill = &p.amber_fill;
  o.edge = &edge;
  draw_glass(v, b, 24.0f, Kind::Card, o);
  const float pulse = reduced_ ? 1.0f : 0.55f + 0.45f * osc(t, 1.6);
  fill_circle(b.x + 26.0f, v.banner_caption_box.y + v.banner_caption_box.h / 2, 3.5f, with_alpha(p.amber, pulse));
  if (v.banner_caption) {
    set_color(p.amber);
    dc_->DrawTextLayout(D2D1::Point2F(v.banner_caption_box.x + 16.0f, v.banner_caption_box.y), v.banner_caption.Get(), brush_.Get());
  }
  if (v.banner_prompt) {
    set_color(p.banner_fg);
    dc_->DrawTextLayout(D2D1::Point2F(v.banner_prompt_box.x, v.banner_prompt_box.y), v.banner_prompt.Get(), brush_.Get());
  }
  if (v.banner_hint) {
    set_color(p.amber);
    dc_->DrawTextLayout(D2D1::Point2F(v.banner_hint_box.x, v.banner_hint_box.y), v.banner_hint.Get(), brush_.Get());
  }
  dc_->SetTransform(D2D1::Matrix3x2F::Identity());
  alpha_ = saved_alpha;
}

void Renderer::draw_card(View& v, double t) {
  const Palette& p = v.pal;
  const Box& c = v.card;
  draw_glass(v, c, 24.0f, Kind::Card);

  // items first painted now (not the ones scrolled into view later) get an entrance
  for (std::size_t i = 0; i < v.items.size(); ++i) {
    const Item& it = v.items[i];
    if (it.born != -1.0) continue;  // -1: not painted yet; -1e9: no entrance
    it.born = i >= seen_items_ ? t : -1e9;
    if (it.born >= 0.0) busy_until_ = std::max(busy_until_, t + 0.3);
  }
  seen_items_ = v.items.size();

  // content is clipped to the card's rounded outline
  ComPtr<ID2D1RoundedRectangleGeometry> clip;
  bool layered = false;
  if (SUCCEEDED(d2d_->CreateRoundedRectangleGeometry(D2D1::RoundedRect(D2D1::RectF(c.x, c.y, c.x + c.w, c.y + c.h), 24.0f, 24.0f), &clip))) {
    const D2D1_LAYER_PARAMETERS1 lp = D2D1::LayerParameters1(D2D1::InfiniteRect(), clip.Get(), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,
                                                             D2D1::IdentityMatrix(), 1.0f, nullptr, D2D1_LAYER_OPTIONS1_NONE);
    dc_->PushLayer(&lp, nullptr);
    layered = true;
  } else {
    dc_->PushAxisAlignedClip(D2D1::RectF(c.x, c.y, c.x + c.w, c.y + c.h), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
  }
  const float top = v.viewport_top() - v.scroll;
  for (const Item& it : v.items) {
    const float y = top + it.box.y;
    if (y + it.box.h < c.y || y > c.y + c.h) continue;
    draw_bubble(v, it, y, t);
  }
  if (v.typing) {
    const Box& tb = v.typing_box;
    const float y = top + tb.y;
    if (ComPtr<ID2D1PathGeometry> g = bubble_path(tb.w - 1.0f, tb.h - 1.0f, false)) {
      dc_->SetTransform(D2D1::Matrix3x2F::Translation(tb.x + 0.5f, y + 0.5f));
      set_color(p.bubble);
      dc_->FillGeometry(g.Get(), brush_.Get());
      set_color(v.prefs.high_contrast ? p.fg : p.bubble_edge);
      dc_->DrawGeometry(g.Get(), brush_.Get(), v.prefs.high_contrast ? 2.0f : 1.0f, round_.Get());
      dc_->SetTransform(D2D1::Matrix3x2F::Identity());
    }
    for (int i = 0; i < 3; ++i) {
      const float s = static_cast<float>(std::sin(kTau * (t - 0.15 * i) / 1.2));  // 1.2 s, 0.15 s stagger
      const float bob = reduced_ ? 0.0f : 1.6f * s;
      fill_circle(tb.x + 20.0f + static_cast<float>(i) * 9.0f, y + 15.0f + bob, 3.0f, with_alpha(p.muted, p.muted.a * (0.725f + 0.275f * s)));
    }
  }
  if (layered) dc_->PopLayer();
  else dc_->PopAxisAlignedClip();

  // scrollbar: shown while scrolling, fades after 900 ms (alpha only)
  const float vh = v.viewport_height();
  const float since = static_cast<float>(t - scroll_stamp_);
  if (v.content_h > vh + 1.0f && since < 1.15f) {
    const float fade = since < 0.9f ? 1.0f : 1.0f - (since - 0.9f) / 0.25f;
    const float th = std::max(24.0f, vh * vh / v.content_h);
    const float range = vh - th;
    const float frac = v.max_scroll() > 0 ? v.scroll / v.max_scroll() : 0.0f;
    fill_rr(Box{c.x + c.w - 7.0f, v.viewport_top() + range * frac, 3.0f, th}, 1.5f, with_alpha(p.muted, 0.55f * clamp01(fade)));
  }
}

// ---------------------------------------------------------------------------------------------- bar

void Renderer::draw_button_icon_start(const Box& b, bool running, Rgba c) {
  if (running) {
    fill_rr(b, 2.5f, c);
    return;
  }
  ComPtr<ID2D1PathGeometry> tri;
  if (FAILED(d2d_->CreatePathGeometry(&tri))) return;
  ComPtr<ID2D1GeometrySink> sink;
  if (FAILED(tri->Open(&sink))) return;
  sink->BeginFigure(D2D1::Point2F(b.x, b.y), D2D1_FIGURE_BEGIN_FILLED);
  sink->AddLine(D2D1::Point2F(b.x + b.w, b.y + b.h / 2));
  sink->AddLine(D2D1::Point2F(b.x, b.y + b.h));
  sink->EndFigure(D2D1_FIGURE_END_CLOSED);
  sink->Close();
  set_color(c);
  dc_->FillGeometry(tri.Get(), brush_.Get());
}

void Renderer::draw_bar(View& v, double t) {
  (void)t;
  const Palette& p = v.pal;
  const bool hc = v.prefs.high_contrast;
  const bool glass = v.prefs.glass && !hc;
  line(0.0f, kBarDivider, View::kWidth, kBarDivider, p.divider, hc ? 2.0f : 1.0f);

  // ---- Start / Stop pill
  const Box& pill = v.start_btn;
  const int si = static_cast<int>(Hit::Start);
  const float hv = hover_t_[si], pr = press_t_[si];
  const float cx = pill.x + pill.w / 2, cy = pill.y + pill.h / 2;
  dc_->SetTransform(D2D1::Matrix3x2F::Scale(D2D1::SizeF(1.0f - 0.02f * pr, 1.0f - 0.02f * pr), D2D1::Point2F(cx, cy)) *
                    D2D1::Matrix3x2F::Translation(0.0f, reduced_ ? 0.0f : -1.0f * hv));
  const bool primary = !v.running && !v.stopping;
  Rgba ink = p.fg;
  if (primary) {
    ink = p.on_accent;
    if (hc) {
      fill_rr(pill, pill.h / 2, p.accent_deep);
      stroke_rr(pill, pill.h / 2, p.fg, 2.0f);
    } else {
      if (glass) {  // the accent glow under the pill: two soft layers
        Box g2 = inflate(pill, 4.0f);
        g2.y += 6.0f;
        fill_rr(g2, g2.h / 2, with_alpha(p.accent_deep, 0.14f));
        Box g1 = inflate(pill, 1.0f);
        g1.y += 3.0f;
        fill_rr(g1, g1.h / 2, with_alpha(p.accent_deep, 0.30f));
      }
      if (accent_grad_) {
        accent_grad_->SetStartPoint(D2D1::Point2F(pill.x, pill.y));
        accent_grad_->SetEndPoint(D2D1::Point2F(pill.x + pill.w, pill.y));
        fill_rr_b(pill, pill.h / 2, accent_grad_.Get());
      } else {
        fill_rr(pill, pill.h / 2, p.accent_deep);
      }
      if (glass && sheen_) {
        sheen_->SetStartPoint(D2D1::Point2F(pill.x, pill.y));
        sheen_->SetEndPoint(D2D1::Point2F(pill.x, pill.y + pill.h * 0.5f));
        fill_rr_b(pill, pill.h / 2, sheen_.Get());
      }
      if (hv > 0.003f) fill_rr(pill, pill.h / 2, Rgba{1, 1, 1, 0.08f * hv});
      if (pr > 0.003f) fill_rr(pill, pill.h / 2, Rgba{0, 0, 0, 0.08f * pr});
    }
  } else {
    Rgba fill = mix(mix(p.btn, p.btn_hover, hv), p.btn_press, pr);
    if (v.stopping) {
      fill = p.btn;
      ink = p.muted;
    }
    GlassOpts o;
    o.fill = &fill;
    draw_glass(v, pill, pill.h / 2, Kind::Pill, o);
  }
  const char* label = v.stopping ? "Stopping…" : (v.running ? "Stop" : "Start");
  ComPtr<IDWriteTextLayout> lay = text(v, label, v.fonts.button.Get(), pill.w, pill.h, true);
  float tw = 40.0f;
  if (lay) {
    DWRITE_TEXT_METRICS m{};
    if (SUCCEEDED(lay->GetMetrics(&m))) tw = m.width;
  }
  const float group = 18.0f + 8.0f + tw;
  const float x0 = pill.x + (pill.w - group) / 2;
  if (v.icon_font) {
    const Rgba glyph_ink = (v.running && !v.stopping && !hc) ? p.danger_fill : ink;  // red = stop
    draw_glyph(v, v.running ? kGlyphStop : kGlyphPlay, Box{x0, pill.y, 18.0f, pill.h}, glyph_ink);
  } else {
    draw_button_icon_start(Box{x0 + 3.0f, pill.y + pill.h / 2 - 6.0f, 12.0f, 12.0f}, v.running, ink);
  }
  if (lay) {
    set_color(ink);
    dc_->DrawTextLayout(D2D1::Point2F(x0 + 26.0f, pill.y), lay.Get(), brush_.Get());
  }
  dc_->SetTransform(D2D1::Matrix3x2F::Identity());

  // ---- round Settings and Quit buttons: glass plates with Fluent glyphs
  auto round_button = [&](Hit h, const Box& b, wchar_t glyph, bool active, bool gear) {
    const int i = static_cast<int>(h);
    const float hover = hover_t_[i], press = press_t_[i];
    const float bx = b.x + b.w / 2, by = b.y + b.h / 2;
    dc_->SetTransform(D2D1::Matrix3x2F::Scale(D2D1::SizeF(1.0f - 0.02f * press, 1.0f - 0.02f * press), D2D1::Point2F(bx, by)));
    Rgba fill = mix(mix(p.btn, p.btn_hover, hover), p.btn_press, press);
    GlassOpts o;
    o.fill = &fill;
    draw_glass(v, b, b.w / 2, Kind::Plate, o);
    if (active && !hc) fill_circle(bx, by, b.w / 2 - 1.0f, with_alpha(p.accent, 0.22f));
    const Rgba glyph_ink = active && !hc ? p.accent : p.fg;
    if (v.icon_font) {
      draw_glyph(v, glyph, b, glyph_ink);
    } else if (gear) {
      // a gear: solid body, eight thick teeth, and a hole
      fill_circle(bx, by, 7.6f, glyph_ink);
      for (int k = 0; k < 8; ++k) {
        const double a = kTau * k / 8.0;
        line(bx + 6.5f * static_cast<float>(std::cos(a)), by + 6.5f * static_cast<float>(std::sin(a)),
             bx + 10.6f * static_cast<float>(std::cos(a)), by + 10.6f * static_cast<float>(std::sin(a)), glyph_ink, 4.2f);
      }
      fill_circle(bx, by, 3.4f, mix(p.bg, fill, fill.a));
    } else {
      if (ComPtr<ID2D1PathGeometry> g = arc(bx, by, 8.5f, -50.0f, 230.0f)) {
        set_color(glyph_ink);
        dc_->DrawGeometry(g.Get(), brush_.Get(), 2.2f, round_.Get());
      }
      line(bx, by - 10.5f, bx, by - 1.5f, glyph_ink, 2.2f);
    }
    dc_->SetTransform(D2D1::Matrix3x2F::Identity());
  };
  round_button(Hit::Settings, v.settings_btn, kGlyphSettings, v.popover, true);
  round_button(Hit::Quit, v.quit_btn, kGlyphPower, false, false);
}

// ---------------------------------------------------------------------------------------------- settings panel

void Renderer::draw_toggle(View& v) {
  const Palette& p = v.pal;
  const bool hc = v.prefs.high_contrast;
  const Box& tg = v.toggle_btn;
  const float e = ease_out(toggle_t_);
  const float r = tg.h / 2;
  if (hc) {
    fill_rr(tg, r, v.autostart ? p.accent_deep : p.bg);
    stroke_rr(tg, r, p.fg, 2.0f);
  } else if (v.autostart || e > 0.5f) {
    if (accent_grad_) {
      accent_grad_->SetStartPoint(D2D1::Point2F(tg.x, tg.y));
      accent_grad_->SetEndPoint(D2D1::Point2F(tg.x + tg.w, tg.y));
      fill_rr_b(tg, r, accent_grad_.Get());
    } else {
      fill_rr(tg, r, p.accent_deep);
    }
  } else {
    fill_rr(tg, r, p.track_off);
    stroke_rr(tg, r, with_alpha(p.fg, 0.5f), 1.0f);
  }
  const float kx = tg.x + 14.0f + (tg.w - 28.0f) * e;
  if (!hc) fill_circle(kx, tg.y + tg.h / 2 + 1.0f, 11.5f, Rgba{0, 0, 0, 0.22f});
  fill_circle(kx, tg.y + tg.h / 2, 11.0f, hc ? p.fg : p.knob);
}

void Renderer::draw_panel(View& v) {
  if (panel_p_ <= 0.002f) return;
  const Palette& p = v.pal;
  const bool hc = v.prefs.high_contrast;
  const float e = reduced_ ? panel_p_ : (v.popover ? ease_out(panel_p_) : ease_in_out(panel_p_));
  const float dx = reduced_ ? 0.0f : (1.0f - e) * kPanelSlide;
  const float saved_alpha = alpha_;

  // the left-edge scrim over everything above the bar (a click on its 40 DIP peek closes the panel)
  fill_rr(Box{0.0f, 0.0f, View::kWidth, View::kPanelBottom}, 0.0f, Rgba{0, 0, 0, (hc ? 0.5f : 0.35f) * e});
  if (reduced_) alpha_ = saved_alpha * e;
  dc_->SetTransform(D2D1::Matrix3x2F::Translation(dx, 0.0f));
  draw_glass(v, v.popover_box, 24.0f, Kind::Panel);

  // header
  if (v.panel_title) {
    set_color(p.fg);
    dc_->DrawTextLayout(D2D1::Point2F(64.0f, 20.0f), v.panel_title.Get(), brush_.Get());
  }
  {
    const Box& cb = v.panel_close;
    const float hover = hover_t_[static_cast<int>(Hit::Settings)];
    Rgba fill = mix(p.btn, p.btn_hover, hover);
    GlassOpts o;
    o.fill = &fill;
    draw_glass(v, cb, cb.w / 2, Kind::Plate, o);
    if (v.icon_font) {
      draw_glyph(v, kGlyphClose, cb, p.fg);
    } else {
      const float x = cb.x + cb.w / 2, y = cb.y + cb.h / 2;
      line(x - 5.0f, y - 5.0f, x + 5.0f, y + 5.0f, p.fg, 2.0f);
      line(x + 5.0f, y - 5.0f, x - 5.0f, y + 5.0f, p.fg, 2.0f);
    }
  }

  // GENERAL
  if (v.panel_cap_general) {
    set_color(p.muted);
    dc_->DrawTextLayout(D2D1::Point2F(64.0f, 72.0f), v.panel_cap_general.Get(), brush_.Get());
  }
  const Rgba group_fill = hc ? p.bg : p.btn;
  const Rgba group_edge = hc ? p.fg : p.divider;
  fill_rr(v.group_a, 18.0f, group_fill);
  stroke_rr(v.group_a, 18.0f, group_edge, hc ? 2.0f : 1.0f);
  draw_text(v, "Start with Windows", v.fonts.body.Get(), Box{72.0f, 100.0f, 220.0f, 20.0f}, p.fg, false);
  draw_text(v, "Launch Max when you sign in", v.fonts.small_text.Get(), Box{72.0f, 122.0f, 220.0f, 18.0f}, p.muted, false);
  draw_toggle(v);

  // DIAGNOSTICS
  if (v.panel_cap_diag) {
    set_color(p.muted);
    dc_->DrawTextLayout(D2D1::Point2F(64.0f, 176.0f), v.panel_cap_diag.Get(), brush_.Get());
  }
  fill_rr(v.group_b, 18.0f, group_fill);
  stroke_rr(v.group_b, 18.0f, group_edge, hc ? 2.0f : 1.0f);
  line(72.0f, 252.0f, 348.0f, 252.0f, hc ? p.fg : p.divider, 1.0f);
  // PHONE
  if (v.panel_cap_phone) {
    set_color(p.muted);
    dc_->DrawTextLayout(D2D1::Point2F(64.0f, 328.0f), v.panel_cap_phone.Get(), brush_.Get());
  }
  fill_rr(v.group_c, 18.0f, group_fill);
  stroke_rr(v.group_c, 18.0f, group_edge, hc ? 2.0f : 1.0f);
  line(72.0f, 404.0f, 348.0f, 404.0f, hc ? p.fg : p.divider, 1.0f);
  struct Row {
    Hit hit;
    const Box* box;
    const char* name;
  };
  for (const Row& row : {Row{Hit::WakeLog, &v.wake_btn, "Wake log"}, Row{Hit::OpenSettings, &v.open_btn, "Open settings file"},
                         Row{Hit::PairPhone, &v.pair_btn, "Pair a phone"}, Row{Hit::ForgetPhones, &v.forget_btn, "Forget paired phones"}}) {
    const int i = static_cast<int>(row.hit);
    const float level = 0.06f * hover_t_[i] + 0.04f * press_t_[i];
    if (level > 0.002f) fill_rr(Box{row.box->x + 4.0f, row.box->y + 4.0f, row.box->w - 8.0f, row.box->h - 8.0f}, 12.0f, with_alpha(p.fg, level));
    draw_text(v, row.name, v.fonts.body.Get(), Box{72.0f, row.box->y, 230.0f, row.box->h}, p.fg);
    if (v.icon_font) {
      draw_glyph(v, kGlyphChevron, Box{row.box->x + row.box->w - 40.0f, row.box->y, 24.0f, row.box->h}, p.muted);
    } else {
      const float x = row.box->x + row.box->w - 24.0f, y = row.box->y + row.box->h / 2;
      line(x - 3.0f, y - 5.0f, x + 3.0f, y, p.muted, 2.0f);
      line(x + 3.0f, y, x - 3.0f, y + 5.0f, p.muted, 2.0f);
    }
  }
  dc_->SetTransform(D2D1::Matrix3x2F::Identity());
  alpha_ = saved_alpha;
}

void Renderer::draw_popover(View& v) { draw_panel(v); }

// ---------------------------------------------------------------------------------------------- frame

void Renderer::paint(View& v, double t, double dt) {
  if (!ready()) return;
  ensure_cache(v);
  step_animation(v, t, dt);
  const Palette& p = v.pal;
  const bool hc = v.prefs.high_contrast;

  const D2D1_COLOR_F transparent = D2D1::ColorF(0, 0, 0, 0);
  dc_->BeginDraw();
  dc_->Clear(&transparent);
  alpha_ = 1.0f;
  // Background: the scrim tints the system backdrop (alpha by prefs: Acrylic 0.62, Mica 0.74, opaque 1.0), then two ambient blobs.
  set_color(p.scrim);
  dc_->FillRectangle(D2D1::RectF(0, 0, View::kWidth, View::kHeight), brush_.Get());
  if (!hc && v.prefs.glass) {
    const float ph = static_cast<float>(kTau * drift_t_ / 24.0);
    const float dxa = 14.0f * std::sin(ph), dya = 14.0f * std::cos(ph * 0.8f);
    glow(120.0f + dxa, 40.0f + dya, 230.0f, p.glow_a);
    glow(330.0f - dxa, 150.0f - dya, 200.0f, p.glow_b);
  }

  draw_orb(v, t, dt);

  if (v.label) {
    const float lx = 14.0f;
    const float ly = kLabelY - v.label_h / 2;
    const Rgba ink = hc ? p.fg : (v.presence.tone == Tone::Amber ? p.amber : (v.presence.tone == Tone::Red ? p.danger : p.fg));
    set_color(ink);
    dc_->DrawTextLayout(D2D1::Point2F(lx, ly), v.label.Get(), brush_.Get());
    fill_circle(kOrbX - v.label_w / 2 - 14.0f, kLabelY, 4.5f, hc ? p.fg : tone_);
  }

  draw_banner(v, t);
  draw_card(v, t);
  draw_bar(v, t);
  draw_popover(v);

  const HRESULT hr = dc_->EndDraw();
  if (hr == D2DERR_RECREATE_TARGET) {
    // device lost: drop every device resource and rebuild the whole chain once; painting resumes next frame
    log_warn("gui", "render target lost, recreating the devices");
    release_all();
    if (!create(hwnd_, dpi_, width_px_, height_px_)) log_error("gui", "could not recreate the render devices");
    return;
  }
  swap_->Present(0, 0);
  comp_->Commit();
}

}  // namespace max::gui
