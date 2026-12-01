// max_echo_probe: measures how much of the laptop's own speaker sound each capture option leaves in the microphone.
// Plays ~10 s of speech-like bursts (no words) through the default speakers and records the microphone in the default, the
// Communications and the Speech category together with the render loopback; then, offline on the plain recording with the loopback as
// reference, runs the Voice Capture DSP (AEC / AEC+NS / NS only) and Max's own EchoCanceller, and mixes a TTS owner clip into the
// mic to see whether near-end speech survives.  Prints a table.  Diagnostics only; Max itself is untouched.
//   max_echo_probe [--owner clip.wav] [--save dir] [--seconds 10]
//   max_echo_probe --max-path [--seconds 8]   the real Max capture path (MicStream) in capture_mode max and dsp_aec side by side, one playback
#include <windows.h>
#include <endpointvolume.h>
#include <mediaobj.h>
#include <dmo.h>
#include <wmcodecdsp.h>
#include <uuids.h>
#include <propsys.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#include "audio/resampler.hpp"
#include "audio/wasapi.hpp"
#include "audio/wav.hpp"
#include "core/util.hpp"
#include "ears/aec.hpp"
#include "ears/mic.hpp"

using namespace max::audio;
using Vec = std::vector<float>;
namespace {
constexpr double kPi = 3.14159265358979;
constexpr int kRate = 16000;

double db(double ms) { return 10.0 * std::log10(ms + 1e-12); }
double ms_of(const Vec& v, size_t a, size_t b) {
  b = std::min(b, v.size());
  if (a >= b) return 0;
  double s = 0;
  for (size_t i = a; i < b; ++i) s += double(v[i]) * v[i];
  return s / double(b - a);
}

// speech-like signal at `rate`: voiced vowel-ish syllables (f0 glide, 3 formants) and fricative bursts, word gaps; RMS of the active part ~ -16 dBFS (loud media).
Vec make_signal(double rate, double secs) {
  const size_t n = size_t(rate * secs);
  Vec x(n, 0.f);
  const double F[5][3] = {{730, 1090, 2440}, {270, 2290, 3010}, {300, 870, 2240}, {530, 1840, 2480}, {660, 1720, 2410}};
  double ph = 0, y1[3] = {0, 0, 0}, y2[3] = {0, 0, 0};
  uint32_t rng = 12345;
  size_t syl = size_t(0.2 * rate), gap = size_t(0.05 * rate);
  for (size_t i = 0; i < n; ++i) {
    size_t k = i / (syl + gap), o = i % (syl + gap);
    bool word_gap = (k % 6) == 5;
    if (o >= syl || word_gap) continue;
    double t = double(o) / syl, env = std::sin(kPi * t);
    const double* f = F[k % 5];
    double f0 = 105 + 25 * std::sin(0.7 * double(k)) + 10 * t;
    ph += f0 / rate;
    if (ph >= 1) ph -= 1;
    double src = (ph < 0.5 ? 1.0 : -1.0) * 0.5 + (ph - 0.5);
    rng = rng * 1664525u + 1013904223u;
    double nz = (double(rng >> 8) / 8388608.0) - 1.0;
    bool fric = (k % 5) == 2;
    double in = fric ? nz : src, out = 0;
    for (int r = 0; r < 3; ++r) {
      double w = 2 * kPi * f[r] / rate, bw = 0.06, rr = std::exp(-bw * w * 4);
      double a1 = 2 * rr * std::cos(w), a2 = -rr * rr;
      double y = (1 - rr) * in + a1 * y1[r] + a2 * y2[r];
      y2[r] = y1[r];
      y1[r] = y;
      out += y * (r == 0 ? 1.0 : (r == 1 ? 0.7 : 0.4));
    }
    x[i] = float(out * env);
  }
  double e = 0;
  size_t c = 0;
  for (float v : x)
    if (v != 0.f) {
      e += double(v) * v;
      ++c;
    }
  double g = std::pow(10.0, -16.0 / 20.0) / std::sqrt(e / std::max<size_t>(1, c));
  for (float& v : x) v = float(std::clamp(v * g, -0.9, 0.9));
  return x;
}

struct Rec {
  Vec mic, loop;
  std::string note;
};

void list_effects(IAudioClient* c, const char* tag) {
  ComPtr<IAudioEffectsManager> fx;
  if (FAILED(c->GetService(__uuidof(IAudioEffectsManager), fx.put_void())) || !fx) {
    std::printf("  [%s] IAudioEffectsManager: unavailable\n", tag);
    return;
  }
  AUDIO_EFFECT* l = nullptr;
  UINT32 n = 0;
  if (FAILED(fx->GetAudioEffects(&l, &n)) || !l) {
    std::printf("  [%s] effects list: unavailable or empty\n", tag);
    return;
  }
  std::printf("  [%s] %u effects:", tag, n);
  for (UINT32 i = 0; i < n; ++i) {
    const GUID& g = l[i].id;
    const char* nm = "?";
    if (g.Data1 == 0x6f64adbe) nm = "AEC";
    else if (g.Data1 == 0x6f64adbf) nm = "NS";
    else if (g.Data1 == 0x6f64adc0) nm = "AGC";
    else if (g.Data1 == 0x6f64adc1) nm = "BEAMFORMING";
    else if (g.Data1 == 0x6f64adc2) nm = "TONE_REMOVAL";
    else if (g.Data1 == 0x6f64adc3) nm = "EQ";
    else if (g.Data1 == 0x6f64adc4) nm = "LOUDNESS_EQ";
    std::printf(" %s(%08lx,state=%d)", nm, g.Data1, int(l[i].state));
  }
  std::printf("\n");
  CoTaskMemFree(l);
}

enum class Cat { Plain, Comm, Speech };
const char* cat_name(Cat c) { return c == Cat::Plain ? "plain" : c == Cat::Comm ? "communications" : "speech"; }

// Records the capture endpoint (mic, in category `cat`) or the render loopback until `stop`, as 16 kHz mono.
void record(bool loopback, Cat cat, std::atomic<bool>& stop, Vec& out, std::string& note, std::atomic<int>& ready) {
  ComScope com;
  ComPtr<IMMDevice> dev;
  std::string err;
  if (!open_endpoint(!loopback, "", dev, err)) {
    note = err;
    ready++;
    return;
  }
  ComPtr<IAudioClient> cl;
  dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, cl.put_void());
  WAVEFORMATEX* mix = nullptr;
  cl->GetMixFormat(&mix);
  SampleFormat fmt = describe(mix);
  ComPtr<IAcousticEchoCancellationControl> ctl;  // kept alive for the stream
  auto try_aec = [&](const char* when) {
    if (!loopback && cat == Cat::Comm) {  // does this Windows build offer the render-reference control?
      HRESULT h = cl->GetService(__uuidof(IAcousticEchoCancellationControl), ctl.put_void());
      note += std::string(when) + ": AEC control GetService " + (SUCCEEDED(h) && ctl ? std::string("ok") : hresult_text(h)) + "; ";
      if (SUCCEEDED(h) && ctl) {
        ComPtr<IMMDevice> r;
        LPWSTR id = nullptr;
        std::string e2;
        if (open_endpoint(false, "", r, e2) && SUCCEEDED(r->GetId(&id))) {
          HRESULT h2 = ctl->SetEchoCancellationRenderEndpoint(id);
          note += std::string(when) + ": SetRenderEndpoint " + (SUCCEEDED(h2) ? std::string("ok") : hresult_text(h2)) + "; ";
          CoTaskMemFree(id);
        }
      }
    }
  };
  if (!loopback && cat != Cat::Plain) {
    ComPtr<IAudioClient2> c2;
    if (SUCCEEDED(cl->QueryInterface(__uuidof(IAudioClient2), c2.put_void()))) {
      AudioClientProperties p{};
      p.cbSize = sizeof(p);
      p.eCategory = cat == Cat::Comm ? AudioCategory_Communications : AudioCategory_Speech;
      p.Options = AUDCLNT_STREAMOPTIONS_NONE;
      HRESULT h = c2->SetClientProperties(&p);
      if (FAILED(h)) note += "SetClientProperties " + hresult_text(h) + "; ";
    }
  }
  try_aec("before Initialize");
  HRESULT hr = cl->Initialize(AUDCLNT_SHAREMODE_SHARED, loopback ? AUDCLNT_STREAMFLAGS_LOOPBACK : 0, 2'000'000, 0, mix, nullptr);
  if (FAILED(hr)) {
    note += "Initialize " + hresult_text(hr);
    ready++;
    return;
  }
  try_aec("after Initialize");
  if (!loopback) list_effects(cl.get(), cat_name(cat));
  ComPtr<IAudioCaptureClient> cap;
  cl->GetService(__uuidof(IAudioCaptureClient), cap.put_void());
  Resampler rs(double(fmt.sample_rate), kRate);
  cl->Start();
  ready++;
  Vec mono, rsm;
  while (!stop.load()) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    UINT32 pk = 0;
    while (SUCCEEDED(cap->GetNextPacketSize(&pk)) && pk) {
      BYTE* d = nullptr;
      UINT32 fr = 0;
      DWORD fl = 0;
      if (FAILED(cap->GetBuffer(&d, &fr, &fl, nullptr, nullptr))) break;
      to_mono(d, fr, fmt, (fl & AUDCLNT_BUFFERFLAGS_SILENT) != 0, mono);
      cap->ReleaseBuffer(fr);
      rsm.clear();
      rs.process(mono.data(), mono.size(), rsm);
      out.insert(out.end(), rsm.begin(), rsm.end());
    }
  }
  cl->Stop();
  CoTaskMemFree(mix);
}

