#include "ears/dsp_aec.hpp"

#include <windows.h>
#include <dmo.h>
#include <mediaobj.h>
#include <propsys.h>
#include <uuids.h>
#include <wmcodecdsp.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <format>

#include "audio/wasapi.hpp"
#include "core/log.hpp"

namespace max::ears {

namespace {
constexpr double kRate = 16000.0;

int16_t to16(float v) { return static_cast<int16_t>(std::clamp(v, -1.0f, 1.0f) * 32767.0f); }

struct Buf final : IMediaBuffer {
  std::vector<BYTE> d;
  ULONG len = 0, max;
  LONG rc = 1;
  explicit Buf(ULONG m) : d(m), max(m) {}
  STDMETHODIMP QueryInterface(REFIID r, void** p) override {
    if (r == IID_IUnknown || r == IID_IMediaBuffer) {
      *p = this;
      AddRef();
      return S_OK;
    }
    *p = nullptr;
    return E_NOINTERFACE;
  }
  STDMETHODIMP_(ULONG) AddRef() override { return ULONG(InterlockedIncrement(&rc)); }
  STDMETHODIMP_(ULONG) Release() override {
    const LONG r = InterlockedDecrement(&rc);
    if (!r) delete this;
    return ULONG(r);
  }
  STDMETHODIMP SetLength(DWORD l) override {
    len = l;
    return S_OK;
  }
  STDMETHODIMP GetMaxLength(DWORD* l) override {
    *l = max;
    return S_OK;
  }
  STDMETHODIMP GetBufferAndLength(BYTE** b, DWORD* l) override {
    if (b) *b = d.data();
    if (l) *l = len;
    return S_OK;
  }
};

class VoiceCaptureBackend final : public IDspBackend {
 public:
  bool init(int aes, std::string& err) {
    HRESULT hr = CoCreateInstance(CLSID_CWMAudioAEC, nullptr, CLSCTX_INPROC_SERVER, IID_IMediaObject, dmo_.put_void());
    if (FAILED(hr)) return fail(err, "cannot create the Voice Capture DSP: " + audio::hresult_text(hr));
    audio::ComPtr<IPropertyStore> ps;
    if (FAILED(dmo_->QueryInterface(IID_IPropertyStore, ps.put_void()))) return fail(err, "the Voice Capture DSP has no property store");
    auto setv = [&](const PROPERTYKEY& k, VARTYPE vt, LONG v) {
      PROPVARIANT pv;
      PropVariantInit(&pv);
      pv.vt = vt;
      if (vt == VT_BOOL) pv.boolVal = v ? VARIANT_TRUE : VARIANT_FALSE;
      else pv.lVal = v;
      return ps->SetValue(k, pv);
    };
    hr = setv(MFPKEY_WMAAECMA_SYSTEM_MODE, VT_I4, SINGLE_CHANNEL_AEC);
    if (FAILED(hr)) return fail(err, "DSP system mode refused: " + audio::hresult_text(hr));
    setv(MFPKEY_WMAAECMA_DMO_SOURCE_MODE, VT_BOOL, 0);  // filter mode: the app supplies microphone and reference
    setv(MFPKEY_WMAAECMA_FEATURE_MODE, VT_BOOL, 1);
    setv(MFPKEY_WMAAECMA_FEATR_NS, VT_I4, 1);
    setv(MFPKEY_WMAAECMA_FEATR_AES, VT_I4, aes);
    setv(MFPKEY_WMAAECMA_FEATR_AGC, VT_BOOL, 0);
    setv(MFPKEY_WMAAECMA_FEATR_ECHO_LENGTH, VT_I4, 256);
    WAVEFORMATEX wf{};
    wf.wFormatTag = WAVE_FORMAT_PCM;
    wf.nChannels = 1;
    wf.nSamplesPerSec = 16000;
    wf.wBitsPerSample = 16;
    wf.nBlockAlign = 2;
    wf.nAvgBytesPerSec = 32000;
    DMO_MEDIA_TYPE mt{};
    MoInitMediaType(&mt, sizeof(wf));
    mt.majortype = MEDIATYPE_Audio;
    mt.subtype = MEDIASUBTYPE_PCM;
    mt.formattype = FORMAT_WaveFormatEx;
    auto set_fmt = [&](int ch) {
      wf.nChannels = static_cast<WORD>(ch);
      wf.nBlockAlign = static_cast<WORD>(2 * ch);
      wf.nAvgBytesPerSec = 32000u * ch;
      mt.lSampleSize = 2u * ch;
      std::memcpy(mt.pbFormat, &wf, sizeof(wf));
    };
    DWORD nin = 0, nout = 0;
    dmo_->GetStreamCount(&nin, &nout);
    stereo_ = nin == 1;  // one input: channel 0 = microphone, channel 1 = reference
    nin_ = nin;
    set_fmt(stereo_ ? 2 : 1);
    for (DWORD s = 0; s < nin; ++s)
      if (FAILED(hr = dmo_->SetInputType(s, &mt, 0))) {
        MoFreeMediaType(&mt);
        return fail(err, "DSP input type refused: " + audio::hresult_text(hr));
      }
    set_fmt(1);
    hr = dmo_->SetOutputType(0, &mt, 0);
    MoFreeMediaType(&mt);
    if (FAILED(hr)) return fail(err, "DSP output type refused: " + audio::hresult_text(hr));
    dmo_->AllocateStreamingResources();
    return true;
  }

