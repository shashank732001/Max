#include "gui/view.hpp"

#include <algorithm>
#include <cmath>

#include "core/util.hpp"

namespace max::gui {

namespace {

constexpr Rgba rgba(int r, int g, int b, float a = 1.0f) {
  return Rgba{static_cast<float>(r) / 255.0f, static_cast<float>(g) / 255.0f, static_cast<float>(b) / 255.0f, a};
}

constexpr float kBubbleMaxW = 234.0f;   // a bubble's text wraps inside this width (card 352 - paddings)
constexpr float kSystemW = 312.0f;      // a system line's width
constexpr float kBubblePadX = 14.0f;
constexpr float kBubblePadY = 9.0f;
constexpr float kGapBubble = 10.0f;
constexpr float kGapSystem = 8.0f;
constexpr float kTypingH = 30.0f;
constexpr std::size_t kMaxItems = 200;

}  // namespace

Palette palette_for(bool dark) {
  Palette p{};
  if (dark) {
    p.bg = rgba(11, 13, 23);
    p.fg = rgba(236, 238, 244);
    p.muted = rgba(141, 147, 163);
    p.accent = rgba(125, 147, 255);
    p.accent_deep = rgba(77, 98, 224);
    p.accent_hover = rgba(99, 120, 240);
    p.accent_press = rgba(63, 82, 200);
    p.on_accent = rgba(255, 255, 255);
    p.btn = rgba(42, 46, 62);
    p.btn_hover = rgba(54, 59, 78);
    p.btn_press = rgba(31, 34, 48);
    p.card = rgba(255, 255, 255, 0.06f);
    p.card_edge = rgba(255, 255, 255, 0.12f);
    p.bubble = rgba(35, 38, 58, 0.80f);
    p.bubble_edge = rgba(255, 255, 255, 0.16f);
    p.user = rgba(77, 98, 224, 0.92f);
    p.user_edge = rgba(255, 255, 255, 0.10f);
    p.amber = rgba(255, 184, 61);
    p.banner_bg = rgba(43, 34, 16, 0.82f);
    p.banner_fg = rgba(255, 227, 163);
    p.danger = rgba(255, 116, 130);
    p.divider = rgba(255, 255, 255, 0.10f);
    p.glow_a = rgba(59, 79, 214, 0.35f);
    p.glow_b = rgba(122, 63, 191, 0.25f);
    p.pop = rgba(37, 40, 56);
    p.pop_edge = rgba(255, 255, 255, 0.14f);
    p.track_off = rgba(70, 75, 95);
    p.knob = rgba(255, 255, 255);
    p.orb_rim = rgba(255, 255, 255, 0.25f);
    p.tone[0][0] = rgba(125, 147, 255);  // accent
    p.tone[1][0] = rgba(255, 184, 61);   // amber
    p.tone[2][0] = rgba(118, 124, 140);  // grey
    p.tone[3][0] = rgba(245, 92, 104);   // red
  } else {
    p.bg = rgba(238, 240, 247);
    p.fg = rgba(23, 25, 35);
    p.muted = rgba(79, 86, 105);
    p.accent = rgba(74, 99, 240);
    p.accent_deep = rgba(74, 99, 240);
    p.accent_hover = rgba(91, 115, 242);
    p.accent_press = rgba(58, 80, 214);
    p.on_accent = rgba(255, 255, 255);
    p.btn = rgba(220, 225, 238);
    p.btn_hover = rgba(238, 241, 249);
    p.btn_press = rgba(205, 212, 229);
    p.card = rgba(255, 255, 255, 0.55f);
    p.card_edge = rgba(255, 255, 255, 0.90f);
    p.bubble = rgba(255, 255, 255, 0.78f);
    p.bubble_edge = rgba(211, 216, 230, 0.90f);
    p.user = rgba(74, 99, 240, 0.92f);
    p.user_edge = rgba(255, 255, 255, 0.20f);
    p.amber = rgba(138, 87, 0);
    p.banner_bg = rgba(255, 243, 209, 0.92f);
    p.banner_fg = rgba(90, 66, 0);
    p.danger = rgba(211, 51, 68);
    p.divider = rgba(0, 0, 0, 0.08f);
    p.glow_a = rgba(183, 198, 255, 0.60f);
    p.glow_b = rgba(255, 199, 228, 0.45f);
    p.pop = rgba(247, 248, 252, 0.96f);
    p.pop_edge = rgba(0, 0, 0, 0.10f);
    p.track_off = rgba(190, 196, 212);
    p.knob = rgba(255, 255, 255);
    p.orb_rim = rgba(255, 255, 255, 0.70f);
    p.tone[0][1] = rgba(74, 99, 240);
    p.tone[1][1] = rgba(236, 152, 12);
    p.tone[2][1] = rgba(150, 156, 170);
    p.tone[3][1] = rgba(224, 60, 72);
  }
  return p;
}

bool View::create() {
  if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                 reinterpret_cast<IUnknown**>(dwrite.GetAddressOf()))))
    return false;
  // Segoe UI Variable is the look; fall back to Segoe UI when this Windows does not have it.
  std::wstring family = L"Segoe UI";
  ComPtr<IDWriteFontCollection> fonts_all;
  if (SUCCEEDED(dwrite->GetSystemFontCollection(&fonts_all))) {
    for (const wchar_t* candidate : {L"Segoe UI Variable", L"Segoe UI Variable Text", L"Segoe UI"}) {
      UINT32 index = 0;
      BOOL exists = FALSE;
      if (SUCCEEDED(fonts_all->FindFamilyName(candidate, &index, &exists)) && exists) {
        family = candidate;
        break;
      }
    }
  }
  auto make = [&](float size, DWRITE_FONT_WEIGHT weight) {
    ComPtr<IDWriteTextFormat> f;
    if (SUCCEEDED(dwrite->CreateTextFormat(family.c_str(), nullptr, weight, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                           size, L"en-us", &f)))
      f->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
    return f;
  };
  fonts.body = make(14.0f, DWRITE_FONT_WEIGHT_NORMAL);
  fonts.small_text = make(12.5f, DWRITE_FONT_WEIGHT_NORMAL);
  fonts.hint = make(12.0f, DWRITE_FONT_WEIGHT_NORMAL);
  fonts.caption = make(11.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
  fonts.banner = make(14.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
  fonts.title = make(17.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
  fonts.button = make(15.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
  if (!fonts.body || !fonts.small_text || !fonts.hint || !fonts.caption || !fonts.banner || !fonts.title || !fonts.button)
    return false;
  // Fixed geometry (logical pixels).  The bar sits at the bottom, the orb at the top.
  start_btn = {16.0f, 488.0f, 240.0f, 46.0f};
  settings_btn = {264.0f, 488.0f, 46.0f, 46.0f};
  quit_btn = {318.0f, 488.0f, 46.0f, 46.0f};
  popover_box = {20.0f, 278.0f, 340.0f, 188.0f};
  toggle_btn = {292.0f, 300.0f, 44.0f, 24.0f};
  wake_btn = {36.0f, 352.0f, 308.0f, 44.0f};
  open_btn = {36.0f, 404.0f, 308.0f, 44.0f};
  set_label();
  relayout();
  return true;
}

ComPtr<IDWriteTextLayout> View::make_layout(const std::string& text, IDWriteTextFormat* fmt, float max_w, float& w, float& h,
                                            bool centred) const {
  w = 0;
  h = 0;
  ComPtr<IDWriteTextLayout> lay;
  const std::wstring wide = widen(text);
  if (!fmt || FAILED(dwrite->CreateTextLayout(wide.c_str(), static_cast<UINT32>(wide.size()), fmt, max_w, 4096.0f, &lay)))
    return nullptr;
  if (centred) lay->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
  DWRITE_TEXT_METRICS m{};
  if (SUCCEEDED(lay->GetMetrics(&m))) {
    w = m.width;
    h = m.height;
  }
  return lay;
}

void View::set_label() {
  label = make_layout(state_label(state), fonts.title.Get(), kWidth, label_w, label_h, true);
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
  banner_caption = make_layout("MAX IS ASKING", fonts.caption.Get(), kInner, cw, ch, false);
  banner_prompt = make_layout(prompt, fonts.banner.Get(), kInner, pw, ph, false);
  banner_hint = make_layout("Answer out loud — there is no button for this.", fonts.hint.Get(), kInner, hw, hh, false);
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
  pal = palette_for(d);
}

void View::set_hover(Hit h) { hover = h; }

void View::set_pressed(Hit h) { pressed = h; }

Hit View::hit_test(float x, float y) const {
  if (popover) {
    if (toggle_btn.contains(x, y)) return Hit::Toggle;
    if (open_btn.contains(x, y)) return Hit::OpenSettings;
    if (wake_btn.contains(x, y)) return Hit::WakeLog;
  }
  if (start_btn.contains(x, y)) return Hit::Start;
  if (settings_btn.contains(x, y)) return Hit::Settings;
  if (quit_btn.contains(x, y)) return Hit::Quit;
  if (popover && popover_box.contains(x, y)) return Hit::Popover;
  if (card.contains(x, y)) return Hit::Card;
  return Hit::None;
}

}  // namespace max::gui