// Renders silence for `lead` s, then the signal, then silence until `total` s.
void render(double lead, double total, double sig_secs, double* vol_out) {
  ComScope com;
  ComPtr<IMMDevice> dev;
  std::string err;
  if (!open_endpoint(false, "", dev, err)) return;
  ComPtr<IAudioClient> cl;
  dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, cl.put_void());
  WAVEFORMATEX* mix = nullptr;
  cl->GetMixFormat(&mix);
  SampleFormat fmt = describe(mix);
  if (!(fmt.is_float && fmt.bits == 32)) {
    std::printf("render: mix format is not float32\n");
    return;
  }
  ComPtr<IAudioEndpointVolume> ev;
  if (vol_out && SUCCEEDED(dev->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr, ev.put_void()))) {
    float v = 0;
    ev->GetMasterVolumeLevelScalar(&v);
    *vol_out = v;
  }
  if (FAILED(cl->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, 2'000'000, 0, mix, nullptr))) return;
  UINT32 bufn = 0;
  cl->GetBufferSize(&bufn);
  ComPtr<IAudioRenderClient> rc;
  cl->GetService(__uuidof(IAudioRenderClient), rc.put_void());
  const Vec sig = make_signal(fmt.sample_rate, sig_secs);
  const size_t lead_n = size_t(lead * fmt.sample_rate), total_n = size_t(total * fmt.sample_rate);
  size_t pos = 0;
  cl->Start();
  while (pos < total_n) {
    UINT32 pad = 0;
    cl->GetCurrentPadding(&pad);
    UINT32 room = bufn - pad;
    if (room > total_n - pos) room = UINT32(total_n - pos);
    if (room) {
      BYTE* d = nullptr;
      if (FAILED(rc->GetBuffer(room, &d))) break;
      float* f = reinterpret_cast<float*>(d);
      for (UINT32 i = 0; i < room; ++i, ++pos) {
        float v = (pos >= lead_n && pos - lead_n < sig.size()) ? sig[pos - lead_n] : 0.f;
        for (int c = 0; c < fmt.channels; ++c) f[i * fmt.channels + c] = v;
      }
      rc->ReleaseBuffer(room, 0);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(400));
  cl->Stop();
  CoTaskMemFree(mix);
}

