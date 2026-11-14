// max_bargein_live: barge-in on this laptop through Max's own path.  The real microphone (WASAPI, the [audio] echo_cancel
// layers as configured) feeds Ears, Ears' barge-in monitor listens while Max's offline voice (SAPI) speaks through
// Voice::say, exactly as in the app.  Nobody speaks: for --detect the owner's clip is mixed DIGITALLY into the captured
// microphone signal at a random moment while Max speaks (a simulation, not a real person).  Only indices and timings are
// printed, never the words.
//   max_bargein_live --false N [--echo MODE] [--sensitivity X]
//       N of Max's sentences, no owner: counts the triggers (false triggers).
//   max_bargein_live --detect N --owner WAV [--level X] [--echo MODE] [--sensitivity X]
//       N trials; the owner clip (WAV, 16 kHz or any rate) is scaled by X (1.0 normal, 0.25 quiet) and mixed in at a random
//       offset 0.4 .. 1.2 s after Max starts a sentence; reports how many trials stopped Max and how fast.
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "audio/capture.hpp"
#include "audio/resampler.hpp"
#include "audio/vad.hpp"
#include "audio/wav.hpp"
#include "bargein/bargein.hpp"
#include "core/config.hpp"
#include "core/log.hpp"
#include "core/util.hpp"
#include "ears/echo.hpp"
#include "ears/ears.hpp"
#include "ears/mic.hpp"
#include "tts/voice.hpp"


namespace {

const char* kSentences[] = {
    "Sure. The capital of France is Paris.",
    "It is about seven weeks until the end of the year.",
    "Your meeting starts at three o'clock this afternoon.",
    "I found two files with that name in your documents folder.",
    "The weather today is mostly sunny with a light breeze.",
    "Okay, I have added milk and eggs to your shopping list.",
    "That will take about ten minutes if the traffic is light.",
    "There are three unread messages waiting in your inbox.",
    "The battery is at sixty percent and charging normally.",
    "Here is a quick summary of what I found online.",
    "I can set a timer for you, just tell me how long.",
    "Tomorrow looks busy, with two calls and a lunch meeting.",
};
constexpr int kSentenceCount = 12;

class NoTranscriber final : public max::ears::ITranscriber {
 public:
  std::string transcribe(const float*, size_t) override { return {}; }
};

// The microphone as the trial sees it: the real capture, with the owner clip mixed in digitally at scheduled moments.
class TrialMic final : public max::ears::IFrameSource {
 public:
  TrialMic(const std::string& device, max::audio::CaptureOptions opts, std::vector<float> owner)
      : real_(device, opts), owner_(std::move(owner)) {}
  bool start(std::string& err) override {
    {
      std::lock_guard lk(mu_);
      pos_ = 0;
      events_.clear();
    }
    return real_.start(err);
  }
  void stop() override { real_.stop(); }
  size_t read(float* out, size_t n) override {
    const size_t got = real_.read(out, n);
    std::lock_guard lk(mu_);
    for (size_t i = 0; i < got; ++i) {
      sum_sq_ += static_cast<double>(out[i]) * out[i];  // the real microphone signal, before the owner is mixed in
      ++n_sq_;
      const uint64_t p = pos_ + i;
      for (auto& e : events_) {
        if (p == e.start) e.onset_wall = max::monotonic_seconds();
        if (p >= e.start && p - e.start < owner_.size()) out[i] += level_ * owner_[static_cast<size_t>(p - e.start)];
      }
    }
    pos_ += got;
    return got;
  }
  size_t backlog() const override { return real_.backlog(); }
  std::string description() const override { return real_.description() + " + owner trial"; }
  bool system_aec_active() const override { return real_.system_aec_active(); }

  /// Forget earlier owner clips; the next one starts `offset_s` from now.
  void schedule(double offset_s, double level) {
    std::lock_guard lk(mu_);
    events_.clear();
    level_ = static_cast<float>(level);
    events_.push_back(Event{pos_ + static_cast<uint64_t>(std::max(0.0, offset_s) * max::audio::kSampleRate)});
  }
  /// dBFS of the real microphone signal since the last call (Max's own voice plus the room while he speaks).
  double take_level_dbfs() {
    std::lock_guard lk(mu_);
    const double ms = n_sq_ ? sum_sq_ / static_cast<double>(n_sq_) : 0.0;
    sum_sq_ = 0.0;
    n_sq_ = 0;
    return ms > 0 ? 10.0 * std::log10(ms) : -200.0;
  }
  /// Monotonic time the owner clip started in the microphone signal (0 if it was never reached).
  double onset() {
    std::lock_guard lk(mu_);
    return events_.empty() ? 0.0 : events_.back().onset_wall;
  }

