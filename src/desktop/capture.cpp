// Screen / foreground-window capture (GDI BitBlt from the screen DC, like Pillow's ImageGrab) and JPEG encoding with
// WIC (resize with a high-quality cubic scaler, quality 85).  Pixel data is never logged or written anywhere.
#include <windows.h>

#include <dwmapi.h>
#include <propidl.h>
#include <wincodec.h>
#include <wrl/client.h>

#include "desktop/desktop.hpp"
#include "desktop/remote.hpp"

namespace max::desktop {

using Microsoft::WRL::ComPtr;

std::string base64_encode(const std::vector<uint8_t>& b) {
  static const char* t = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  out.reserve((b.size() + 2) / 3 * 4);
  size_t i = 0;
  for (; i + 2 < b.size(); i += 3) {
    const uint32_t v = (uint32_t{b[i]} << 16) | (uint32_t{b[i + 1]} << 8) | b[i + 2];
    out += t[v >> 18]; out += t[(v >> 12) & 63]; out += t[(v >> 6) & 63]; out += t[v & 63];
  }
  if (i + 1 == b.size()) {
    const uint32_t v = uint32_t{b[i]} << 16;
    out += t[v >> 18]; out += t[(v >> 12) & 63]; out += "==";
  } else if (i + 2 == b.size()) {
    const uint32_t v = (uint32_t{b[i]} << 16) | (uint32_t{b[i + 1]} << 8);
    out += t[v >> 18]; out += t[(v >> 12) & 63]; out += t[(v >> 6) & 63]; out += '=';
  }
  return out;
}

namespace {

/// Thread-scoped per-monitor DPI awareness so rectangles and grabs use physical pixels (the process stays unchanged).
struct DpiScope {
  DPI_AWARENESS_CONTEXT old = nullptr;
  DpiScope() { old = SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2); }
  DpiScope(const DpiScope&) = delete;
  DpiScope& operator=(const DpiScope&) = delete;
  ~DpiScope() {
    if (old) SetThreadDpiAwarenessContext(old);
  }
};

struct ScreenDc {
  HDC dc;
  ScreenDc() : dc(GetDC(nullptr)) {}
  ScreenDc(const ScreenDc&) = delete;
  ScreenDc& operator=(const ScreenDc&) = delete;
  ~ScreenDc() {
    if (dc) ReleaseDC(nullptr, dc);
  }
};
struct MemDc {
  HDC dc;
  explicit MemDc(HDC like) : dc(CreateCompatibleDC(like)) {}
  MemDc(const MemDc&) = delete;
  MemDc& operator=(const MemDc&) = delete;
  ~MemDc() {
    if (dc) DeleteDC(dc);
  }
};
struct GdiObj {
  HGDIOBJ o;
  explicit GdiObj(HGDIOBJ x) : o(x) {}
  GdiObj(const GdiObj&) = delete;
  GdiObj& operator=(const GdiObj&) = delete;
  ~GdiObj() {
    if (o) DeleteObject(o);
  }
};

GrabResult grab_rect(int left, int top, int width, int height) {
  if (width < 1 || height < 1) return {std::nullopt, "the capture area has no size"};
  ScreenDc screen;
  if (!screen.dc) return {std::nullopt, "could not open the screen"};
  MemDc mem(screen.dc);
  BITMAPINFO bi{};
  bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
  bi.bmiHeader.biWidth = width;
  bi.bmiHeader.biHeight = -height;  // top-down
  bi.bmiHeader.biPlanes = 1;
  bi.bmiHeader.biBitCount = 32;
  bi.bmiHeader.biCompression = BI_RGB;
  void* bits = nullptr;
  GdiObj dib(CreateDIBSection(screen.dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0));
  if (!dib.o || !bits) return {std::nullopt, "could not allocate the image"};
  HGDIOBJ old = SelectObject(mem.dc, dib.o);
  const BOOL ok = BitBlt(mem.dc, 0, 0, width, height, screen.dc, left, top, SRCCOPY | CAPTUREBLT);
  SelectObject(mem.dc, old);
  if (!ok) return {std::nullopt, "the screen could not be copied"};
  Bitmap bmp;
  bmp.width = width;
  bmp.height = height;
  bmp.left = left;
  bmp.top = top;
  bmp.bgra.assign(static_cast<const uint8_t*>(bits), static_cast<const uint8_t*>(bits) + static_cast<size_t>(width) * static_cast<size_t>(height) * 4);
  return {std::move(bmp), ""};
}

}  // namespace

