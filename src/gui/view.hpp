// The window's model and layout, in logical pixels (DIPs; 380 x 560 client area).  DirectWrite lays out the text, this file
// decides where everything goes and which part of the window a click lands on.  Painting is in renderer.cpp.
#pragma once
#include <windows.h>
#include <dwrite.h>
#include <wrl/client.h>

#include <string>
#include <vector>

#include "gui/gui_logic.hpp"
#include "gui/palette.hpp"

namespace max::gui {

using Microsoft::WRL::ComPtr;

struct Box {
  float x = 0, y = 0, w = 0, h = 0;
  bool contains(float px, float py) const { return px >= x && px < x + w && py >= y && py < y + h; }
};

enum class Hit { None, Start, Settings, Quit, Toggle, OpenSettings, WakeLog, Popover, Card, PairPhone, ForgetPhones };
inline constexpr int kHitCount = 11;

/// One conversation entry, laid out.  `box` is in content coordinates (the scroll offset is not applied).
struct Item {
  LineKind kind = LineKind::System;
  std::string text;
  ComPtr<IDWriteTextLayout> layout;
  float text_w = 0, text_h = 0;
  Box box;
  mutable double born = -1.0;  // renderer: paint time of the first frame (entrance animation)
};

struct Fonts {
  ComPtr<IDWriteTextFormat> body, small_text, hint, caption, banner, title, button, icons, display;
};

class View {
 public:
  static constexpr float kWidth = 380.0f;
  static constexpr float kHeight = 560.0f;
  static constexpr float kCardBottom = 468.0f;   // the conversation card ends here
  static constexpr float kCardTop = 208.0f;      // ... and starts here when there is no banner
  static constexpr float kCardPad = 12.0f;       // inside the card, above and below the bubbles
  static constexpr float kBubblePadX = 14.0f;
  static constexpr float kBubblePadY = 10.0f;
  static constexpr float kPanelBottom = 472.0f;  // the settings panel ends here (the bar stays usable)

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
  /// OS preferences (glass, reduced motion, high contrast): rebuilds `pal`.  Does not paint.
  void set_prefs(const RenderPrefs& p);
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
  RenderPrefs prefs;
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
  Box typing_box, start_btn, settings_btn, quit_btn, toggle_btn, open_btn, wake_btn, popover_box, pair_btn, forget_btn;
  // settings panel (window coordinates, at rest)
  Box panel_close, group_a, group_b, group_c;
  ComPtr<IDWriteTextLayout> panel_title, panel_cap_general, panel_cap_diag, panel_cap_phone;
  Hit hover = Hit::None, pressed = Hit::None;
  Fonts fonts;
  ComPtr<IDWriteFactory> dwrite;
  bool icon_font = false;  // Segoe Fluent Icons / Segoe MDL2 Assets is installed (else the renderer draws the old glyphs)

 private:
  void relayout();
  ComPtr<IDWriteTextLayout> make_layout(const std::string& text, IDWriteTextFormat* fmt, float max_w, float& w, float& h,
                                        bool centred, float tracking = 0.0f) const;
  void layout_banner(const std::string& prompt);
  void set_label();
  std::string banner_text_;
};

}  // namespace max::gui
