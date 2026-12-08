// Design tokens (src/gui/palette.hpp): brand tokens, text and glyph contrast on every surface, worst-case backdrop, flatten, frozen orb stops.
#include <doctest/doctest.h>

#include "gui/palette.hpp"

using namespace max::gui;

namespace {

float contrast_of(Rgba ink, Rgba flat_surface) { return contrast_ratio(Rgba{ink.r, ink.g, ink.b, 1.0f}, flat_surface); }

void check_palette(const Palette& p, bool dark, bool glass) {
  // worst case: pure white behind dark glass, pure black behind light glass (no help from the system's own tint)
  const Rgba backdrop = dark ? Rgba{1, 1, 1, 1} : Rgba{0, 0, 0, 1};
  const Rgba base = over(p.scrim, backdrop);
  const Rgba on_card = over(p.card, base);
  const Rgba on_bubble = over(p.bubble, on_card);
  const Rgba flat_bg = Rgba{p.bg.r, p.bg.g, p.bg.b, 1.0f};  // the scrim over nothing: ink / paper
  INFO("dark " << dark << " glass " << glass);
  // text roles on the raised surface, the raised-2 plate, the buttons and the settings panel: 4.5:1
  CHECK(contrast_of(p.fg, on_card) >= 4.5f);
  CHECK(contrast_of(p.muted, on_card) >= 4.5f);
  CHECK(contrast_of(p.accent, on_card) >= 4.5f);  // Max teal as text
  CHECK(contrast_of(p.danger, on_card) >= 4.5f);
  CHECK(contrast_of(p.fg, over(p.btn, on_card)) >= 4.5f);
  CHECK(contrast_of(p.muted, over(p.btn, on_card)) >= 4.5f);
  CHECK(contrast_of(p.fg, on_bubble) >= 4.5f);
  CHECK(contrast_of(p.muted, on_bubble) >= 4.5f);
  // glyphs and UI parts (not text): 3:1
  CHECK(contrast_of(p.accent, on_bubble) >= 3.0f);
  CHECK(contrast_of(p.accent, over(p.btn, on_card)) >= 3.0f);  // the active settings glyph
  CHECK(contrast_of(p.danger, on_bubble) >= 3.0f);
  CHECK(contrast_of(p.danger_fill, over(p.btn, on_card)) >= 3.0f);  // the red Stop glyph on its button
  // the settings panel and its rows
  const Rgba on_panel = over(p.pop, base);
  CHECK(contrast_of(p.fg, on_panel) >= 4.5f);
  CHECK(contrast_of(p.muted, on_panel) >= 4.5f);
  CHECK(contrast_of(p.accent, on_panel) >= 4.5f);
  CHECK(contrast_of(p.fg, over(p.btn, on_panel)) >= 4.5f);
  CHECK(contrast_of(p.muted, over(p.btn, on_panel)) >= 4.5f);
  CHECK(contrast_of(p.danger, on_panel) >= 4.5f);
  // the user's bubble: text on the raised-2 plate (over the card), and its 2 px teal edge against the card
  const Rgba on_user = over(p.user, on_card);
  CHECK(contrast_of(p.fg, on_user) >= 4.5f);
  CHECK(contrast_of(p.muted, on_user) >= 4.5f);
  CHECK(contrast_of(p.user_edge, on_card) >= 3.0f);
  // primary button (Start): ink on teal in dark, white on deep teal in light, hover and press included
  CHECK(contrast_of(p.on_accent, over(p.accent_deep, on_card)) >= 4.5f);
  CHECK(contrast_of(p.on_accent, over(p.accent_hover, on_card)) >= 4.5f);
  CHECK(contrast_of(p.on_accent, over(p.accent_press, on_card)) >= 4.5f);
  // the amber banner and the confirming bubble (both use amber_fill)
  const Rgba on_banner = over(p.amber_fill, on_card);
  CHECK(contrast_of(p.amber, on_banner) >= 4.5f);
  CHECK(contrast_of(p.banner_fg, on_banner) >= 4.5f);
  // the orb: bars and dots (ink) on every sphere body 4.5:1, on its rim 3:1; the rim and the ring colours stand out from the window
  for (int i = 0; i < 4; ++i) {
    const Rgba body = p.orb[i][1], rim = p.orb[i][2], ring = p.tone[i][dark ? 0 : 1];
    CHECK(contrast_of(p.orb_ink, body) >= 4.5f);
    CHECK(contrast_of(p.orb_ink, p.orb[i][0]) >= 4.5f);
    CHECK(contrast_of(p.orb_ink, rim) >= 3.0f);
    CHECK(contrast_of(rim, flat_bg) >= 3.0f);   // the sphere's silhouette on ink or paper
    CHECK(contrast_of(ring, flat_bg) >= 3.0f);  // rings, comet and halo colour
  }
  CHECK(p.tone[1][dark ? 0 : 1].r != p.tone[0][dark ? 0 : 1].r);  // confirming is told apart from teal
  CHECK(p.orb[1][1].r > p.orb[0][1].r);
  // bare label text on the scrim itself
  CHECK(contrast_of(p.fg, base) >= 4.5f);
}

}  // namespace

