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
#include "core/wake_log.hpp"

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


// The microphone can go away while Max runs: headphones or a Bluetooth headset are plugged in or connect, the default device is switched, the
// laptop wakes from sleep, a driver resets.  The WASAPI client then fails with AUDCLNT_E_DEVICE_INVALIDATED (or just stops delivering).  A session
// that ran ends with `lost` set; this opens the (default) device again, forever, until stop().
void CaptureStream::run() {
  bool first = true;
  int failed_opens = 0;
  while (!stop_.load()) {
    std::string lost;
    bool opened = false;
    session(first, lost, opened);
    running_ = false;
    if (first && !opened) return;  // never opened: start() reports why
    first = false;
    if (stop_.load()) break;
    if (opened) {
      failed_opens = 0;
      ++restarts_;
      log_warn("audio", "microphone stream lost ({}); opening the capture device again", lost);
      wake_log("mic", "stream lost ({}); opening the capture device again", lost);
    } else if (++failed_opens == 1 || failed_opens % 15 == 0) {
      log_warn("audio", "cannot reopen the microphone yet ({}); trying again", lost);
      wake_log("mic", "cannot reopen the microphone yet ({}); trying again", lost);
    }
    for (int i = 0; i < 20 && !stop_.load(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(failed_opens == 0 ? 15 : 50));
  }
}

void CaptureStream::session(bool first, std::string& lost, bool& opened) {
  ComScope com;
  ComPtr<IMMDevice> dev;
  ComPtr<IAudioClient> client;
  ComPtr<IAudioCaptureClient> cap;
  WAVEFORMATEX* mix = nullptr;
  HANDLE event = nullptr;
  auto fail = [&](const std::string& why) {
    if (first) {
      start_error_ = why;
      start_state_ = 2;
    }
    lost = why;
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
  event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  auto note = [&](const std::string& s) { aec_note_ += (aec_note_.empty() ? "" : "; ") + s; };
  // Opens a fresh client, in the communications category when `comm`, and initialises it.  With `comm` and a reference wanted, the render
  // endpoint is then set as the echo canceller's reference: the control exists only AFTER Initialize (before it GetService returns
  // AUDCLNT_E_NOT_INITIALIZED, which made this look like "no echo cancellation control").  Returns an error text, or "" when ready to Start.
  auto open_client = [&](bool comm) -> std::string {
    cap.reset();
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
    raw_active_ = false;
    if (options_.raw) {
      // Whether the driver honours RAW is not known beforehand (RawProcessingSupported reads 0 on the development laptop yet the effect list
      // empties): the caller checks raw_active() and the measured result, not this call.
      ComPtr<IAudioClient2> c2;
      if (FAILED(client->QueryInterface(__uuidof(IAudioClient2), c2.put_void())) || !c2) {
        note("IAudioClient2 is not available");
      } else {
        AudioClientProperties props{};
        props.cbSize = sizeof(props);
        props.eCategory = AudioCategory_Other;
        props.Options = AUDCLNT_STREAMOPTIONS_RAW;
        const HRESULT hr2 = c2->SetClientProperties(&props);
        if (FAILED(hr2)) {
          note("raw capture refused: " + hresult_text(hr2));
        } else {
          raw_active_ = true;
          note("raw capture accepted");
        }
      }
    } else if (comm) {
      ComPtr<IAudioClient2> c2;
      HRESULT h2 = client->QueryInterface(__uuidof(IAudioClient2), c2.put_void());
      if (FAILED(h2) || !c2) {
        note("IAudioClient2 is not available");
      } else {
        AudioClientProperties props{};
        props.cbSize = sizeof(props);
        props.eCategory = AudioCategory_Communications;
        props.Options = AUDCLNT_STREAMOPTIONS_NONE;  // not RAW: the communications processing stays on
        h2 = c2->SetClientProperties(&props);
        if (FAILED(h2)) note("communications category refused: " + hresult_text(h2));
      }
    }
    h = client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_EVENTCALLBACK, 2'000'000, 0, mix, nullptr);
    if (FAILED(h)) return "cannot open the capture device: " + hresult_text(h);
    h = client->SetEventHandle(event);
    if (FAILED(h)) return "cannot set the capture event: " + hresult_text(h);
    h = client->GetService(__uuidof(IAudioCaptureClient), cap.put_void());
    if (FAILED(h)) return "cannot get the capture service: " + hresult_text(h);
    if (comm && options_.system_echo_reference) {
      // Windows 11 only; fails soft (to the plain microphone or the gate).
      std::string why;
      const HRESULT hg = client->GetService(__uuidof(IAcousticEchoCancellationControl), aec.put_void());
      if (SUCCEEDED(hg) && aec) {
        ComPtr<IMMDevice> render;
        std::string rerr;
        LPWSTR rid = nullptr;
        if (open_endpoint(false, "", render, rerr) && SUCCEEDED(render->GetId(&rid)) && rid) {
          const HRESULT h3 = aec->SetEchoCancellationRenderEndpoint(rid);
          if (FAILED(h3)) why = "render reference refused: " + hresult_text(h3);
          else reference_bound = true;
        } else {
          why = "no default render endpoint";
        }
        if (rid) CoTaskMemFree(rid);
      } else {
        why = "no echo cancellation control on this Windows (" + hresult_text(hg) + ")";
      }
      if (!why.empty()) note(why);
      if (!ref_logged_) {  // once per run, not per reopen of the device
        ref_logged_ = true;
        if (reference_bound) log_info("audio", "system echo cancellation: the default render endpoint is set as the echo reference");
        else log_warn("audio", "system echo cancellation: the render endpoint could not be set as the echo reference ({})", why);
      }
    }
    return "";
  };
  aec_note_.clear();
  bool aec_wanted = options_.communications || options_.system_echo_reference;
  if (std::string e = open_client(aec_wanted); !e.empty()) return fail(e);
  if (aec_wanted && !keep_communications_stream(options_, reference_bound)) {
    // Without the reference the communications stream cancels nothing and only colours the owner's voice: plain capture.
    log_info("audio", "system echo cancellation has no render reference ({}); using the plain microphone", aec_note_);
    aec_note_ = "no render reference, plain microphone";
    aec_wanted = false;
    if (std::string e = open_client(false); !e.empty()) return fail(e);
  }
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
  opened = true;
  start_state_ = 1;
  if (!first) {
    log_info("audio", "microphone reopened: {}", description_);
    wake_log("mic", "microphone reopened: {}", description_);
  }
  restart_ = false;  // a request made while this session was opening is answered by it

  // Which device the default is, to notice a switch (headphones plugged in, a Bluetooth headset connected).  Only when following the default.
  auto id_of = [](IMMDevice* d) {
    std::wstring s;
    LPWSTR id = nullptr;
    if (d && SUCCEEDED(d->GetId(&id)) && id) s = id;
    if (id) CoTaskMemFree(id);
    return s;
  };
  const std::wstring opened_id = device_.empty() ? id_of(dev.get()) : std::wstring();
  using SteadyClock = std::chrono::steady_clock;
  auto last_data = SteadyClock::now(), last_check = last_data;
  while (!stop_.load()) {
    DWORD w = WaitForSingleObject(event, 100);
    if (w == WAIT_FAILED) {
      lost = "waiting for audio failed";
      break;
    }
    if (restart_.exchange(false)) {
      std::lock_guard lk(restart_mu_);
      lost = "restart requested: " + restart_why_;
      break;
    }
    UINT32 packet = 0;
    bool got = false;
    for (;;) {
      const HRESULT hp = cap->GetNextPacketSize(&packet);
      if (FAILED(hp)) {
        lost = "the device reported an error, " + hresult_text(hp);
        break;
      }
      if (packet == 0) break;
      BYTE* data = nullptr;
      UINT32 frames = 0;
      DWORD flags = 0;
      const HRESULT hb = cap->GetBuffer(&data, &frames, &flags, nullptr, nullptr);
      if (FAILED(hb)) {
        lost = "the device reported an error, " + hresult_text(hb);
        break;
      }
      got = true;
      to_mono(data, frames, fmt, (flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0, mono);
      cap->ReleaseBuffer(frames);
      resampled.clear();
      rs.process(mono.data(), mono.size(), resampled);
      captured_ += resampled.size();
      const size_t stored = ring_.push(resampled.data(), resampled.size());
      if (stored < resampled.size()) dropped_ += resampled.size() - stored;
    }
    if (!lost.empty()) break;
    const auto now = SteadyClock::now();
    if (got) {
      last_data = now;
    } else if (now - last_data > std::chrono::seconds(3)) {
      lost = "no audio for 3 s";
      break;
    }
    if (!opened_id.empty() && now - last_check >= std::chrono::seconds(1)) {
      last_check = now;
      ComPtr<IMMDevice> cur;
      std::string derr;
      if (open_endpoint(true, "", cur, derr) && id_of(cur.get()) != opened_id) {
        lost = "the default input device changed";
        break;
      }
    }
  }
  client->Stop();
  if (mm) AvRevertMmThreadCharacteristics(mm);
  if (mix) CoTaskMemFree(mix);
  CloseHandle(event);
  running_ = false;
  if (stop_.load()) lost.clear();
}

}  // namespace max::audio
