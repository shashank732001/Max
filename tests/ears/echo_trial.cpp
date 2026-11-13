// max_echo_trial: measures the speaker-echo layers on this laptop with the real microphone and the real speakers.
// Driven by tools\audio_echo_trial.ps1 (one run per mode).  Playback is through the default speakers at the current volume
// (the tool never changes it).  Phases per run:
//   A  speaker only: the wake clip "Hey Max, open notepad" played N times through the speakers (the laptop's own voice)
//   B  speaker + owner: the speaker paragraph played once while the owner's wake clip is mixed DIGITALLY into the captured
//      microphone signal at a few moments (a simulation of the owner talking over the laptop; not a real person)
//   C  owner only: the same owner clip mixed digitally into the microphone with the laptop silent (no playback)
// Every counted utterance is one the real segmenter closed; every wake match is one the real wake matcher found in the
// real Moonshine transcript.  Output: one JSON line on stdout, prefixed "RESULT ".
#include <windows.h>
#include <mmsystem.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "audio/stt.hpp"
#include "audio/vad.hpp"
#include "audio/wav.hpp"
#include "audio/resampler.hpp"
#include "core/config.hpp"
#include "core/log.hpp"
#include "core/util.hpp"
#include "ears/echo.hpp"
#include "ears/ears.hpp"
#include "ears/factory.hpp"
#include "ears/mic.hpp"
#include "wake/wake.hpp"

using namespace max;
using namespace max::ears;
namespace fs = std::filesystem;
using nlohmann::json;

namespace {

constexpr double kTrialRate = 16000.0;
constexpr size_t kFrameSamples = 512;

double now_s() { return monotonic_seconds(); }
void sleep_s(double s) { std::this_thread::sleep_for(std::chrono::milliseconds(static_cast<int>(s * 1000))); }

/// The microphone as the trial sees it: WASAPI capture plus digitally mixed owner speech (the simulation).
class SimulatedOwnerSource final : public IFrameSource {
 public:
  SimulatedOwnerSource(const std::string& device, audio::CaptureOptions opts, std::vector<float> owner)
      : real_(device, opts), owner_(std::move(owner)) {}
  bool start(std::string& err) override {
    {
      std::lock_guard lk(mu_);
      pos_ = 0;
      events_.clear();
      rec_ = false;
    }
    return real_.start(err);
  }
  void stop() override { real_.stop(); }
  size_t read(float* out, size_t n) override {
    const size_t got = real_.read(out, n);
    std::lock_guard lk(mu_);
    for (size_t i = 0; i < got; ++i) {
      if (dump_on_) dump_.push_back(out[i]);
      if (rec_) {
        rec_sum_ += static_cast<double>(out[i]) * out[i];
        ++rec_n_;
      }
      for (const auto& e : events_) {
        const uint64_t p = pos_ + i;
        if (p >= e && p - e < owner_.size()) out[i] += owner_[static_cast<size_t>(p - e)];
      }
    }
    pos_ += got;
    return got;
  }
  size_t backlog() const override { return real_.backlog(); }
  std::string description() const override { return real_.description() + " + simulated owner"; }
  bool system_aec_active() const override { return real_.system_aec_active(); }

  /// Owner clip starts `offset_s` from now.
  void schedule(double offset_s) {
    std::lock_guard lk(mu_);
    events_.push_back(pos_ + static_cast<uint64_t>(std::max(0.0, offset_s) * kTrialRate));
  }
  /// Keeps the real (speaker + room) microphone signal for the whole run (diagnosis).
  void dump_on() {
    std::lock_guard lk(mu_);
    dump_on_ = true;
  }
  std::vector<float> dump() {
    std::lock_guard lk(mu_);
    return dump_;
  }
  void record_on() {
    std::lock_guard lk(mu_);
    rec_sum_ = 0;
    rec_n_ = 0;
    rec_ = true;
  }
  /// dBFS of the real (speaker + room) microphone signal while recording.
  double record_off_dbfs() {
    std::lock_guard lk(mu_);
    rec_ = false;
    const double ms = rec_n_ ? rec_sum_ / static_cast<double>(rec_n_) : 0.0;
    return ms > 0 ? 10.0 * std::log10(ms) : -200.0;
  }
  std::string aec_note() const { return real_.aec_note(); }

