// Design tokens (src/gui/palette.hpp): text contrast on every surface, worst-case backdrop, flatten, frozen orb tones.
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
  CHECK(contrast_of(p.fg, on_bubble) >= 4.5f);
  CHECK(contrast_of(p.muted, on_bubble) >= 4.5f);
  CHECK(contrast_of(p.danger, on_bubble) >= 4.5f);
  // the settings panel and its rows
  const Rgba on_panel = over(p.pop, base);
  CHECK(contrast_of(p.fg, over(p.btn, on_panel)) >= 4.5f);
  CHECK(contrast_of(p.muted, over(p.btn, on_panel)) >= 4.5f);
  // user bubble: white text on both ends of the gradient
  CHECK(contrast_of(p.on_accent, over(p.user, on_card)) >= 4.5f);
  CHECK(contrast_of(p.on_accent, over(p.user_b, on_card)) >= 4.5f);
  // the amber banner
  const Rgba on_banner = over(p.amber_fill, on_card);
  CHECK(contrast_of(p.amber, on_banner) >= 4.5f);
  CHECK(contrast_of(p.banner_fg, on_banner) >= 4.5f);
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
  CHECK(palette_for(true, acrylic).scrim.a == doctest::Approx(0.62f));
  CHECK(palette_for(true, mica).scrim.a == doctest::Approx(0.74f));
  CHECK(palette_for(true, solid).scrim.a == doctest::Approx(1.0f));
  CHECK(palette_for(false, acrylic).scrim.a == doctest::Approx(0.60f));
  CHECK(palette_for(false, mica).scrim.a == doctest::Approx(0.72f));
}

TEST_CASE("palette: orb tones are frozen (the overlay and dialog read them)") {
  const Palette d = palette_for(true), l = palette_for(false);
  auto rgb = [](int r, int g, int b) { return Rgba{static_cast<float>(r) / 255.0f, static_cast<float>(g) / 255.0f, static_cast<float>(b) / 255.0f, 1.0f}; };
  const Rgba want_dark[4] = {rgb(125, 147, 255), rgb(255, 184, 61), rgb(118, 124, 140), rgb(245, 92, 104)};
  const Rgba want_light[4] = {rgb(74, 99, 240), rgb(236, 152, 12), rgb(150, 156, 170), rgb(224, 60, 72)};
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
