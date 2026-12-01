# Max UI redesign: premium glass (Acrylic + Direct2D), plan

Scope: `src/gui` only. Keep the system caption (coloured through DWM); no frameless window. Two work packages (WP-A, WP-B) edit **disjoint files** and meet at one interface (section 2).

## 0. Design sources used (ui-ux-pro-max v2.15.0, `scripts/search.py`)

| Query (domain) | Used for |
|---|---|
| `glassmorphism dark liquid glass` (style) -> `liquid-glass` | Glass only on controls and panels, content on its own layer, colour used sparingly, **must honour reduced transparency and reduced motion**, verify 4.5:1 text contrast, solid fallback |
| `AI voice assistant desktop` (--design-system) | Returned Minimalism/Swiss + Inter ("dark, cinematic, premium, AI dashboards") + "recording red + waveform blue" note. I kept the type direction (clean grotesque) and the red/blue semantics, but overrode the style: the owner asked for glass |
| `glass dark` / color | "Podcast Platform: dark audio + warm accent" (deep navy base #0F0F23, warm amber accent, destructive #EF4444) and "Spatial OS: glass white + blue": the basis for indigo/violet accent + amber confirm + red danger |
| `modern clean assistant` / typography | DM Sans, "Premium Sans"; Inter. Not bundled: Segoe UI Variable (Win11 native, same grotesque family, free in DirectWrite, no asset) is used. Hierarchy and weights follow the pairing notes |
| `reduced motion easing duration` (ux) | Reduced Motion (High): honour the OS setting. Duration Timing: duration scales with distance and complexity; one duration for everything is an anti-pattern. Exit faster than enter (quick-reference 7) |
| quick-reference priorities 1, 2, 6, 7 | Contrast 4.5:1, visible focus, 44 px targets (buttons here are 46-48), semantic tokens not raw hex, no instant 0 ms state changes |

Contrast ratios below were computed (WCAG relative luminance) against a **worst-case backdrop**: pure white behind dark glass, pure black behind light glass, with no help from DWM's own tint.

## 1. Design tokens

### 1.1 Colour (dark / light). All alpha values are straight (non-premultiplied) RGBA over the layer below.

| Token | Dark | Light | Notes |
|---|---|---|---|
| `scrim` (window tint over the backdrop) | #0B0D17 @ 0.62 Acrylic, 0.74 Mica, 1.0 solid | #EEF0F7 @ 0.60 / 0.72 / 1.0 | replaces the 0.90 scrim that hid the backdrop |
| `glow_a` / `glow_b` (ambient blobs) | #5B6CFF @ 0.30 / #8B5CF6 @ 0.22 | #AFC0FF @ 0.55 / #FFC4E4 @ 0.40 | slow drift, see 4.1 |
| `card` glass fill | #121422 @ 0.45 | #FFFFFF @ 0.62 | darkening glass in dark mode keeps text legible |
| `edge_top` / `edge_bot` (hairline gradient) | white @ 0.28 / 0.06 | white @ 0.95 / 0.55 (+ 1 px #0000 0.06 outer) | the specular "lit edge" |
| `sheen` (top highlight gradient, 0 -> 40 % height) | white @ 0.10 -> 0 | white @ 0.55 -> 0 | |
| `bubble` (Max) fill / edge | #1A1D2E @ 0.78 / edge_top | #FFFFFF @ 0.80 / edge_top | |
| `user` bubble gradient (left -> right) | #4F5FE8 -> #7B4FE0 | #3F52E0 -> #6A3FD0 | white text: 5.08 / 5.20 dark, 6.01 / 6.49 light |
| `accent` (text, ring, link) | #A9B4FF | #3342C2 | 5.00 on card dark worst case, 5.29 light |
| `accent_a/b` (button gradient) | #4F5FE8 / #7B4FE0 | #3F52E0 / #6A3FD0 | hover +8 % lightness, press -8 % |
| `fg` | #F2F4FA | #171923 | 8.96 on card (worst), 11.91 light |
| `muted` (only on plates, never free on the scrim) | #B4BACD | #444B61 | 5.09 on card worst, 5.89 light |
| `amber` (text/icon) / `amber_fill` | #FFC75A / #2B2210 @ 0.86 | #7A4B00 / #FFF3D1 @ 0.94 | banner: 8.9 amber on fill, 11.5 body text (#FFE9B8); light 6.35 / 9.99 (#4A3500) |
| `danger` (text) / `danger_fill` (orb) | #FF7A88 / #F55C68 | #A3182A / #E03C48 | dark 5.22 on bubble |
| `track_off` | white @ 0.34 + 1 px white @ 0.50 | #0000 @ 0.22 + 1 px #0000 @ 0.45 | verify >= 3:1 on the screenshot |
| `shadow` | black @ 0.10 / 0.06 / 0.03 (3 layers) | #1A2040 @ 0.10 / 0.06 / 0.03 | see 3.1 |
| `focus` ring | #A9B4FF, 2 px, 2 px offset | #3342C2 | |
| High contrast | from `GetSysColor`: bg WINDOW, fg/muted WINDOWTEXT, accent HOTLIGHT, button face BTNFACE, on_accent HIGHLIGHTTEXT | same | 2 px WINDOWTEXT edges, no gradients, no blur, no shadow, no glow |

Opaque ("glass off") palette = every translucent fill composited over the opaque `bg` (`flatten()`); scrim alpha 1.0.

### 1.2 Radii and spacing
Radii: 8 (rows, small), 12 (toggle track uses h/2), 18 (bubbles; tail corner 6), 24 (cards, panels, pills use h/2), full (circle buttons).
Spacing (DIP): 4, 8, 12, 16, 20, 24. Card inner pad 12 (kept), bubble pad 14 x 10 (kept), gaps 10/8 (kept: layout code unchanged).

### 1.3 Typography (DirectWrite, Segoe UI Variable, fall back to Segoe UI)
| Role | Family | Size / weight | Use |
|---|---|---|---|
| title | Segoe UI Variable **Display** | 20 / 600 | state label, "Settings" |
| body | Variable **Text** | 14.5 / 400, uniform line 20 | bubbles |
| button | Text | 15 / 600 | |
| banner | Text | 15 / 600 | |
| small | Variable **Small** | 12.5 / 400 | system lines, row sublabels |
| hint | Small | 12 / 400 | |
| caption | Small | 11 / 600, +0.8 DIP tracking (`IDWriteTextLayout1::SetCharacterSpacing`), UPPERCASE | "MAX IS ASKING", "GENERAL" |
Icons: **Segoe Fluent Icons** glyphs (Settings E713, Power E7E8, Close E711, Chevron E76C, Play E768, Stop E71A) from the same DWrite collection, fallback "Segoe MDL2 Assets", then the existing hand-drawn gear/power.

### 1.4 Motion tokens
| Token | Value |
|---|---|
| ease-out (enter) | cubic-bezier(0.22, 1, 0.36, 1) |
| ease-in-out | cubic-bezier(0.65, 0, 0.35, 1) |
| hover/press | 140 ms ease-out in, 200 ms out, `k = 1 - exp(-dt * 18)` (frame-rate independent) |
| press scale | 0.98 about centre, 80 ms |
| toggle knob | 180 ms ease-out |
| panel in / out | 320 ms ease-out / 220 ms ease-in-out (exit faster) |
| bubble entrance | 180 ms: alpha 0 -> 1, rise 6 DIP |
| banner entrance | 240 ms: alpha + rise 8 DIP |
| orb state cross-fade | weights `k = 1 - exp(-dt * 9)` (~250 ms), tone same |

## 2. Interface between the packages (frozen)

Owner: **WP-A** (`src/gui/palette.hpp`, new, header-only, no Windows headers; included by `view.hpp`). WP-B only consumes it.

```cpp
// src/gui/palette.hpp  (namespace max::gui)
struct RenderPrefs {
  bool reduced_motion = false;  // OS "Animation effects" off
  bool high_contrast  = false;  // OS high-contrast theme on
  bool glass          = true;   // false: transparency off or no system backdrop -> opaque surfaces
  bool acrylic        = false;  // true: Acrylic behind (live blur, scrim 0.62); false with glass: Mica (scrim 0.74)
};
```
WP-A also provides, in `view.hpp` (all existing names and meanings are kept; additions only):
- `View::prefs` (public member, `RenderPrefs`) and `void View::set_prefs(const RenderPrefs&)` (rebuilds `pal`, schedules an immediate repaint state; does not paint).
- `Palette palette_for(bool dark)` stays (dialog and overlay call it; returns the glass palette) and `Palette palette_for(bool dark, const RenderPrefs&)` is added. `Palette::tone[][]`, `amber`, `orb_rim`, `fg`, `muted`, `accent`, `accent_deep`, `pop`, `btn*` keep their names and are never removed.
- `int Renderer::next_frame_ms(const View&) const` (renderer.hpp): returns **0** (no timer: nothing is moving), **16** (any transition running or the orb is listening/thinking/speaking/confirming), **33** (idle breathing only). With `reduced_motion` it is 0 whenever settled.
- `Renderer::set_opaque_background(bool)` stays as a no-op shim so WP-B compiles either way; opacity now comes from `View::prefs.glass`.
- `enum class Hit` is **unchanged** (scrim click returns `Hit::None`, panel close returns `Hit::Settings`, row/toggle hits keep their names), so `MaxWindow::action` compiles untouched.

WP-B does not need anything else from WP-A. WP-A's first 10 minutes land `palette.hpp` + the `View` / `Renderer` declarations (stubs are fine); WP-B starts with `prompt_dialog.cpp` and `orb_overlay.cpp`, which need none of it.

## 3. Visual specs (apply to both the main window and, where noted, the overlay)

### 3.1 Glass recipe `Renderer::draw_glass(Box, radius, Kind)` (Kind: Card, Plate, Panel, Pill)
1. Shadow (glass on, not HC): three `fill_rr` expanded by 2 / 6 / 12 DIP, offset y +4, token `shadow` alphas. No effect graph, no blur bitmap.
2. Fill with the kind's tint.
3. Sheen: vertical linear-gradient brush (cached, `SetStartPoint/EndPoint` per use), clipped by the rounded rect fill itself (fill the same rr with the gradient brush).
4. Hairline: 1 px stroke with a linear gradient `edge_top -> edge_bot` (cached brush).
5. HC: steps 1, 3 skipped, edge 2 px solid `fg`, fill `bg`.
Only Card, Panel, buttons and bubbles are glass; the state label and orb sit directly on the scrim (liquid-glass rule: content layer separate from control layer).

### 3.2 Orb (centre 190,88; R 40; geometry unchanged so layout is untouched)
Always: layered glow (cached A8 mask, 4.4), sphere radial gradient (hi = tone mixed 45 % white, mid = tone, lo = tone mixed 30 % black, light at -0.25r,-0.3r), a second hue stop shifting toward violet (#7B4FE0 mixed 35 %) on the lower right, **specular** (small white radial @0.55 at -0.30r,-0.38r, 0.34r radius), bottom bounce light (white @0.12 at +0.7r), rim stroke gradient (white @0.45 top -> 0 bottom). Cross-fade between states as 1.4.

| State | Motion | Timings / easing |
|---|---|---|
| idle (Sleep) | scale 1 + 0.025 breath, glow alpha 0.22 -> 0.30 | 4.0 s sine in-out |
| listening | scale 1 + 0.05 pulse; two ripple rings radius +34, alpha 0.5 -> 0, stroke 1.5; glow brighter (0.40) | pulse 1.4 s sine; ripple 1.6 s ease-out, 0.8 s phase offset |
| thinking | comet arc at r+9, 2.5 px: head 110 deg full alpha plus two trailing segments (70 deg @0.5, 35 deg @0.2); specular orbits 0.18r | arc 1.2 s linear 360 deg; specular 3.2 s |
| speaking | 9 bars, width 3.2, round caps, per-bar fixed phase `sin(t*(5+1.9i)+1.7i)`, amplitude smoothed attack 80 ms / release 220 ms; sphere breath +2 % | bars as now; breath 0.9 s |
| confirming | amber tone; ring r+10, alpha 0.45 <-> 1.0; dashed ring (2,6) rotating; 9 dots | ring 1.8 s ease-in-out; dashes 12 s linear |
| error / stopped | grey or red tone, no animation, glow 0.10 | static |
Reduced motion: no scale breath, no ripples (one static ring @0.35), thinking = arc fixed at 270 deg plus a 1.2 s opacity swell (0.7 <-> 1), speaking = bars fixed at a stored shape, confirming static; cross-fades 120 ms. High contrast: flat disk `accent` with 2 px `fg` outline, state shown by the label and a glyph, no glow.

### 3.3 Card, bubbles, buttons, toggle
- Card (352 wide, radius 24, glass Kind Card), scrollbar 3 px `muted` @0.55 appearing on scroll, fading after 900 ms (alpha only).
- Bubbles: radius 18 with the speaker-side corner 6 (cached `ID2D1PathGeometry` per quantised (w,h,side), translated with `SetTransform`; cache cleared on device reset). Max = `bubble` plate. User = accent gradient + sheen + white text. Confirm = amber 0.14 fill, amber 0.55 edge. System lines: `muted`, centred, 12.5.
- Typing dots: 3 dots, 1.2 s, 0.15 s stagger, offset +/-1.6 and alpha 0.45 -> 1. Reduced: alpha only.
- Start pill (46 h, radius 23): not running = accent gradient horizontal, inner top sheen, accent glow shadow below (2 layers @0.30/0.14); running = neutral glass pill with a danger-coloured stop square (semantic: red = stop); stopping = muted. Hover brighten 8 %, 1 px lift; press 0.98. Focus ring when reached by keyboard (WP-B Tab, see 5.8).
- Round buttons Settings and Quit (46): glass Plate circle, Fluent glyphs 18 px; Settings shows an active tint (accent @0.22) while the panel is open.
- Toggle 48 x 28 (track h/2), knob 22 white with 1 px shadow, on = accent gradient, off = `track_off`; knob x eased 180 ms.

### 3.4 Settings as a full slide-over (no clipping)
Replaces the popover. Panel box (window coords, at rest): `popover_box = {40, 0, 364, 472}` clipped to the client, left corners radius 24, Kind Panel (stronger: fill bg @0.82 dark / 0.88 light so rows stay legible), shadow cast to the left. Everything above the bottom bar is covered, the bar stays usable (Start works, the gear is active). Slides in from x = +380 with the panel curve in 1.4; a left-edge scrim (black @0.35 * t over the whole area above the bar) peeks 40 DIP and a click on it closes (`Hit::None`).
Rests (all view boxes rewritten in `View::create`):
- header: title "Settings" (Display 20/600) at (64,20); close circle 36 at (324,16), glyph E711, hit = `settings_btn`-equivalent via `Hit::Settings` (the bar gear is the other hit; both toggle).
- caption "GENERAL" (64,72); group A rounded 18 at {56,92,308,64}: "Start with Windows" body at (72,100) + sublabel "Launch Max when you sign in" small muted at (72,122); toggle at `toggle_btn = {300,106,48,28}`.
- caption "DIAGNOSTICS" (64,176); group B at {56,196,308,112} with a hairline at y=252: `wake_btn = {56,196,308,56}` "Wake log" + chevron; `open_btn = {56,252,308,56}` "Open settings file" + chevron. Row hover white @0.06, press @0.10.
- Escape closes (WP-B `WM_KEYDOWN`).
`hit_test` is unchanged in shape (panel boxes tested only when `popover`), so a panel that is still sliding uses the resting boxes: acceptable for 320 ms.
Reduced motion: 120 ms cross-fade instead of the slide.

### 3.5 Confirm banner
Amber glass (Kind Card tinted with `amber_fill`), radius 24, 1 px amber @0.45 hairline, a 3 DIP left accent is **not** used (avoid side-stripe clichés); a pulsing amber dot (1.6 s, static when reduced) before the caption, prompt 15/600 in `banner_fg`, hint "Answer out loud, there is no button for this." in 12 amber. Entrance per 1.4 (the card below still snaps to its new top: layout is not animated, a known limit). Text and boxes unchanged in `layout_banner` except fonts.

### 3.6 Background (`Renderer::paint`)
`Clear(transparent)`, fill scrim (alpha by prefs: Acrylic 0.62, Mica 0.74, solid 1.0), two ambient blobs through the cached glow mask, drift +/-14 DIP over 24 s sine (off when reduced, static position), then orb, label, banner, card, bar, panel. DwmExtendFrame stays, so the caption shows the same backdrop.

### 3.7 Passphrase dialog (keep the Win32 classic window and the "Show while typing" checkbox)
Opaque (a dialog needs a stable, readable surface), themed with DWM and owner-draw. Local colours (do not depend on WP-A): dark sheet #1B1E2E, field #12141F, border #2C3047, text #F2F4FA, muted #B4BACD, accent #4F5FE8 / press #3F4CC8, focus #A9B4FF; light sheet #F6F7FB, field #FFFFFF, border #CDD2E3, text #171923, accent #3F52E0.
- DWM: `DWMWA_USE_IMMERSIVE_DARK_MODE`, `DWMWA_WINDOW_CORNER_PREFERENCE = ROUND`, `DWMWA_CAPTION_COLOR` = sheet, `DWMWA_TEXT_COLOR`, new `DWMWA_BORDER_COLOR (34)` = border. Keep the title text set explicitly.
- Size 360 x 176. Label Variable Text 15 / 600 at (24,20). Field: drop `WS_BORDER`; the edit is inset 10 DIP inside a rounded (radius 12) container drawn in `WM_PAINT` of the dialog (fill `field`, 1 px border, **2 px focus ring** in `focus` when the edit has focus; `EN_SETFOCUS/KILLFOCUS` invalidate the container). Container {24,48,312,40}, edit {34,57,292,22}.
- "Show while typing": owner-drawn (`BS_OWNERDRAW`, still `kIdShow`) switch 40 x 22 + label, because `BM_GETCHECK` no longer applies keep a `bool show_on` in `DialogState` flipped on click/Space; `toggle_show` reads it. Row at y=100.
- Buttons Cancel / OK: pills 36 h at y=128 (Cancel {132,128,96,36}, OK {240,128,96,36}), OK = accent fill white text, Cancel = border outline + text; hover (track `ODS_HOTLIGHT` through `WM_MOUSEMOVE` + `TME_LEAVE` subclass), press, and a **2 px focus ring** when `ODS_FOCUS`. Antialiased edges: draw the pill with GDI+ is avoided; use `RoundRect` on a DC with `SetGraphicsMode`-free approach is aliased, so render each button to a 4x supersampled `CreateDIBSection` and `StretchBlt(HALFTONE)`, or (simpler, used here) draw it with a tiny D2D `ID2D1DCRenderTarget` (the overlay already does this), one factory kept in `DialogState`.
- Font: fix `make_font` to pixels: `-MulDiv(15, dpi, 96)` (it was points, ~19 px).
- Behaviour that must not change: Enter = OK, Esc = Cancel, copy/cut blocked for a passphrase, `take_answer` wiping, `cancel_open_prompt_dialog`.
- HC: system colours (`COLOR_WINDOW`, `COLOR_WINDOWTEXT`, `COLOR_HIGHLIGHT`) and 2 px WINDOWTEXT borders.
- Reduced motion: n/a (no animation).

### 3.8 OrbOverlay restyle (GDI `UpdateLayeredWindow`, per-pixel alpha: real blur-behind is not possible here, so the glass is faked on the pill and opaque enough to read on any wallpaper)
- Orb: same layered look as 3.2 (glow mask, sphere, specular, rim), duplicated locally with R 24 (a shared `orb_draw.hpp` is a later refactor, not now).
- Subtitle pill: radius `min(20, h/2)`, fill dark #0F1119 @0.84 / light #FBFBFE @0.90 (>= 11:1 over white or black), top sheen, hairline gradient, three-layer soft shadow below (the layered bitmap is 190 DIP tall, there is room), text Variable Text 15.5 / 500 (`DWRITE_FONT_WEIGHT_MEDIUM`), amber text for confirmations (#FFC75A dark, #7A4B00 light).
- Slide-in 0.38 s -> keep, but easing becomes ease-out-quint (1.4) and slide-out 0.26 s ease-in-out; reduced motion: no translation, 120 ms alpha fade.
- Timer: 16 ms only while a slide/fade/subtitle move or an animated state runs; when reduced and settled, repaint on state changes only (kill the timer).
- Interface: `void OrbOverlay::set_prefs(bool reduced_motion, bool high_contrast)` (declared in orb_overlay.hpp, WP-B). HC: flat disk + 2 px outline, opaque pill with system colours.

## 4. Renderer internals (WP-A)

### 4.1 Cached resources
- `glow_mask_`: one `ID2D1Bitmap1` 256 x 256 `DXGI_FORMAT_A8_UNORM`, premultiplied, alpha `a(r) = (1 - smoothstep(0,1,r))^1.5` (no banding). Created in `Renderer::create` and rebuilt in `make_target` after a device-lost. Draw any tint with `dc_->FillOpacityMask(glow_mask_.Get(), brush_.Get(), &dest, &src)`. If creation fails, keep the old `glow()` gradient code as fallback.
- Cached linear gradient brushes (sheen, hairline, accent) and the `ID2D1Factory` path geometries (gear fallback, bubble outlines) in a small map; cleared on `D2DERR_RECREATE_TARGET`.
- Per frame we no longer create gradient stop collections for glows (currently 8 allocations per frame); only the orb sphere gradient (tone moves) is created per frame.
- Handle `EndDraw() == D2DERR_RECREATE_TARGET`: drop all cached device resources, recreate target (the current code ignores it).

### 4.2 Animation state (owned by Renderer, driven by View targets)
`hover_t_[9]` per `Hit`, `press_t_`, `toggle_t_`, `panel_t_`, `banner_t_`, per-item `born` (`mutable double` added to `Item`), scrollbar fade. `next_frame_ms` is derived from these plus the orb state and `View::prefs.reduced_motion`. `paint` stays the single entry; hover changes in `max_window.cpp` still call `paint_now()`.

## 5. Work packages

### WP-A: tokens, painting, layout (files: `src/gui/palette.hpp` NEW, `view.hpp`, `view.cpp`, `renderer.hpp`, `renderer.cpp`, `tests/gui/CMakeLists.txt`, `tests/gui/test_palette.cpp` NEW)
Functions and exact changes:
1. `palette.hpp`: `Rgba`, `Palette` (existing fields + `scrim`, `edge_top`, `edge_bot`, `sheen`, `user_b`, `accent_b`, `focus`, `shadow`, `amber_fill`, `danger_fill`), `RenderPrefs`, `palette_for(bool)`, `palette_for(bool, RenderPrefs)`, `flatten(Palette)`, `palette_high_contrast()` (reads `GetSysColor`; only this function includes `<windows.h>` behind `#ifdef _WIN32` so tests do not need it), `over()`, `contrast_ratio()`. Move the dark and light tables from `view.cpp::palette_for` into it with the values in 1.1. `view.hpp` includes it and drops the duplicated definitions.
2. `view.hpp/.cpp`: add `prefs`, `set_prefs`; `Item::born`; `View::create`: new fonts (1.3 incl. `small_text`/`caption` families, `IDWriteTextLayout1` letter-spacing on captions, uniform line spacing 20 for body), icon format (`icons`), rewritten boxes for the panel (3.4), `kBubbleMaxW` re-derived from the new body size; `set_dark` calls the prefs-aware `palette_for`; `layout_banner` fonts only.
3. `renderer.hpp/.cpp`: `draw_glass`, `draw_orb` (3.2), `draw_bubble` (geometry cache, gradient user bubble, entrance), `draw_card`, `draw_banner`, `draw_bar` (new pill states, Fluent glyphs, fallback to the old hand-drawn gear if the icon font is missing), `draw_popover` becomes `draw_panel` (3.4; keep the name `draw_popover` as a thin caller to limit the header diff), `paint` (3.6, animation state, `D2DERR_RECREATE_TARGET`), `next_frame_ms`, `glow()` -> mask version, `set_opaque_background` shim, high-contrast path in every draw function (flat, 2 px edges).
4. `tests/gui`: `test_palette.cpp` (doctest, header-only `palette.hpp`): for dark and light, glass and flattened, composite `fg`, `muted` over `bubble` over `card` over `scrim` over worst-case backdrop and assert `contrast_ratio >= 4.5`; user bubble text >= 4.5; `flatten` has all alphas == 1; `palette_for(true).tone` unchanged vs the old values (guards WP-B). Add the file to `add_executable(max_gui_tests ...)`.

Acceptance:
- `cmd /c .\build.bat test` from PowerShell in the repo: warning-free (`/W4 /WX`), `max_gui_tests` and the other tests pass.
- Screenshots: `powershell -NoProfile -ExecutionPolicy Bypass -File scripts\gui_capture.ps1 -Exe build\bin\MaxApp.exe` (the existing `--demo` harness: captures idle, listening, thinking, speaking, confirming, settings, passphrase to `docs\ui\`). Compare against the 8 existing `docs\ui\gui-*.png`: no clipped settings rows (settings capture shows all three rows and both captions), banner readable, orb specular visible.
- Run once with Windows "Transparency effects" off, "Animation effects" off and a high-contrast theme: the window is opaque / static / flat respectively (WP-B supplies the prefs; until it lands set `view_.prefs` by hand in a local build).
- Frame cost: with PresentMon-less check, `next_frame_ms` is 0 in a stopped state with reduced motion (log it once per change).

### WP-B: window integration, dialog, overlay (files: `max_window.cpp`, `max_window.hpp`, `prompt_dialog.cpp`, `orb_overlay.cpp`, `orb_overlay.hpp`, `orb_preview.cpp` only if flags are added)
1. `max_window.cpp`
   - Defines: `DWMSBT_NONE 1`, `DWMSBT_TRANSIENTWINDOW 3`, `DWMWA_CAPTION_COLOR 35`, `DWMWA_TEXT_COLOR 36`, `DWMWA_BORDER_COLOR 34`, `DWMWA_COLOR_DEFAULT 0xFFFFFFFF`.
   - `RenderPrefs read_prefs()`: `high_contrast` = `SystemParametersInfoW(SPI_GETHIGHCONTRAST)` with `HCF_HIGHCONTRASTON`; `reduced_motion` = `!SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION)`; transparency = HKCU `...\Themes\Personalize\EnableTransparency` (DWORD, default 1).
   - `Backdrop apply_backdrop(HWND, bool dark, const RenderPrefs&, const std::string& want)`: dark-mode attr; round corners; if `high_contrast` or transparency off: `DWMSBT_NONE`, return None; else Acrylic (`DWMSBT_TRANSIENTWINDOW`) by default, Mica (`DWMSBT_MAINWINDOW`) when `[ui] backdrop = "mica"` (read like `orb_position`) or when Acrylic fails; keep the Get-back verify and `DwmExtendFrameIntoClientArea(-1)`; caption: `DWMWA_CAPTION_COLOR = DWMWA_COLOR_DEFAULT` for glass so the title bar shows the same backdrop, opaque `bg` colour otherwise; `DWMWA_BORDER_COLOR` #2C3047 / #CDD2E3 (default in HC).
   - `MaxWindow::apply_prefs()` (new, declared in the header): `read_prefs`, `apply_backdrop`, set `prefs.glass/acrylic`, `view_.set_prefs`, `overlay_.set_prefs`, `renderer_.set_opaque_background(!glass)`, `update_timer()`, `paint_now()`. Call it from `create` (replaces the `mica_` block) and `apply_theme` (so dark/light and transparency changes re-apply the backdrop and caption together).
   - `handle`: `WM_SETTINGCHANGE`: `lp == "ImmersiveColorSet"` -> `apply_theme()` (re-reads everything, including transparency); `wp == SPI_SETHIGHCONTRAST` or `SPI_SETCLIENTAREAANIMATION` -> `apply_prefs()`; also `WM_THEMECHANGED` and `WM_SYSCOLORCHANGE` -> `apply_prefs()`. New `WM_KEYDOWN`: `VK_ESCAPE` closes the panel (`view_.set_popover(false)`), Tab focus cycling is **not** in scope (documented gap; mouse and tray remain the paths).
   - `update_timer()`: `ms = renderer_.next_frame_ms(view_)` when visible else 0; store `timer_ms_` (new member) and only `SetTimer`/`KillTimer` when it changes; also called after every `WM_TIMER` paint and from `on_state`, `action`, `refresh_view`. Note: `SetTimer` has ~15.6 ms granularity, so "16" gives ~64 fps; fine, and no 60 fps loop while static.
   - `log_info` line reports "Acrylic/Mica/solid", reduced, HC.
2. `prompt_dialog.cpp`: everything in 3.7. The `run_prompt_dialog` signature, `cancel_open_prompt_dialog`, secret wiping and the Enter/Esc/copy rules stay byte-compatible. WP-B passes `dark` as today (no prefs param): the dialog calls the same `read_prefs`-style `SPI_GETHIGHCONTRAST` itself for the HC branch (a small local static helper, no dependency on `max_window.cpp`).
3. `orb_overlay.cpp/.hpp`: everything in 3.8; `OrbOverlay::set_prefs`; `plan_for_state` and `parse_orb_edge` unchanged (unit tested elsewhere). A cached A8 glow mask on `rt_->CreateBitmap`.

Acceptance:
- `cmd /c .\build.bat test` passes, `/W4 /WX` clean.
- `build\bin\MaxOrbPreview.exe top dark`, `bottom light` (existing scripted conversation: listening, thinking, speaking, confirming): pill readable on a white and a black wallpaper, no flicker on slide, window hidden afterwards.
- `scripts\gui_capture.ps1` (passphrase screenshots `gui-passphrase*.png`): themed dialog, focus ring visible on field and buttons, Show-while-typing toggles dots/plain text, Esc cancels, Enter confirms.
- Toggle Windows Settings > Personalization > Colors "Transparency effects", Accessibility > Visual effects "Animation effects", and a contrast theme while the window is open: the window re-applies without a restart (log lines show the new mode); timer stops when settled and reduced.

## 6. Risks and non-goals
- Acrylic (`DWMSBT_TRANSIENTWINDOW`) is documented for transient windows; on a normal top-level window it works on current Windows 11 but the verify step falls back to Mica. Check once on build 26300 that it stays active when the window is unfocused; if it greys out, flip the default to Mica (one constant in `apply_backdrop`).
- `FillOpacityMask` with A8 and the fallback glow: validate on the WARP device too (D3D11 device falls back to WARP in `Renderer::create`).
- Not planned: frameless window, custom title bar, animating the card relayout when the banner appears, full keyboard focus model for the main window, bundled fonts, shared orb drawing module.
