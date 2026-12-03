#include "gui/pair_dialog.hpp"

#include <dwmapi.h>
#include <commctrl.h>
#include <d2d1.h>
#include <wrl/client.h>

#include <chrono>
#include <string>

#include "core/util.hpp"
#include "gui/gui_resource.h"

namespace max::gui {

namespace {

constexpr wchar_t kClassName[] = L"MaxPairDialog";
constexpr int kIdNew = 101;
constexpr int kIdDone = IDOK;
constexpr UINT_PTR kTimerId = 1;
constexpr int kWidth = 380;  // logical pixels
constexpr int kHeight = 336;
#ifndef DWMWA_BORDER_COLOR
#define DWMWA_BORDER_COLOR 34
#endif

struct State {
  HWND hwnd = nullptr, title = nullptr, hint = nullptr, urls = nullptr, code = nullptr, left = nullptr;
  HINSTANCE hinst = nullptr;
  UINT dpi = 96;
  bool dark = true, hc = false, done = false;
  HWND hot = nullptr;
  COLORREF bg = 0, fg = 0, muted = 0, field = 0, border = 0, accent = 0, accent_press = 0, on_accent = 0, focus = 0;
  Microsoft::WRL::ComPtr<ID2D1Factory> d2d;
  Microsoft::WRL::ComPtr<ID2D1DCRenderTarget> rt;
  HBRUSH bg_brush = nullptr, field_brush = nullptr;
  HFONT font = nullptr, font_bold = nullptr, font_code = nullptr;
  const PairFetch* fetch = nullptr;
  app::PhonePairInfo info;
};

State* g_open = nullptr;
bool g_registered = false;

int scaled(int logical, UINT dpi) { return MulDiv(logical, static_cast<int>(dpi), 96); }

bool high_contrast() {
  HIGHCONTRASTW hc{};
  hc.cbSize = sizeof hc;
  return SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof hc, &hc, 0) && (hc.dwFlags & HCF_HIGHCONTRASTON) != 0;
}

// The same sheet colours as the prompt dialog (opaque, independent of the main window palette).
void apply_theme(State& st) {
  st.hc = high_contrast();
  if (st.hc) {
    st.bg = st.field = GetSysColor(COLOR_WINDOW);
    st.fg = st.muted = st.border = GetSysColor(COLOR_WINDOWTEXT);
    st.accent = st.accent_press = GetSysColor(COLOR_HIGHLIGHT);
    st.on_accent = GetSysColor(COLOR_HIGHLIGHTTEXT);
    st.focus = GetSysColor(COLOR_HOTLIGHT);
  } else if (st.dark) {
    st.bg = RGB(0x1B, 0x1E, 0x2E);
    st.field = RGB(0x12, 0x14, 0x1F);
    st.border = RGB(0x2C, 0x30, 0x47);
    st.fg = RGB(0xF2, 0xF4, 0xFA);
    st.muted = RGB(0xB4, 0xBA, 0xCD);
    st.accent = RGB(0x4F, 0x5F, 0xE8);
    st.accent_press = RGB(0x3F, 0x4C, 0xC8);
    st.on_accent = RGB(255, 255, 255);
    st.focus = RGB(0xA9, 0xB4, 0xFF);
  } else {
    st.bg = RGB(0xF6, 0xF7, 0xFB);
    st.field = RGB(255, 255, 255);
    st.border = RGB(0xCD, 0xD2, 0xE3);
    st.fg = RGB(0x17, 0x19, 0x23);
    st.muted = RGB(0x44, 0x4B, 0x61);
    st.accent = RGB(0x3F, 0x52, 0xE0);
    st.accent_press = RGB(0x33, 0x42, 0xC2);
    st.on_accent = RGB(255, 255, 255);
    st.focus = RGB(0x33, 0x42, 0xC2);
  }
  st.bg_brush = CreateSolidBrush(st.bg);
  st.field_brush = CreateSolidBrush(st.field);
}

D2D1_COLOR_F cf(COLORREF c) { return D2D1::ColorF(GetRValue(c) / 255.0f, GetGValue(c) / 255.0f, GetBValue(c) / 255.0f, 1.0f); }

void round_rect(State& st, HDC dc, const RECT& rc, float radius, const COLORREF* fill, const COLORREF* stroke, float w) {
  if (!st.rt || FAILED(st.rt->BindDC(dc, &rc))) return;
  st.rt->SetDpi(96.0f, 96.0f);
  Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brush;
  if (FAILED(st.rt->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0, 1), &brush))) return;
  const float inset = stroke ? w / 2.0f : 0.0f;
  const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(
      D2D1::RectF(inset, inset, static_cast<float>(rc.right - rc.left) - inset, static_cast<float>(rc.bottom - rc.top) - inset), radius, radius);
  st.rt->BeginDraw();
  if (fill) {
    brush->SetColor(cf(*fill));
    st.rt->FillRoundedRectangle(rr, brush.Get());
  }
  if (stroke) {
    brush->SetColor(cf(*stroke));
    st.rt->DrawRoundedRectangle(rr, brush.Get(), w);
  }
  st.rt->EndDraw();
}

