#include "audio/wasapi.hpp"

#include <functiondiscoverykeys_devpkey.h>
#include <ks.h>
#include <ksmedia.h>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <format>

#include "core/util.hpp"

namespace max::audio {

std::string hresult_text(HRESULT hr) { return std::format("HRESULT 0x{:08X}", static_cast<unsigned>(hr)); }

namespace {

std::string friendly_name(IMMDevice* dev) {
  ComPtr<IPropertyStore> props;
  if (FAILED(dev->OpenPropertyStore(STGM_READ, props.put()))) return "(unknown)";
  PROPVARIANT v;
  PropVariantInit(&v);
  std::string name = "(unknown)";
  if (SUCCEEDED(props->GetValue(PKEY_Device_FriendlyName, &v)) && v.vt == VT_LPWSTR && v.pwszVal) name = narrow(v.pwszVal);
  PropVariantClear(&v);
  return name;
}

std::string device_id(IMMDevice* dev) {
  LPWSTR id = nullptr;
  std::string s;
  if (SUCCEEDED(dev->GetId(&id)) && id) s = narrow(id);
  if (id) CoTaskMemFree(id);
  return s;
}

std::string lower_ascii(std::string s) {
  std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return s;
}

}  // namespace

std::vector<DeviceInfo> list_devices(bool capture) {
  ComScope com;
  std::vector<DeviceInfo> out;
  ComPtr<IMMDeviceEnumerator> en;
  if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator), en.put_void())))
    return out;
  ComPtr<IMMDeviceCollection> col;
  if (FAILED(en->EnumAudioEndpoints(capture ? eCapture : eRender, DEVICE_STATE_ACTIVE, col.put()))) return out;
  UINT n = 0;
  col->GetCount(&n);
  for (UINT i = 0; i < n; ++i) {
    ComPtr<IMMDevice> d;
    if (SUCCEEDED(col->Item(i, d.put()))) out.push_back({device_id(d.get()), friendly_name(d.get())});
  }
  return out;
}

bool open_endpoint(bool capture, std::string_view spec, ComPtr<IMMDevice>& out, std::string& err) {
  ComPtr<IMMDeviceEnumerator> en;
  HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator), en.put_void());
  if (FAILED(hr)) {
    err = "cannot create the device enumerator: " + hresult_text(hr);
    return false;
  }
  const EDataFlow flow = capture ? eCapture : eRender;
  if (spec.empty()) {
    hr = en->GetDefaultAudioEndpoint(flow, eConsole, out.put());
    if (FAILED(hr)) {
      err = std::string("no default audio ") + (capture ? "input" : "output") + " device (" + hresult_text(hr) + ")";
      return false;
    }
    return true;
  }
  ComPtr<IMMDeviceCollection> col;
  hr = en->EnumAudioEndpoints(flow, DEVICE_STATE_ACTIVE, col.put());
  if (FAILED(hr)) {
    err = "cannot enumerate audio devices: " + hresult_text(hr);
    return false;
  }
  UINT n = 0;
  col->GetCount(&n);
  size_t index = 0;
  const bool numeric = std::from_chars(spec.data(), spec.data() + spec.size(), index).ec == std::errc() && index < n;
  const std::string needle = lower_ascii(std::string(spec));
  for (UINT i = 0; i < n; ++i) {
    ComPtr<IMMDevice> d;
    if (FAILED(col->Item(i, d.put()))) continue;
    if ((numeric && i == index) || (!numeric && lower_ascii(friendly_name(d.get())).find(needle) != std::string::npos)) {
      out = std::move(d);
      return true;
    }
  }
  err = "no audio device matches '" + std::string(spec) + "'";
  return false;
}

SampleFormat describe(const WAVEFORMATEX* wf) {
  SampleFormat f;
  f.channels = wf->nChannels;
  f.sample_rate = static_cast<int>(wf->nSamplesPerSec);
  f.bits = wf->wBitsPerSample;
  if (wf->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) {
    f.is_float = true;
  } else if (wf->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
    const auto* ex = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(wf);
    f.is_float = ex->SubFormat == KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;
  }
  return f;
}

// ------------------------------------------------------------------------------------------ conversion

void to_mono(const BYTE* data, UINT32 frames, const SampleFormat& f, bool silent, std::vector<float>& out) {
  out.resize(frames);
  if (silent || data == nullptr) {
    std::fill(out.begin(), out.end(), 0.0f);
    return;
  }
  const int bytes = f.bits / 8;
  const int ch = f.channels;
  for (UINT32 i = 0; i < frames; ++i) {
    double acc = 0;
    for (int c = 0; c < ch; ++c) {
      const BYTE* s = data + (static_cast<size_t>(i) * static_cast<size_t>(ch) + static_cast<size_t>(c)) * static_cast<size_t>(bytes);
      if (f.is_float && bytes == 4) {
        float x;
        std::memcpy(&x, s, 4);
        acc += x;
      } else if (bytes == 2) {
        int16_t x;
        std::memcpy(&x, s, 2);
        acc += x / 32768.0;
      } else if (bytes == 3) {
        int32_t x = static_cast<int32_t>((static_cast<uint32_t>(s[0]) << 8) | (static_cast<uint32_t>(s[1]) << 16) | (static_cast<uint32_t>(s[2]) << 24));
        acc += x / 2147483648.0;
      } else if (bytes == 4) {
        int32_t x;
        std::memcpy(&x, s, 4);
        acc += x / 2147483648.0;
      }
    }
    out[i] = static_cast<float>(acc / ch);
  }
}

}  // namespace max::audio
