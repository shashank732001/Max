#include "gui/view.hpp"

#include <dwrite_1.h>

#include <algorithm>
#include <cmath>

#include "core/util.hpp"

namespace max::gui {

namespace {

constexpr float kBubbleMaxW = 232.0f;   // a bubble's text wraps inside this width (card 352 - paddings, room left on the far side)
constexpr float kSystemW = 312.0f;      // a system line's width
constexpr float kGapBubble = 10.0f;
constexpr float kGapSystem = 8.0f;
constexpr float kTypingH = 30.0f;
constexpr std::size_t kMaxItems = 200;

Palette build_palette(bool dark, const RenderPrefs& prefs) {
  if (prefs.high_contrast) return palette_high_contrast();
  const Palette p = palette_for(dark, prefs);
  return prefs.glass ? p : flatten(p);
}

}  // namespace

Palette palette_high_contrast() {
  auto sys = [](int index) {
    const DWORD c = GetSysColor(index);
    return Rgba{static_cast<float>(GetRValue(c)) / 255.0f, static_cast<float>(GetGValue(c)) / 255.0f,
                static_cast<float>(GetBValue(c)) / 255.0f, 1.0f};
  };
  Palette p = palette_for(true);
  const Rgba bg = sys(COLOR_WINDOW), fg = sys(COLOR_WINDOWTEXT), link = sys(COLOR_HOTLIGHT), face = sys(COLOR_BTNFACE);
  const Rgba hi = sys(COLOR_HIGHLIGHT), hi_text = sys(COLOR_HIGHLIGHTTEXT), grey = sys(COLOR_GRAYTEXT);
  p.bg = p.scrim = p.card = p.bubble = p.pop = p.banner_bg = p.amber_fill = bg;
  p.fg = p.muted = p.banner_fg = p.amber = p.card_edge = p.bubble_edge = p.pop_edge = p.edge_top = p.edge_bot = p.divider = fg;
  p.danger = p.danger_fill = fg;
  p.accent = p.focus = link;
  p.accent_deep = p.accent_b = p.accent_hover = p.accent_press = p.user = p.user_b = hi;
  p.on_accent = hi_text;
  p.user_edge = fg;
  p.btn = p.btn_hover = p.btn_press = face;
  p.track_off = face;
  p.knob = fg;
  p.glow_a = p.glow_b = p.sheen = p.shadow = Rgba{0, 0, 0, 0};
  p.orb_rim = fg;
  p.orb_ink = bg;
  for (int m = 0; m < 2; ++m) {
    p.tone[0][m] = link;
    p.tone[1][m] = hi;
    p.tone[2][m] = grey;
    p.tone[3][m] = fg;
  }
  return p;
}

bool View::create() {
  if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                 reinterpret_cast<IUnknown**>(dwrite.GetAddressOf()))))
    return false;
  // Segoe UI Variable (Display / Text / Small optical sizes) is the look; fall back to Segoe UI when this Windows lacks it.
  ComPtr<IDWriteFontCollection> fonts_all;
  const bool have_fonts = SUCCEEDED(dwrite->GetSystemFontCollection(&fonts_all));
  auto pick = [&](std::initializer_list<const wchar_t*> candidates) -> std::wstring {
    if (have_fonts) {
      for (const wchar_t* candidate : candidates) {
        UINT32 index = 0;
        BOOL exists = FALSE;
        if (SUCCEEDED(fonts_all->FindFamilyName(candidate, &index, &exists)) && exists) return candidate;
      }
    }
    return L"";
  };
  std::wstring f_text = pick({L"Segoe UI Variable Text", L"Segoe UI Variable", L"Segoe UI"});
  if (f_text.empty()) f_text = L"Segoe UI";
  std::wstring f_display = pick({L"Segoe UI Variable Display"});
  if (f_display.empty()) f_display = f_text;
  std::wstring f_small = pick({L"Segoe UI Variable Small"});
  if (f_small.empty()) f_small = f_text;
  const std::wstring f_icons = pick({L"Segoe Fluent Icons", L"Segoe MDL2 Assets"});
  icon_font = !f_icons.empty();

  auto make = [&](const std::wstring& family, float size, DWRITE_FONT_WEIGHT weight, bool wrap = true) {
    ComPtr<IDWriteTextFormat> f;
    if (SUCCEEDED(dwrite->CreateTextFormat(family.c_str(), nullptr, weight, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                           size, L"en-us", &f)))
      f->SetWordWrapping(wrap ? DWRITE_WORD_WRAPPING_WRAP : DWRITE_WORD_WRAPPING_NO_WRAP);
    return f;
  };
  fonts.body = make(f_text, 14.0f, DWRITE_FONT_WEIGHT_NORMAL);
  if (fonts.body) fonts.body->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_UNIFORM, 20.0f, 16.0f);  // uniform 20 DIP lines
  fonts.small_text = make(f_small, 12.0f, DWRITE_FONT_WEIGHT_NORMAL);
  fonts.hint = make(f_small, 12.0f, DWRITE_FONT_WEIGHT_MEDIUM);     // caption 12 / 500
  fonts.caption = make(f_small, 12.0f, DWRITE_FONT_WEIGHT_MEDIUM);
  fonts.banner = make(f_text, 14.0f, DWRITE_FONT_WEIGHT_MEDIUM);
  fonts.title = make(f_display, 20.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD);   // panel title
  fonts.display = make(f_display, 26.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD);  // the state word under the orb
  fonts.button = make(f_text, 14.0f, DWRITE_FONT_WEIGHT_MEDIUM, false);
  if (icon_font) fonts.icons = make(f_icons, 18.0f, DWRITE_FONT_WEIGHT_NORMAL, false);
  if (fonts.icons) {
    fonts.icons->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    fonts.icons->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
  } else {
    icon_font = false;
  }
  if (!fonts.body || !fonts.small_text || !fonts.hint || !fonts.caption || !fonts.banner || !fonts.title || !fonts.display || !fonts.button)
    return false;

  // Fixed geometry (logical pixels).  The bar sits at the bottom, the orb at the top.
  start_btn = {16.0f, 488.0f, 240.0f, 46.0f};
  settings_btn = {264.0f, 488.0f, 46.0f, 46.0f};
  quit_btn = {318.0f, 488.0f, 46.0f, 46.0f};
  // The settings slide-over (at rest): 40 DIP of scrim peek on the left, everything above the bar covered.
  popover_box = {40.0f, 0.0f, 364.0f, kPanelBottom};
  panel_close = {324.0f, 16.0f, 36.0f, 36.0f};
  group_a = {56.0f, 92.0f, 308.0f, 64.0f};
  group_b = {56.0f, 196.0f, 308.0f, 112.0f};
  toggle_btn = {300.0f, 106.0f, 48.0f, 28.0f};
  wake_btn = {56.0f, 196.0f, 308.0f, 56.0f};
  open_btn = {56.0f, 252.0f, 308.0f, 56.0f};
  group_c = {56.0f, 348.0f, 308.0f, 112.0f};  // PHONE: pair, forget
  pair_btn = {56.0f, 348.0f, 308.0f, 56.0f};
  forget_btn = {56.0f, 404.0f, 308.0f, 56.0f};
  float w = 0, h = 0;
  panel_title = make_layout("Settings", fonts.title.Get(), 240.0f, w, h, false);
  panel_cap_general = make_layout("General", fonts.caption.Get(), 240.0f, w, h, false);
  panel_cap_diag = make_layout("Diagnostics", fonts.caption.Get(), 240.0f, w, h, false);
  panel_cap_phone = make_layout("Phone", fonts.caption.Get(), 240.0f, w, h, false);
  set_label();
  relayout();
  return true;
}