// One playback; three microphone clients (default / communications / speech category) and the loopback recorded at once.
struct Multi {
  Vec mic[3], loop;
  std::string note[3];
};
Multi run_capture(double lead, double sig_secs, double tail, double* vol) {
  Multi r;
  std::atomic<bool> stop{false};
  std::atomic<int> ready{0};
  std::string n2;
  std::thread t0(record, false, Cat::Plain, std::ref(stop), std::ref(r.mic[0]), std::ref(r.note[0]), std::ref(ready));
  std::thread t1(record, false, Cat::Comm, std::ref(stop), std::ref(r.mic[1]), std::ref(r.note[1]), std::ref(ready));
  std::thread t2(record, false, Cat::Speech, std::ref(stop), std::ref(r.mic[2]), std::ref(r.note[2]), std::ref(ready));
  std::thread tl(record, true, Cat::Plain, std::ref(stop), std::ref(r.loop), std::ref(n2), std::ref(ready));
  while (ready.load() < 4) std::this_thread::sleep_for(std::chrono::milliseconds(10));
  render(lead, lead + sig_secs + tail, sig_secs, vol);
  stop = true;
  t0.join();
  t1.join();
  t2.join();
  tl.join();
  return r;
}

// median of the 100 ms block powers in [a,b): ignores short room noises (a cough, Max speaking) inside the window
double median_db(const Vec& v, size_t a, size_t b) {
  std::vector<double> p;
  for (size_t i = a; i + 1600 <= std::min(b, v.size()); i += 1600) p.push_back(ms_of(v, i, i + 1600));
  if (p.empty()) return -120;
  std::nth_element(p.begin(), p.begin() + p.size() / 2, p.end());
  return db(p[p.size() / 2]);
}