 private:
  WasapiSource real_;
  std::vector<float> owner_;
  std::mutex mu_;
  uint64_t pos_ = 0;
  std::vector<uint64_t> events_;
  bool rec_ = false;
  bool dump_on_ = false;
  std::vector<float> dump_;
  double rec_sum_ = 0;
  size_t rec_n_ = 0;
};

struct MoonshineAdapter final : ITranscriber {
  explicit MoonshineAdapter(audio::MoonshineTranscriber& t) : t_(t) {}
  std::string transcribe(const float* s, size_t n) override { return t_.transcribe(s, n); }
  audio::MoonshineTranscriber& t_;
};

/// Wake matches and utterances grouped by the utterance that produced them (a transcript belongs to the last utterance
/// closed before it arrived).
struct Timeline {
  std::mutex mu;
  std::vector<double> utter;                // close times
  std::vector<std::pair<double, bool>> transcripts;  // arrival, wake
  void add_utterance(double t) {
    std::lock_guard lk(mu);
    utter.push_back(t);
  }
  void add_transcript(double t, bool wake) {
    std::lock_guard lk(mu);
    transcripts.push_back({t, wake});
  }
  size_t utterances_in(double a, double b) {
    std::lock_guard lk(mu);
    size_t n = 0;
    for (double u : utter) n += (u >= a && u < b) ? 1 : 0;
    return n;
  }
  /// Wake matches whose owning utterance closed in [a, b).
  size_t wakes_in(double a, double b) {
    std::lock_guard lk(mu);
    size_t n = 0;
    for (const auto& [arr, wake] : transcripts) {
      if (!wake) continue;
      double owner = -1;
      for (double u : utter)
        if (u <= arr && u > owner) owner = u;
      if (owner >= a && owner < b) ++n;
    }
    return n;
  }
};

double process_cpu_s() {
  FILETIME c, e, k, u;
  GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u);
  auto f = [](FILETIME x) { return static_cast<double>((static_cast<unsigned long long>(x.dwHighDateTime) << 32) | x.dwLowDateTime) / 1e7; };
  return f(k) + f(u);
}

void play(const fs::path& wav, bool sync) {
  PlaySoundW(wav.wstring().c_str(), nullptr, SND_FILENAME | (sync ? SND_SYNC : SND_ASYNC));
}

std::vector<float> rms_scaled(std::vector<float> x, double target_dbfs) {
  double e = 0;
  for (float v : x) e += static_cast<double>(v) * v;
  const double rms = std::sqrt(e / std::max<size_t>(1, x.size()));
  if (rms <= 0) return x;
  const double g = std::pow(10.0, target_dbfs / 20.0) / rms;
  for (auto& v : x) v = static_cast<float>(v * g);
  return x;
}

}  // namespace

/// --analyze FILE: Silero speech probability per 32 ms frame of a 16 kHz WAV (no devices, no playback).
int analyze(const fs::path& file) {
  const audio::WavData w = audio::read_wav(file);
  const std::vector<float> x = w.sample_rate == 16000 ? w.mono : audio::resample(w.mono, w.sample_rate, kTrialRate);
  audio::SileroVad vad(audio::find_silero_model(audio::default_models_dir(widen(MAX_MODELS_DIR))));
  size_t frames = 0, speech = 0, runs = 0;
  bool in = false;
  double rms_db_max = -200;
  for (size_t f = 0; f + kFrameSamples <= x.size(); f += kFrameSamples) {
    const float p = vad(x.data() + f);
    double e = 0;
    for (size_t i = 0; i < kFrameSamples; ++i) e += static_cast<double>(x[f + i]) * x[f + i];
    rms_db_max = std::max(rms_db_max, 10.0 * std::log10(e / kFrameSamples + 1e-12));
    ++frames;
    const bool s = p >= 0.5f;
    speech += s ? 1 : 0;
    if (s && !in) ++runs;
    in = s;
  }
  std::cout << "ANALYZE frames=" << frames << " speech_frames=" << speech << " speech_runs=" << runs << " loudest_frame_dbfs=" << rms_db_max
            << std::endl;
  return 0;
}