TEST_CASE("palette: text contrast is at least 4.5:1 (dark and light, glass and flattened)") {
  for (bool dark : {true, false}) {
    for (bool acrylic : {true, false}) {
      RenderPrefs prefs;
      prefs.acrylic = acrylic;
      check_palette(palette_for(dark, prefs), dark, true);
    }
    check_palette(flatten(palette_for(dark)), dark, false);
  }
}

TEST_CASE("palette: legacy gradient / glow fields stay inert, hairlines stay hairlines") {
  for (bool dark : {true, false}) {
    const Palette p = palette_for(dark);
    CHECK(p.accent_b.r == doctest::Approx(p.accent_deep.r));
    CHECK(p.accent_b.g == doctest::Approx(p.accent_deep.g));
    CHECK(p.accent_b.b == doctest::Approx(p.accent_deep.b));
    CHECK(p.user_b.r == doctest::Approx(p.user.r));
    CHECK(p.user_b.g == doctest::Approx(p.user.g));
    CHECK(p.user_b.b == doctest::Approx(p.user.b));
    CHECK(p.edge_top.a == doctest::Approx(p.edge_bot.a));
    CHECK(p.glow_a.a == doctest::Approx(0.0f));
    CHECK(p.glow_b.a == doctest::Approx(0.0f));
    CHECK(p.sheen.a == doctest::Approx(0.0f));
    CHECK(p.orb_rim.a == doctest::Approx(0.0f));
    CHECK(p.edge_top.a <= 0.12f);  // a hairline, not a lit edge
    CHECK(p.divider.a <= 0.12f);
    if (dark) CHECK(p.shadow.a == doctest::Approx(0.0f));  // dark depth comes from surface steps
    else CHECK(p.shadow.a <= 0.08f);                        // light: one soft, short shadow
  }
}

TEST_CASE("palette: brand tokens (shared with the phone)") {
  auto same = [](Rgba c, int r, int g, int b) {
    return doctest::Approx(c.r).epsilon(0.002) == static_cast<float>(r) / 255.0f &&
           doctest::Approx(c.g).epsilon(0.002) == static_cast<float>(g) / 255.0f &&
           doctest::Approx(c.b).epsilon(0.002) == static_cast<float>(b) / 255.0f;
  };
  const Palette d = palette_for(true), l = palette_for(false);
  CHECK(same(d.bg, 0x0E, 0x11, 0x16));
  CHECK(same(d.card, 0x16, 0x1A, 0x21));
  CHECK(same(d.bubble, 0x1D, 0x22, 0x2B));
  CHECK(same(d.fg, 0xEC, 0xEF, 0xF4));
  CHECK(same(d.muted, 0x9A, 0xA3, 0xB2));
  CHECK(same(d.accent, 0x3F, 0xD9, 0xB8));
  CHECK(same(d.accent_deep, 0x19, 0xC2, 0xA0));
  CHECK(same(d.on_accent, 0x0E, 0x11, 0x16));
  CHECK(same(d.amber, 0xF5, 0xA5, 0x24));
  CHECK(same(d.danger, 0xF0, 0x52, 0x4F));
  CHECK(same(l.bg, 0xF6, 0xF4, 0xEF));
  CHECK(same(l.card, 0xFF, 0xFF, 0xFF));
  CHECK(same(l.bubble, 0xEE, 0xEB, 0xE4));
  CHECK(same(l.fg, 0x16, 0x18, 0x1D));
  CHECK(same(l.muted, 0x5E, 0x65, 0x73));
  CHECK(same(l.accent, 0x0A, 0x7F, 0x6A));
  CHECK(same(l.amber, 0x9A, 0x5B, 0x00));
  CHECK(same(l.danger, 0xC4, 0x30, 0x2B));
  CHECK(d.edge_top.a == doctest::Approx(0.08f));
  CHECK(l.edge_top.a == doctest::Approx(0.10f));
}

