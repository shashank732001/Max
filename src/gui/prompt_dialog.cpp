#include "gui/prompt_dialog.hpp"

#include <dwmapi.h>
#include <commctrl.h>

#include <cwchar>
#include <string_view>
#include <vector>

#include "core/util.hpp"
#include "gui/gui_logic.hpp"
#include "gui/gui_resource.h"
#include "gui/view.hpp"

namespace max::gui {

namespace {

constexpr wchar_t kClassName[] = L"MaxPromptDialog";
constexpr int kIdEdit = 100;
constexpr int kIdShow = 101;
constexpr int kIdOk = IDOK;
constexpr int kIdCancel = IDCANCEL;
constexpr int kWidth = 360;   // logical pixels
constexpr int kHeight = 150;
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
  COLORREF bg = 0, fg = 0, field = 0, accent = 0, accent_press = 0, btn = 0, btn_press = 0;
  HBRUSH bg_brush = nullptr;
  HBRUSH field_brush = nullptr;
  HFONT font = nullptr;
  HFONT font_bold = nullptr;
  std::string answer;  // filled on OK, moved out by run_prompt_dialog, then wiped
};

DialogState* g_open = nullptr;
bool g_registered = false;

COLORREF to_colorref(Rgba c) {
  return RGB(static_cast<int>(c.r * 255.0f + 0.5f), static_cast<int>(c.g * 255.0f + 0.5f), static_cast<int>(c.b * 255.0f + 0.5f));
}

int scaled(int logical, UINT dpi) { return MulDiv(logical, static_cast<int>(dpi), 96); }

void apply_theme(DialogState& st) {
  const Palette p = palette_for(st.dark);
  st.bg = to_colorref(p.pop);
  st.fg = to_colorref(p.fg);
  st.field = st.dark ? RGB(26, 29, 41) : RGB(255, 255, 255);
  st.accent = to_colorref(p.accent_deep);
  st.accent_press = to_colorref(p.accent_press);
  st.btn = to_colorref(p.btn);
  st.btn_press = to_colorref(p.btn_press);
  st.bg_brush = CreateSolidBrush(st.bg);
  st.field_brush = CreateSolidBrush(st.field);
}

HFONT make_font(UINT dpi, int weight) {
  return CreateFontW(-MulDiv(14, static_cast<int>(dpi), 72), 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                     CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI Variable Text");
}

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
  const bool showing = SendMessageW(st.show, BM_GETCHECK, 0, 0) == BST_CHECKED;
  SendMessageW(st.edit, EM_SETPASSWORDCHAR, showing ? 0 : kDotMask, 0);
  InvalidateRect(st.edit, nullptr, TRUE);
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

void create_children(HWND h, DialogState& st) {
  const UINT dpi = st.dpi;
  st.font = make_font(dpi, FW_NORMAL);
  st.font_bold = make_font(dpi, FW_SEMIBOLD);
  // The first child is the prompt's label; run_prompt_dialog sets its text.
  st.label = CreateWindowExW(0, L"STATIC", L"", WS_CHILD | WS_VISIBLE | SS_LEFT, scaled(24, dpi), scaled(20, dpi), scaled(312, dpi),
                             scaled(22, dpi), h, nullptr, st.hinst, nullptr);
  SendMessageW(st.label, WM_SETFONT, reinterpret_cast<WPARAM>(st.font), TRUE);

  DWORD style = WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL | WS_BORDER;
  if (st.secret) style |= ES_PASSWORD;
  st.edit = CreateWindowExW(0, L"EDIT", L"", style, scaled(24, dpi), scaled(48, dpi), scaled(312, dpi), scaled(34, dpi), h,
                            reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdEdit)), st.hinst, nullptr);
  if (st.secret) SendMessageW(st.edit, EM_SETPASSWORDCHAR, kDotMask, 0);
  SendMessageW(st.edit, EM_SETLIMITTEXT, 1024, 0);
  SendMessageW(st.edit, WM_SETFONT, reinterpret_cast<WPARAM>(st.font), TRUE);
  SetWindowSubclass(st.edit, edit_proc, 1, reinterpret_cast<DWORD_PTR>(&st));

  if (st.eleven) {
    st.show = CreateWindowExW(0, L"BUTTON", L"Show while typing", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTOCHECKBOX,
                              scaled(24, dpi), scaled(92, dpi), scaled(200, dpi), scaled(22, dpi), h,
                              reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdShow)), st.hinst, nullptr);
    SendMessageW(st.show, WM_SETFONT, reinterpret_cast<WPARAM>(st.font), TRUE);
  }

  CreateWindowExW(0, L"BUTTON", L"Cancel", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW, scaled(132, dpi), scaled(100, dpi),
                  scaled(96, dpi), scaled(36, dpi), h, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdCancel)), st.hinst, nullptr);
  CreateWindowExW(0, L"BUTTON", L"OK", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW, scaled(240, dpi), scaled(100, dpi),
                  scaled(96, dpi), scaled(36, dpi), h, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdOk)), st.hinst, nullptr);
  SetFocus(st.edit);
}

void draw_button(DialogState& st, const DRAWITEMSTRUCT& d) {
  const bool is_ok = d.CtlID == static_cast<UINT>(kIdOk);
  COLORREF fill = is_ok ? st.accent : st.btn;
  if (d.itemState & ODS_SELECTED) fill = is_ok ? st.accent_press : st.btn_press;
  RECT rc = d.rcItem;
  FillRect(d.hDC, &rc, st.bg_brush);  // the corners outside the pill show the dialog colour
  HBRUSH brush = CreateSolidBrush(fill);
  HGDIOBJ old_brush = SelectObject(d.hDC, brush);
  HGDIOBJ old_pen = SelectObject(d.hDC, GetStockObject(NULL_PEN));
  HGDIOBJ old_font = SelectObject(d.hDC, st.font_bold);
  const int h = rc.bottom - rc.top;
  RoundRect(d.hDC, rc.left, rc.top, rc.right, rc.bottom, h, h);
  wchar_t text[64] = {};
  GetWindowTextW(d.hwndItem, text, 64);
  SetBkMode(d.hDC, TRANSPARENT);
  SetTextColor(d.hDC, is_ok ? RGB(255, 255, 255) : st.fg);
  DrawTextW(d.hDC, text, -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
  SelectObject(d.hDC, old_font);
  SelectObject(d.hDC, old_pen);
  SelectObject(d.hDC, old_brush);
  DeleteObject(brush);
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
      if (id == kIdOk && HIWORD(wp) == BN_CLICKED) take_answer(*st);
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
  const DWORD style = WS_POPUP | WS_CAPTION | WS_SYSMENU;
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
  // The caption follows the dialog palette, and the title text is set explicitly, so it stays readable (Windows 11).
  const COLORREF caption_bg = dark ? RGB(20, 22, 32) : RGB(238, 240, 247);
  const COLORREF caption_fg = dark ? RGB(236, 238, 244) : RGB(23, 25, 35);
  DwmSetWindowAttribute(st.hwnd, 35 /* DWMWA_CAPTION_COLOR */, &caption_bg, sizeof caption_bg);
  DwmSetWindowAttribute(st.hwnd, 36 /* DWMWA_TEXT_COLOR */, &caption_fg, sizeof caption_fg);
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
