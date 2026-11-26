#include "gui/renderer.hpp"

#include <algorithm>
#include <cmath>

#include "core/util.hpp"

namespace max::gui {

namespace {

constexpr double kTau = 6.283185307179586;
constexpr float kOrbX = 190.0f;   // orb centre (logical pixels)
constexpr float kOrbY = 88.0f;
constexpr float kOrbR = 40.0f;
constexpr float kLabelY = 193.0f; // centre of the state line
constexpr float kBarDivider = 477.5f;

D2D1_COLOR_F col(Rgba c, float alpha_scale = 1.0f) { return D2D1::ColorF(c.r, c.g, c.b, c.a * alpha_scale); }

Rgba mix(Rgba a, Rgba b, float t) {
  return Rgba{a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t, a.a + (b.a - a.a) * t};
}

}  // namespace

bool Renderer::create(HWND hwnd, UINT dpi, int width_px, int height_px) {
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
  return true;
}

void Renderer::resize(int width_px, int height_px, UINT dpi) {
  if (!ready()) return;
  dpi_ = dpi;
  dc_->SetTarget(nullptr);
  swap_->ResizeBuffers(0, static_cast<UINT>(std::max(1, width_px)), static_cast<UINT>(std::max(1, height_px)),
                       DXGI_FORMAT_UNKNOWN, 0);
  dc_->SetDpi(static_cast<float>(dpi_), static_cast<float>(dpi_));
  make_target();
}

void Renderer::set_color(Rgba c) { brush_->SetColor(col(c)); }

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

void Renderer::glow(float cx, float cy, float r, Rgba c) {
  const D2D1_GRADIENT_STOP stops[2] = {{0.0f, col(c)}, {1.0f, col(c, 0.0f)}};
  ComPtr<ID2D1GradientStopCollection> coll;
  ComPtr<ID2D1RadialGradientBrush> radial;
  if (FAILED(dc_->CreateGradientStopCollection(stops, 2, D2D1_GAMMA_2_2, D2D1_EXTEND_MODE_CLAMP, &coll))) return;
  const D2D1_RADIAL_GRADIENT_BRUSH_PROPERTIES rprops = D2D1::RadialGradientBrushProperties(D2D1::Point2F(cx, cy), D2D1::Point2F(0, 0), r, r);
  const D2D1_BRUSH_PROPERTIES* no_props = nullptr;
  if (FAILED(dc_->CreateRadialGradientBrush(&rprops, no_props, coll.Get(), radial.GetAddressOf())))
    return;
  dc_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r), radial.Get());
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