  bool process(const int16_t* mic, const int16_t* ref, std::vector<int16_t>& out, std::string& err) override {
    constexpr size_t B = DspAec::kChunk;
    for (DWORD s = 0; s < (stereo_ ? 1u : nin_); ++s) {
      auto* b = new Buf(static_cast<ULONG>(B * 4));
      auto* p = reinterpret_cast<int16_t*>(b->d.data());
      if (stereo_) {
        for (size_t k = 0; k < B; ++k) {
          p[2 * k] = mic[k];
          p[2 * k + 1] = ref[k];
        }
      } else {
        std::memcpy(p, s == 0 ? mic : ref, B * 2);
      }
      b->len = static_cast<DWORD>(B * (stereo_ ? 4 : 2));
      HRESULT h = dmo_->ProcessInput(s, b, 0, 0, 0);
      if (h == DMO_E_NOTACCEPTING) {
        drain(out);
        h = dmo_->ProcessInput(s, b, 0, 0, 0);
      }
      b->Release();
      if (FAILED(h)) return fail(err, "DSP ProcessInput: " + audio::hresult_text(h));
    }
    drain(out);
    return true;
  }

 private:
  static bool fail(std::string& err, std::string why) {
    err = std::move(why);
    return false;
  }
  void drain(std::vector<int16_t>& out) {
    auto* ob = new Buf(DspAec::kChunk * 2 * 8);
    for (;;) {
      DMO_OUTPUT_DATA_BUFFER d{};
      d.pBuffer = ob;
      ob->len = 0;
      DWORD st = 0;
      if (dmo_->ProcessOutput(0, 1, &d, &st) != S_OK) break;
      const auto* p = reinterpret_cast<const int16_t*>(ob->d.data());
      out.insert(out.end(), p, p + ob->len / 2);
      if (!(d.dwStatus & DMO_OUTPUT_DATA_BUFFERF_INCOMPLETE)) break;
    }
    ob->Release();
  }
  audio::ComPtr<IMediaObject> dmo_;
  bool stereo_ = false;
  DWORD nin_ = 2;
};
}  // namespace

std::unique_ptr<IDspBackend> make_voice_capture_backend(int aes, std::string& err) {
  // MTA for this thread, deliberately never undone: the DSP object outlives this call and is used from the reader thread.
  CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  auto b = std::make_unique<VoiceCaptureBackend>();
  if (!b->init(std::clamp(aes, 0, 2), err)) return nullptr;
  return b;
}

// ------------------------------------------------------------------------------------------ DspAec

DspAec::DspAec(std::unique_ptr<IDspBackend> backend)
    : backend_(std::move(backend)), ring_(kRing, 0.0f), out_(kPrefill, 0.0f), mic16_(kChunk), ref16_(kChunk) {}

void DspAec::push_reference(const float* x, size_t n, double end_ts) {
  if (n == 0) return;
  std::lock_guard lk(mu_);
  const int64_t ring = static_cast<int64_t>(kRing);
  int64_t start = std::llround(end_ts * kRate) - static_cast<int64_t>(n) + 1;
  if (ref_valid_) {
    const int64_t gap = start - (ref_end_ + 1);
    if (gap >= -kResync && gap <= kResync) {
      start = ref_end_ + 1;  // jitter of the packet times: keep the timeline contiguous
    } else if (gap > 0) {  // silence between packets (the loopback sends none while nothing plays): zeros, not stale audio
      if (gap >= ring) std::fill(ring_.begin(), ring_.end(), 0.0f);
      else
        for (int64_t i = ref_end_ + 1; i < start; ++i) ring_[static_cast<size_t>(i & (ring - 1))] = 0.0f;
    }
  }
  for (size_t i = 0; i < n; ++i) ring_[static_cast<size_t>((start + static_cast<int64_t>(i)) & (ring - 1))] = x[i];
  ref_end_ = start + static_cast<int64_t>(n) - 1;
  ref_valid_ = true;
}

void DspAec::read_reference(int64_t end_idx, int16_t* out) const {
  std::lock_guard lk(mu_);
  const int64_t ring = static_cast<int64_t>(kRing);
  for (size_t k = 0; k < kChunk; ++k) {
    const int64_t idx = end_idx - static_cast<int64_t>(kChunk) + 1 + static_cast<int64_t>(k);
    out[k] = (!ref_valid_ || idx > ref_end_ || idx <= ref_end_ - ring) ? int16_t{0} : to16(ring_[static_cast<size_t>(idx & (ring - 1))]);
  }
}

bool DspAec::process(float* frame, size_t n, double ts) {
  if (!active() || n == 0) return false;
  mic_.insert(mic_.end(), frame, frame + n);
  while (mic_.size() >= kChunk + kHold) {
    const double chunk_end_ts = ts - static_cast<double>(mic_.size() - kChunk) / kRate;
    const int64_t want = std::llround((chunk_end_ts + static_cast<double>(kHold) / kRate) * kRate);
    if (!pos_valid_ || std::llabs(want - (ref_pos_ + static_cast<int64_t>(kChunk))) > kResync) ref_pos_ = want;
    else ref_pos_ += static_cast<int64_t>(kChunk);
    pos_valid_ = true;
    for (size_t k = 0; k < kChunk; ++k) mic16_[k] = to16(mic_[k]);
    mic_.erase(mic_.begin(), mic_.begin() + static_cast<std::ptrdiff_t>(kChunk));
    read_reference(ref_pos_, ref16_.data());
    out16_.clear();
    std::string err;
    if (!backend_->process(mic16_.data(), ref16_.data(), out16_, err)) {
      failed_ = true;
      {
        std::lock_guard lk(mu_);
        fault_ = err;
      }
      log_warn("ears", "dsp_aec: {}; the microphone is passed through unchanged from now on", err);
      return false;
    }
    for (int16_t v : out16_) out_.push_back(static_cast<float>(v) / 32768.0f);
  }
  size_t i = 0;
  for (; i < n && !out_.empty(); ++i) {
    frame[i] = out_.front();
    out_.pop_front();
  }
  if (i < n) {
    underruns_.fetch_add(1);
    std::fill(frame + i, frame + n, 0.0f);
  }
  return true;
}

std::string DspAec::status() const {
  std::lock_guard lk(mu_);
  if (!backend_) return "unavailable";
  if (failed_.load()) return "failed (" + fault_ + ")";
  return std::format("running, {} underruns", underruns_.load());
}

}  // namespace max::ears
