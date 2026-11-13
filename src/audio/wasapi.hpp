// maxaudio: shared WASAPI helpers (COM smart pointer, device lookup, mix-format description).
#pragma once
#include <windows.h>
#include <audioclient.h>
#include <mmdeviceapi.h>

#include <string>
#include <string_view>
#include <vector>

namespace max::audio {

template <class T>
class ComPtr {
 public:
  ComPtr() = default;
  ~ComPtr() { reset(); }
  ComPtr(const ComPtr&) = delete;
  ComPtr& operator=(const ComPtr&) = delete;
  ComPtr(ComPtr&& o) noexcept : p_(o.p_) { o.p_ = nullptr; }
  ComPtr& operator=(ComPtr&& o) noexcept {
    if (this != &o) {
      reset();
      p_ = o.p_;
      o.p_ = nullptr;
    }
    return *this;
  }
  void reset() {
    if (p_) p_->Release();
    p_ = nullptr;
  }
  T** put() {
    reset();
    return &p_;
  }
  void** put_void() { return reinterpret_cast<void**>(put()); }
  T* get() const { return p_; }
  T* operator->() const { return p_; }
  explicit operator bool() const { return p_ != nullptr; }

 private:
  T* p_ = nullptr;
};

/// RAII CoInitializeEx for the calling thread.
struct ComScope {
  HRESULT hr;
  ComScope() : hr(CoInitializeEx(nullptr, COINIT_MULTITHREADED)) {}
  ~ComScope() {
    if (SUCCEEDED(hr)) CoUninitialize();
  }
};

struct DeviceInfo {
  std::string id;    // UTF-8
  std::string name;  // friendly name, UTF-8
};

/// Active capture (true) or render (false) endpoints.
std::vector<DeviceInfo> list_devices(bool capture);

/// Resolve "" (default device), a case-insensitive name fragment, or a decimal index into an endpoint.
/// Must be called on a COM-initialised thread.  On failure returns false and fills `err`.
bool open_endpoint(bool capture, std::string_view spec, ComPtr<IMMDevice>& out, std::string& err);

struct SampleFormat {
  int channels = 0;
  int sample_rate = 0;
  int bits = 0;       // container bits per sample
  bool is_float = false;
};
SampleFormat describe(const WAVEFORMATEX* wf);

std::string hresult_text(HRESULT hr);

/// Interleaved device frames -> mono float (silent or null data gives zeros).
void to_mono(const BYTE* data, UINT32 frames, const SampleFormat& f, bool silent, std::vector<float>& out);

}  // namespace max::audio