 private:
  struct Event {
    uint64_t start;
    double onset_wall = 0.0;
  };
  max::ears::WasapiSource real_;
  std::vector<float> owner_;
  std::mutex mu_;
  uint64_t pos_ = 0;
  std::vector<Event> events_;
  float level_ = 1.0f;
  double sum_sq_ = 0.0;
  uint64_t n_sq_ = 0;
};

// Median band-energy sum (dB, the detector's units) over the loud frames of a clip: the owner's level as the detector sees it.
double clip_level_db(const std::vector<float>& x, double level) {
  std::vector<double> db;
  std::array<float, max::bargein::kFrame> f{};
  for (size_t at = 0; at + max::bargein::kFrame <= x.size(); at += max::bargein::kFrame) {
    for (size_t i = 0; i < max::bargein::kFrame; ++i) f[i] = static_cast<float>(level * x[at + i]);
    double s = 0;
    for (double v : max::bargein::band_energies(f.data())) s += v;
    db.push_back(10.0 * std::log10(s + 1e-12));
  }
  if (db.empty()) return -200.0;
  std::sort(db.begin(), db.end());
  return db[static_cast<size_t>(0.9 * static_cast<double>(db.size() - 1))];  // the loud part of the clip
}

std::vector<float> load_16k(const std::string& path) {
  max::audio::WavData w = max::audio::read_wav(std::filesystem::path(max::widen(path)));
  return w.sample_rate == max::audio::kSampleRate ? std::move(w.mono) : max::audio::resample(w.mono, w.sample_rate, max::audio::kSampleRate);
}

}  // namespace