TEST_CASE("palette: flatten leaves every alpha at 1") {
  for (bool dark : {true, false}) {
    const Palette f = flatten(palette_for(dark));
    for (const Rgba& c : {f.bg, f.fg, f.muted, f.accent, f.btn, f.card, f.card_edge, f.bubble, f.bubble_edge, f.user, f.amber,
                          f.banner_bg, f.danger, f.divider, f.glow_a, f.glow_b, f.pop, f.track_off, f.scrim, f.edge_top, f.edge_bot,
                          f.sheen, f.shadow, f.amber_fill, f.danger_fill, f.focus, f.orb_rim, f.orb_ink, f.user_edge})
      CHECK(c.a == doctest::Approx(1.0f));
    CHECK(f.scrim.r == doctest::Approx(f.bg.r));
  }
}

TEST_CASE("palette: scrim alpha follows the prefs") {
  RenderPrefs acrylic;
  acrylic.acrylic = true;
  RenderPrefs mica;
  RenderPrefs solid;
  solid.glass = false;
  CHECK(palette_for(true, acrylic).scrim.a == doctest::Approx(0.70f));
  CHECK(palette_for(true, mica).scrim.a == doctest::Approx(0.74f));
  CHECK(palette_for(true, solid).scrim.a == doctest::Approx(1.0f));
  CHECK(palette_for(false, acrylic).scrim.a == doctest::Approx(0.60f));
  CHECK(palette_for(false, mica).scrim.a == doctest::Approx(0.72f));
}

TEST_CASE("palette: orb shading stops and ring tones are frozen (the window, the overlay and the mock read them)") {
  const Palette d = palette_for(true), l = palette_for(false);
  auto rgb = [](int r, int g, int b) { return Rgba{static_cast<float>(r) / 255.0f, static_cast<float>(g) / 255.0f, static_cast<float>(b) / 255.0f, 1.0f}; };
  auto eq = [](Rgba a, Rgba b) { return a.r == doctest::Approx(b.r) && a.g == doctest::Approx(b.g) && a.b == doctest::Approx(b.b); };
  const Rgba want_orb[4][3] = {{rgb(0x3F, 0xD9, 0xB8), rgb(0x19, 0xC2, 0xA0), rgb(0x0E, 0x8F, 0x9E)},
                               {rgb(0xFF, 0xC8, 0x5E), rgb(0xF5, 0xA5, 0x24), rgb(0xC7, 0x77, 0x00)},
                               {rgb(0xA9, 0xB1, 0xC0), rgb(0x7D, 0x86, 0x96), rgb(0x59, 0x61, 0x70)},
                               {rgb(0xFF, 0x86, 0x82), rgb(0xF0, 0x52, 0x4F), rgb(0xB8, 0x30, 0x2E)}};
  const Rgba want_dark[4] = {rgb(0x19, 0xC2, 0xA0), rgb(0xF5, 0xA5, 0x24), rgb(0x7D, 0x86, 0x96), rgb(0xF0, 0x52, 0x4F)};
  const Rgba want_light[4] = {rgb(0x0A, 0x7F, 0x6A), rgb(0xC7, 0x77, 0x00), rgb(0x6B, 0x73, 0x82), rgb(0xC4, 0x30, 0x2B)};
  for (int i = 0; i < 4; ++i) {
    CHECK(eq(d.tone[i][0], want_dark[i]));
    CHECK(eq(l.tone[i][1], want_light[i]));
    for (int k = 0; k < 3; ++k) {
      CHECK(eq(d.orb[i][k], want_orb[i][k]));
      CHECK(eq(l.orb[i][k], want_orb[i][k]));
    }
  }
  CHECK(eq(d.orb_ink, rgb(0x0E, 0x11, 0x16)));
}

TEST_CASE("palette: contrast_ratio and over behave") {
  CHECK(contrast_ratio(Rgba{0, 0, 0, 1}, Rgba{1, 1, 1, 1}) == doctest::Approx(21.0f));
  CHECK(contrast_ratio(Rgba{1, 1, 1, 1}, Rgba{1, 1, 1, 1}) == doctest::Approx(1.0f));
  const Rgba half = over(Rgba{1, 1, 1, 0.5f}, Rgba{0, 0, 0, 1});
  CHECK(half.r == doctest::Approx(0.5f));
  CHECK(half.a == doctest::Approx(1.0f));
}