int main(int argc, char** argv) {
  std::string mode_s = "auto", device;
  fs::path wake_wav, para_wav, owner_wav, dump_path, analyze_path;
  double owner_db = -22.0;
  int trials = 10;
  int c_n_arg = 10;
  bool c_only = false;
  for (int i = 1; i + 1 < argc; i += 2) {
    const std::string a = argv[i], v = argv[i + 1];
    if (a == "--mode") mode_s = v;
    else if (a == "--speaker-wake") wake_wav = v;
    else if (a == "--speaker-para") para_wav = v;
    else if (a == "--owner-wav") owner_wav = v;
    else if (a == "--owner-db") owner_db = std::stod(v);
    else if (a == "--trials") trials = std::stoi(v);
    else if (a == "--device") device = v;
    else if (a == "--c-n") c_n_arg = std::stoi(v);
    else if (a == "--c-only") c_only = v != "0";
    else if (a == "--dump") dump_path = v;
    else if (a == "--analyze") analyze_path = v;
  }
  if (!analyze_path.empty()) return analyze(analyze_path);
  {
    LogOptions lo;
    lo.console = true;
    log_configure(lo);
  }
  if (wake_wav.empty() || para_wav.empty() || owner_wav.empty()) {
    std::cerr << "usage: max_echo_trial --mode off|gate|auto|system --speaker-wake FILE --speaker-para FILE --owner-wav FILE "
                 "[--owner-db -22] [--trials 10]\n";
    return 2;
  }
  bool bad = false;
  const EchoMode mode = parse_echo_mode(mode_s, &bad);

  const Json cfg = {{"audio", {{"echo_cancel", echo_mode_name(mode)}}}, {"stt", {{"download_root", audio::default_models_dir(widen(MAX_MODELS_DIR)).string()}, {"moonshine_model", "base"}}}};
  const fs::path models = models_dir(cfg);
  const audio::WavData wake_clip = audio::read_wav(wake_wav);
  const audio::WavData para_clip = audio::read_wav(para_wav);
  const audio::WavData owner_raw = audio::read_wav(owner_wav);
  const double wake_s = static_cast<double>(wake_clip.mono.size()) / wake_clip.sample_rate;
  const double para_s = static_cast<double>(para_clip.mono.size()) / para_clip.sample_rate;
  std::vector<float> owner = owner_raw.sample_rate == 16000 ? owner_raw.mono : audio::resample(owner_raw.mono, owner_raw.sample_rate, kTrialRate);
  owner = rms_scaled(owner, owner_db);
  const double owner_s = static_cast<double>(owner.size()) / kTrialRate;

  // the same pieces the app builds (factory.cpp), with the owner simulation in front of the echo gate
  audio::CaptureOptions opts;
  opts.communications = mode == EchoMode::Auto || mode == EchoMode::System;
  opts.system_echo_reference = opts.communications;
  opts.require_reference = mode == EchoMode::Auto;
  auto src = std::make_unique<SimulatedOwnerSource>(device, opts, owner);
  SimulatedOwnerSource* sim = src.get();
  auto mic = std::make_shared<MicStream>(std::move(src));
  mic->configure_echo(mode, EchoGateConfig::from_config(cfg));
  const fs::path vad_path = vad_model_path(cfg);
  auto vad = std::make_shared<audio::SileroVad>(vad_path);
  audio::MoonshineTranscriber stt(models, "base", 4);
  MoonshineAdapter adapter(stt);
  EarsDeps d;
  d.mic = mic;
  d.vad = [vad](const float* f) { return (*vad)(f); };
  d.vad_reset = [vad] { vad->reset(); };
  d.wake_stt = std::shared_ptr<ITranscriber>(&adapter, [](ITranscriber*) {});
  d.command_stt = d.wake_stt;
  auto matcher = wake::WakeMatcher::from_config(cfg);
  Ears ears(cfg, std::move(d));

  Timeline tl;
  ears.set_on_capture([&tl] { tl.add_utterance(now_s()); });
  std::atomic<bool> listening{true};
  std::thread listener([&] {
    while (listening.load()) {
      try {
        auto text = ears.listen(0.4);
        if (text) tl.add_transcript(now_s(), matcher.match(*text).matched);
      } catch (...) {
        break;
      }
    }
  });

  if (!dump_path.empty()) sim->dump_on();
  const double cpu0 = process_cpu_s(), wall0 = now_s();
  sleep_s(1.5);  // the microphone opens with the first listen; the gate starts its loopback with it

  // ---- A: speaker only, the wake clip, N trials
  std::vector<double> trial_t0;
  std::vector<size_t> trial_wake;
  size_t a_utter = 0;
  for (int i = 0; i < (c_only ? 0 : trials); ++i) {
    const double t0 = now_s();
    trial_t0.push_back(t0);
    play(wake_wav, true);
    sleep_s(0.9);
  }
  const double a_end = now_s() + 2.5;
  if (!c_only) sleep_s(2.5);
  for (size_t i = 0; i < trial_t0.size(); ++i) {
    const double b = i + 1 < trial_t0.size() ? trial_t0[i + 1] : a_end;
    trial_wake.push_back(tl.wakes_in(trial_t0[i], b));
  }
  a_utter = trial_t0.empty() ? 0 : tl.utterances_in(trial_t0.front(), a_end);
  size_t a_wake_trials = 0;
  for (size_t w : trial_wake) a_wake_trials += w ? 1 : 0;
  size_t a_wake_total = 0;
  for (size_t w : trial_wake) a_wake_total += w;

  // ---- B: the speaker paragraph once, owner wake clip mixed in digitally at four moments
  const std::vector<double> inject_s = {0.5, 3.0, 5.5, 8.0};
  sim->record_on();
  const double b0 = now_s();
  if (!c_only) {
    play(para_wav, false);
    for (double s : inject_s) sim->schedule(s);
    sleep_s(para_s + 2.5);
  }
  const double echo_dbfs = sim->record_off_dbfs();
  const double b_end = now_s();
  std::vector<std::pair<double, double>> owner_windows;
  for (double s : inject_s) owner_windows.push_back({b0 + s, b0 + s + owner_s});
  size_t b_utter_total = tl.utterances_in(b0, b_end);
  size_t b_utter_in_owner = 0;
  size_t b_wake_total = tl.wakes_in(b0, b_end);
  size_t b_owner_detected = 0;
  for (const auto& [a, b] : owner_windows) {
    b_utter_in_owner += tl.utterances_in(a, b + 2.0);
    b_owner_detected += tl.wakes_in(a, b + 2.0) ? 1 : 0;
  }
  const size_t b_speaker_wakes = b_wake_total > b_owner_detected ? b_wake_total - b_owner_detected : 0;

  // ---- C: owner only, digital mixing, the laptop silent
  const std::string c_status_before = mic->echo_status();
  const double c0 = now_s();
  const int c_n = c_n_arg;
  for (int i = 0; i < c_n; ++i) sim->schedule(0.4 + i * 2.4);
  sleep_s(0.4 + c_n * 2.4 + 2.5);
  const double c_end = now_s();
  const std::string c_status_after = mic->echo_status();
  size_t c_detected = 0;
  for (int i = 0; i < c_n; ++i) c_detected += tl.wakes_in(c0 + 0.4 + i * 2.4, c0 + 0.4 + (i + 1) * 2.4) ? 1 : 0;

  const double cpu1 = process_cpu_s(), wall1 = now_s();
  const std::string live_status = mic->echo_status();  // before close: the gate's state while it was running
  listening = false;
  ears.close();
  if (listener.joinable()) listener.join();

  json r;
  r["mode"] = echo_mode_name(mode);
  r["bad_mode"] = bad;
  r["system_aec"] = sim->system_aec_active() ? "active" : "not active";
  r["aec_note"] = sim->aec_note();
  r["echo_status"] = live_status;
  r["wake_clip_s"] = wake_s;
  r["para_clip_s"] = para_s;
  r["owner_clip_s"] = owner_s;
  r["owner_db"] = owner_db;
  r["a_trials"] = trials;
  r["a_trials_with_wake"] = a_wake_trials;
  r["a_wake_matches"] = a_wake_total;
  r["a_utterances"] = a_utter;
  r["b_utterances_total"] = b_utter_total;
  r["b_utterances_outside_owner"] = b_utter_total > b_utter_in_owner ? b_utter_total - b_utter_in_owner : 0;
  r["b_speaker_wake_matches"] = b_speaker_wakes;
  r["b_echo_dbfs"] = echo_dbfs;
  r["b_owner_injections"] = inject_s.size();
  r["b_owner_detected"] = b_owner_detected;
  r["c_status_before"] = c_status_before;
  r["c_status_after"] = c_status_after;
  r["c_owner_injections"] = c_n;
  r["c_owner_detected"] = c_detected;
  const double wall = wall1 - wall0;
  r["cpu_percent"] = wall > 0 ? 100.0 * (cpu1 - cpu0) / wall : 0.0;
  r["wall_s"] = wall;
  r["c_wall_s"] = c_end - c0;
  r["b_wall_s"] = b_end - b0;
  if (!dump_path.empty()) audio::write_wav16(dump_path, sim->dump(), 16000);
  std::cout << "RESULT " << r.dump() << std::endl;
  return 0;
}
