#include "gui/remote_banner.hpp"

#include "core/util.hpp"

namespace max::gui {

namespace {
constexpr wchar_t kClass[] = L"MaxRemoteBanner";
std::wstring g_text;

LRESULT CALLBACK proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
  switch (msg) {
    case WM_NCHITTEST:
      return HTTRANSPARENT;
    case WM_MOUSEACTIVATE:
      return MA_NOACTIVATEANDEAT;
    case WM_ERASEBKGND:
      return 1;
    case WM_PAINT: {
      PAINTSTRUCT ps;
      HDC dc = BeginPaint(h, &ps);
      RECT r;
      GetClientRect(h, &r);
      HBRUSH red = CreateSolidBrush(RGB(176, 0, 32));
      FillRect(dc, &r, red);
      DeleteObject(red);
      SetBkMode(dc, TRANSPARENT);
      SetTextColor(dc, RGB(255, 255, 255));
      HFONT f = CreateFontW(-MulDiv(11, GetDpiForWindow(h), 72), 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
      HGDIOBJ old = SelectObject(dc, f);
      DrawTextW(dc, g_text.c_str(), -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
      SelectObject(dc, old);
      DeleteObject(f);
      EndPaint(h, &ps);
      return 0;
    }
    default:
      return DefWindowProcW(h, msg, wp, lp);
  }
}
}  // namespace

void RemoteBanner::show(HINSTANCE hinst, const std::string& text) {
  g_text = widen(text);
  if (hwnd_) {
    InvalidateRect(hwnd_, nullptr, TRUE);
    return;
  }
  WNDCLASSEXW wc{};
  wc.cbSize = sizeof wc;
  wc.lpfnWndProc = proc;
  wc.hInstance = hinst;
  wc.lpszClassName = kClass;
  if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return;
  const DWORD ex = WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_TOPMOST;
  hwnd_ = CreateWindowExW(ex, kClass, L"Max phone control", WS_POPUP, 0, 0, 1, 1, nullptr, nullptr, hinst, nullptr);
  if (!hwnd_) return;
  SetLayeredWindowAttributes(hwnd_, 0, 235, LWA_ALPHA);
  SetWindowDisplayAffinity(hwnd_, WDA_EXCLUDEFROMCAPTURE);  // failure is fine: the banner then shows in the phone's frame
  const UINT dpi = GetDpiForWindow(hwnd_);
  const int w = MulDiv(640, dpi, 96), h = MulDiv(36, dpi, 96);
  const int x = (GetSystemMetrics(SM_CXSCREEN) - w) / 2;
  SetWindowPos(hwnd_, HWND_TOPMOST, x, 0, w, h, SWP_NOACTIVATE | SWP_SHOWWINDOW);
}

void RemoteBanner::hide() {
  if (!hwnd_) return;
  DestroyWindow(hwnd_);
  hwnd_ = nullptr;
}

}  // namespace max::gui
