#include "audio/capture.hpp"

#include <windows.h>
#include <avrt.h>

#include <chrono>
#include <cstring>
#include <format>

#include "audio/resampler.hpp"
#include "audio/wasapi.hpp"
#include "core/log.hpp"
#include "core/util.hpp"

namespace max::audio {

namespace {
// AUDIO_EFFECT_TYPE_ACOUSTIC_ECHO_CANCELLATION (ksmedia.h), spelled out so this file needs no extra SDK header.
const GUID kAecEffectType = {0x6f64adbe, 0x8211, 0x11e2, {0x8c, 0x70, 0x2c, 0x27, 0xd7, 0xf0, 0x01, 0xfa}};
}  // namespace

CaptureStream::CaptureStream(double ring_seconds)
    : ring_(static_cast<size_t>(ring_seconds * kSampleRate)) {}

CaptureStream::~CaptureStream() { stop(); }

bool CaptureStream::start(std::string_view device, std::string& err) {
  if (running_.load()) return true;
  device_ = std::string(device);
  stop_ = false;
  start_state_ = 0;
  start_error_.clear();
  thread_ = std::thread([this] { run(); });
  while (start_state_.load() == 0) std::this_thread::sleep_for(std::chrono::milliseconds(5));
  if (start_state_.load() == 2) {
    err = start_error_;
    if (thread_.joinable()) thread_.join();
    return false;
  }
  return true;
}

void CaptureStream::stop() {
  stop_ = true;
  if (thread_.joinable()) thread_.join();
  running_ = false;
}


void CaptureStream::run() {
  ComScope com;
  ComPtr<IMMDevice> dev;
  ComPtr<IAudioClient> client;
  ComPtr<IAudioCaptureClient> cap;
  WAVEFORMATEX* mix = nullptr;
  HANDLE event = nullptr;
  auto fail = [&](const std::string& why) {
    start_error_ = why;
    start_state_ = 2;
    if (mix) CoTaskMemFree(mix);
    if (event) CloseHandle(event);
  };
  if (FAILED(com.hr)) return fail("COM initialisation failed");
  std::string err;
  if (!open_endpoint(true, device_, dev, err)) return fail(err);
  HRESULT hr = S_OK;
  SampleFormat fmt;
  ComPtr<IAcousticEchoCancellationControl> aec;
  bool reference_bound = false;
  // Activates a fresh client and, when `comm`, puts it in the communications category with the render endpoint as the
  // echo canceller's reference.  Returns an error text, or "" when the client is ready for Initialize.
  auto prepare = [&](bool comm) -> std::string {
    client.reset();
    aec.reset();
    if (mix) {
      CoTaskMemFree(mix);
      mix = nullptr;
    }
    reference_bound = false;
    HRESULT h = dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, client.put_void());
    if (FAILED(h)) return "cannot activate the capture device: " + hresult_text(h);
    h = client->GetMixFormat(&mix);
    if (FAILED(h)) return "cannot read the device format: " + hresult_text(h);
    fmt = describe(mix);
    if (!((fmt.is_float && fmt.bits == 32) || (!fmt.is_float && (fmt.bits == 16 || fmt.bits == 24 || fmt.bits == 32))))
      return "unsupported device sample format";
    if (!comm) return "";
    ComPtr<IAudioClient2> c2;
    HRESULT h2 = client->QueryInterface(__uuidof(IAudioClient2), c2.put_void());
    if (FAILED(h2) || !c2) {
      aec_note_ = "IAudioClient2 is not available";
    } else {
      AudioClientProperties props{};
      props.cbSize = sizeof(props);
      props.eCategory = AudioCategory_Communications;
      props.Options = AUDCLNT_STREAMOPTIONS_NONE;  // not RAW: the communications processing stays on
      h2 = c2->SetClientProperties(&props);
      if (FAILED(h2)) aec_note_ = "communications category refused: " + hresult_text(h2);
    }
    if (options_.system_echo_reference) {
      // Windows 11 only; fail soft to the gate.  Obtained before Initialize, as the echo canceller needs its reference then.
      if (SUCCEEDED(client->GetService(__uuidof(IAcousticEchoCancellationControl), aec.put_void())) && aec) {
        ComPtr<IMMDevice> render;
        std::string rerr;
        LPWSTR rid = nullptr;
        if (open_endpoint(false, "", render, rerr) && SUCCEEDED(render->GetId(&rid)) && rid) {
          const HRESULT h3 = aec->SetEchoCancellationRenderEndpoint(rid);
          if (FAILED(h3)) aec_note_ += (aec_note_.empty() ? "" : "; ") + std::string("render reference refused: ") + hresult_text(h3);
          else reference_bound = true;
        } else {
          aec_note_ += (aec_note_.empty() ? "" : "; ") + std::string("no default render endpoint");
        }
        if (rid) CoTaskMemFree(rid);
      } else {
        aec_note_ += (aec_note_.empty() ? "" : "; ") + std::string("no echo cancellation control on this Windows");
      }
    }
    return "";
  };
  aec_note_.clear();
  bool aec_wanted = options_.communications || options_.system_echo_reference;
  if (std::string e = prepare(aec_wanted); !e.empty()) return fail(e);
  if (aec_wanted && !keep_communications_stream(options_, reference_bound)) {
    // Without the reference the communications stream cancels nothing and only colours the owner's voice: plain capture.
    log_info("audio", "system echo cancellation has no render reference ({}); using the plain microphone", aec_note_);
    aec_note_ = "no render reference, plain microphone";
    aec_wanted = false;
    if (std::string e = prepare(false); !e.empty()) return fail(e);
  }
  event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_EVENTCALLBACK, 2'000'000, 0, mix, nullptr);
  if (FAILED(hr)) return fail("cannot open the capture device: " + hresult_text(hr));
  hr = client->SetEventHandle(event);
  if (FAILED(hr)) return fail("cannot set the capture event: " + hresult_text(hr));
  hr = client->GetService(__uuidof(IAudioCaptureClient), cap.put_void());
  if (FAILED(hr)) return fail("cannot get the capture service: " + hresult_text(hr));
  description_ = std::format("{} Hz, {} ch, {}-bit {}", fmt.sample_rate, fmt.channels, fmt.bits, fmt.is_float ? "float" : "int");
  if (aec_wanted) {
    // The effect list says whether Windows actually applies echo cancellation to this stream.
    ComPtr<IAudioEffectsManager> fx;
    bool active = false;
    if (SUCCEEDED(client->GetService(__uuidof(IAudioEffectsManager), fx.put_void())) && fx) {
      AUDIO_EFFECT* list = nullptr;
      UINT32 n = 0;
      if (SUCCEEDED(fx->GetAudioEffects(&list, &n)) && list) {
        for (UINT32 i = 0; i < n; ++i)
          if (IsEqualGUID(list[i].id, kAecEffectType) && list[i].state == AUDIO_EFFECT_STATE_ON) active = true;
        CoTaskMemFree(list);
      } else {
        aec_note_ += (aec_note_.empty() ? "" : "; ") + std::string("effect list unavailable");
      }
    } else {
      aec_note_ += (aec_note_.empty() ? "" : "; ") + std::string("effects manager unavailable");
    }
    aec_active_ = active;
    if (active) {
      log_info("audio", "system echo cancellation active on the microphone ({})", options_.system_echo_reference ? "render reference set" : "communications mode");
    } else {
      log_info("audio", "system echo cancellation not active ({})", aec_note_.empty() ? std::string("the driver applies none") : aec_note_);
    }
  }
  hr = client->Start();
  if (FAILED(hr)) return fail("cannot start capturing: " + hresult_text(hr));

  DWORD task = 0;
  HANDLE mm = AvSetMmThreadCharacteristicsW(L"Audio", &task);
  Resampler rs(static_cast<double>(fmt.sample_rate), static_cast<double>(kSampleRate));
  std::vector<float> mono, resampled;
  running_ = true;
  start_state_ = 1;

  while (!stop_.load()) {
    DWORD w = WaitForSingleObject(event, 100);
    if (w == WAIT_FAILED) break;
    UINT32 packet = 0;
    while (SUCCEEDED(cap->GetNextPacketSize(&packet)) && packet > 0) {
      BYTE* data = nullptr;
      UINT32 frames = 0;
      DWORD flags = 0;
      if (FAILED(cap->GetBuffer(&data, &frames, &flags, nullptr, nullptr))) break;
      to_mono(data, frames, fmt, (flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0, mono);
      cap->ReleaseBuffer(frames);
      resampled.clear();
      rs.process(mono.data(), mono.size(), resampled);
      captured_ += resampled.size();
      const size_t stored = ring_.push(resampled.data(), resampled.size());
      if (stored < resampled.size()) dropped_ += resampled.size() - stored;
    }
  }
  client->Stop();
  if (mm) AvRevertMmThreadCharacteristics(mm);
  if (mix) CoTaskMemFree(mix);
  CloseHandle(event);
  running_ = false;
}

}  // namespace max::audio