// ---- Voice Capture DSP (filter mode: input 0 = microphone, input 1 = render reference, one output), offline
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
    LONG r = InterlockedDecrement(&rc);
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

struct DspOpts {
  int ns = 0, aes = 0;
  bool agc = false;
  bool zero_ref = false;
};

bool run_dsp(const Vec& mic, const Vec& ref, const DspOpts& o, Vec& out, std::string& err) {
  ComPtr<IMediaObject> dmo;
  HRESULT hr = CoCreateInstance(CLSID_CWMAudioAEC, nullptr, CLSCTX_INPROC_SERVER, IID_IMediaObject, dmo.put_void());
  if (FAILED(hr)) {
    err = "CoCreate " + hresult_text(hr);
    return false;
  }
  ComPtr<IPropertyStore> ps;
  if (FAILED(dmo->QueryInterface(IID_IPropertyStore, ps.put_void()))) {
    err = "no IPropertyStore";
    return false;
  }
  auto setv = [&](const PROPERTYKEY& k, VARTYPE vt, LONG v) {
    PROPVARIANT pv;
    PropVariantInit(&pv);
    pv.vt = vt;
    if (vt == VT_BOOL) pv.boolVal = v ? VARIANT_TRUE : VARIANT_FALSE;
    else pv.lVal = v;
    return ps->SetValue(k, pv);
  };
  hr = setv(MFPKEY_WMAAECMA_SYSTEM_MODE, VT_I4, SINGLE_CHANNEL_AEC);
  if (FAILED(hr)) {
    err = "SYSTEM_MODE " + hresult_text(hr);
    return false;
  }
  setv(MFPKEY_WMAAECMA_DMO_SOURCE_MODE, VT_BOOL, 0);  // filter mode: the app supplies microphone and reference
  setv(MFPKEY_WMAAECMA_FEATURE_MODE, VT_BOOL, 1);
  setv(MFPKEY_WMAAECMA_FEATR_NS, VT_I4, o.ns);
  setv(MFPKEY_WMAAECMA_FEATR_AES, VT_I4, o.aes);
  setv(MFPKEY_WMAAECMA_FEATR_AGC, VT_BOOL, o.agc);
  setv(MFPKEY_WMAAECMA_FEATR_ECHO_LENGTH, VT_I4, 256);
  WAVEFORMATEX wf{};
  wf.wFormatTag = WAVE_FORMAT_PCM;
  wf.nChannels = 1;
  wf.nSamplesPerSec = kRate;
  wf.wBitsPerSample = 16;
  wf.nBlockAlign = 2;
  wf.nAvgBytesPerSec = kRate * 2;
  DMO_MEDIA_TYPE mt{};
  MoInitMediaType(&mt, sizeof(wf));
  mt.majortype = MEDIATYPE_Audio;
  mt.subtype = MEDIASUBTYPE_PCM;
  mt.formattype = FORMAT_WaveFormatEx;
  mt.lSampleSize = 2;
  std::memcpy(mt.pbFormat, &wf, sizeof(wf));
  DWORD nin = 0, nout = 0;
  dmo->GetStreamCount(&nin, &nout);
  static bool said = false;
  if (!said) std::printf("  Voice Capture DSP streams: %lu in, %lu out\n", nin, nout), said = true;
  const bool stereo = nin == 1;  // filter mode with one input: channel 0 = microphone, channel 1 = reference
  if (stereo) {
    wf.nChannels = 2; wf.nBlockAlign = 4; wf.nAvgBytesPerSec = kRate * 4; mt.lSampleSize = 4;
    std::memcpy(mt.pbFormat, &wf, sizeof(wf));
  }
  for (DWORD s = 0; s < nin; ++s)
    if (FAILED(hr = dmo->SetInputType(s, &mt, 0))) {
      err = "SetInputType " + std::to_string(s) + " " + hresult_text(hr);
      return false;
    }
  if (stereo) {
    wf.nChannels = 1; wf.nBlockAlign = 2; wf.nAvgBytesPerSec = kRate * 2; mt.lSampleSize = 2;
    std::memcpy(mt.pbFormat, &wf, sizeof(wf));
  }
  if (FAILED(hr = dmo->SetOutputType(0, &mt, 0))) {
    err = "SetOutputType " + hresult_text(hr);
    return false;
  }
  MoFreeMediaType(&mt);
  dmo->AllocateStreamingResources();
  constexpr size_t B = 160;
  auto* ob = new Buf(B * 2 * 8);
  out.clear();
  auto drain = [&] {
    for (;;) {
      DMO_OUTPUT_DATA_BUFFER d{};
      d.pBuffer = ob;
      ob->len = 0;
      DWORD st = 0;
      HRESULT h = dmo->ProcessOutput(0, 1, &d, &st);
      if (h != S_OK) break;
      const int16_t* p = reinterpret_cast<const int16_t*>(ob->d.data());
      for (ULONG i = 0; i < ob->len / 2; ++i) out.push_back(p[i] / 32768.f);
      if (!(d.dwStatus & DMO_OUTPUT_DATA_BUFFERF_INCOMPLETE)) break;
    }
  };
  for (size_t i = 0; i + B <= mic.size(); i += B) {
    for (DWORD s = 0; s < (stereo ? 1u : 2u); ++s) {
      auto* b = new Buf(B * 4);
      int16_t* p = reinterpret_cast<int16_t*>(b->d.data());
      auto smp = [&](DWORD which, size_t k) {
        float v = which == 0 ? mic[i + k] : (o.zero_ref || i + k >= ref.size() ? 0.f : ref[i + k]);
        return int16_t(std::clamp(v, -1.f, 1.f) * 32767.f);
      };
      for (size_t k = 0; k < B; ++k) {
        if (stereo) {
          p[2 * k] = smp(0, k);
          p[2 * k + 1] = smp(1, k);
        } else {
          p[k] = smp(s, k);
        }
      }
      b->len = DWORD(B * (stereo ? 4 : 2));
      HRESULT h = dmo->ProcessInput(s, b, 0, 0, 0);
      if (h == DMO_E_NOTACCEPTING) {
        drain();
        h = dmo->ProcessInput(s, b, 0, 0, 0);
      }
      b->Release();
      if (FAILED(h)) {
        err = "ProcessInput " + hresult_text(h);
        ob->Release();
        return false;
      }
    }
    drain();
  }
  ob->Release();
  return true;
}

