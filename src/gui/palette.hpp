// Design tokens of the window (docs/UI_REDESIGN_PLAN.md section 1): colours for dark and light, glass or opaque, plus the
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
  bool acrylic = false;         // true: Acrylic behind (live blur, scrim 0.62); false with glass: Mica (scrim 0.74)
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

/// The glass palette (the plan's token table).  `prefs.glass` / `prefs.acrylic` only change the scrim alpha here.
inline Palette palette_for(bool dark, const RenderPrefs& prefs) {
  using detail::rgba;
  Palette p{};
  if (dark) {
    p.bg = rgba(11, 13, 23);
    p.scrim = rgba(11, 13, 23, prefs.glass ? (prefs.acrylic ? 0.62f : 0.74f) : 1.0f);
    p.fg = rgba(242, 244, 250);
    p.muted = rgba(180, 186, 205);
    p.accent = rgba(169, 180, 255);
    p.accent_deep = rgba(79, 95, 232);
    p.accent_b = rgba(123, 79, 224);
    p.accent_hover = detail::lighten(p.accent_deep, 0.08f);
    p.accent_press = detail::darken(p.accent_deep, 0.08f);
    p.on_accent = rgba(255, 255, 255);
    p.btn = rgba(255, 255, 255, 0.09f);
    p.btn_hover = rgba(255, 255, 255, 0.15f);
    p.btn_press = rgba(255, 255, 255, 0.05f);
    p.card = rgba(18, 20, 34, 0.45f);
    p.edge_top = rgba(255, 255, 255, 0.28f);
    p.edge_bot = rgba(255, 255, 255, 0.06f);
    p.card_edge = p.edge_top;
    p.sheen = rgba(255, 255, 255, 0.10f);
    p.bubble = rgba(26, 29, 46, 0.78f);
    p.bubble_edge = p.edge_top;
    p.user = rgba(79, 95, 232);
    p.user_b = rgba(123, 79, 224);
    p.user_edge = rgba(255, 255, 255, 0.10f);
    p.amber = rgba(255, 199, 90);
    p.amber_fill = rgba(43, 34, 16, 0.86f);
    p.banner_bg = p.amber_fill;
    p.banner_fg = rgba(255, 233, 184);
    p.danger = rgba(255, 122, 136);
    p.danger_fill = rgba(245, 92, 104);
    p.divider = rgba(255, 255, 255, 0.10f);
    p.glow_a = rgba(91, 108, 255, 0.30f);
    p.glow_b = rgba(139, 92, 246, 0.22f);
    p.pop = rgba(11, 13, 23, 1.0f);  // opaque: at 0.82/0.94 the chat behind showed through the rows
    p.pop_edge = p.edge_top;
    p.track_off = rgba(255, 255, 255, 0.34f);
    p.knob = rgba(255, 255, 255);
    p.orb_rim = rgba(255, 255, 255, 0.45f);
    p.focus = rgba(169, 180, 255);
    p.shadow = rgba(0, 0, 0, 0.10f);
    p.tone[0][0] = rgba(125, 147, 255);  // accent
    p.tone[1][0] = rgba(255, 184, 61);   // amber
    p.tone[2][0] = rgba(118, 124, 140);  // grey
    p.tone[3][0] = rgba(245, 92, 104);   // red
  } else {
    p.bg = rgba(238, 240, 247);
    p.scrim = rgba(238, 240, 247, prefs.glass ? (prefs.acrylic ? 0.60f : 0.72f) : 1.0f);
    p.fg = rgba(23, 25, 35);
    p.muted = rgba(68, 75, 97);
    p.accent = rgba(51, 66, 194);
    p.accent_deep = rgba(63, 82, 224);
    p.accent_b = rgba(106, 63, 208);
    p.accent_hover = detail::lighten(p.accent_deep, 0.08f);
    p.accent_press = detail::darken(p.accent_deep, 0.08f);
    p.on_accent = rgba(255, 255, 255);
    p.btn = rgba(255, 255, 255, 0.62f);
    p.btn_hover = rgba(255, 255, 255, 0.82f);
    p.btn_press = rgba(255, 255, 255, 0.45f);
    p.card = rgba(255, 255, 255, 0.62f);
    p.edge_top = rgba(255, 255, 255, 0.95f);
    p.edge_bot = rgba(255, 255, 255, 0.55f);
    p.card_edge = p.edge_top;
    p.sheen = rgba(255, 255, 255, 0.55f);
    p.bubble = rgba(255, 255, 255, 0.80f);
    p.bubble_edge = p.edge_top;
    p.user = rgba(63, 82, 224);
    p.user_b = rgba(106, 63, 208);
    p.user_edge = rgba(255, 255, 255, 0.20f);
    p.amber = rgba(122, 75, 0);
    p.amber_fill = rgba(255, 243, 209, 0.94f);
    p.banner_bg = p.amber_fill;
    p.banner_fg = rgba(74, 53, 0);
    p.danger = rgba(163, 24, 42);
    p.danger_fill = rgba(224, 60, 72);
    p.divider = rgba(0, 0, 0, 0.08f);
    p.glow_a = rgba(175, 192, 255, 0.55f);
    p.glow_b = rgba(255, 196, 228, 0.40f);
    p.pop = rgba(238, 240, 247, 1.0f);
    p.pop_edge = p.edge_top;
    p.track_off = rgba(0, 0, 0, 0.22f);
    p.knob = rgba(255, 255, 255);
    p.orb_rim = rgba(255, 255, 255, 0.70f);
    p.focus = rgba(51, 66, 194);
    p.shadow = rgba(26, 32, 64, 0.10f);
    p.tone[0][1] = rgba(74, 99, 240);
    p.tone[1][1] = rgba(236, 152, 12);
    p.tone[2][1] = rgba(150, 156, 170);
    p.tone[3][1] = rgba(224, 60, 72);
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