HFONT make_font(UINT dpi, int px, int weight) {
  return CreateFontW(-MulDiv(px, static_cast<int>(dpi), 96), 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                     CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI Variable Text");
}

RECT code_box(const State& st) { return RECT{scaled(24, st.dpi), scaled(164, st.dpi), scaled(356, st.dpi), scaled(226, st.dpi)}; }

HWND make_static(HWND parent, State& st, int x, int y, int w, int h, HFONT font, DWORD style = SS_LEFT) {
  HWND c = CreateWindowExW(0, L"STATIC", L"", WS_CHILD | WS_VISIBLE | style, scaled(x, st.dpi), scaled(y, st.dpi), scaled(w, st.dpi),
                           scaled(h, st.dpi), parent, nullptr, st.hinst, nullptr);
  SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
  return c;
}

// What is shown: the addresses and the code with its time left, or why there is none.
void refresh(State& st) {
  const app::PhonePairInfo& i = st.info;
  std::string urls;
  for (const auto& u : i.urls) urls += (urls.empty() ? "" : "\n") + u;
  SetWindowTextW(st.urls, widen(i.available ? urls : std::string()).c_str());
  SetWindowTextW(st.hint, widen(i.available ? "On your iPhone, on the same Wi-Fi, open this address in Safari and enter the code:"
                                            : (i.message.empty() ? "No code could be made." : i.message))
                              .c_str());
  const long long left = i.expires_at - std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
  const bool live = i.available && left > 0;
  SetWindowTextW(st.code, widen(live ? group_code(i.code) : (i.available ? std::string("expired") : std::string("- - -"))).c_str());
  std::string foot;
  if (live) foot = "Valid for " + format_countdown(left) + ", works once";
  else if (i.available) foot = "This code has expired. Press New code.";
  if (live && i.devices > 0) foot += "; " + std::to_string(i.devices) + " phone(s) already paired";
  SetWindowTextW(st.left, widen(foot).c_str());
  RECT cb = code_box(st);
  InvalidateRect(st.hwnd, &cb, FALSE);
}

void fetch_new(State& st) {
  try {
    st.info = (*st.fetch)();
  } catch (const std::exception& e) {
    st.info = {};
    st.info.message = std::string("Could not make a code: ") + e.what();
  }
  refresh(st);
}

LRESULT CALLBACK button_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR ref) {
  auto* st = reinterpret_cast<State*>(ref);
  switch (msg) {
    case WM_MOUSEMOVE:
      if (st->hot != h) {
        st->hot = h;
        TRACKMOUSEEVENT tme{sizeof tme, TME_LEAVE, h, 0};
        TrackMouseEvent(&tme);
        InvalidateRect(h, nullptr, TRUE);
      }
      break;
    case WM_MOUSELEAVE:
      if (st->hot == h) st->hot = nullptr;
      InvalidateRect(h, nullptr, TRUE);
      break;
    case WM_SETFOCUS:
    case WM_KILLFOCUS:
      InvalidateRect(h, nullptr, TRUE);
      break;
    case WM_NCDESTROY:
      RemoveWindowSubclass(h, button_proc, id);
      break;
    default:
      break;
  }
  return DefSubclassProc(h, msg, wp, lp);
}

