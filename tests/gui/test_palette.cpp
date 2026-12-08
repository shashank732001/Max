// Design tokens (src/gui/palette.hpp): text contrast on every surface, worst-case backdrop, flatten, frozen orb tones, no gradients or glows.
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
  INFO("dark " << dark << " glass " << glass);
  CHECK(contrast_of(p.fg, on_card) >= 4.5f);
  CHECK(contrast_of(p.muted, on_card) >= 4.5f);
  CHECK(contrast_of(p.accent, on_card) >= 4.5f);
  CHECK(contrast_of(p.danger, on_card) >= 4.5f);
  CHECK(contrast_of(p.fg, over(p.btn, on_card)) >= 4.5f);
  CHECK(contrast_of(p.muted, over(p.btn, on_card)) >= 4.5f);
  CHECK(contrast_of(p.fg, on_bubble) >= 4.5f);
  CHECK(contrast_of(p.muted, on_bubble) >= 4.5f);
  CHECK(contrast_of(p.accent, on_bubble) >= 4.5f);
  CHECK(contrast_of(p.danger, on_bubble) >= 4.5f);
  // confirming bubble: amber text on an amber tint over the card
  CHECK(contrast_of(p.amber, over(Rgba{p.amber.r, p.amber.g, p.amber.b, 0.14f}, on_card)) >= 4.5f);
  // the settings panel and its rows
  const Rgba on_panel = over(p.pop, base);
  CHECK(contrast_of(p.fg, on_panel) >= 4.5f);
  CHECK(contrast_of(p.muted, on_panel) >= 4.5f);
  CHECK(contrast_of(p.accent, on_panel) >= 4.5f);
  CHECK(contrast_of(p.fg, over(p.btn, on_panel)) >= 4.5f);
  CHECK(contrast_of(p.muted, over(p.btn, on_panel)) >= 4.5f);
  CHECK(contrast_of(p.danger, over(p.btn, on_panel)) >= 4.5f);
  // user bubble and primary button: white text on the solid accent fill, hover and press included
  CHECK(contrast_of(p.on_accent, over(p.user, on_card)) >= 4.5f);
  CHECK(contrast_of(p.on_accent, over(p.accent_deep, on_card)) >= 4.5f);
  CHECK(contrast_of(p.on_accent, over(p.accent_hover, on_card)) >= 4.5f);
  CHECK(contrast_of(p.on_accent, over(p.accent_press, on_card)) >= 4.5f);
  // the amber banner
  const Rgba on_banner = over(p.amber_fill, on_card);
  CHECK(contrast_of(p.amber, on_banner) >= 4.5f);
  CHECK(contrast_of(p.banner_fg, on_banner) >= 4.5f);
  // state disc: white glyphs (speaking bars, thinking arc, confirm dots) on every tone: graphics need 3:1
  for (int i = 0; i < 4; ++i) {
    const Rgba tone = p.tone[i][dark ? 0 : 1];
    CHECK(contrast_of(Rgba{1, 1, 1, 1}, Rgba{tone.r, tone.g, tone.b, 1.0f}) >= 3.0f);
    CHECK(contrast_of(Rgba{tone.r, tone.g, tone.b, 1.0f}, on_card) >= 3.0f);  // the disc and its rings stand out from the card
  }
  CHECK(p.tone[1][dark ? 0 : 1].r != p.tone[0][dark ? 0 : 1].r);  // confirming is told apart from the accent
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

TEST_CASE("palette: no gradients, glows or sheen (flat accent, hairline edges, invisible legacy fields)") {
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
    else CHECK(p.shadow.a <= 0.08f);
  }
}

TEST_CASE("palette: flatten leaves every alpha at 1") {
  for (bool dark : {true, false}) {
    const Palette f = flatten(palette_for(dark));
    for (const Rgba& c : {f.bg, f.fg, f.muted, f.accent, f.btn, f.card, f.card_edge, f.bubble, f.bubble_edge, f.user, f.amber,
                          f.banner_bg, f.danger, f.divider, f.glow_a, f.glow_b, f.pop, f.track_off, f.scrim, f.edge_top, f.edge_bot,
                          f.sheen, f.shadow, f.amber_fill, f.danger_fill, f.focus, f.orb_rim})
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

TEST_CASE("palette: orb tones are frozen (the overlay and dialog read them)") {
  const Palette d = palette_for(true), l = palette_for(false);
  auto rgb = [](int r, int g, int b) { return Rgba{static_cast<float>(r) / 255.0f, static_cast<float>(g) / 255.0f, static_cast<float>(b) / 255.0f, 1.0f}; };
  const Rgba want_dark[4] = {rgb(0, 128, 224), rgb(196, 126, 0), rgb(128, 128, 128), rgb(224, 64, 64)};
  const Rgba want_light[4] = {rgb(0, 103, 192), rgb(157, 93, 0), rgb(110, 110, 110), rgb(196, 43, 28)};
  for (int i = 0; i < 4; ++i) {
    CHECK(d.tone[i][0].r == doctest::Approx(want_dark[i].r));
    CHECK(d.tone[i][0].g == doctest::Approx(want_dark[i].g));
    CHECK(d.tone[i][0].b == doctest::Approx(want_dark[i].b));
    CHECK(l.tone[i][1].r == doctest::Approx(want_light[i].r));
    CHECK(l.tone[i][1].g == doctest::Approx(want_light[i].g));
    CHECK(l.tone[i][1].b == doctest::Approx(want_light[i].b));
  }
}

TEST_CASE("palette: contrast_ratio and over behave") {
  CHECK(contrast_ratio(Rgba{0, 0, 0, 1}, Rgba{1, 1, 1, 1}) == doctest::Approx(21.0f));
  CHECK(contrast_ratio(Rgba{1, 1, 1, 1}, Rgba{1, 1, 1, 1}) == doctest::Approx(1.0f));
  const Rgba half = over(Rgba{1, 1, 1, 0.5f}, Rgba{0, 0, 0, 1});
  CHECK(half.r == doctest::Approx(0.5f));
  CHECK(half.a == doctest::Approx(1.0f));
}
