// max_echo_rec: records the REAL echo path of this laptop for the echo bench (tools\echo_bench.ps1).  Plays a WAV through the default speakers
// (at the current system volume: this tool never changes it, it only reads it) while recording, at the same time,
//   * the microphone (plain WASAPI capture, 16 kHz, in the 32 ms frames Max uses), and
//   * the WASAPI loopback of the default render device (what the speakers were given), time-stamped like Max does,
// into one dump file (records [u8 1=reference 2=microphone][f64 end time][u32 n][n x f32]; max_aec_replay and max_wake_bench --ref read it).
//   max_echo_rec --play MEDIA.wav --out DUMP [--lead 1.5] [--tail 2.0] [--raw 1]
// The sound is audible for the length of MEDIA.wav.
#include <windows.h>
#include <endpointvolume.h>
#include <mmdeviceapi.h>
#include <mmsystem.h>

#include <chrono>
#include <cmath>
#include <cstdio>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#include <audioclient.h>
#include <audioenginebaseapo.h>

#include "audio/capture.hpp"
#include "audio/wasapi.hpp"
#include "audio/wav.hpp"
#include "core/util.hpp"
#include "ears/echo.hpp"
#include "ears/mic.hpp"

using namespace max;
using namespace max::ears;

namespace {
void print_volume() {
  CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  IMMDeviceEnumerator* en = nullptr;
  IMMDevice* dev = nullptr;
  IAudioEndpointVolume* vol = nullptr;
  if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(&en))) &&
      SUCCEEDED(en->GetDefaultAudioEndpoint(eRender, eMultimedia, &dev)) &&
      SUCCEEDED(dev->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&vol)))) {
    float level = 0;
    BOOL mute = FALSE;
    vol->GetMasterVolumeLevelScalar(&level);
    vol->GetMute(&mute);
    std::printf("system volume %.0f%%%s (read only)\n", level * 100.0f, mute ? ", MUTED" : "");
  }
  if (vol) vol->Release();
  if (dev) dev->Release();
  if (en) en->Release();
}

// Which Windows audio effects (echo cancellation, noise suppression, ...) the default microphone's plain shared stream has switched on.
void print_effects(bool raw) {
  audio::ComScope com;
  audio::ComPtr<IMMDevice> dev;
  audio::ComPtr<IAudioClient> client;
  audio::ComPtr<IAudioEffectsManager> fx;
  std::string err;
  WAVEFORMATEX* mix = nullptr;
  if (!audio::open_endpoint(true, "", dev, err) || FAILED(dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, client.put_void())) ||
      FAILED(client->GetMixFormat(&mix)) ||
      (raw && [&] {  // --raw 1: ask for AUDCLNT_STREAMOPTIONS_RAW before Initialize, then list what Windows still applies
        audio::ComPtr<IAudioClient2> c2;
        AudioClientProperties pr{};
        pr.cbSize = sizeof(pr);
        pr.eCategory = AudioCategory_Other;
        pr.Options = AUDCLNT_STREAMOPTIONS_RAW;
        const bool failed = FAILED(client->QueryInterface(__uuidof(IAudioClient2), c2.put_void())) || FAILED(c2->SetClientProperties(&pr));
        std::printf("raw client properties %s\n", failed ? "refused" : "accepted");
        return failed;
      }()) ||
      FAILED(client->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, 2'000'000, 0, mix, nullptr)) ||
      FAILED(client->GetService(__uuidof(IAudioEffectsManager), fx.put_void()))) {
    std::printf("effects: not available\n");
    return;
  }
  AUDIO_EFFECT* list = nullptr;
  UINT32 n = 0;
  if (FAILED(fx->GetAudioEffects(&list, &n)) || !list) {
    std::printf("effects: none listed\n");
    return;
  }
  for (UINT32 i = 0; i < n; ++i) {
    const GUID& g = list[i].id;
    std::printf("effect %08lx-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x: %s%s\n", g.Data1, g.Data2, g.Data3, g.Data4[0], g.Data4[1], g.Data4[2], g.Data4[3],
                g.Data4[4], g.Data4[5], g.Data4[6], g.Data4[7], list[i].state == AUDIO_EFFECT_STATE_ON ? "ON" : "off", list[i].canSetState ? " (switchable)" : "");
  }
  CoTaskMemFree(list);
  CoTaskMemFree(mix);
}
}  // namespace

