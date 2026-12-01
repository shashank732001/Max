#include "gui/prompt_dialog.hpp"

#include <dwmapi.h>
#include <commctrl.h>
#include <d2d1.h>
#include <wrl/client.h>

#include <cwchar>
#include <string_view>
#include <vector>

#include "core/util.hpp"
#include "gui/gui_logic.hpp"
#include "gui/gui_resource.h"

namespace max::gui {

namespace {

constexpr wchar_t kClassName[] = L"MaxPromptDialog";
constexpr int kIdEdit = 100;
constexpr int kIdShow = 101;
constexpr int kIdOk = IDOK;
constexpr int kIdCancel = IDCANCEL;
constexpr int kWidth = 360;   // logical pixels
constexpr int kHeight = 176;
#ifndef DWMWA_BORDER_COLOR
#define DWMWA_BORDER_COLOR 34
#endif
#ifndef DWMWCP_ROUND
#define DWMWCP_ROUND 2
#endif
constexpr wchar_t kDotMask = 0x2022;

struct DialogState {
  HWND hwnd = nullptr;
  HWND edit = nullptr;
  HWND show = nullptr;
  HWND label = nullptr;
  HINSTANCE hinst = nullptr;
  UINT dpi = 96;
  bool dark = true;
  bool secret = true;
  bool passphrase = false;
  bool eleven = false;
  bool done = false;
  bool ok = false;
  bool hc = false;       // high contrast: system colours, 2 px borders
  bool show_on = false;  // "Show while typing" (owner-drawn switch: BM_GETCHECK does not apply)
  HWND hot = nullptr;    // the button under the mouse
  COLORREF bg = 0, fg = 0, muted = 0, field = 0, border = 0, accent = 0, accent_press = 0, on_accent = 0, focus = 0;
  Microsoft::WRL::ComPtr<ID2D1Factory> d2d;
  Microsoft::WRL::ComPtr<ID2D1DCRenderTarget> rt;
  HBRUSH bg_brush = nullptr;
  HBRUSH field_brush = nullptr;
  HFONT font = nullptr;
  HFONT font_bold = nullptr;
  std::string answer;  // filled on OK, moved out by run_prompt_dialog, then wiped
};

DialogState* g_open = nullptr;
bool g_registered = false;

int scaled(int logical, UINT dpi) { return MulDiv(logical, static_cast<int>(dpi), 96); }

bool high_contrast() {
  HIGHCONTRASTW hc{};
  hc.cbSize = sizeof hc;
  return SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof hc, &hc, 0) && (hc.dwFlags & HCF_HIGHCONTRASTON) != 0;
}

// Opaque sheet, local colours (the dialog does not depend on the main window palette).
void apply_theme(DialogState& st) {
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

/// Antialiased rounded rectangle on `dc` inside `rc`: optional fill, optional stroke (`w` px, inside the edge).  Without Direct2D
/// nothing is drawn (the sheet colour stays).
void round_rect(DialogState& st, HDC dc, const RECT& rc, float radius, const COLORREF* fill, const COLORREF* stroke, float w) {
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

HFONT make_font(UINT dpi, int weight) {
  return CreateFontW(-MulDiv(15, static_cast<int>(dpi), 96), 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                     CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI Variable Text");
}

RECT field_box(const DialogState& st) { return RECT{scaled(24, st.dpi), scaled(48, st.dpi), scaled(336, st.dpi), scaled(88, st.dpi)}; }

/// Copy the edit text into the answer, then wipe every copy of it that this code can reach.
void take_answer(DialogState& st) {
  const int len = GetWindowTextLengthW(st.edit);
  std::vector<wchar_t> buf(static_cast<std::size_t>(len) + 1, L'\0');
  GetWindowTextW(st.edit, buf.data(), len + 1);
  st.answer = narrow(std::wstring_view(buf.data(), std::char_traits<wchar_t>::length(buf.data())));
  SecureZeroMemory(buf.data(), buf.size() * sizeof(wchar_t));
  SetWindowTextW(st.edit, L"");  // the control no longer holds the value
  SendMessageW(st.edit, EM_EMPTYUNDOBUFFER, 0, 0);
  st.ok = true;
  st.done = true;
}

void toggle_show(DialogState& st) {
  st.show_on = !st.show_on;
  SendMessageW(st.edit, EM_SETPASSWORDCHAR, st.show_on ? 0 : kDotMask, 0);
  InvalidateRect(st.edit, nullptr, TRUE);
  InvalidateRect(st.show, nullptr, TRUE);
}

/// Edit control rules: Enter is OK, Escape is Cancel; a passphrase cannot be copied or cut (paste stays allowed).
LRESULT CALLBACK edit_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR ref) {
  auto* st = reinterpret_cast<DialogState*>(ref);
  switch (msg) {
    case WM_KEYDOWN:
      if (wp == VK_RETURN) {
        SendMessageW(GetParent(h), WM_COMMAND, MAKEWPARAM(kIdOk, BN_CLICKED), 0);
        return 0;
      }
      if (wp == VK_ESCAPE) {
        SendMessageW(GetParent(h), WM_CLOSE, 0, 0);
        return 0;
      }
      if (st->passphrase && (GetKeyState(VK_CONTROL) & 0x8000) != 0 && (wp == 'C' || wp == 'X')) return 0;
      break;
    case WM_CHAR:
      if (st->passphrase && (wp == 0x03 || wp == 0x18)) return 0;  // Ctrl+C and Ctrl+X as characters
      break;
    case WM_COPY:
    case WM_CUT:
    case WM_CONTEXTMENU:
      if (st->passphrase) return 0;
      break;
    case WM_NCDESTROY:
      RemoveWindowSubclass(h, edit_proc, id);
      break;
    default:
      break;
  }
  return DefSubclassProc(h, msg, wp, lp);
}

/// Buttons: track the mouse for the hover look (owner-draw does not report it).
LRESULT CALLBACK button_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR ref) {
  auto* st = reinterpret_cast<DialogState*>(ref);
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

void create_children(HWND h, DialogState& st) {
  const UINT dpi = st.dpi;
  st.font = make_font(dpi, FW_NORMAL);
  st.font_bold = make_font(dpi, FW_SEMIBOLD);
  D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, st.d2d.GetAddressOf());
  if (st.d2d) {
    const D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_DEFAULT, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 0, 0,
        D2D1_RENDER_TARGET_USAGE_NONE, D2D1_FEATURE_LEVEL_DEFAULT);
    st.d2d->CreateDCRenderTarget(&props, &st.rt);
  }
  // The first child is the prompt's label; run_prompt_dialog sets its text.
  st.label = CreateWindowExW(0, L"STATIC", L"", WS_CHILD | WS_VISIBLE | SS_LEFT, scaled(24, dpi), scaled(20, dpi), scaled(312, dpi),
                             scaled(22, dpi), h, nullptr, st.hinst, nullptr);
  SendMessageW(st.label, WM_SETFONT, reinterpret_cast<WPARAM>(st.font_bold), TRUE);

  DWORD style = WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL;
  if (st.secret) style |= ES_PASSWORD;
  st.edit = CreateWindowExW(0, L"EDIT", L"", style, scaled(34, dpi), scaled(57, dpi), scaled(292, dpi), scaled(22, dpi), h,
                            reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdEdit)), st.hinst, nullptr);
  if (st.secret) SendMessageW(st.edit, EM_SETPASSWORDCHAR, kDotMask, 0);
  SendMessageW(st.edit, EM_SETLIMITTEXT, 1024, 0);
  SendMessageW(st.edit, WM_SETFONT, reinterpret_cast<WPARAM>(st.font), TRUE);
  SetWindowSubclass(st.edit, edit_proc, 1, reinterpret_cast<DWORD_PTR>(&st));

  if (st.eleven) {
    st.show = CreateWindowExW(0, L"BUTTON", L"Show while typing", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
                              scaled(24, dpi), scaled(100, dpi), scaled(220, dpi), scaled(22, dpi), h,
                              reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdShow)), st.hinst, nullptr);
    SendMessageW(st.show, WM_SETFONT, reinterpret_cast<WPARAM>(st.font), TRUE);
    SetWindowSubclass(st.show, button_proc, 1, reinterpret_cast<DWORD_PTR>(&st));
  }

  HWND cancel = CreateWindowExW(0, L"BUTTON", L"Cancel", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW, scaled(132, dpi), scaled(128, dpi),
                  scaled(96, dpi), scaled(36, dpi), h, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdCancel)), st.hinst, nullptr);
  HWND ok = CreateWindowExW(0, L"BUTTON", L"OK", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW, scaled(240, dpi), scaled(128, dpi),
                  scaled(96, dpi), scaled(36, dpi), h, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdOk)), st.hinst, nullptr);
  SetWindowSubclass(cancel, button_proc, 1, reinterpret_cast<DWORD_PTR>(&st));
  SetWindowSubclass(ok, button_proc, 1, reinterpret_cast<DWORD_PTR>(&st));
  SetFocus(st.edit);
}

