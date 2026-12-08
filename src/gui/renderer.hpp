// Direct2D painting of the window.  The surface is a DXGI swap chain with premultiplied alpha, shown through DirectComposition,
// so the areas that are not painted let the system backdrop (Acrylic / Mica) show through.  Drawing happens in logical pixels.
#pragma once
#include <windows.h>
#include <d2d1_1.h>
#include <d3d11.h>
#include <dcomp.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <map>

#include "gui/view.hpp"

namespace max::gui {

class Renderer {
 public:
  /// Devices, swap chain and composition target for `hwnd` (client size in pixels).  False when a device cannot be made.
  bool create(HWND hwnd, UINT dpi, int width_px, int height_px);
  /// New client size or DPI.
  void resize(int width_px, int height_px, UINT dpi);
  /// Paint one frame (t: seconds since start, dt: seconds since the last frame) and present it.
  void paint(View& view, double t, double dt);
  /// Kept so older callers compile; opacity now comes from View::prefs.glass.
  void set_opaque_background(bool) {}
  bool ready() const { return dc_ != nullptr && swap_ != nullptr; }
  /// Milliseconds until the next frame is needed: 0 (nothing is moving: no timer), 16 (a transition runs or the orb is
  /// listening / thinking / speaking / confirming), 33 (idle breathing only).  0 whenever settled with reduced motion.
  int next_frame_ms(const View& view) const;

 private:
  enum class Kind { Card, Plate, Panel, Pill };
  struct GlassOpts {
    const Rgba* fill = nullptr;
    const Rgba* edge = nullptr;  // solid hairline instead of the lit-edge gradient
  };

  bool make_target();
  void release_all();
  void ensure_cache(const View& v);
  void make_glow_mask();
  ComPtr<ID2D1LinearGradientBrush> linear(Rgba a, Rgba b);
  ComPtr<ID2D1RadialGradientBrush> radial(Rgba centre, Rgba edge);
  void step_animation(const View& v, double t, double dt);
  bool settling(const View& v) const;
  void set_color(Rgba c);
  void fill_rr(const Box& b, float radius, Rgba c);
  void stroke_rr(const Box& b, float radius, Rgba c, float width);
  void fill_rr_b(const Box& b, float radius, ID2D1Brush* br);
  void stroke_rr_b(const Box& b, float radius, ID2D1Brush* br, float width);
  void fill_circle(float cx, float cy, float r, Rgba c);
  void stroke_circle(float cx, float cy, float r, Rgba c, float width);
  void glow(float cx, float cy, float r, Rgba c);
  void line(float x0, float y0, float x1, float y1, Rgba c, float width);
  ComPtr<ID2D1PathGeometry> arc(float cx, float cy, float r, float a0_deg, float a1_deg);
  ComPtr<ID2D1PathGeometry> bubble_path(float w, float h, bool tail_right);
  ComPtr<IDWriteTextLayout> text(View& v, const std::string& s, IDWriteTextFormat* fmt, float w, float h, bool centred_v);
  void draw_text(View& v, const std::string& s, IDWriteTextFormat* fmt, const Box& b, Rgba c, bool centred_v = true);
  void draw_glyph(View& v, wchar_t glyph, const Box& b, Rgba c);
  void draw_glass(View& v, const Box& b, float radius, Kind kind, const GlassOpts& o);
  void draw_glass(View& v, const Box& b, float radius, Kind kind) { draw_glass(v, b, radius, kind, GlassOpts{}); }
  void draw_orb(View& v, double t, double dt);
  void draw_bar(View& v, double t);
  void draw_card(View& v, double t);
  void draw_banner(View& v, double t);
  void draw_popover(View& v);
  void draw_panel(View& v);
  void draw_bubble(View& v, const Item& it, float y, double t);
  void draw_button_icon_start(const Box& b, bool running, Rgba c);
  void draw_toggle(View& v);

  ComPtr<ID3D11Device> d3d_;
  ComPtr<IDXGIDevice> dxgi_;
  ComPtr<ID2D1Factory1> d2d_;
  ComPtr<ID2D1Device> d2d_device_;
  ComPtr<ID2D1DeviceContext> dc_;
  ComPtr<IDXGISwapChain1> swap_;
  ComPtr<IDCompositionDevice> comp_;
  ComPtr<IDCompositionTarget> target_;
  ComPtr<IDCompositionVisual> visual_;
  ComPtr<ID2D1SolidColorBrush> brush_;
  ComPtr<ID2D1StrokeStyle> round_;   // round caps and joins for every stroke
  ComPtr<ID2D1StrokeStyle> flat_;    // flat caps (the orb's comet tail)
  ComPtr<ID2D1StrokeStyle> dashed_;  // the confirming ring
  HWND hwnd_ = nullptr;
  int width_px_ = 0, height_px_ = 0;
  UINT dpi_ = 96;

  // cached device resources (rebuilt after a device loss or a palette change)
  ComPtr<ID2D1Bitmap1> glow_mask_;
  ComPtr<ID2D1LinearGradientBrush> sheen_, edge_, accent_grad_, user_grad_, rim_;
  ComPtr<ID2D1RadialGradientBrush> spec_, bounce_, violet_;
  std::map<unsigned long long, ComPtr<ID2D1PathGeometry>> bubble_paths_;
  int cache_key_ = -1;

  // animation state
  float alpha_ = 1.0f;  // global alpha of the thing being drawn (entrances, panel fade)
  float hover_t_[kHitCount] = {};
  float press_t_[kHitCount] = {};
  float toggle_t_ = 0.0f, panel_p_ = 0.0f, banner_p_ = 0.0f;
  float bars_[9] = {};
  double drift_t_ = 0.0, last_t_ = 0.0, busy_until_ = 0.0, scroll_stamp_ = -1e9;
  float last_scroll_ = 0.0f;
  std::size_t seen_items_ = 0;
  bool reduced_ = false;
  bool first_frame_ = true;
  mutable int logged_ms_ = -1;
  // cross-fade: weight of each orb animation (Orb order) and the orb colour, moved toward the current state every frame
  float weight_[7] = {1, 0, 0, 0, 0, 0, 0};
  Rgba tone_{0.5f, 0.5f, 0.5f, 1.0f};
  Rgba shade_[3] = {};      // orb shading stops {highlight, body, rim}, cross-faded like tone_
  bool tone_set_ = false;
  bool shade_set_ = false;
};

}  // namespace max::gui
