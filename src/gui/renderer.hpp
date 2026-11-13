// Direct2D painting of the window.  The surface is a DXGI swap chain with premultiplied alpha, shown through DirectComposition,
// so the areas that are not painted let the system backdrop (Mica) show through.  Drawing happens in logical pixels.
#pragma once
#include <windows.h>
#include <d2d1_1.h>
#include <d3d11.h>
#include <dcomp.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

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
  /// No system backdrop: paint an opaque background instead of transparent pixels.
  void set_opaque_background(bool opaque) { opaque_ = opaque; }
  bool ready() const { return dc_ != nullptr && swap_ != nullptr; }

 private:
  bool make_target();
  void set_color(Rgba c);
  void fill_rr(const Box& b, float radius, Rgba c);
  void stroke_rr(const Box& b, float radius, Rgba c, float width);
  void fill_circle(float cx, float cy, float r, Rgba c);
  void stroke_circle(float cx, float cy, float r, Rgba c, float width);
  void glow(float cx, float cy, float r, Rgba c);
  void line(float x0, float y0, float x1, float y1, Rgba c, float width);
  ComPtr<ID2D1PathGeometry> arc(float cx, float cy, float r, float a0_deg, float a1_deg);
  ComPtr<IDWriteTextLayout> text(View& v, const std::string& s, IDWriteTextFormat* fmt, float w, float h, bool centred_v);
  void draw_text(View& v, const std::string& s, IDWriteTextFormat* fmt, const Box& b, Rgba c, bool centred_v = true);
  void draw_orb(View& v, double t, double dt);
  void draw_bar(View& v, double t);
  void draw_card(View& v, double t);
  void draw_banner(View& v);
  void draw_popover(View& v);
  void draw_bubble(View& v, const Item& it, float y, double t);
  void draw_button_icon_start(const Box& b, bool running, Rgba c);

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
  ComPtr<ID2D1StrokeStyle> round_;  // round caps and joins for every stroke
  UINT dpi_ = 96;
  bool opaque_ = false;
  // cross-fade: weight of each orb animation (Orb order) and the orb colour, moved toward the current state every frame
  float weight_[7] = {1, 0, 0, 0, 0, 0, 0};
  Rgba tone_{0.5f, 0.5f, 0.5f, 1.0f};
  bool tone_set_ = false;
  int last_mode_ = 0;
};

}  // namespace max::gui