ComPtr<IDWriteTextLayout> View::make_layout(const std::string& text, IDWriteTextFormat* fmt, float max_w, float& w, float& h,
                                            bool centred, float tracking) const {
  w = 0;
  h = 0;
  ComPtr<IDWriteTextLayout> lay;
  const std::wstring wide = widen(text);
  if (!fmt || FAILED(dwrite->CreateTextLayout(wide.c_str(), static_cast<UINT32>(wide.size()), fmt, max_w, 4096.0f, &lay)))
    return nullptr;
  if (centred) lay->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
  if (tracking != 0.0f) {
    ComPtr<IDWriteTextLayout1> l1;
    if (SUCCEEDED(lay.As(&l1))) l1->SetCharacterSpacing(0.0f, tracking, 0.0f, DWRITE_TEXT_RANGE{0, static_cast<UINT32>(wide.size())});
  }
  DWRITE_TEXT_METRICS m{};
  if (SUCCEEDED(lay->GetMetrics(&m))) {
    w = m.width;
    h = m.height;
  }
  return lay;
}

void View::set_label() {
  label = make_layout(state_label(state), fonts.display.Get(), kWidth, label_w, label_h, true, -0.4f);  // slight negative tracking
}

void View::set_state(const std::string& s) {
  state = s;
  presence = presence_for(s);
  typing = (s == "thinking");
  set_label();
  if (s != "confirming") set_banner_prompt("");
  relayout();
}

void View::set_banner_prompt(const std::string& prompt) {
  has_banner = !prompt.empty();
  if (!has_banner) {
    banner_caption.Reset();
    banner_prompt.Reset();
    banner_hint.Reset();
    banner = Box{};
    relayout();
    return;
  }
  banner_text_ = prompt;
  layout_banner(prompt);
  relayout();
}