void Renderer::draw_orb(View& v, double t, double dt) {
  (void)dt;
  const float w_sleep = weight_[0], w_listen = weight_[1], w_think = weight_[2], w_speak = weight_[3], w_confirm = weight_[4];
  const float breath = 0.5f + 0.5f * static_cast<float>(std::sin(kTau * t / 4.0));
  const float pulse = 0.5f + 0.5f * static_cast<float>(std::sin(kTau * t / 1.1));
  const float r = kOrbR * (1.0f + 0.025f * breath * w_sleep + 0.05f * pulse * w_listen);
  const Rgba tone = tone_;

  glow(kOrbX, kOrbY, r * 2.4f, Rgba{tone.r, tone.g, tone.b, 0.30f * (0.75f + 0.25f * breath)});

  if (w_listen > 0.01f) {
    for (int k = 0; k < 2; ++k) {
      const float f = static_cast<float>(std::fmod(t / 1.2 + 0.5 * k, 1.0));
      stroke_circle(kOrbX, kOrbY, r + f * 30.0f, Rgba{tone.r, tone.g, tone.b, (1.0f - f) * 0.55f * w_listen}, 1.5f);
    }
  }

  if (w_think > 0.01f) {
    stroke_circle(kOrbX, kOrbY, r + 9.0f, Rgba{tone.r, tone.g, tone.b, 0.16f * w_think}, 1.0f);
    const float a0 = static_cast<float>(std::fmod(t * 360.0 / 1.4, 360.0));
    if (ComPtr<ID2D1PathGeometry> g = arc(kOrbX, kOrbY, r + 9.0f, a0, a0 + 110.0f)) {
      set_color(Rgba{1.0f, 1.0f, 1.0f, 0.90f * w_think});
      dc_->DrawGeometry(g.Get(), brush_.Get(), 2.5f, round_.Get());
    }
  }

  // the sphere: a radial gradient with its light at the upper left
  const Rgba hi = mix(tone, Rgba{1, 1, 1, 1}, 0.45f);
  const Rgba lo = mix(tone, Rgba{0, 0, 0, 1}, 0.30f);
  const D2D1_GRADIENT_STOP stops[3] = {{0.0f, col(hi)}, {0.6f, col(tone)}, {1.0f, col(lo)}};
  ComPtr<ID2D1GradientStopCollection> coll;
  if (SUCCEEDED(dc_->CreateGradientStopCollection(stops, 3, D2D1_GAMMA_2_2, D2D1_EXTEND_MODE_CLAMP, &coll))) {
    ComPtr<ID2D1RadialGradientBrush> sphere;
    const D2D1_RADIAL_GRADIENT_BRUSH_PROPERTIES sprops = D2D1::RadialGradientBrushProperties(
        D2D1::Point2F(kOrbX - r * 0.25f, kOrbY - r * 0.3f), D2D1::Point2F(0, 0), r * 1.3f, r * 1.3f);
    const D2D1_BRUSH_PROPERTIES* no_props = nullptr;
    if (SUCCEEDED(dc_->CreateRadialGradientBrush(&sprops, no_props, coll.Get(), sphere.GetAddressOf())))
      dc_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(kOrbX, kOrbY), r, r), sphere.Get());
  }
  stroke_circle(kOrbX, kOrbY, r, v.pal.orb_rim, 1.0f);

  if (w_confirm > 0.01f) stroke_circle(kOrbX, kOrbY, r + 10.0f, Rgba{tone.r, tone.g, tone.b, w_confirm}, 2.0f);

  if (w_speak > 0.01f) {
    for (int i = 0; i < 9; ++i) {
      const float wave = static_cast<float>(std::fabs(std::sin(t * (5.0 + 1.9 * i) + i * 1.7)));
      const float h = kOrbR * 0.9f * (0.22f + 0.78f * wave) * w_speak;
      const float x = kOrbX + static_cast<float>(i - 4) * 6.2f - 1.6f;
      fill_rr(Box{x, kOrbY - h / 2, 3.2f, std::max(3.2f, h)}, 1.6f, Rgba{1, 1, 1, 0.92f * w_speak});
    }
  }
  if (w_confirm > 0.01f) {
    for (int i = 0; i < 9; ++i)
      fill_circle(kOrbX + static_cast<float>(i - 4) * 7.0f, kOrbY, 1.8f, Rgba{1, 1, 1, 0.55f * w_confirm});
  }
}

void Renderer::draw_bubble(View& v, const Item& it, float y, double t) {
  (void)t;
  if (it.kind == LineKind::System) {
    if (!it.layout) return;
    set_color(v.pal.muted);
    dc_->DrawTextLayout(D2D1::Point2F(it.box.x, y), it.layout.Get(), brush_.Get());
    return;
  }
  Rgba fill = v.pal.bubble, edge = v.pal.bubble_edge, ink = v.pal.fg;
  if (it.kind == LineKind::Heard) {
    fill = v.pal.user;
    edge = v.pal.user_edge;
    ink = v.pal.on_accent;
  } else if (it.kind == LineKind::Confirm) {
    fill = Rgba{v.pal.amber.r, v.pal.amber.g, v.pal.amber.b, 0.14f};
    edge = Rgba{v.pal.amber.r, v.pal.amber.g, v.pal.amber.b, 0.55f};
    ink = v.pal.amber;
  }
  const Box bb{it.box.x, y, it.box.w, it.box.h};
  fill_rr(bb, 15.0f, fill);
  stroke_rr(bb, 15.0f, edge, 1.0f);
  if (!it.layout) return;
  set_color(ink);
  dc_->DrawTextLayout(D2D1::Point2F(bb.x + 14.0f, bb.y + 9.0f), it.layout.Get(), brush_.Get());
}

void Renderer::draw_banner(View& v) {
  if (!v.has_banner) return;
  const Box& b = v.banner;
  fill_rr(b, 16.0f, v.pal.banner_bg);
  stroke_rr(b, 16.0f, Rgba{v.pal.amber.r, v.pal.amber.g, v.pal.amber.b, 0.45f}, 1.0f);
  fill_circle(b.x + 22.0f, v.banner_caption_box.y + v.banner_caption_box.h / 2, 3.5f, v.pal.amber);
  if (v.banner_caption) {
    set_color(v.pal.amber);
    dc_->DrawTextLayout(D2D1::Point2F(v.banner_caption_box.x + 12.0f, v.banner_caption_box.y), v.banner_caption.Get(), brush_.Get());
  }
  if (v.banner_prompt) {
    set_color(v.pal.banner_fg);
    dc_->DrawTextLayout(D2D1::Point2F(v.banner_prompt_box.x, v.banner_prompt_box.y), v.banner_prompt.Get(), brush_.Get());
  }
  if (v.banner_hint) {
    set_color(v.pal.amber);
    dc_->DrawTextLayout(D2D1::Point2F(v.banner_hint_box.x, v.banner_hint_box.y), v.banner_hint.Get(), brush_.Get());
  }
}

