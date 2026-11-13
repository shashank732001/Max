// max_listen: listen on the microphone (or WAV files), segment utterances with Silero VAD, transcribe with
// Moonshine (sherpa-onnx) and print each transcript with timings.  Ctrl+C exits.
//
//   max_listen [--wav FILE]... [--json] [--models DIR] [--size base|tiny] [--silero FILE] [--config FILE]
//              [--device NAME|INDEX] [--duration SEC] [--mem-after SEC] [--mic-test] [--list-devices] [--wake]
#include <windows.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <format>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "audio/capture.hpp"
#include "audio/resampler.hpp"
#include "audio/segmenter.hpp"
#include "audio/stt.hpp"
#include "audio/vad.hpp"
#include "audio/wasapi.hpp"
#include "audio/wav.hpp"
#include "core/config.hpp"
#include "core/util.hpp"
#include "wake/wake.hpp"

using namespace max;
using namespace max::audio;
using Clock = std::chrono::steady_clock;

namespace {
std::atomic<bool> g_stop{false};
BOOL WINAPI on_ctrl(DWORD type) {
  if (type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT || type == CTRL_CLOSE_EVENT) {
    g_stop = true;
    return TRUE;
  }
  return FALSE;
}

double ms_since(Clock::time_point t) { return std::chrono::duration<double, std::milli>(Clock::now() - t).count(); }

// Milliseconds from process creation to now (start-up time to "ready").
double since_process_start_ms() {
  FILETIME create, exit_t, kernel, user, now;
  GetProcessTimes(GetCurrentProcess(), &create, &exit_t, &kernel, &user);
  GetSystemTimeAsFileTime(&now);
  auto u64 = [](FILETIME f) { return (static_cast<unsigned long long>(f.dwHighDateTime) << 32) | f.dwLowDateTime; };
  return static_cast<double>(u64(now) - u64(create)) / 10000.0;
}

struct Options {
  std::vector<std::filesystem::path> wavs;
  bool json = false, mic_test = false, list = false, wake = false;
  std::filesystem::path models = std::filesystem::path(widen(MAX_PY_DIR)) / L"models";
  std::filesystem::path silero, config;
  std::string size = "base", device;
  double duration = 0, mem_after = 0;
};

Options parse(int argc, wchar_t** argv) {
  Options o;
  for (int i = 1; i < argc; ++i) {
    std::wstring a = argv[i];
    auto next = [&]() -> std::wstring {
      if (i + 1 >= argc) throw std::runtime_error("missing value after " + narrow(a));
      return argv[++i];
    };
    if (a == L"--wav") o.wavs.emplace_back(next());
    else if (a == L"--json") o.json = true;
    else if (a == L"--models") o.models = next();
    else if (a == L"--size") o.size = narrow(next());
    else if (a == L"--silero") o.silero = next();
    else if (a == L"--config") o.config = next();
    else if (a == L"--device") o.device = narrow(next());
    else if (a == L"--duration") o.duration = std::stod(next());
    else if (a == L"--mem-after") o.mem_after = std::stod(next());
    else if (a == L"--mic-test") o.mic_test = true;
    else if (a == L"--list-devices") o.list = true;
    else if (a == L"--wake") o.wake = true;
    else throw std::runtime_error("unknown option " + narrow(a));
  }
  return o;
}

void emit(const Options& o, const nlohmann::json& j, const std::string& human) {
  if (o.json) std::cout << j.dump() << std::endl;
  else std::cout << human << std::endl;
}

void print_memory(const Options& o, const char* when) {
  MemoryInfo m = process_memory();
  nlohmann::json j = {{"memory", when},
                      {"working_set_mb", std::round(m.working_set_mb * 10) / 10},
                      {"private_mb", std::round(m.private_mb * 10) / 10},
                      {"peak_working_set_mb", std::round(m.peak_working_set_mb * 10) / 10}};
  emit(o, j, std::format("[memory {}] working set {:.1f} MB, private {:.1f} MB, peak {:.1f} MB", when, m.working_set_mb, m.private_mb, m.peak_working_set_mb));
}
}  // namespace

