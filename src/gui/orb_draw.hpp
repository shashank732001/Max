// The Max orb: one drawing routine shared by the main window (renderer.cpp, R 40) and the overlay (orb_overlay.cpp, R 24), so the
// signature looks the same everywhere.  Header-only, Direct2D only (works on any ID2D1RenderTarget, so the device context and the DC
// render target both fit).  Spec and the exact numbers: docs/UI_REDESIGN_PLAN.md section 1.6; the HTML mock under
// /mnt/project-files/max-ui/desktop-v2/ implements the same math.
//
// Layers, back to front:  halo (active states only, tight) -> state rings (sonar / comet / dashed / speech ring) -> sphere
// (radial shading hi -> body -> rim, edge darkening, bounce light, specular arc) -> bars or dots on the sphere.
// Locked / error: the sphere is flat (body colour, hairline rim), no halo, no motion.
#pragma once
#include <windows.h>
#include <d2d1.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>

#include "gui/palette.hpp"

namespace max::gui::orbdraw {

constexpr double kTau = 6.283185307179586;

/// What to draw.  The weights are the cross-faded Orb animation weights (Orb order: Sleep, Listen, Think, Speak, Confirm, Locked, Error).
struct Look {
  float cx = 0, cy = 0, radius = 40.0f;
  double t = 0;           // seconds
  float alpha = 1.0f;     // everything is multiplied by this (entrance fade)
  float w_sleep = 0, w_listen = 0, w_think = 0, w_speak = 0, w_confirm = 0, w_flat = 0;  // w_flat = locked + error
  Rgba tone{};            // ring / halo / comet colour (cross-faded)
  Rgba hi{}, body{}, rim{};  // sphere shading stops (cross-faded)
  Rgba ink{};             // bars and dots
  bool dark = true;       // dark: bright comet head and stronger halo
  bool reduced = false;   // reduced motion: static variants
};

/// What the routine draws with.
struct Tools {
  ID2D1Factory* factory = nullptr;
  ID2D1RenderTarget* rt = nullptr;
  ID2D1SolidColorBrush* brush = nullptr;
  ID2D1StrokeStyle* round = nullptr;   // round caps
  ID2D1StrokeStyle* flat = nullptr;    // flat caps, solid (comet tail segments; null: round is used)
  ID2D1StrokeStyle* dashed = nullptr;  // dashes {1.3, 4} stroke widths (may be null: the dashed ring is then skipped)
};

/// Pseudo speech envelope in 0..1: a smooth sum of three sines (1.9 Hz, 3.1 Hz, 0.8 Hz).
inline float envelope(double t) {
  const double e = 0.5 + 0.27 * std::sin(kTau * 1.9 * t) + 0.16 * std::sin(kTau * 3.1 * t + 1.3) + 0.09 * std::sin(kTau * 0.8 * t + 0.4);
  return static_cast<float>(std::clamp(e, 0.0, 1.0));
}

/// 0..1 sine with the given period.
inline float wave(double t, double period) { return 0.5f + 0.5f * static_cast<float>(std::sin(kTau * t / period)); }

inline float ease_out_cubic(float f) { return 1.0f - (1.0f - f) * (1.0f - f) * (1.0f - f); }

inline Rgba mix_rgb(Rgba a, Rgba b, float t) { return Rgba{a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t, a.a}; }

struct Stop {
  float pos;
  Rgba c;
  float a;  // alpha of this stop (before the global alpha)
};

inline Microsoft::WRL::ComPtr<ID2D1RadialGradientBrush> radial(ID2D1RenderTarget* rt, D2D1_POINT_2F centre, D2D1_POINT_2F origin, float rad,
                                                               const Stop* st, UINT32 n, float alpha) {
  D2D1_GRADIENT_STOP gs[4];
  const UINT32 count = std::min<UINT32>(n, 4);
  for (UINT32 i = 0; i < count; ++i) gs[i] = D2D1_GRADIENT_STOP{st[i].pos, D2D1::ColorF(st[i].c.r, st[i].c.g, st[i].c.b, st[i].a * alpha)};
  Microsoft::WRL::ComPtr<ID2D1GradientStopCollection> coll;
  Microsoft::WRL::ComPtr<ID2D1RadialGradientBrush> out;
  if (FAILED(rt->CreateGradientStopCollection(gs, count, D2D1_GAMMA_2_2, D2D1_EXTEND_MODE_CLAMP, &coll))) return nullptr;
  if (FAILED(rt->CreateRadialGradientBrush(D2D1::RadialGradientBrushProperties(centre, D2D1::Point2F(origin.x - centre.x, origin.y - centre.y), rad, rad),
                                           coll.Get(), &out)))
    return nullptr;
  return out;
}

/// Open arc of a circle, clockwise on screen from a0 to a1 degrees (0 = 3 o'clock, 270 = 12 o'clock), a1 - a0 < 180.
inline Microsoft::WRL::ComPtr<ID2D1PathGeometry> arc(ID2D1Factory* f, float cx, float cy, float r, float a0, float a1) {
  Microsoft::WRL::ComPtr<ID2D1PathGeometry> g;
  if (!f || FAILED(f->CreatePathGeometry(&g))) return nullptr;
  Microsoft::WRL::ComPtr<ID2D1GeometrySink> sink;
  if (FAILED(g->Open(&sink))) return nullptr;
  auto pt = [&](float deg) {
    const double rad = static_cast<double>(deg) * kTau / 360.0;
    return D2D1::Point2F(cx + r * static_cast<float>(std::cos(rad)), cy + r * static_cast<float>(std::sin(rad)));
  };
  sink->BeginFigure(pt(a0), D2D1_FIGURE_BEGIN_HOLLOW);
  sink->AddArc(D2D1::ArcSegment(pt(a1), D2D1::SizeF(r, r), 0.0f, D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
  sink->EndFigure(D2D1_FIGURE_END_OPEN);
  if (FAILED(sink->Close())) return nullptr;
  return g;
}

inline void draw(const Tools& k, const Look& L) {
  ID2D1RenderTarget* rt = k.rt;
  if (!rt || !k.brush) return;
  const float R = L.radius;
  const float a = L.alpha;
  const bool mot = !L.reduced;
  const D2D1_POINT_2F c = D2D1::Point2F(L.cx, L.cy);
  const float act = std::clamp(L.w_listen + L.w_think + L.w_speak + L.w_confirm, 0.0f, 1.0f);
  const float e = mot ? envelope(L.t) : 0.62f;
  const float breath = mot ? wave(L.t, 4.0) : 0.5f;
  const float flat = std::clamp(L.w_flat, 0.0f, 1.0f);
  const float r = R * (1.0f + 0.02f * breath * L.w_sleep + 0.045f * e * L.w_speak);  // idle 1.00..1.02, speaking surface pulse
  const float bright = 0.10f * L.w_listen + 0.16f * e * L.w_speak;                    // listening slightly brighter, speaking pulses

  auto solid = [&](Rgba col, float alpha_mul) { k.brush->SetColor(D2D1::ColorF(col.r, col.g, col.b, col.a * alpha_mul * a)); };
  auto ring = [&](float rad, Rgba col, float alpha_mul, float width) {
    solid(col, alpha_mul);
    rt->DrawEllipse(D2D1::Ellipse(c, rad, rad), k.brush, width, k.round);
  };
  auto dot = [&](float x, float y, float rad, Rgba col, float alpha_mul) {
    solid(col, alpha_mul);
    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(x, y), rad, rad), k.brush);
  };
  auto stroke_arc = [&](float rad, float a0, float a1, Rgba col, float alpha_mul, float width, ID2D1StrokeStyle* style) {
    if (auto g = arc(k.factory, L.cx, L.cy, rad, a0, a1)) {
      solid(col, alpha_mul);
      rt->DrawGeometry(g.Get(), k.brush, width, style);
    }
  };
  const float hair = std::max(1.0f, 0.03f * R);

  // 1. halo: tight and only while a conversation state is active (listening, thinking, speaking, confirming)
  if (act > 0.01f && flat < 0.99f) {
    const float strength = (L.dark ? 0.28f : 0.20f) * act * (1.0f - flat) * (1.0f + 0.5f * (e - 0.5f) * L.w_speak);
    const float rh = r * 1.45f;
    const Stop st[4] = {{0.0f, L.tone, strength}, {0.69f, L.tone, strength}, {0.8f, L.tone, strength * 0.4f}, {1.0f, L.tone, 0.0f}};
    if (auto br = radial(rt, c, c, rh, st, 4, a)) rt->FillEllipse(D2D1::Ellipse(c, rh, rh), br.Get());
  }

  // 2. listening: two thin rings rippling out from the sphere edge (1.8 s, ease-out, half a period apart)
  if (L.w_listen > 0.01f) {
    if (mot) {
      for (int i = 0; i < 2; ++i) {
        const float f = static_cast<float>(std::fmod(L.t / 1.8 + 0.5 * i, 1.0));
        ring(r * (1.10f + 0.9f * ease_out_cubic(f)), L.tone, 0.55f * std::pow(1.0f - f, 1.3f) * L.w_listen, hair);
      }
    } else {
      ring(r * 1.30f, L.tone, 0.35f * L.w_listen, hair);
    }
  }

  // 3. thinking: a short bright comet with a fading, tapering tail orbiting the sphere (1.2 s per turn)
  if (L.w_think > 0.01f) {
    const float rc = r * 1.20f;
    const float head = mot ? static_cast<float>(std::fmod(L.t * 360.0 / 1.2, 360.0)) : 300.0f;
    const float swell = mot ? 1.0f : 0.7f + 0.3f * wave(L.t, 1.2);
    const float wmax = std::max(1.8f, 0.075f * R);
    const float w = L.w_think * swell;
    const Rgba comet = L.dark ? mix_rgb(L.hi, Rgba{1, 1, 1, 1}, 0.35f) : L.tone;
    ring(rc, L.tone, 0.12f * L.w_think, 1.0f);
    constexpr int kN = 14;
    constexpr float kSpan = 120.0f;
    for (int j = 0; j < kN; ++j) {
      const float f = static_cast<float>(j + 1) / static_cast<float>(kN);
      const float a0 = head - kSpan + kSpan * static_cast<float>(j) / static_cast<float>(kN);
      const float a1 = head - kSpan + kSpan * f + (j + 1 < kN ? 0.8f : 0.0f);
      stroke_arc(rc, a0, a1, comet, 0.9f * std::pow(f, 1.7f) * w, wmax * (0.35f + 0.65f * f), k.flat ? k.flat : k.round);
    }
    const double hr = static_cast<double>(head) * kTau / 360.0;
    const float hx = L.cx + rc * static_cast<float>(std::cos(hr)), hy = L.cy + rc * static_cast<float>(std::sin(hr));
    dot(hx, hy, wmax * 1.6f, L.tone, 0.28f * w);
    dot(hx, hy, wmax * 0.8f, L.dark ? Rgba{1, 1, 1, 1} : mix_rgb(L.tone, Rgba{0, 0, 0, 1}, 0.25f), 0.95f * w);
  }

  // 4. confirming: a faint solid ring and a slowly turning dashed ring (12 s per turn)
  if (L.w_confirm > 0.01f) {
    const float rc = r * 1.28f;
    ring(rc, L.tone, 0.16f * L.w_confirm, 1.0f);
    if (k.dashed) {
      const float wd = std::max(1.2f, 0.04f * R);
      if (mot) rt->SetTransform(D2D1::Matrix3x2F::Rotation(static_cast<float>(std::fmod(L.t * 360.0 / 12.0, 360.0)), c));  // callers draw at identity
      solid(L.tone, 0.9f * L.w_confirm);
      rt->DrawEllipse(D2D1::Ellipse(c, rc, rc), k.brush, wd, k.dashed);
      rt->SetTransform(D2D1::Matrix3x2F::Identity());
    }
  }

  // 5. speaking: a thin ring that breathes with the speech envelope
  if (L.w_speak > 0.01f) ring(r * (1.16f + 0.10f * e), L.tone, (0.28f + 0.30f * e) * L.w_speak, hair);

  // 6. the sphere: shading from the upper left (highlight -> body -> rim), then edge darkening, bounce light and the specular arc
  {
    const Rgba hi = detail::lighten(L.hi, bright), body = detail::lighten(L.body, bright * 0.6f), rim = detail::lighten(L.rim, bright * 0.3f);
    const Stop st[3] = {{0.0f, hi, 1.0f}, {0.38f, body, 1.0f}, {1.0f, rim, 1.0f}};
    const D2D1_POINT_2F origin = D2D1::Point2F(c.x - 0.28f * r, c.y - 0.32f * r);
    if (auto br = radial(rt, c, origin, 1.15f * r, st, 3, a)) rt->FillEllipse(D2D1::Ellipse(c, r, r), br.Get());
    const float shade = 1.0f - flat;
    if (flat > 0.01f) {  // locked / error: the flat variant over the shading
      solid(L.body, flat);
      rt->FillEllipse(D2D1::Ellipse(c, r, r), k.brush);
      ring(r - 0.5f, L.rim, flat, 1.0f);
    }
    if (shade > 0.01f) {
      const Rgba deep = mix_rgb(L.rim, Rgba{0, 0, 0, 1}, 0.45f);
      const Stop edge[2] = {{0.70f, deep, 0.0f}, {1.0f, deep, 0.40f * shade}};
      if (auto br = radial(rt, c, c, r, edge, 2, a)) rt->FillEllipse(D2D1::Ellipse(c, r, r), br.Get());
      const Stop bounce[2] = {{0.0f, L.hi, 0.20f * shade}, {1.0f, L.hi, 0.0f}};
      if (auto br = radial(rt, D2D1::Point2F(c.x + 0.42f * r, c.y + 0.50f * r), D2D1::Point2F(c.x + 0.42f * r, c.y + 0.50f * r), 0.6f * r, bounce, 2, a))
        rt->FillEllipse(D2D1::Ellipse(c, r, r), br.Get());
    }
    const Rgba white{1, 1, 1, 1};
    const float spec = 1.0f - 0.7f * flat;
    stroke_arc(0.80f * r, 205.0f, 255.0f, white, 0.20f * spec, 0.075f * r, k.round);
    stroke_arc(0.80f * r, 214.0f, 248.0f, white, 0.85f * spec, std::max(1.0f, 0.035f * r), k.round);
  }

  // 7. on the sphere: three speech bars (speaking) or three dots (confirming), in ink
  if (L.w_speak > 0.01f) {
    static const float kStored[3] = {0.55f, 0.90f, 0.70f};  // reduced motion: a fixed shape
    static const double kDelay[3] = {0.10, 0.0, 0.20};
    for (int i = 0; i < 3; ++i) {
      const float ei = mot ? envelope(L.t - kDelay[i]) : kStored[i];
      const float h = R * (0.20f + 0.52f * ei) * L.w_speak;
      const float bw = 0.11f * R;
      const float x = L.cx + static_cast<float>(i - 1) * 0.26f * R;
      solid(L.ink, 0.82f * L.w_speak);
      rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(x - bw / 2, L.cy - h / 2, x + bw / 2, L.cy + h / 2), bw / 2, bw / 2), k.brush);
    }
  }
  if (L.w_confirm > 0.01f) {
    for (int i = 0; i < 3; ++i) dot(L.cx + static_cast<float>(i - 1) * 0.26f * R, L.cy, 0.075f * R, L.ink, 0.75f * L.w_confirm);
  }
}

}  // namespace max::gui::orbdraw