void Renderer::draw_card(View& v, double t) {
  const Box& c = v.card;
  fill_rr(c, 18.0f, v.pal.card);
  stroke_rr(c, 18.0f, v.pal.card_edge, 1.0f);
  dc_->PushAxisAlignedClip(D2D1::RectF(c.x, c.y, c.x + c.w, c.y + c.h), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
  const float top = v.viewport_top() - v.scroll;
  for (const Item& it : v.items) {
    const float y = top + it.box.y;
    if (y + it.box.h < c.y || y > c.y + c.h) continue;
    draw_bubble(v, it, y, t);
  }
  if (v.typing) {
    const Box& tb = v.typing_box;
    const float y = top + tb.y;
    fill_rr(Box{tb.x, y, tb.w, tb.h}, 15.0f, v.pal.bubble);
    stroke_rr(Box{tb.x, y, tb.w, tb.h}, 15.0f, v.pal.bubble_edge, 1.0f);
    for (int i = 0; i < 3; ++i) {
      const float bob = 1.6f * static_cast<float>(std::sin(t * 6.0 - i * 0.9));
      fill_circle(tb.x + 20.0f + static_cast<float>(i) * 9.0f, y + 15.0f + bob, 3.0f, v.pal.muted);
    }
  }
  dc_->PopAxisAlignedClip();
  const float vh = v.viewport_height();
  if (v.content_h > vh + 1.0f) {
    const float th = std::max(24.0f, vh * vh / v.content_h);
    const float range = vh - th;
    const float frac = v.max_scroll() > 0 ? v.scroll / v.max_scroll() : 0.0f;
    fill_rr(Box{c.x + c.w - 7.0f, v.viewport_top() + range * frac, 3.0f, th}, 1.5f, Rgba{v.pal.muted.r, v.pal.muted.g, v.pal.muted.b, 0.55f});
  }
}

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

void Renderer::draw_popover(View& v) {
  if (!v.popover) return;
  const Box& p = v.popover_box;
  fill_rr(p, 16.0f, v.pal.pop);
  stroke_rr(p, 16.0f, v.pal.pop_edge, 1.0f);
  draw_text(v, "Start with Windows", v.fonts.body.Get(), Box{44.0f, 300.0f, 230.0f, 24.0f}, v.pal.fg);
  const Box& tg = v.toggle_btn;
  fill_rr(tg, 12.0f, v.autostart ? v.pal.accent_deep : v.pal.track_off);
  const float kx = v.autostart ? tg.x + tg.w - 12.0f : tg.x + 12.0f;
  fill_circle(kx, tg.y + tg.h / 2, 9.0f, v.pal.knob);
  line(36.0f, 338.5f, 344.0f, 338.5f, v.pal.divider, 1.0f);
  Rgba wfill = v.pal.btn;
  if (v.pressed == Hit::WakeLog) wfill = v.pal.btn_press;
  else if (v.hover == Hit::WakeLog) wfill = v.pal.btn_hover;
  fill_rr(v.wake_btn, 22.0f, wfill);
  draw_text(v, "Wake log", v.fonts.button.Get(), v.wake_btn, v.pal.fg);
  Rgba fill = v.pal.btn;
  if (v.pressed == Hit::OpenSettings) fill = v.pal.btn_press;
  else if (v.hover == Hit::OpenSettings) fill = v.pal.btn_hover;
  fill_rr(v.open_btn, 22.0f, fill);
  draw_text(v, "Open settings file", v.fonts.button.Get(), v.open_btn, v.pal.fg);
}

void Renderer::draw_bar(View& v, double t) {
  (void)t;
  line(0.0f, kBarDivider, View::kWidth, kBarDivider, v.pal.divider, 1.0f);

  // Start / Stop pill
  const Box& pill = v.start_btn;
  Rgba fill = v.pal.accent_deep;
  if (v.stopping) fill = v.pal.btn;
  else if (v.pressed == Hit::Start) fill = v.pal.accent_press;
  else if (v.hover == Hit::Start) fill = v.pal.accent_hover;
  fill_rr(pill, pill.h / 2, fill);
  const char* label = v.stopping ? "Stopping…" : (v.running ? "Stop" : "Start");
  const Rgba ink = v.stopping ? v.pal.muted : v.pal.on_accent;
  ComPtr<IDWriteTextLayout> lay = text(v, label, v.fonts.button.Get(), pill.w, pill.h, true);
  float tw = 40.0f;
  if (lay) {
    DWRITE_TEXT_METRICS m{};
    if (SUCCEEDED(lay->GetMetrics(&m))) tw = m.width;
  }
  const float group = 12.0f + 10.0f + tw;
  const float x0 = pill.x + (pill.w - group) / 2;
  draw_button_icon_start(Box{x0, pill.y + pill.h / 2 - 6.0f, 12.0f, 12.0f}, v.running, ink);
  if (lay) {
    set_color(ink);
    dc_->DrawTextLayout(D2D1::Point2F(x0 + 22.0f, pill.y), lay.Get(), brush_.Get());
  }

  // round Settings and Quit buttons
  const Box& sb = v.settings_btn;
  Rgba sfill = v.pal.btn;
  if (v.pressed == Hit::Settings) sfill = v.pal.btn_press;
  else if (v.hover == Hit::Settings || v.popover) sfill = v.pal.btn_hover;
  fill_circle(sb.x + sb.w / 2, sb.y + sb.h / 2, sb.w / 2, sfill);
  {
    // a gear: solid body, eight thick teeth, and a hole in the button colour
    const float cx = sb.x + sb.w / 2, cy = sb.y + sb.h / 2;
    fill_circle(cx, cy, 7.6f, v.pal.fg);
    for (int k = 0; k < 8; ++k) {
      const double a = kTau * k / 8.0;
      line(cx + 6.5f * static_cast<float>(std::cos(a)), cy + 6.5f * static_cast<float>(std::sin(a)),
           cx + 10.6f * static_cast<float>(std::cos(a)), cy + 10.6f * static_cast<float>(std::sin(a)), v.pal.fg, 4.2f);
    }
    fill_circle(cx, cy, 3.4f, sfill);
  }

  const Box& qb = v.quit_btn;
  Rgba qfill = v.pal.btn;
  if (v.pressed == Hit::Quit) qfill = v.pal.btn_press;
  else if (v.hover == Hit::Quit) qfill = v.pal.btn_hover;
  fill_circle(qb.x + qb.w / 2, qb.y + qb.h / 2, qb.w / 2, qfill);
  {
    const float cx = qb.x + qb.w / 2, cy = qb.y + qb.h / 2;
    if (ComPtr<ID2D1PathGeometry> g = arc(cx, cy, 8.5f, -50.0f, 230.0f)) {
      set_color(v.pal.fg);
      dc_->DrawGeometry(g.Get(), brush_.Get(), 2.2f, round_.Get());
    }
    line(cx, cy - 10.5f, cx, cy - 1.5f, v.pal.fg, 2.2f);
  }
}

void Renderer::paint(View& v, double t, double dt) {
  if (!ready()) return;
  // cross-fade: every orb animation and the orb colour move toward the current state
  const float k = static_cast<float>(std::min(1.0, dt * 7.0));
  const int target = static_cast<int>(v.presence.orb);
  for (int i = 0; i < 7; ++i) weight_[i] += ((i == target ? 1.0f : 0.0f) - weight_[i]) * k;
  const int mode = v.dark ? 0 : 1;
  const Rgba goal = v.pal.tone[static_cast<int>(v.presence.tone)][mode];
  if (!tone_set_) {
    tone_ = goal;
    tone_set_ = true;
  }
  tone_ = mix(tone_, goal, k);

  const D2D1_COLOR_F transparent = D2D1::ColorF(0, 0, 0, 0);
  dc_->BeginDraw();
  dc_->Clear(&transparent);
  {
    // The background: a dark frosted scrim over the Mica backdrop (Mica shows through at ~10%), or opaque without Mica.
    Rgba scrim = v.pal.bg;
    scrim.a = opaque_ ? 1.0f : 0.90f;
    set_color(scrim);
    dc_->FillRectangle(D2D1::RectF(0, 0, View::kWidth, View::kHeight), brush_.Get());
  }
  glow(120.0f, 40.0f, 230.0f, v.pal.glow_a);
  glow(330.0f, 150.0f, 200.0f, v.pal.glow_b);

  draw_orb(v, t, dt);

  if (v.label) {
    const float lx = 14.0f;
    const float ly = kLabelY - v.label_h / 2;
    const Rgba ink = v.presence.tone == Tone::Amber ? v.pal.amber : (v.presence.tone == Tone::Red ? v.pal.danger : v.pal.fg);
    set_color(ink);
    dc_->DrawTextLayout(D2D1::Point2F(lx, ly), v.label.Get(), brush_.Get());
    fill_circle(kOrbX - v.label_w / 2 - 14.0f, kLabelY, 4.5f, tone_);
  }

  draw_banner(v);
  draw_card(v, t);
  draw_bar(v, t);
  draw_popover(v);

  dc_->EndDraw();
  swap_->Present(0, 0);
  comp_->Commit();
}

}  // namespace max::gui
