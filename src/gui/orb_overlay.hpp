// The orb overlay: a small, fully click-through, never-focused layer at the top or bottom edge of the screen.  When Max is
// in a conversation (listening, thinking, speaking, confirming) the orb slides in from that edge and shows the state; while
// Max speaks, the sentence is shown as a subtitle next to the orb.  When the conversation ends everything slides away and the
// window is hidden.  It never takes clicks, focus or keyboard input: a per-pixel-alpha layered window with WS_EX_TRANSPARENT
// (hit tests pass through to whatever is below) and WS_EX_NOACTIVATE, shown without activation and never made foreground.
#pragma once
#include <windows.h>
#include <d2d1.h>
#include <dwrite.h>
#include <wrl/client.h>

#include <chrono>
#include <string>

#include "gui/gui_logic.hpp"
#include "gui/view.hpp"

namespace max::gui {

/// What the overlay does with a state report (pure logic, unit tested).
struct OrbPlan {
  enum class Sub { Keep, Set, Clear, ClearLater };
  bool show = false;        // the orb should be on screen
  double hide_after_s = 0;  // show == false: wait this long before sliding away (a short linger avoids flicker)
  Sub sub = Sub::Keep;
  std::string subtitle;     // Sub::Set
  bool amber = false;       // Sub::Set: a confirmation question
};
OrbPlan plan_for_state(const std::string& state, const std::string& detail);

enum class OrbEdge { Bottom, Top };
/// [ui] orb_position: "top" or "bottom" (default, also for anything else).
OrbEdge parse_orb_edge(const std::string& s);

class OrbOverlay {
 public:
  OrbOverlay() = default;
  ~OrbOverlay();
  OrbOverlay(const OrbOverlay&) = delete;
  OrbOverlay& operator=(const OrbOverlay&) = delete;

  /// The (hidden) overlay window and its drawing.  False when it cannot be made (Max still works without it).
  bool create(HINSTANCE hinst, OrbEdge edge, bool dark);
  /// A state report from Max (UI thread).
  void on_state(const std::string& state, const std::string& detail);
  void set_dark(bool dark);
  /// OS "Animation effects" off / high-contrast theme on (the overlay is restyled at once).
  void set_prefs(bool reduced_motion, bool high_contrast);
  /// Slide away now (Max stopped).
  void dismiss();
  bool visible() const { return shown_; }

 private:
  static LRESULT CALLBACK thunk(HWND h, UINT msg, WPARAM wp, LPARAM lp);
  LRESULT handle(UINT msg, WPARAM wp, LPARAM lp);
  bool place();  // size and position for the current monitor / DPI; (re)makes the bitmap
  void free_bitmap();
  void tick();
  void paint(double t, double dt);
  void present();
  void start_anim();
  double now_s() const;
  void set_subtitle(const std::string& text, bool amber);
  ComPtr<ID2D1PathGeometry> arc(float cx, float cy, float r, float a0_deg, float a1_deg);
  void draw_orb(float cx, float cy, float r, double t, float alpha);
  void set_color(Rgba c, float alpha = 1.0f);
  void fill_circle(float cx, float cy, float r, Rgba c);
  void stroke_circle(float cx, float cy, float r, Rgba c, float width);
  void glow(float cx, float cy, float r, Rgba c);
  void make_glow_mask();
  bool settled() const;
  ComPtr<ID2D1RadialGradientBrush> radial(float cx, float cy, float r, const D2D1_GRADIENT_STOP* stops, UINT32 n);
  ComPtr<ID2D1LinearGradientBrush> linear(float x0, float y0, float x1, float y1, Rgba from, Rgba to);

  HINSTANCE hinst_ = nullptr;
  HWND hwnd_ = nullptr;
  OrbEdge edge_ = OrbEdge::Bottom;
  bool dark_ = true;
  bool reduced_ = false, hc_ = false;
  UINT dpi_ = 96;
  POINT pos_{0, 0};
  SIZE size_{0, 0};          // pixels
  float width_dip_ = 0, height_dip_ = 0;
  HDC mem_dc_ = nullptr;
  HBITMAP dib_ = nullptr;
  HGDIOBJ old_bmp_ = nullptr;

  bool shown_ = false;       // the window is shown
  bool want_ = false;        // the orb should be (or become) visible
  bool animating_ = false;
  double hide_at_ = -1;      // now_s() when a pending hide happens; < 0 none
  double sub_clear_at_ = -1; // now_s() when a pending subtitle clear happens; < 0 none
  float slide_ = 0;          // 0 hidden .. 1 fully in (linear; eased when drawn)
  float sub_alpha_ = 0;      // subtitle opacity
  float shift_ = 0;          // horizontal offset of the orb from the centre (moves left when a subtitle is shown)
  float sub_w_ = 0, sub_h_ = 0;
  std::string subtitle_;
  bool sub_amber_ = false;
  Presence presence_{Orb::Listen, Tone::Accent};
  float weight_[7] = {0, 1, 0, 0, 0, 0, 0};
  Rgba tone_{0.5f, 0.5f, 0.5f, 1.0f};
  bool tone_set_ = false;
  Palette pal_ = palette_for(true);
  std::chrono::steady_clock::time_point t0_ = std::chrono::steady_clock::now();
  std::chrono::steady_clock::time_point last_ = t0_;

  ComPtr<ID2D1Factory> d2d_;
  ComPtr<ID2D1DCRenderTarget> rt_;
  ComPtr<ID2D1SolidColorBrush> brush_;
  ComPtr<ID2D1StrokeStyle> round_, dash_;
  ComPtr<ID2D1Bitmap> glow_mask_;
  ComPtr<IDWriteFactory> dwrite_;
  ComPtr<IDWriteTextFormat> font_;
  ComPtr<IDWriteTextLayout> sub_layout_;
};

}  // namespace max::gui