int wmain(int argc, wchar_t** argv) {
  SetConsoleOutputCP(CP_UTF8);
  Options o;
  try {
    o = parse(argc, argv);
  } catch (const std::exception& e) {
    std::fprintf(stderr, "error: %s\n", e.what());
    return 2;
  }
  SetConsoleCtrlHandler(on_ctrl, TRUE);

  if (o.list) {
    for (bool cap : {true, false})
      for (const auto& d : list_devices(cap)) std::cout << (cap ? "input  " : "output ") << d.name << "\n";
    return 0;
  }

  if (o.mic_test) {  // 2 seconds on the default microphone, report RMS only
    CaptureStream cs;
    std::string err;
    if (!cs.start(o.device, err)) {
      std::fprintf(stderr, "cannot open the microphone: %s\n", err.c_str());
      return 1;
    }
    std::this_thread::sleep_for(std::chrono::seconds(2));
    std::vector<float> buf(cs.available());
    size_t n = cs.read(buf.data(), buf.size());
    double ss = 0;
    for (size_t i = 0; i < n; ++i) ss += static_cast<double>(buf[i]) * buf[i];
    double rms = n ? std::sqrt(ss / static_cast<double>(n)) : 0.0;
    nlohmann::json j = {{"mic_test", true}, {"device", cs.description()}, {"samples_16k", n}, {"rms", rms},
                        {"dropped", cs.dropped_samples()}};
    std::cout << j.dump() << std::endl;
    return n > 16000 ? 0 : 1;
  }

  nlohmann::json cfg = nlohmann::json::object();
  if (!o.config.empty()) cfg = load_config(o.config);
  const std::filesystem::path py_dir = widen(MAX_PY_DIR);
  std::unique_ptr<SileroVad> vad;
  std::unique_ptr<MoonshineTranscriber> stt;
  const auto t_load = Clock::now();
  try {
    vad = std::make_unique<SileroVad>(o.silero.empty() ? find_silero_model(py_dir) : o.silero);
    stt = std::make_unique<MoonshineTranscriber>(o.models, o.size, 4);
    // Warm-up decode so the first real utterance is not charged for lazy initialisation.
    std::vector<float> warm(8000, 0.0f);
    stt->transcribe(warm.data(), warm.size());
  } catch (const std::exception& e) {
    std::fprintf(stderr, "error: %s\n", e.what());
    return 1;
  }
  const double load_ms = ms_since(t_load);
  nlohmann::json ready = {{"ready", true}, {"model_load_ms", std::round(load_ms)}, {"startup_to_ready_ms", std::round(since_process_start_ms())}};
  emit(o, ready, std::format("ready: models loaded in {:.0f} ms (process start to ready {:.0f} ms)", load_ms, since_process_start_ms()));

  Segmenter seg([&](const float* f) { return (*vad)(f); }, SegmenterConfig::from_config(cfg), [&] { vad->reset(); });
  const wake::WakeMatcher matcher = wake::WakeMatcher::from_config(cfg);
  int count = 0;
  auto handle = [&](const std::vector<float>& audio, bool live) {
    const auto t0 = Clock::now();
    std::string text = stt->transcribe(audio.data(), audio.size());
    const double decode_ms = ms_since(t0);
    const double dur_s = static_cast<double>(audio.size()) / kSampleRate;
    const double end_to_text = decode_ms + (live ? seg.last_silence_s * 1000.0 : 0.0);
    nlohmann::json j = {{"utterance", ++count}, {"audio_s", std::round(dur_s * 1000) / 1000}, {"text", text},
                        {"decode_ms", std::round(decode_ms * 10) / 10}, {"trailing_silence_s", seg.last_silence_s},
                        {"speech_end_to_text_ms", std::round(end_to_text)}};
    std::string extra;
    if (o.wake) {
      auto m = matcher.match(text);
      j["wake"] = {{"matched", m.matched}, {"remainder", m.remainder}};
      extra = std::format("  wake={} rest='{}'", m.matched ? "yes" : "no", m.remainder);
    }
    emit(o, j, std::format("[{}] \"{}\"  (audio {:.2f} s, decode {:.0f} ms, speech end -> text {:.0f} ms){}", count, text, dur_s,
                           decode_ms, end_to_text, extra));
  };

  if (!o.wavs.empty()) {
    for (const auto& path : o.wavs) {
      try {
        WavData w = read_wav(path);
        std::vector<float> pcm = resample(w.mono, w.sample_rate, kSampleRate);
        pcm.insert(pcm.end(), static_cast<size_t>(kSampleRate * 1.5), 0.0f);  // let the last utterance close
        seg.reset();
        if (!o.json) std::cout << "-- " << narrow(path.filename().wstring()) << std::endl;
        else std::cout << nlohmann::json{{"file", narrow(path.filename().wstring())}}.dump() << std::endl;
        for (size_t i = 0; i + kFrameSamples <= pcm.size(); i += kFrameSamples) {
          if (auto u = seg.feed(pcm.data() + i)) handle(*u, false);
        }
      } catch (const std::exception& e) {
        std::fprintf(stderr, "error in %s: %s\n", narrow(path.wstring()).c_str(), e.what());
        return 1;
      }
    }
    if (o.mem_after >= 0 && o.mem_after > 0) print_memory(o, "after-files");
    return 0;
  }

  CaptureStream cs;
  std::string err;
  if (!cs.start(o.device, err)) {
    std::fprintf(stderr, "cannot open the microphone: %s\n", err.c_str());
    return 1;
  }
  emit(o, {{"listening", cs.description()}}, "listening on the default microphone (" + cs.description() + "); Ctrl+C to quit");
  const auto t_start = Clock::now();
  bool mem_done = false;
  std::vector<float> frame(kFrameSamples);
  while (!g_stop.load()) {
    if (cs.available() < kFrameSamples) {
      std::this_thread::sleep_for(std::chrono::milliseconds(4));
    } else {
      cs.read(frame.data(), kFrameSamples);
      if (auto u = seg.feed(frame.data())) handle(*u, true);
    }
    const double elapsed = ms_since(t_start) / 1000.0;
    if (o.mem_after > 0 && !mem_done && elapsed >= o.mem_after) {
      print_memory(o, "idle");
      mem_done = true;
    }
    if (o.duration > 0 && elapsed >= o.duration) break;
  }
  if (cs.dropped_samples() > 0) std::fprintf(stderr, "note: %llu samples dropped (ring full)\n", cs.dropped_samples());
  return 0;
}
