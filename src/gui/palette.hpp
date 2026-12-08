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
  Rgba tone[4][2];  // [Tone][0 = dark, 1 = light] ring / halo colour: teal, amber, grey, red
  Rgba orb[4][3];   // [Tone][highlight, body, rim] sphere shading stops (same on dark and light)
  Rgba orb_ink;     // bars and dots drawn on the sphere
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

/// The "Max teal" palette (docs/UI_REDESIGN_PLAN.md section 1, revision 3): ink / warm paper surfaces with one signature accent,
/// hairline edges, solid fills.  The orb carries the only gradients (`orb`).  The legacy gradient / glow / sheen fields stay
/// inert (alpha 0 or equal to their flat twin).  `prefs.glass` / `prefs.acrylic` only change the scrim alpha here.
inline Palette palette_for(bool dark, const RenderPrefs& prefs) {
  using detail::rgba;
  Palette p{};
  // The orb's shading stops {highlight, body, rim}; the same on ink and on paper (the sphere carries its own light).
  p.orb[0][0] = rgba(0x3F, 0xD9, 0xB8);  // teal
  p.orb[0][1] = rgba(0x19, 0xC2, 0xA0);
  p.orb[0][2] = rgba(0x0E, 0x8F, 0x9E);
  p.orb[1][0] = rgba(0xFF, 0xC8, 0x5E);  // amber (confirming)
  p.orb[1][1] = rgba(0xF5, 0xA5, 0x24);
  p.orb[1][2] = rgba(0xC7, 0x77, 0x00);
  p.orb[2][0] = rgba(0xA9, 0xB1, 0xC0);  // grey (locked, stopped, starting)
  p.orb[2][1] = rgba(0x7D, 0x86, 0x96);
  p.orb[2][2] = rgba(0x59, 0x61, 0x70);
  p.orb[3][0] = rgba(0xFF, 0x86, 0x82);  // red (error)
  p.orb[3][1] = rgba(0xF0, 0x52, 0x4F);
  p.orb[3][2] = rgba(0xB8, 0x30, 0x2E);
  p.orb_ink = rgba(0x0E, 0x11, 0x16);    // bars and dots on the sphere
  if (dark) {
    p.bg = rgba(0x0E, 0x11, 0x16);       // ink
    p.scrim = rgba(0x0E, 0x11, 0x16, prefs.glass ? (prefs.acrylic ? 0.70f : 0.74f) : 1.0f);
    p.fg = rgba(0xEC, 0xEF, 0xF4);
    p.muted = rgba(0x9A, 0xA3, 0xB2);
    p.accent = rgba(0x3F, 0xD9, 0xB8);       // Max teal as text, focus ring, active glyph
    p.accent_deep = rgba(0x19, 0xC2, 0xA0);  // Max teal as a fill (ink text 8.3:1)
    p.accent_b = p.accent_deep;              // no gradient
    p.accent_hover = detail::lighten(p.accent_deep, 0.10f);
    p.accent_press = detail::darken(p.accent_deep, 0.10f);
    p.on_accent = rgba(0x0E, 0x11, 0x16);
    p.btn = rgba(255, 255, 255, 0.06f);
    p.btn_hover = rgba(255, 255, 255, 0.10f);
    p.btn_press = rgba(255, 255, 255, 0.04f);
    p.card = rgba(0x16, 0x1A, 0x21, 0.90f);  // raised surface
    p.edge_top = rgba(255, 255, 255, 0.08f);
    p.edge_bot = p.edge_top;
    p.card_edge = p.edge_top;
    p.sheen = rgba(255, 255, 255, 0.0f);
    p.bubble = rgba(0x1D, 0x22, 0x2B, 0.96f);  // raised-2: the typing dots' plate
    p.bubble_edge = p.edge_top;
    p.user = rgba(0x1D, 0x22, 0x2B, 0.96f);    // raised-2 bubble with a 2 px teal edge on the speaker's side
    p.user_b = p.user;
    p.user_edge = p.accent_deep;
    p.amber = rgba(0xF5, 0xA5, 0x24);
    p.amber_fill = rgba(0x2A, 0x20, 0x10, 0.96f);
    p.banner_bg = p.amber_fill;
    p.banner_fg = rgba(0xFB, 0xE6, 0xBC);
    p.danger = rgba(0xF0, 0x52, 0x4F);
    p.danger_fill = rgba(0xF0, 0x52, 0x4F);
    p.divider = rgba(255, 255, 255, 0.08f);
    p.glow_a = rgba(0, 0, 0, 0.0f);
    p.glow_b = rgba(0, 0, 0, 0.0f);
    p.pop = rgba(0x16, 0x1A, 0x21, 1.0f);
    p.pop_edge = p.edge_top;
    p.track_off = rgba(255, 255, 255, 0.40f);
    p.knob = rgba(255, 255, 255);
    p.orb_rim = rgba(255, 255, 255, 0.0f);
    p.focus = p.accent;
    p.shadow = rgba(0, 0, 0, 0.0f);     // dark: depth from surface steps and hairlines, no shadow
    p.tone[0][0] = rgba(0x19, 0xC2, 0xA0);  // ring / halo colour: teal (listening, thinking, speaking, idle)
    p.tone[1][0] = rgba(0xF5, 0xA5, 0x24);  // amber (confirming)
    p.tone[2][0] = rgba(0x7D, 0x86, 0x96);  // grey (locked, stopped, starting)
    p.tone[3][0] = rgba(0xF0, 0x52, 0x4F);  // red (error)
  } else {
    p.bg = rgba(0xF6, 0xF4, 0xEF);       // warm paper
    p.scrim = rgba(0xF6, 0xF4, 0xEF, prefs.glass ? (prefs.acrylic ? 0.60f : 0.72f) : 1.0f);
    p.fg = rgba(0x16, 0x18, 0x1D);
    p.muted = rgba(0x5E, 0x65, 0x73);
    p.accent = rgba(0x0A, 0x7F, 0x6A);
    p.accent_deep = rgba(0x0A, 0x7F, 0x6A);  // white text 4.9:1
    p.accent_b = p.accent_deep;
    p.accent_hover = detail::darken(p.accent_deep, 0.08f);  // darker on hover and press: white text keeps its contrast
    p.accent_press = detail::darken(p.accent_deep, 0.16f);
    p.on_accent = rgba(255, 255, 255);
    p.btn = rgba(20, 20, 20, 0.04f);
    p.btn_hover = rgba(20, 20, 20, 0.07f);
    p.btn_press = rgba(20, 20, 20, 0.03f);
    p.card = rgba(255, 255, 255, 0.92f);
    p.edge_top = rgba(20, 20, 20, 0.10f);
    p.edge_bot = p.edge_top;
    p.card_edge = p.edge_top;
    p.sheen = rgba(255, 255, 255, 0.0f);
    p.bubble = rgba(0xEE, 0xEB, 0xE4, 0.98f);
    p.bubble_edge = p.edge_top;
    p.user = rgba(0xEE, 0xEB, 0xE4, 0.98f);
    p.user_b = p.user;
    p.user_edge = p.accent_deep;
    p.amber = rgba(0x9A, 0x5B, 0x00);
    p.amber_fill = rgba(0xFF, 0xF3, 0xDB, 0.96f);
    p.banner_bg = p.amber_fill;
    p.banner_fg = rgba(0x4A, 0x2E, 0x00);
    p.danger = rgba(0xC4, 0x30, 0x2B);
    p.danger_fill = rgba(0xC4, 0x30, 0x2B);
    p.divider = rgba(20, 20, 20, 0.10f);
    p.glow_a = rgba(0, 0, 0, 0.0f);
    p.glow_b = rgba(0, 0, 0, 0.0f);
    p.pop = rgba(255, 255, 255, 1.0f);
    p.pop_edge = p.edge_top;
    p.track_off = rgba(20, 20, 20, 0.56f);
    p.knob = rgba(255, 255, 255);
    p.orb_rim = rgba(255, 255, 255, 0.0f);
    p.focus = p.accent;
    p.shadow = rgba(20, 20, 20, 0.06f);  // light: one soft, short shadow
    p.tone[0][1] = rgba(0x0A, 0x7F, 0x6A);
    p.tone[1][1] = rgba(0xC7, 0x77, 0x00);
    p.tone[2][1] = rgba(0x6B, 0x73, 0x82);
    p.tone[3][1] = rgba(0xC4, 0x30, 0x2B);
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
  for (auto& row : p.orb)
    for (Rgba& c : row) f(c);
  f(p.orb_ink);
  return p;
}

/// The system high-contrast colours (GetSysColor); defined in view.cpp so this header needs no Windows headers.
Palette palette_high_contrast();

}  // namespace max::gui
