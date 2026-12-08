// Design tokens of the window (docs/UI_REDESIGN_PLAN.md section 1): colours for dark and light, over the backdrop or opaque, plus the
// render preferences that choose between them.  Header-only and free of Windows headers so it is unit tested without a display.
// All alphas are straight (non-premultiplied) RGBA over the layer below.
#pragma once
#include <algorithm>
#include <cmath>
#include <initializer_list>

namespace max::gui {

struct Rgba {
  float r, g, b, a;
};

/// What the OS asks for.  The window fills it in (WP-B) and passes it to View::set_prefs.
struct RenderPrefs {
  bool reduced_motion = false;  // OS "Animation effects" off
  bool high_contrast = false;   // OS high-contrast theme on
  bool glass = true;            // false: transparency off or no system backdrop -> opaque surfaces
  bool acrylic = false;         // true: Acrylic behind (live blur, scrim 0.70); false with glass: Mica (scrim 0.74)
};

struct Palette {
  Rgba bg, fg, muted, accent, accent_deep, accent_hover, accent_press, on_accent, btn, btn_hover, btn_press;
  Rgba card, card_edge, bubble, bubble_edge, user, user_edge, amber, banner_bg, banner_fg, danger, divider;
  Rgba glow_a, glow_b, pop, pop_edge, track_off, knob, orb_rim;
  Rgba scrim, edge_top, edge_bot, sheen, user_b, accent_b, focus, shadow, amber_fill, danger_fill;
  Rgba tone[4][2];  // [Tone][0 = dark, 1 = light] orb colour: accent, amber, grey, red
};

namespace detail {
constexpr Rgba rgba(int r, int g, int b, float a = 1.0f) {
  return Rgba{static_cast<float>(r) / 255.0f, static_cast<float>(g) / 255.0f, static_cast<float>(b) / 255.0f, a};
}
inline Rgba lighten(Rgba c, float t) { return Rgba{c.r + (1 - c.r) * t, c.g + (1 - c.g) * t, c.b + (1 - c.b) * t, c.a}; }
inline Rgba darken(Rgba c, float t) { return Rgba{c.r * (1 - t), c.g * (1 - t), c.b * (1 - t), c.a}; }
}  // namespace detail

/// `top` painted over `below` (straight alpha).
inline Rgba over(Rgba top, Rgba below) {
  const float a = top.a + below.a * (1.0f - top.a);
  if (a <= 0.0f) return Rgba{0, 0, 0, 0};
  auto ch = [&](float t, float b) { return (t * top.a + b * below.a * (1.0f - top.a)) / a; };
  return Rgba{ch(top.r, below.r), ch(top.g, below.g), ch(top.b, below.b), a};
}

/// WCAG relative luminance of an opaque colour.
inline float luminance(Rgba c) {
  auto lin = [](float v) { return v <= 0.03928f ? v / 12.92f : std::pow((v + 0.055f) / 1.055f, 2.4f); };
  return 0.2126f * lin(c.r) + 0.7152f * lin(c.g) + 0.0722f * lin(c.b);
}

/// WCAG contrast ratio (1..21) between two opaque colours.
inline float contrast_ratio(Rgba a, Rgba b) {
  const float la = luminance(a), lb = luminance(b);
  return (std::max(la, lb) + 0.05f) / (std::min(la, lb) + 0.05f);
}

/// The restrained palette (docs/UI_REDESIGN_PLAN.md section 1): a neutral graphite ramp over the system backdrop, one blue accent,
/// hairline edges, solid fills.  Legacy gradient / glow / sheen fields are kept for the interface and set flat or fully transparent.
/// `prefs.glass` / `prefs.acrylic` only change the scrim alpha here.
inline Palette palette_for(bool dark, const RenderPrefs& prefs) {
  using detail::rgba;
  Palette p{};
  if (dark) {
    p.bg = rgba(32, 32, 32);
    p.scrim = rgba(32, 32, 32, prefs.glass ? (prefs.acrylic ? 0.70f : 0.74f) : 1.0f);
    p.fg = rgba(245, 245, 245);
    p.muted = rgba(176, 176, 176);
    p.accent = rgba(96, 205, 255);       // accent as text, focus ring, active glyph
    p.accent_deep = rgba(0, 103, 192);   // accent as a fill (white text 5.9:1)
    p.accent_b = p.accent_deep;          // no gradient
    p.accent_hover = detail::lighten(p.accent_deep, 0.08f);
    p.accent_press = detail::darken(p.accent_deep, 0.08f);
    p.on_accent = rgba(255, 255, 255);
    p.btn = rgba(255, 255, 255, 0.06f);
    p.btn_hover = rgba(255, 255, 255, 0.10f);
    p.btn_press = rgba(255, 255, 255, 0.04f);
    p.card = rgba(43, 43, 43, 0.86f);
    p.edge_top = rgba(255, 255, 255, 0.09f);
    p.edge_bot = p.edge_top;
    p.card_edge = p.edge_top;
    p.sheen = rgba(255, 255, 255, 0.0f);
    p.bubble = rgba(56, 56, 56, 0.94f);
    p.bubble_edge = p.edge_top;
    p.user = p.accent_deep;
    p.user_b = p.user;
    p.user_edge = rgba(255, 255, 255, 0.0f);
    p.amber = rgba(252, 225, 0);
    p.amber_fill = rgba(67, 53, 25, 0.94f);
    p.banner_bg = p.amber_fill;
    p.banner_fg = rgba(255, 244, 206);
    p.danger = rgba(255, 153, 164);
    p.danger_fill = rgba(235, 90, 90);
    p.divider = rgba(255, 255, 255, 0.09f);
    p.glow_a = rgba(0, 0, 0, 0.0f);
    p.glow_b = rgba(0, 0, 0, 0.0f);
    p.pop = rgba(44, 44, 44, 1.0f);
    p.pop_edge = p.edge_top;
    p.track_off = rgba(255, 255, 255, 0.40f);
    p.knob = rgba(255, 255, 255);
    p.orb_rim = rgba(255, 255, 255, 0.0f);
    p.focus = p.accent;
    p.shadow = rgba(0, 0, 0, 0.0f);     // dark: depth from surface steps and hairlines, no shadow
    p.tone[0][0] = rgba(0, 128, 224);   // accent (listening, thinking, speaking, idle)
    p.tone[1][0] = rgba(196, 126, 0);   // amber (confirming)
    p.tone[2][0] = rgba(128, 128, 128); // grey (locked, stopped, starting)
    p.tone[3][0] = rgba(224, 64, 64);   // red (error)
  } else {
    p.bg = rgba(243, 243, 243);
    p.scrim = rgba(243, 243, 243, prefs.glass ? (prefs.acrylic ? 0.60f : 0.72f) : 1.0f);
    p.fg = rgba(26, 26, 26);
    p.muted = rgba(90, 90, 90);
    p.accent = rgba(0, 95, 184);
    p.accent_deep = rgba(0, 103, 192);
    p.accent_b = p.accent_deep;
    p.accent_hover = detail::lighten(p.accent_deep, 0.08f);
    p.accent_press = detail::darken(p.accent_deep, 0.08f);
    p.on_accent = rgba(255, 255, 255);
    p.btn = rgba(0, 0, 0, 0.04f);
    p.btn_hover = rgba(0, 0, 0, 0.07f);
    p.btn_press = rgba(0, 0, 0, 0.03f);
    p.card = rgba(255, 255, 255, 0.88f);
    p.edge_top = rgba(0, 0, 0, 0.09f);
    p.edge_bot = p.edge_top;
    p.card_edge = p.edge_top;
    p.sheen = rgba(255, 255, 255, 0.0f);
    p.bubble = rgba(243, 243, 243, 0.96f);
    p.bubble_edge = p.edge_top;
    p.user = p.accent_deep;
    p.user_b = p.user;
    p.user_edge = rgba(0, 0, 0, 0.0f);
    p.amber = rgba(122, 75, 0);
    p.amber_fill = rgba(255, 244, 206, 0.96f);
    p.banner_bg = p.amber_fill;
    p.banner_fg = rgba(74, 53, 0);
    p.danger = rgba(163, 24, 42);
    p.danger_fill = rgba(196, 43, 28);
    p.divider = rgba(0, 0, 0, 0.08f);
    p.glow_a = rgba(0, 0, 0, 0.0f);
    p.glow_b = rgba(0, 0, 0, 0.0f);
    p.pop = rgba(251, 251, 251, 1.0f);
    p.pop_edge = p.edge_top;
    p.track_off = rgba(0, 0, 0, 0.56f);
    p.knob = rgba(255, 255, 255);
    p.orb_rim = rgba(255, 255, 255, 0.0f);
    p.focus = p.accent;
    p.shadow = rgba(0, 0, 0, 0.06f);    // light: one small neutral shadow
    p.tone[0][1] = rgba(0, 103, 192);
    p.tone[1][1] = rgba(157, 93, 0);
    p.tone[2][1] = rgba(110, 110, 110);
    p.tone[3][1] = rgba(196, 43, 28);
  }
  return p;
}

inline Palette palette_for(bool dark) { return palette_for(dark, RenderPrefs{}); }

/// Every translucent fill composited over the opaque `bg` (the "glass off" palette): all alphas become 1.
inline Palette flatten(Palette p) {
  const Rgba base = Rgba{p.bg.r, p.bg.g, p.bg.b, 1.0f};
  auto f = [&](Rgba& c) { c = over(c, base); };
  for (Rgba* c : {&p.bg, &p.fg, &p.muted, &p.accent, &p.accent_deep, &p.accent_hover, &p.accent_press, &p.on_accent, &p.btn,
                  &p.btn_hover, &p.btn_press, &p.card, &p.card_edge, &p.bubble, &p.bubble_edge, &p.user, &p.user_edge, &p.amber,
                  &p.banner_bg, &p.banner_fg, &p.danger, &p.divider, &p.glow_a, &p.glow_b, &p.pop, &p.pop_edge, &p.track_off,
                  &p.knob, &p.orb_rim, &p.scrim, &p.edge_top, &p.edge_bot, &p.sheen, &p.user_b, &p.accent_b, &p.focus, &p.shadow,
                  &p.amber_fill, &p.danger_fill})
    f(*c);
  for (auto& row : p.tone)
    for (Rgba& c : row) f(c);
  return p;
}

/// The system high-contrast colours (GetSysColor); defined in view.cpp so this header needs no Windows headers.
Palette palette_high_contrast();

}  // namespace max::gui