Grabber make_win32_grabber() {
  return [](const std::string& mode) -> GrabResult {
    try {
      DpiScope dpi;
      if (mode == "primary") {  // the phone remote: the monitor holding (0,0), read afresh each time
        const DesktopRect p = primary_monitor_rect();
        return grab_rect(p.x, p.y, p.w, p.h);
      }
      if (mode == "screen")
        return grab_rect(GetSystemMetrics(SM_XVIRTUALSCREEN), GetSystemMetrics(SM_YVIRTUALSCREEN), GetSystemMetrics(SM_CXVIRTUALSCREEN),
                         GetSystemMetrics(SM_CYVIRTUALSCREEN));
      HWND hwnd = GetForegroundWindow();
      if (!hwnd || IsIconic(hwnd)) return {std::nullopt, "no visible foreground window"};
      RECT r{};
      if (FAILED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &r, sizeof r)) && !GetWindowRect(hwnd, &r))
        return {std::nullopt, "could not read the window rectangle"};
      if (r.right - r.left < 2 || r.bottom - r.top < 2) return {std::nullopt, "the foreground window has no size"};
      return grab_rect(r.left, r.top, r.right - r.left, r.bottom - r.top);
    } catch (const std::exception&) {
      return {std::nullopt, "Exception"};
    }
  };
}

JpegEncoder make_wic_jpeg_encoder(float quality, bool fast) {
  return [quality, fast](const Bitmap& bmp, int w, int h) -> std::vector<uint8_t> {
    auto check = [](HRESULT hr, const char* what) {
      if (FAILED(hr)) throw OsError(std::string("image encoding failed at ") + what);
    };
    struct Com {
      bool owned;
      Com() : owned(SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) {}
      Com(const Com&) = delete;
      Com& operator=(const Com&) = delete;
      ~Com() {
        if (owned) CoUninitialize();
      }
    } com;
    ComPtr<IWICImagingFactory> f;
    check(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f)), "factory");
    ComPtr<IWICBitmap> src;
    check(f->CreateBitmapFromMemory(static_cast<UINT>(bmp.width), static_cast<UINT>(bmp.height), GUID_WICPixelFormat32bppBGR,
                                    static_cast<UINT>(bmp.width) * 4, static_cast<UINT>(bmp.bgra.size()),
                                    const_cast<BYTE*>(bmp.bgra.data()), &src),
          "bitmap");
    ComPtr<IWICBitmapSource> cur = src;
    if (w != bmp.width || h != bmp.height) {
      ComPtr<IWICBitmapScaler> sc;
      check(f->CreateBitmapScaler(&sc), "scaler");
      check(sc->Initialize(cur.Get(), static_cast<UINT>(w), static_cast<UINT>(h), fast ? WICBitmapInterpolationModeFant : WICBitmapInterpolationModeHighQualityCubic), "scale");
      cur = sc;
    }
    ComPtr<IWICFormatConverter> conv;
    check(f->CreateFormatConverter(&conv), "converter");
    check(conv->Initialize(cur.Get(), GUID_WICPixelFormat24bppBGR, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom), "convert");
    ComPtr<IStream> stream;
    check(CreateStreamOnHGlobal(nullptr, TRUE, &stream), "stream");
    ComPtr<IWICBitmapEncoder> enc;
    check(f->CreateEncoder(GUID_ContainerFormatJpeg, nullptr, &enc), "encoder");
    check(enc->Initialize(stream.Get(), WICBitmapEncoderNoCache), "encoder init");
    ComPtr<IWICBitmapFrameEncode> frame;
    ComPtr<IPropertyBag2> props;
    check(enc->CreateNewFrame(&frame, &props), "frame");
    PROPBAG2 opt{};
    wchar_t name[] = L"ImageQuality";
    opt.pstrName = name;
    VARIANT v;
    VariantInit(&v);
    v.vt = VT_R4;
    v.fltVal = quality;
    check(props->Write(1, &opt, &v), "quality");
    check(frame->Initialize(props.Get()), "frame init");
    check(frame->SetSize(static_cast<UINT>(w), static_cast<UINT>(h)), "size");
    WICPixelFormatGUID fmt = GUID_WICPixelFormat24bppBGR;
    check(frame->SetPixelFormat(&fmt), "format");
    check(frame->WriteSource(conv.Get(), nullptr), "write");
    check(frame->Commit(), "commit frame");
    check(enc->Commit(), "commit");
    STATSTG st{};
    check(stream->Stat(&st, STATFLAG_NONAME), "stat");
    HGLOBAL hg = nullptr;
    check(GetHGlobalFromStream(stream.Get(), &hg), "hglobal");
    const size_t n = static_cast<size_t>(st.cbSize.QuadPart);
    const auto* p = static_cast<const uint8_t*>(GlobalLock(hg));
    if (!p) throw OsError("image encoding failed at lock");
    std::vector<uint8_t> out(p, p + n);
    GlobalUnlock(hg);
    return out;
  };
}

}  // namespace max::desktop