Vec run_max_aec(const Vec& mic, const Vec& ref) {
  max::ears::EchoCanceller aec;
  constexpr size_t F = max::ears::EchoCanceller::kFrame;
  Vec out;
  const size_t n = std::min(mic.size(), ref.size());
  for (size_t i = 0; i + F <= n; i += F) {
    double ts = double(i + F) / kRate;
    aec.push_reference(ref.data() + i, F, ts);
    auto o = std::make_unique<max::ears::EchoCanceller::Out>();
    aec.process(mic.data() + i, ts, *o);
    out.insert(out.end(), o->residual, o->residual + F);
  }
  std::printf("  Max EchoCanceller: delay %.0f ms, ERLE(self-reported) %.1f dB, prominence %.1f\n", aec.delay_ms(), aec.erle_db(), aec.delay_prominence());
  return out;
}

Vec trim(const Vec& v, size_t n) { return Vec(v.begin(), v.begin() + std::min(n, v.size())); }

// The real Max microphone path: two MicStreams (capture_mode max and dsp_aec) listen to the same playback.
int run_max_path(double secs) {
  using namespace max::ears;
  struct Arm {
    const char* mode;
    std::unique_ptr<MicStream> mic;
    std::vector<std::pair<double, double>> blocks;  // (frame end ts, frame power)
  };
  Arm arms[2] = {{"max", nullptr, {}}, {"dsp_aec", nullptr, {}}};
  ComScope com;
  for (Arm& a : arms) {
    a.mic = MicStream::from_config(max::Json{{"audio", {{"capture_mode", a.mode}}}});
    a.mic->start();
    std::printf("  [%s] %s\n", a.mode, a.mic->echo_status().c_str());
  }
  std::atomic<bool> stop{false};
  std::vector<std::thread> th;
  for (Arm& a : arms)
    th.emplace_back([&a, &stop] {
      while (!stop.load())
        if (auto f = a.mic->read(0.1)) {
          double e = 0;
          for (float v : f->samples) e += double(v) * v;
          a.blocks.emplace_back(f->ts, e / double(f->samples.size()));
        }
    });
  std::this_thread::sleep_for(std::chrono::milliseconds(500));
  const double lead = 3.0, tail = 1.0, t0 = max::monotonic_seconds();
  double vol = -1;
  std::printf("playing %.0f s of speech-like bursts\n", secs);
  render(lead, lead + secs + tail, secs, &vol);
  stop = true;
  for (auto& t : th) t.join();
  auto med = [](const std::vector<std::pair<double, double>>& b, double a, double z) {
    std::vector<double> p;
    for (auto& [ts, e] : b)
      if (ts >= a && ts < z) p.push_back(e);
    if (p.empty()) return -120.0;
    std::nth_element(p.begin(), p.begin() + p.size() / 2, p.end());
    return db(p[p.size() / 2]);
  };
  std::printf("\nsystem render volume %.2f\n%-10s %10s %10s %12s\n", vol, "mode", "floor dBFS", "echo dBFS", "reduction dB");
  double base = 0;
  for (int i = 0; i < 2; ++i) {
    const double fl = med(arms[i].blocks, t0 + 0.5, t0 + lead - 0.25), ec = med(arms[i].blocks, t0 + lead + 0.5, t0 + lead + secs);
    if (i == 0) base = ec;
    std::printf("%-10s %10.1f %10.1f %12.1f   (%zu frames)\n", arms[i].mode, fl, ec, base - ec, arms[i].blocks.size());
    std::printf("  [%s] after: %s\n", arms[i].mode, arms[i].mic->echo_status().c_str());
    arms[i].mic->stop();
  }
  return 0;
}
}  // namespace