void draw_focus_ring(DialogState& st, HDC dc, const RECT& rc, float radius) {
  round_rect(st, dc, rc, radius, nullptr, &st.focus, 2.0f);
}

// OK = accent pill, Cancel = outline pill; the "Show while typing" row is a 40 x 22 switch plus its label.  Hover, press and a
// 2 px focus ring on the outside of the pill.
void draw_button(DialogState& st, const DRAWITEMSTRUCT& d) {
  RECT rc = d.rcItem;
  FillRect(d.hDC, &rc, st.bg_brush);
  const bool focus = (d.itemState & ODS_FOCUS) != 0;
  const bool down = (d.itemState & ODS_SELECTED) != 0;
  const bool hot = st.hot == d.hwndItem;
  HGDIOBJ old_font = SelectObject(d.hDC, st.font);
  SetBkMode(d.hDC, TRANSPARENT);
  if (d.CtlID == static_cast<UINT>(kIdShow)) {
    const int sw = scaled(40, st.dpi), sh = scaled(22, st.dpi);
    const int top = rc.top + (rc.bottom - rc.top - sh) / 2;
    RECT sr{rc.left, top, rc.left + sw, top + sh};
    const COLORREF track = st.show_on ? (hot ? st.accent_press : st.accent) : st.field;
    round_rect(st, d.hDC, sr, static_cast<float>(sh) / 2, &track, st.show_on ? nullptr : &st.border, st.hc ? 2.0f : 1.0f);
    const int kd = sh - scaled(6, st.dpi);
    const int kx = st.show_on ? sr.right - scaled(3, st.dpi) - kd : sr.left + scaled(3, st.dpi);
    RECT kr{kx, sr.top + scaled(3, st.dpi), kx + kd, sr.top + scaled(3, st.dpi) + kd};
    const COLORREF knob = st.show_on ? st.on_accent : st.muted;
    round_rect(st, d.hDC, kr, static_cast<float>(kd) / 2, &knob, nullptr, 0);
    wchar_t text[64] = {};
    GetWindowTextW(d.hwndItem, text, 64);
    SetTextColor(d.hDC, st.fg);
    RECT tr{sr.right + scaled(10, st.dpi), rc.top, rc.right, rc.bottom};
    DrawTextW(d.hDC, text, -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
    if (focus) {
      RECT fr{rc.left, sr.top - scaled(2, st.dpi), sr.right + scaled(2, st.dpi), sr.bottom + scaled(2, st.dpi)};
      draw_focus_ring(st, d.hDC, fr, static_cast<float>(sh) / 2 + 2);
    }
  } else {
    const bool is_ok = d.CtlID == static_cast<UINT>(kIdOk);
    const int pad = scaled(3, st.dpi);
    RECT pr{rc.left + pad, rc.top + pad, rc.right - pad, rc.bottom - pad};
    const float radius = static_cast<float>(pr.bottom - pr.top) / 2;
    COLORREF fill = st.bg;
    if (is_ok) fill = down || hot ? st.accent_press : st.accent;
    else if (down || hot) fill = st.field;
    if (is_ok) round_rect(st, d.hDC, pr, radius, &fill, nullptr, 0);
    else round_rect(st, d.hDC, pr, radius, &fill, &st.border, st.hc ? 2.0f : 1.0f);
    wchar_t text[64] = {};
    GetWindowTextW(d.hwndItem, text, 64);
    SelectObject(d.hDC, st.font_bold);
    SetTextColor(d.hDC, is_ok ? st.on_accent : st.fg);
    DrawTextW(d.hDC, text, -1, &pr, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    if (focus) draw_focus_ring(st, d.hDC, rc, static_cast<float>(rc.bottom - rc.top) / 2);
  }
  SelectObject(d.hDC, old_font);
}

// The rounded container behind the edit: fill, 1 px border, 2 px focus ring while the edit has focus.
void paint_field(DialogState& st, HDC dc) {
  const RECT fb = field_box(st);
  const bool focus = GetFocus() == st.edit;
  const COLORREF stroke = focus ? st.focus : st.border;
  round_rect(st, dc, fb, static_cast<float>(scaled(12, st.dpi)), &st.field, &stroke, focus || st.hc ? 2.0f : 1.0f);
}

LRESULT CALLBACK dialog_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
  auto* st = reinterpret_cast<DialogState*>(GetWindowLongPtrW(h, GWLP_USERDATA));
  switch (msg) {
    case WM_NCCREATE: {
      const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lp);
      SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
      return TRUE;
    }
    case WM_CREATE:
      if (st) create_children(h, *st);
      return 0;
    case WM_PAINT: {
      if (!st) break;
      PAINTSTRUCT ps{};
      HDC dc = BeginPaint(h, &ps);
      paint_field(*st, dc);
      EndPaint(h, &ps);
      return 0;
    }
    case WM_SETFOCUS:
      if (st && st->edit) SetFocus(st->edit);
      return 0;
    case WM_ERASEBKGND: {
      if (!st) break;
      RECT rc{};
      GetClientRect(h, &rc);
      FillRect(reinterpret_cast<HDC>(wp), &rc, st->bg_brush);
      return 1;
    }
    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLORBTN: {
      if (!st) break;
      HDC dc = reinterpret_cast<HDC>(wp);
      SetTextColor(dc, st->fg);
      SetBkMode(dc, TRANSPARENT);
      return reinterpret_cast<LRESULT>(st->bg_brush);
    }
    case WM_CTLCOLOREDIT: {
      if (!st) break;
      HDC dc = reinterpret_cast<HDC>(wp);
      SetTextColor(dc, st->fg);
      SetBkColor(dc, st->field);
      return reinterpret_cast<LRESULT>(st->field_brush);
    }
    case WM_DRAWITEM:
      if (st) draw_button(*st, *reinterpret_cast<const DRAWITEMSTRUCT*>(lp));
      return TRUE;
    case WM_COMMAND: {
      if (!st) break;
      const int id = LOWORD(wp);
      if (id == kIdEdit) {
        if (HIWORD(wp) == EN_SETFOCUS || HIWORD(wp) == EN_KILLFOCUS) {
          const RECT fb = field_box(*st);
          InvalidateRect(h, &fb, FALSE);
        }
      } else if (id == kIdOk && HIWORD(wp) == BN_CLICKED) take_answer(*st);
      else if (id == kIdCancel && HIWORD(wp) == BN_CLICKED) st->done = true;
      else if (id == kIdShow && HIWORD(wp) == BN_CLICKED) toggle_show(*st);
      return 0;
    }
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

bool run_prompt_dialog(HINSTANCE hinst, UINT dpi, bool dark, const std::string& prompt, bool secret, std::string& answer) {
  if (g_open) return false;
  register_class(hinst);

  DialogState st;
  st.hinst = hinst;
  st.dpi = dpi ? dpi : 96;
  st.dark = dark;
  st.secret = secret;
  st.passphrase = is_passphrase_prompt(prompt);
  st.eleven = secret && is_elevenlabs_prompt(prompt);
  apply_theme(st);

  RECT rc{0, 0, scaled(kWidth, st.dpi), scaled(kHeight, st.dpi)};
  const DWORD style = WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_CLIPCHILDREN;
  AdjustWindowRectExForDpi(&rc, style, FALSE, 0, st.dpi);
  const int outer_w = rc.right - rc.left;
  const int outer_h = rc.bottom - rc.top;
  const int x = (GetSystemMetrics(SM_CXSCREEN) - outer_w) / 2;
  const int y = (GetSystemMetrics(SM_CYSCREEN) - outer_h) / 3;
  const std::wstring title = widen(prompt_title(prompt));
  // The label text is set from the prompt once the controls exist (see create_children).
  st.hwnd = CreateWindowExW(0, kClassName, title.c_str(), style, x, y, outer_w, outer_h, nullptr, nullptr, hinst, &st);
  if (!st.hwnd) {
    DeleteObject(st.bg_brush);
    DeleteObject(st.field_brush);
    return false;
  }
  const BOOL dark_title = dark ? TRUE : FALSE;
  DwmSetWindowAttribute(st.hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark_title, sizeof dark_title);
  const int corner = DWMWCP_ROUND;
  DwmSetWindowAttribute(st.hwnd, 33 /* DWMWA_WINDOW_CORNER_PREFERENCE */, &corner, sizeof corner);
  if (!st.hc) {
    // The caption follows the sheet and the title text is set explicitly, so it stays readable (Windows 11).
    DwmSetWindowAttribute(st.hwnd, 35 /* DWMWA_CAPTION_COLOR */, &st.bg, sizeof st.bg);
    DwmSetWindowAttribute(st.hwnd, 36 /* DWMWA_TEXT_COLOR */, &st.fg, sizeof st.fg);
    DwmSetWindowAttribute(st.hwnd, DWMWA_BORDER_COLOR, &st.border, sizeof st.border);
  }
  SetWindowTextW(st.hwnd, title.c_str());
  g_open = &st;
  const std::wstring label = widen(prompt_label(prompt));
  SetWindowTextW(st.label, label.c_str());

  ShowWindow(st.hwnd, SW_SHOW);
  SetForegroundWindow(st.hwnd);
  MSG m{};
  while (!st.done) {
    const BOOL r = GetMessageW(&m, nullptr, 0, 0);
    if (r == 0) {  // WM_QUIT: leave the dialog as cancelled and pass the quit on to the caller's loop
      PostQuitMessage(static_cast<int>(m.wParam));
      break;
    }
    if (r < 0) break;
    // Enter on a focused Cancel or switch presses that button (IsDialogMessage would press OK); Tab, Space and Esc are its.
    if (m.message == WM_KEYDOWN && m.wParam == VK_RETURN && m.hwnd != st.edit && GetParent(m.hwnd) == st.hwnd && GetDlgCtrlID(m.hwnd) != kIdOk) {
      SendMessageW(m.hwnd, BM_CLICK, 0, 0);
      continue;
    }
    if (IsDialogMessageW(st.hwnd, &m)) continue;
    TranslateMessage(&m);
    DispatchMessageW(&m);
  }
  g_open = nullptr;
  if (IsWindow(st.hwnd)) DestroyWindow(st.hwnd);
  if (st.font) DeleteObject(st.font);
  if (st.font_bold) DeleteObject(st.font_bold);
  if (st.bg_brush) DeleteObject(st.bg_brush);
  if (st.field_brush) DeleteObject(st.field_brush);

  if (!st.ok) {
    wipe_string(st.answer);
    return false;
  }
  answer = std::move(st.answer);
  wipe_string(st.answer);
  return true;
}

void cancel_open_prompt_dialog() {
  if (g_open && IsWindow(g_open->hwnd)) PostMessageW(g_open->hwnd, WM_CLOSE, 0, 0);
}

}  // namespace max::gui