int main(int argc, char** argv) {
  std::string play, out;
  double lead = 1.5, tail = 2.0;
  bool raw = false;
  for (int i = 1; i + 1 < argc; i += 2) {
    const std::string a = argv[i], v = argv[i + 1];
    if (a == "--play") play = v;
    else if (a == "--out") out = v;
    else if (a == "--lead") lead = std::stod(v);
    else if (a == "--tail") tail = std::stod(v);
    else if (a == "--raw") raw = v != "0";
  }
  if (play.empty() || out.empty()) {
    std::fprintf(stderr, "usage: max_echo_rec --play MEDIA.wav --out DUMP [--lead S] [--tail S]\n");
    return 2;
  }
  const audio::WavData w = audio::read_wav(std::filesystem::path(widen(play)));
  const double dur = static_cast<double>(w.mono.size()) / w.sample_rate;
  print_volume();
  print_effects(raw);
  audio::CaptureOptions copts;
  copts.raw = raw;  // --raw 1: AUDCLNT_STREAMOPTIONS_RAW, no vendor effects
  WasapiSource mic("", copts);
  std::string err;
  if (!mic.start(err)) {
    std::fprintf(stderr, "microphone: %s\n", err.c_str());
    return 1;
  }
  EchoGate gate{EchoGateConfig{}};
  if (!gate.start(err)) {
    std::fprintf(stderr, "loopback: %s\n", err.c_str());
    return 1;
  }
  gate.canceller().set_dump(true);
  std::printf("mic: %s\nraw requested %d, note: %s\nrecording %.1f s of media\n", mic.description().c_str(), raw ? 1 : 0,
              mic.aec_note().empty() ? "none (not requested)" : mic.aec_note().c_str(), dur);
  const double t0 = monotonic_seconds();
  bool started = false, stopped = false;
  std::vector<float> buf(512);
  size_t filled = 0;
  auto out_rec = std::make_unique<EchoCanceller::Out>();
  double mic_sq = 0;
  size_t mic_n = 0;
  while (true) {
    const double now = monotonic_seconds() - t0;
    if (!started && now >= lead) {
      PlaySoundW(widen(play).c_str(), nullptr, SND_FILENAME | SND_ASYNC);
      started = true;
    }
    if (now >= lead + dur + tail) break;
    filled += mic.read(buf.data() + filled, 512 - filled);
    if (filled < 512) {
      std::this_thread::sleep_for(std::chrono::milliseconds(3));
      continue;
    }
    filled = 0;
    const double ts = monotonic_seconds() - static_cast<double>(mic.backlog()) / 16000.0;
    gate.cancel(buf.data(), ts, *out_rec);  // records the frame in the dump
    for (float v : buf) mic_sq += static_cast<double>(v) * v;
    mic_n += 512;
  }
  (void)stopped;
  PlaySoundW(nullptr, nullptr, 0);
  gate.stop();
  mic.stop();
  if (!gate.canceller().save_dump(out)) {
    std::fprintf(stderr, "cannot write %s\n", out.c_str());
    return 1;
  }
  std::printf("mic rms over the run %.1f dBFS; canceller (stock) ERLE %.1f dB, delay %.0f ms\n", 10.0 * std::log10(mic_sq / std::max<size_t>(1, mic_n) + 1e-14),
              gate.canceller().erle_db(), gate.canceller().delay_ms());
  std::printf("wrote %s\n", out.c_str());
  return 0;
}
