// The window's model and layout, in logical pixels (DIPs; 380 x 560 client area).  DirectWrite lays out the text, this file
// decides where everything goes and which part of the window a click lands on.  Painting is in renderer.cpp.
#pragma once
#include <windows.h>
#include <dwrite.h>
#include <wrl/client.h>

#include <string>
#include <vector>

#include "gui/gui_logic.hpp"

namespace max::gui {

using Microsoft::WRL::ComPtr;

struct Box {
  float x = 0, y = 0, w = 0, h = 0;
  bool contains(float px, float py) const { return px >= x && px < x + w && py >= y && py < y + h; }
};

struct Rgba {
  float r, g, b, a;
};

struct Palette {
  Rgba bg, fg, muted, accent, accent_deep, accent_hover, accent_press, on_accent, btn, btn_hover, btn_press;
  Rgba card, card_edge, bubble, bubble_edge, user, user_edge, amber, banner_bg, banner_fg, danger, divider;
  Rgba glow_a, glow_b, pop, pop_edge, track_off, knob, orb_rim;
  Rgba tone[4][2];  // [Tone][0 = dark, 1 = light] orb colour: accent, amber, grey, red
};

/// Dark and light palettes (the values of gui_theme.py, one accent colour).
Palette palette_for(bool dark);

enum class Hit { None, Start, Settings, Quit, Toggle, OpenSettings, WakeLog, Popover, Card };

/// One conversation entry, laid out.  `box` is in content coordinates (the scroll offset is not applied).
struct Item {
  LineKind kind = LineKind::System;
  std::string text;
  ComPtr<IDWriteTextLayout> layout;
  float text_w = 0, text_h = 0;
  Box box;
};

struct Fonts {
  ComPtr<IDWriteTextFormat> body, small_text, hint, caption, banner, title, button;
};

class View {
 public:
  static constexpr float kWidth = 380.0f;
  static constexpr float kHeight = 560.0f;
  static constexpr float kCardBottom = 468.0f;   // the conversation card ends here
  static constexpr float kCardTop = 208.0f;      // ... and starts here when there is no banner
  static constexpr float kCardPad = 12.0f;       // inside the card, above and below the bubbles

  /// DirectWrite factory and text formats.  False when DirectWrite cannot be used.
  bool create();

  // ---- model (UI thread only)
  void set_state(const std::string& state);
  /// The confirmation prompt shown in the amber card; empty hides the card.
  void set_banner_prompt(const std::string& prompt);
  void add_line(LineKind kind, const std::string& text);
  void set_running(bool running, bool stopping);
  void set_popover(bool open);
  void set_autostart(bool on);
  void set_dark(bool dark);
  void set_hover(Hit h);
  void set_pressed(Hit h);
  /// Mouse wheel / keyboard scrolling of the conversation.  Returns true when the position changed.
  bool scroll_by(float dip);

  // ---- queries
  Hit hit_test(float x, float y) const;
  float max_scroll() const;
  float viewport_top() const { return card.y + kCardPad; }
  float viewport_height() const { return card.h - 2 * kCardPad; }

  // ---- state shown (the renderer reads these)
  bool dark = true;
  Palette pal = palette_for(true);
  std::string state = "starting";
  Presence presence{Orb::Sleep, Tone::Accent};
  ComPtr<IDWriteTextLayout> label;
  float label_w = 0, label_h = 0;
  bool running = false, stopping = false, popover = false, autostart = false;
  bool typing = false;  // "thinking": the three dots
  bool has_banner = false;
  ComPtr<IDWriteTextLayout> banner_caption, banner_prompt, banner_hint;
  Box banner, card;
  Box banner_caption_box, banner_prompt_box, banner_hint_box;  // window coordinates
  std::vector<Item> items;
  float content_h = 0;  // including the typing dots when shown
  float scroll = 0;
  bool follow_tail = true;
  Box typing_box, start_btn, settings_btn, quit_btn, toggle_btn, open_btn, wake_btn, popover_box;
  Hit hover = Hit::None, pressed = Hit::None;
  Fonts fonts;
  ComPtr<IDWriteFactory> dwrite;

 private:
  void relayout();
  ComPtr<IDWriteTextLayout> make_layout(const std::string& text, IDWriteTextFormat* fmt, float max_w, float& w, float& h,
                                        bool centred) const;
  void layout_banner(const std::string& prompt);
  void set_label();
  std::string banner_text_;
};

}  // namespace max::gui