void create_children(HWND h, State& st) {
  const UINT dpi = st.dpi;
  st.font = make_font(dpi, 15, FW_NORMAL);
  st.font_bold = make_font(dpi, 15, FW_SEMIBOLD);
  st.font_code = make_font(dpi, 34, FW_SEMIBOLD);
  D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, st.d2d.GetAddressOf());
  if (st.d2d) {
    const D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_DEFAULT, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 0, 0,
        D2D1_RENDER_TARGET_USAGE_NONE, D2D1_FEATURE_LEVEL_DEFAULT);
    st.d2d->CreateDCRenderTarget(&props, &st.rt);
  }
  st.title = make_static(h, st, 24, 18, 332, 24, st.font_bold);
  SetWindowTextW(st.title, L"Pair a phone");
  st.hint = make_static(h, st, 24, 50, 332, 40, st.font);
  st.urls = make_static(h, st, 24, 96, 332, 60, st.font_bold);
  st.code = make_static(h, st, 36, 174, 308, 44, st.font_code, SS_CENTER);
  st.left = make_static(h, st, 24, 238, 332, 40, st.font);
  HWND again = CreateWindowExW(0, L"BUTTON", L"New code", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW, scaled(132, dpi), scaled(284, dpi),
                               scaled(96, dpi), scaled(36, dpi), h, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdNew)), st.hinst, nullptr);
  HWND done = CreateWindowExW(0, L"BUTTON", L"Done", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW, scaled(240, dpi), scaled(284, dpi),
                              scaled(96, dpi), scaled(36, dpi), h, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdDone)), st.hinst, nullptr);
  SetWindowSubclass(again, button_proc, 1, reinterpret_cast<DWORD_PTR>(&st));
  SetWindowSubclass(done, button_proc, 1, reinterpret_cast<DWORD_PTR>(&st));
  SetFocus(done);
}

// Done = accent pill, New code = outline pill (as OK / Cancel in the prompt dialog).
void draw_button(State& st, const DRAWITEMSTRUCT& d) {
  RECT rc = d.rcItem;
  FillRect(d.hDC, &rc, st.bg_brush);
  const bool focus = (d.itemState & ODS_FOCUS) != 0;
  const bool down = (d.itemState & ODS_SELECTED) != 0;
  const bool hot = st.hot == d.hwndItem;
  SetBkMode(d.hDC, TRANSPARENT);
  const bool primary = d.CtlID == static_cast<UINT>(kIdDone);
  const int pad = scaled(3, st.dpi);
  RECT pr{rc.left + pad, rc.top + pad, rc.right - pad, rc.bottom - pad};
  const float radius = static_cast<float>(pr.bottom - pr.top) / 2;
  COLORREF fill = st.bg;
  if (primary) fill = down || hot ? st.accent_press : st.accent;
  else if (down || hot) fill = st.field;
  if (primary) round_rect(st, d.hDC, pr, radius, &fill, nullptr, 0);
  else round_rect(st, d.hDC, pr, radius, &fill, &st.border, st.hc ? 2.0f : 1.0f);
  wchar_t text[64] = {};
  GetWindowTextW(d.hwndItem, text, 64);
  HGDIOBJ old = SelectObject(d.hDC, st.font_bold);
  SetTextColor(d.hDC, primary ? st.on_accent : st.fg);
  DrawTextW(d.hDC, text, -1, &pr, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
  SelectObject(d.hDC, old);
  if (focus) round_rect(st, d.hDC, rc, static_cast<float>(rc.bottom - rc.top) / 2, nullptr, &st.focus, 2.0f);
}

LRESULT CALLBACK dialog_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
  auto* st = reinterpret_cast<State*>(GetWindowLongPtrW(h, GWLP_USERDATA));
  switch (msg) {
    case WM_NCCREATE:
      SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(reinterpret_cast<const CREATESTRUCTW*>(lp)->lpCreateParams));
      return TRUE;
    case WM_CREATE:
      if (st) create_children(h, *st);
      return 0;
    case WM_PAINT: {
      if (!st) break;
      PAINTSTRUCT ps{};
      HDC dc = BeginPaint(h, &ps);
      round_rect(*st, dc, code_box(*st), static_cast<float>(scaled(14, st->dpi)), &st->field, &st->border, st->hc ? 2.0f : 1.0f);
      EndPaint(h, &ps);
      return 0;
    }
    case WM_ERASEBKGND: {
      if (!st) break;
      RECT rc{};
      GetClientRect(h, &rc);
      FillRect(reinterpret_cast<HDC>(wp), &rc, st->bg_brush);
      return 1;
    }
    case WM_CTLCOLORSTATIC: {
      if (!st) break;
      HDC dc = reinterpret_cast<HDC>(wp);
      const HWND c = reinterpret_cast<HWND>(lp);
      SetBkMode(dc, TRANSPARENT);
      SetTextColor(dc, c == st->left || c == st->hint ? st->muted : st->fg);
      return reinterpret_cast<LRESULT>(c == st->code ? st->field_brush : st->bg_brush);
    }
    case WM_CTLCOLORBTN:
      if (!st) break;
      return reinterpret_cast<LRESULT>(st->bg_brush);
    case WM_DRAWITEM:
      if (st) draw_button(*st, *reinterpret_cast<const DRAWITEMSTRUCT*>(lp));
      return TRUE;
    case WM_TIMER:
      if (st && wp == kTimerId) refresh(*st);  // the countdown
      return 0;
    case WM_COMMAND:
      if (!st || HIWORD(wp) != BN_CLICKED) break;
      if (LOWORD(wp) == kIdNew) fetch_new(*st);
      else if (LOWORD(wp) == kIdDone) st->done = true;
      return 0;
    case WM_CLOSE:
      if (st) st->done = true;
      return 0;
    default:
      break;
  }
  return DefWindowProcW(h, msg, wp, lp);
}