void View::layout_banner(const std::string& prompt) {
  constexpr float kInner = 316.0f;  // 352 - 2 * 18
  float cw = 0, ch = 0, pw = 0, ph = 0, hw = 0, hh = 0;
  banner_caption = make_layout("Max is asking", fonts.caption.Get(), kInner, cw, ch, false);
  banner_prompt = make_layout(prompt, fonts.banner.Get(), kInner, pw, ph, false);
  banner_hint = make_layout("Answer out loud, there is no button for this.", fonts.hint.Get(), kInner, hw, hh, false);
  const float top = kCardTop;
  banner = Box{14.0f, top, 352.0f, 14.0f + ch + 6.0f + ph + 6.0f + hh + 14.0f};
  banner_caption_box = Box{banner.x + 18.0f, top + 14.0f, kInner, ch};
  banner_prompt_box = Box{banner.x + 18.0f, banner_caption_box.y + ch + 6.0f, kInner, ph};
  banner_hint_box = Box{banner.x + 18.0f, banner_prompt_box.y + ph + 6.0f, kInner, hh};
}

void View::add_line(LineKind kind, const std::string& text) {
  Item it;
  it.kind = kind;
  it.text = text;
  if (kind == LineKind::System)
    it.layout = make_layout(text, fonts.small_text.Get(), kSystemW, it.text_w, it.text_h, true);
  else
    it.layout = make_layout(text, fonts.body.Get(), kBubbleMaxW, it.text_w, it.text_h, false);
  items.push_back(std::move(it));
  if (items.size() > kMaxItems) items.erase(items.begin());
  relayout();
}

void View::relayout() {
  const float card_top = has_banner ? banner.y + banner.h + 10.0f : kCardTop;
  card = Box{14.0f, card_top, 352.0f, kCardBottom - card_top};
  float y = 0;
  for (Item& it : items) {
    if (it.kind == LineKind::System) {
      const float h = it.text_h + 4.0f;
      it.box = Box{card.x + 20.0f, y, kSystemW, h};
      y += h + kGapSystem;
    } else {
      const float w = std::min(it.text_w, kBubbleMaxW) + 2 * kBubblePadX;
      const float h = it.text_h + 2 * kBubblePadY;
      const float x = it.kind == LineKind::Heard ? card.x + card.w - 12.0f - w : card.x + 12.0f;
      it.box = Box{x, y, w, h};
      y += h + kGapBubble;
    }
  }
  if (typing) {
    typing_box = Box{card.x + 12.0f, y, 58.0f, kTypingH};
    y += kTypingH + kGapBubble;
  }
  content_h = y;
  if (follow_tail) scroll = max_scroll();
  scroll = std::clamp(scroll, 0.0f, max_scroll());
}

float View::max_scroll() const { return std::max(0.0f, content_h - viewport_height()); }

bool View::scroll_by(float dip) {
  const float m = max_scroll();
  const float next = std::clamp(scroll + dip, 0.0f, m);
  if (next == scroll) return false;
  scroll = next;
  follow_tail = next >= m - 1.0f;
  return true;
}

void View::set_running(bool r, bool s) {
  running = r;
  stopping = s;
}

void View::set_popover(bool open) { popover = open; }

void View::set_autostart(bool on) { autostart = on; }

void View::set_dark(bool d) {
  dark = d;
  pal = build_palette(dark, prefs);
}

void View::set_prefs(const RenderPrefs& p) {
  prefs = p;
  pal = build_palette(dark, prefs);
}

void View::set_hover(Hit h) { hover = h; }

void View::set_pressed(Hit h) { pressed = h; }

Hit View::hit_test(float x, float y) const {
  if (popover) {
    if (toggle_btn.contains(x, y)) return Hit::Toggle;
    if (open_btn.contains(x, y)) return Hit::OpenSettings;
    if (wake_btn.contains(x, y)) return Hit::WakeLog;
    if (pair_btn.contains(x, y)) return Hit::PairPhone;
    if (forget_btn.contains(x, y)) return Hit::ForgetPhones;
    if (panel_close.contains(x, y)) return Hit::Settings;
  }
  if (start_btn.contains(x, y)) return Hit::Start;
  if (settings_btn.contains(x, y)) return Hit::Settings;
  if (quit_btn.contains(x, y)) return Hit::Quit;
  if (popover) {
    if (popover_box.contains(x, y)) return Hit::Popover;
    if (y < kPanelBottom) return Hit::None;  // the scrim peeking at the left edge: a click closes the panel
  }
  if (card.contains(x, y)) return Hit::Card;
  return Hit::None;
}

}  // namespace max::gui