int main(int argc, char** argv) {
  int n_false = 0, n_detect = 0;
  double level = 1.0;
  std::string owner_path, echo = "auto", sensitivity;
  for (int i = 1; i + 1 < argc; i += 2) {
    const std::string a = argv[i], v = argv[i + 1];
    if (a == "--false") n_false = std::atoi(v.c_str());
    else if (a == "--detect") n_detect = std::atoi(v.c_str());
    else if (a == "--owner") owner_path = v;
    else if (a == "--level") level = std::atof(v.c_str());
    else if (a == "--echo") echo = v;
    else if (a == "--sensitivity") sensitivity = v;
  }
  if (n_false <= 0 && n_detect <= 0) {
    std::fprintf(stderr, "usage: max_bargein_live (--false N | --detect N --owner WAV [--level X]) [--echo MODE] [--sensitivity X]\n");
    return 2;
  }
  if (n_detect > 0 && owner_path.empty()) {
    std::fprintf(stderr, "--detect needs --owner WAV\n");
    return 2;
  }

  max::Json cfg = max::config_defaults();
  cfg["audio"]["echo_cancel"] = echo;
  if (!sensitivity.empty()) cfg["app"]["barge_in_sensitivity"] = sensitivity;

  // The microphone exactly as MicStream::from_config builds it (communications mode for Windows' echo cancellation).
  bool bad = false;
  const max::ears::EchoMode mode = max::ears::parse_echo_mode(echo, &bad);
  max::audio::CaptureOptions opts;
  opts.communications = mode == max::ears::EchoMode::Auto || mode == max::ears::EchoMode::System;
  opts.system_echo_reference = opts.communications;
  opts.require_reference = mode == max::ears::EchoMode::Auto;
  const std::string device = cfg["audio"].value("input_device", std::string());
  std::vector<float> owner;
  if (n_detect > 0) owner = load_16k(owner_path);
  const double owner_db = n_detect > 0 ? clip_level_db(owner, level) : -200.0;
  auto src = std::make_unique<TrialMic>(device, opts, std::move(owner));
  TrialMic* sim = src.get();
  auto mic = std::make_shared<max::ears::MicStream>(std::move(src), 400, 250.0);
  mic->configure_echo(mode, max::ears::EchoGateConfig::from_config(cfg));

  // Ears with the real VAD; no speech recognition is needed for barge-in itself.
  const auto vad_path = max::audio::find_silero_model(max::audio::default_models_dir(max::widen(MAX_MODELS_DIR)));
  auto vad = std::make_shared<max::audio::SileroVad>(vad_path);
  max::ears::EarsDeps deps;
  deps.mic = mic;
  deps.vad = [vad](const float* f) { return (*vad)(f); };
  deps.vad_reset = [vad] { vad->reset(); };
  auto stt = std::make_shared<NoTranscriber>();
  deps.wake_stt = stt;
  deps.command_stt = stt;
  deps.make_barge_vad = [vad_path] {
    auto v = std::make_shared<max::audio::SileroVad>(vad_path);
    return max::ears::BargeVad{[v](const float* f) { return (*v)(f); }, [v] { v->reset(); }};
  };
  max::ears::Ears ears(cfg, std::move(deps));

  max::tts::Voice voice(max::tts::TtsSettings::from_config(cfg), std::nullopt);
  mic->start();
  std::printf("microphone: %s; echo_cancel %s\n", mic->description().c_str(), mic->echo_status().c_str());
  std::this_thread::sleep_for(std::chrono::seconds(1));  // ambient level before the first sentence

  std::atomic<bool> fired{false};
  std::atomic<double> fired_at{0.0};
  auto on_trigger = [&] {
    fired_at = max::monotonic_seconds();
    fired = true;
    voice.stop();
  };
  const bool detect = n_detect > 0;
  const int trials = detect ? n_detect : n_false;
  std::mt19937 rng(20261113u);
  std::uniform_real_distribution<double> offset_dist(0.4, 1.2);
  int triggers = 0, early = 0, owner_reached = 0, stopped = 0;
  std::vector<double> delays_ms;
  double speaking_s = 0.0, mic_db_sum = 0.0;
  int mic_db_n = 0;
  for (int i = 0; i < trials; ++i) {
    fired = false;
    fired_at = 0.0;
    sim->take_level_dbfs();
    const double offset = detect ? offset_dist(rng) : 0.0;
    if (detect) sim->schedule(offset, level);
    if (!ears.arm_barge_in(&voice.reference(), on_trigger)) {
      std::printf("trial %2d: barge-in not armed (%s)\n", i + 1, ears.barge_in_available() ? "unknown" : "off");
      break;
    }
    const auto t0 = std::chrono::steady_clock::now();
    voice.say(kSentences[i % kSentenceCount]);
    const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    speaking_s += secs;
    const double mic_db = sim->take_level_dbfs();
    mic_db_sum += mic_db;
    ++mic_db_n;
    const bool heard = ears.disarm_barge_in();
    ears.pause();  // back to half duplex; clears the trigger
    const max::bargein::BargeState st = ears.detector() ? ears.detector()->state() : max::bargein::BargeState::Learning;
    if (!detect) {
      triggers += heard ? 1 : 0;
      std::printf("sentence %2d: %.1f s  state=%-9s triggers=%d\n", i + 1, secs, max::bargein::to_string(st), heard ? 1 : 0);
      continue;
    }
    const double onset = sim->onset();
    if (onset > 0) ++owner_reached;
    const double base_db = ears.detector() && ears.detector()->baseline_level() > 0
                               ? 10.0 * std::log10(ears.detector()->baseline_level())
                               : -200.0;
    if (heard && onset > 0 && fired_at.load() >= onset) {
      ++stopped;
      const double ms = (fired_at.load() - onset) * 1000.0;
      delays_ms.push_back(ms);
      std::printf("trial %2d: offset %.2f s  level %.2f  stopped Max after %4.0f ms  state=%s  (owner %.0f dB, residual %.0f dB)\n",
                  i + 1, offset, level, ms, max::bargein::to_string(st), owner_db, base_db);
    } else if (heard) {
      ++early;
      std::printf("trial %2d: offset %.2f s  level %.2f  triggered before the owner (false trigger)  state=%s\n", i + 1, offset, level,
                  max::bargein::to_string(st));
    } else {
      std::printf("trial %2d: offset %.2f s  level %.2f  no trigger%s  state=%s  (owner %.0f dB, residual %.0f dB)\n", i + 1, offset,
                  level, onset > 0 ? "" : " (Max stopped before the owner started)", max::bargein::to_string(st), owner_db, base_db);
    }
  }
  const std::string final_status = mic->echo_status();
  mic->stop();
  std::printf("mean real microphone level while Max speaks: %.1f dBFS (%s)\n", mic_db_n ? mic_db_sum / mic_db_n : -200.0,
              final_status.c_str());
  if (!detect) {
    std::printf("RESULT false triggers: %d of %d sentences (%.0f s of playback); state %s\n", triggers, trials, speaking_s,
                ears.detector() ? max::bargein::to_string(ears.detector()->state()) : "none");
    return 0;
  }
  double sum = 0;
  for (double d : delays_ms) sum += d;
  std::printf("RESULT detection (level %.2f): %d of %d trials stopped Max (owner reached in %d); mean onset-to-stop %.0f ms; "
              "triggers before the owner %d; %.0f s of playback\n",
              level, stopped, trials, owner_reached, delays_ms.empty() ? 0.0 : sum / static_cast<double>(delays_ms.size()), early,
              speaking_s);
  return 0;
}