void register_class(HINSTANCE hinst) {
  if (g_registered) return;
  WNDCLASSEXW wc{};
  wc.cbSize = sizeof wc;
  wc.lpfnWndProc = dialog_proc;
  wc.hInstance = hinst;
  wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
  wc.hIcon = LoadIconW(hinst, MAKEINTRESOURCEW(IDI_MAX_APP));
  wc.hIconSm = wc.hIcon;
  wc.lpszClassName = kClassName;
  RegisterClassExW(&wc);
  g_registered = true;
}

}  // namespace

void run_pair_dialog(HINSTANCE hinst, UINT dpi, bool dark, const PairFetch& fetch) {
  if (g_open) return;
  register_class(hinst);
  State st;
  st.hinst = hinst;
  st.dpi = dpi ? dpi : 96;
  st.dark = dark;
  st.fetch = &fetch;
  apply_theme(st);
  RECT rc{0, 0, scaled(kWidth, st.dpi), scaled(kHeight, st.dpi)};
  const DWORD style = WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_CLIPCHILDREN;
  AdjustWindowRectExForDpi(&rc, style, FALSE, 0, st.dpi);
  const int outer_w = rc.right - rc.left, outer_h = rc.bottom - rc.top;
  const int x = (GetSystemMetrics(SM_CXSCREEN) - outer_w) / 2;
  const int y = (GetSystemMetrics(SM_CYSCREEN) - outer_h) / 3;
  st.hwnd = CreateWindowExW(0, kClassName, L"Max - pair a phone", style, x, y, outer_w, outer_h, nullptr, nullptr, hinst, &st);
  if (!st.hwnd) {
    DeleteObject(st.bg_brush);
    DeleteObject(st.field_brush);
    return;
  }
  const BOOL dark_title = dark ? TRUE : FALSE;
  DwmSetWindowAttribute(st.hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark_title, sizeof dark_title);
  const int corner = 2;  // DWMWCP_ROUND
  DwmSetWindowAttribute(st.hwnd, 33 /* DWMWA_WINDOW_CORNER_PREFERENCE */, &corner, sizeof corner);
  if (!st.hc) {
    DwmSetWindowAttribute(st.hwnd, 35 /* DWMWA_CAPTION_COLOR */, &st.bg, sizeof st.bg);
    DwmSetWindowAttribute(st.hwnd, 36 /* DWMWA_TEXT_COLOR */, &st.fg, sizeof st.fg);
    DwmSetWindowAttribute(st.hwnd, DWMWA_BORDER_COLOR, &st.border, sizeof st.border);
  }
  g_open = &st;
  fetch_new(st);
  SetTimer(st.hwnd, kTimerId, 1000, nullptr);
  ShowWindow(st.hwnd, SW_SHOW);
  SetForegroundWindow(st.hwnd);
  MSG m{};
  while (!st.done) {
    const BOOL r = GetMessageW(&m, nullptr, 0, 0);
    if (r == 0) {  // WM_QUIT: leave and pass the quit on to the caller's loop
      PostQuitMessage(static_cast<int>(m.wParam));
      break;
    }
    if (r < 0) break;
    if (m.message == WM_KEYDOWN && m.wParam == VK_RETURN && GetParent(m.hwnd) == st.hwnd && GetDlgCtrlID(m.hwnd) != kIdDone) {
      SendMessageW(m.hwnd, BM_CLICK, 0, 0);  // Enter on a focused New code presses it
      continue;
    }
    if (IsDialogMessageW(st.hwnd, &m)) continue;
    TranslateMessage(&m);
    DispatchMessageW(&m);
  }
  g_open = nullptr;
  KillTimer(st.hwnd, kTimerId);
  if (IsWindow(st.hwnd)) DestroyWindow(st.hwnd);
  for (HFONT f : {st.font, st.font_bold, st.font_code})
    if (f) DeleteObject(f);
  if (st.bg_brush) DeleteObject(st.bg_brush);
  if (st.field_brush) DeleteObject(st.field_brush);
}

void cancel_open_pair_dialog() {
  if (g_open && IsWindow(g_open->hwnd)) PostMessageW(g_open->hwnd, WM_CLOSE, 0, 0);
}

}  // namespace max::gui