int main(int argc, char** argv) {
  for (int i = 1; i < argc; ++i)
    if (std::string(argv[i]) == "--max-path") {
      double s = 8;
      for (int j = 1; j + 1 < argc; ++j)
        if (std::string(argv[j]) == "--seconds") s = std::atof(argv[j + 1]);
      return run_max_path(s);
    }
  std::string owner_path, save;
  double secs = 10;
  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    if (a == "--owner" && i + 1 < argc) owner_path = argv[++i];
    else if (a == "--save" && i + 1 < argc) save = argv[++i];
    else if (a == "--seconds" && i + 1 < argc) secs = std::atof(argv[++i]);
  }
  ComScope com;
  const double lead = 3.0, tail = 1.0;
  double vol = -1;
  struct Row {
    std::string name;
    double floor_db, echo_db, loop_db;
  };
  std::vector<Row> rows;
  Rec plain1;
  size_t t0 = 0, a0 = 0, a1 = 0;
  const Cat cats[] = {Cat::Plain, Cat::Comm, Cat::Speech};
  std::string replay;
  for (int i = 1; i < argc; ++i)
    if (std::string(argv[i]) == "--replay" && i + 1 < argc) replay = argv[i + 1];
  int ntrials = replay.empty() ? 2 : 1;
  for (int i = 1; i + 1 < argc; ++i)
    if (std::string(argv[i]) == "--trials") ntrials = std::atoi(argv[i + 1]);
  for (int tr = 0; tr < ntrials; ++tr) {
    Multi r;
    if (replay.empty()) {
      std::printf("trial %d: playing %.0f s of speech-like bursts; mic recorded in plain / communications / speech category\n", tr, secs);
      r = run_capture(lead, secs, tail, tr == 0 ? &vol : nullptr);
      for (int k = 0; k < 3; ++k)
        if (!r.note[k].empty()) std::printf("  note [%s]: %s\n", cat_name(cats[k]), r.note[k].c_str());
    } else if (replay == "synth") {  // no devices: a linear 60 ms-delayed, -30 dB echo of the test signal (checks the cancellers themselves)
      Vec sig = make_signal(kRate, secs);
      r.loop.assign(size_t((lead + secs + tail) * kRate), 0.f);
      r.mic[0] = r.loop;
      uint32_t rng = 7;
      for (size_t i = 0; i < sig.size(); ++i) r.loop[size_t(lead * kRate) + i] = sig[i];
      for (size_t i = 0; i < r.mic[0].size(); ++i) {
        rng = rng * 1664525u + 1013904223u;
        const float nz = float((double(rng >> 8) / 8388608.0) - 1.0) * 0.0005f;
        r.mic[0][i] = (i >= 960 ? 0.0316f * r.loop[i - 960] : 0.f) + nz;
      }
    } else {
      r.mic[0] = read_wav(std::filesystem::path(replay) / "mic_plain.wav").mono;
      r.loop = read_wav(std::filesystem::path(replay) / "loop.wav").mono;
    }
    size_t on = 0;
    for (size_t i = 0; i + 512 <= r.loop.size(); i += 512)
      if (db(ms_of(r.loop, i, i + 512)) > -50) {
        on = i;
        break;
      }
    a0 = on + size_t(0.5 * kRate);
    a1 = on + size_t(secs * kRate);
    const size_t fl_end = on > kRate ? on - kRate / 4 : on;
    for (int k = 0; k < 3; ++k) {
      if (r.mic[k].empty()) continue;
      rows.push_back({std::string(cat_name(cats[k])) + " #" + std::to_string(tr), median_db(r.mic[k], kRate / 2, fl_end), median_db(r.mic[k], a0, a1), median_db(r.loop, a0, a1)});
      if (tr == 0 && replay.empty()) {
        std::printf("  per-second mic dBFS [%s]:", cat_name(cats[k]));
        for (size_t s0 = 0; s0 + kRate <= r.mic[k].size(); s0 += kRate) std::printf(" %.0f", db(ms_of(r.mic[k], s0, s0 + kRate)));
        std::printf("\n");
      }
    }
    if (tr == 0 && replay.empty()) {
      std::printf("  per-second loopback dBFS:");
      for (size_t s0 = 0; s0 + kRate <= r.loop.size(); s0 += kRate) std::printf(" %.0f", db(ms_of(r.loop, s0, s0 + kRate)));
      std::printf("\n");
    }
    if (tr == 0) {
      plain1.mic = r.mic[0];
      plain1.loop = r.loop;
      t0 = on;
    }
    if (!save.empty() && replay.empty()) {
      for (int k = 0; k < 3; ++k) write_wav16(std::filesystem::path(save) / (std::string("mic_") + cat_name(cats[k]) + (tr ? "2" : "") + ".wav"), r.mic[k], kRate);
      write_wav16(std::filesystem::path(save) / (std::string("loop") + (tr ? "2" : "") + ".wav"), r.loop, kRate);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
  }
  std::printf("\nsystem render volume (scalar) %.2f; signal onset %.2f s in the loopback\n", vol, double(t0) / kRate);

  const size_t n = std::min(plain1.mic.size(), plain1.loop.size());
  Vec m = trim(plain1.mic, n), rf = trim(plain1.loop, n);
  Vec owner;
  if (!owner_path.empty()) {
    WavData w = read_wav(std::filesystem::path(owner_path));
    owner = resample(w.mono, w.sample_rate, kRate);
    double e = 0;
    size_t c = 0;
    for (float v : owner)
      if (std::fabs(v) > 0.01f) {
        e += double(v) * v;
        ++c;
      }
    double g = std::pow(10.0, -30.0 / 20.0) / std::sqrt(e / std::max<size_t>(1, c));
    for (float& v : owner) v *= float(g);
  }
  struct Algo {
    const char* name;
    DspOpts o;
    bool maxaec;
  };
  const Algo algos[] = {{"dsp AEC only", {0, 0, false, false}, false},
                        {"dsp AEC+NS", {1, 0, false, false}, false},
                        {"dsp AEC+NS+AES2", {1, 2, false, false}, false},
                        {"dsp NS only (zero ref)", {1, 0, false, true}, false},
                        {"Max EchoCanceller", {}, true}};
  const double plain_echo = rows[0].echo_db, plain_floor = rows[0].floor_db;
  std::printf("\n%-24s %10s %10s %12s %14s\n", "option", "floor dBFS", "echo dBFS", "reduction dB", "owner kept dB");
  std::printf("%-24s %10.1f %10.1f %12s %14s\n", rows[0].name.c_str(), plain_floor, plain_echo, "0.0", "0.0");
  for (size_t i = 1; i < rows.size(); ++i)
    std::printf("%-24s %10.1f %10.1f %12.1f %14s\n", rows[i].name.c_str(), rows[i].floor_db, rows[i].echo_db, rows[(i / 3) * 3].echo_db - rows[i].echo_db, "n/a (live)");
  const size_t fl_end = t0 > kRate ? t0 - kRate / 4 : t0;
  for (const Algo& al : algos) {
    Vec o0, o1;
    std::string err;
    auto go = [&](const Vec& in, Vec& o) {
      if (al.maxaec) {
        o = run_max_aec(in, rf);
        return true;
      }
      return run_dsp(in, rf, al.o, o, err);
    };
    if (!go(m, o0)) {
      std::printf("%-24s failed: %s\n", al.name, err.c_str());
      continue;
    }
    double floor_db = median_db(o0, kRate / 2, fl_end), echo = median_db(o0, a0, a1);
    double kept = 0;
    if (!owner.empty()) {
      Vec mm = m;
      const size_t at = t0 + kRate;
      for (size_t i = 0; i < owner.size() && at + i < mm.size(); ++i) mm[at + i] += owner[i];
      if (go(mm, o1)) {
        const size_t b = std::min(at + owner.size(), o0.size());
        double p1 = ms_of(o1, at, b), p0 = ms_of(o0, at, b), po = ms_of(owner, 0, owner.size());
        kept = db(std::max(p1 - p0, 1e-12)) - db(po);
      }
    }
    std::printf("%-24s %10.1f %10.1f %12.1f %14.1f\n", al.name, floor_db, echo, plain_echo - echo, kept);
    if (!save.empty()) write_wav16(std::filesystem::path(save) / (std::string("out_") + std::to_string(&al - algos) + ".wav"), o0, kRate);
  }
  std::printf("\n(loopback level over the window: %.1f dBFS; owner kept = near-end power the output gained vs. the input gained, 0 = untouched)\n", rows[0].loop_db);
  (void)a1;
  return 0;
}
