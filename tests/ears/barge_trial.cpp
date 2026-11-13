// max_barge_trial: barge-in measured with the REAL speakers and the REAL microphone of this laptop.
//
//   REAL      Max's voice (the offline Windows voice, SAPI) played by the app's own Voice through the default speakers at the
//             current system volume (never changed); the real microphone; the real loopback; the real Silero VAD; the real Ears
//             barge-in monitor, exactly as the app arms it.
//   SIMULATED the owner: a clip of a different SAPI voice mixed DIGITALLY into the captured microphone samples (before the
//             echo canceller / detector see them) at a level relative to the echo's own level at the microphone, measured in
//             a calibration pass: +0, -6 and -12 dB.  Nobody has to talk; keep the room quiet.
//
// Phase A: N sentences, nobody talks: every stop is a false stop.  Phase B: for each owner level, K sentences with the owner
// clip starting ~1.5 s into the sentence: detection rate and reaction time (clip start to the monitor's trigger).
// `--aec 0` measures the detector as it was before the echo canceller (the level detector on the loopback-gated microphone).
// Output: one JSON line prefixed "RESULT ".  Playback is audible; the whole run takes about two minutes.
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "audio/resampler.hpp"
#include "audio/stt.hpp"
#include "audio/vad.hpp"
#include "core/config.hpp"
#include "core/log.hpp"
#include "core/util.hpp"
#include "ears/ears.hpp"
#include "ears/factory.hpp"
#include "ears/mic.hpp"
#include "tts/sapi_voice.hpp"
#include "tts/voice.hpp"

using namespace max;
using namespace max::ears;
using nlohmann::json;

namespace {

constexpr double kRate16 = 16000.0;
double now_s() { return monotonic_seconds(); }
void sleep_s(double s) { std::this_thread::sleep_for(std::chrono::milliseconds(static_cast<int>(s * 1000))); }

/// Real WASAPI microphone plus digitally mixed owner clips; keeps the real signal while recording.
class MixSource final : public IFrameSource {
 public:
  MixSource(audio::CaptureOptions opts) : real_("", opts) {}
  bool start(std::string& err) override { return real_.start(err); }
  void stop() override { real_.stop(); }
  size_t read(float* out, size_t n) override {
    const size_t got = real_.read(out, n);
    std::lock_guard lk(mu_);
    for (size_t i = 0; i < got; ++i) {
      if (rec_) rec_buf_.push_back(out[i]);
      const uint64_t p = pos_ + i;
      for (const auto& e : events_)
        if (p >= e.start && p - e.start < clip_.size()) out[i] += static_cast<float>(e.gain * clip_[static_cast<size_t>(p - e.start)]);
    }
    pos_ += got;
    return got;
  }
  size_t backlog() const override { return real_.backlog(); }
  std::string description() const override { return real_.description() + " + simulated owner"; }
  bool system_aec_active() const override { return real_.system_aec_active(); }
  std::string aec_note() const { return real_.aec_note(); }

  void set_clip(std::vector<float> c) {
    std::lock_guard lk(mu_);
    clip_ = std::move(c);
  }
  /// The clip starts `offset_s` from now, scaled by `gain`.
  void schedule(double offset_s, double gain) {
    std::lock_guard lk(mu_);
    events_.push_back({pos_ + static_cast<uint64_t>(std::max(0.0, offset_s) * kRate16), gain});
  }
  void record(bool on) {
    std::lock_guard lk(mu_);
    rec_ = on;
    if (on) rec_buf_.clear();
  }
  std::vector<float> take_recording() {
    std::lock_guard lk(mu_);
    return std::move(rec_buf_);
  }

 private:
  struct Ev {
    uint64_t start;
    double gain;
  };
  WasapiSource real_;
  std::mutex mu_;
  std::vector<float> clip_;
  std::vector<Ev> events_;
  uint64_t pos_ = 0;
  bool rec_ = false;
  std::vector<float> rec_buf_;
};

struct NullStt final : ITranscriber {
  std::string transcribe(const float*, size_t) override { return {}; }
};

/// RMS (dBFS) of the voiced part of a signal: the frames within 15 dB of the loudest 10%.
double voiced_db(const std::vector<float>& x) {
  const size_t F = 512;
  std::vector<double> e;
  for (size_t f = 0; f + F <= x.size(); f += F) {
    double s = 0;
    for (size_t i = 0; i < F; ++i) s += static_cast<double>(x[f + i]) * x[f + i];
    e.push_back(s / F);
  }
  if (e.empty()) return -120.0;
  std::vector<double> sorted = e;
  std::sort(sorted.begin(), sorted.end());
  const double ref = sorted[static_cast<size_t>(0.9 * static_cast<double>(sorted.size() - 1))];
  double sum = 0;
  size_t n = 0;
  for (double v : e)
    if (v >= ref * 0.03) {
      sum += v;
      ++n;
    }
  return n ? 10.0 * std::log10(sum / static_cast<double>(n) + 1e-14) : -120.0;
}

const char* kSentences[] = {
    "The tide comes in twice a day because of the moon's gravity pulling on the oceans.",
    "To make good coffee, use water just below boiling and grind the beans right before brewing.",
    "A binary search halves the remaining range every step, so it finds an item in logarithmic time.",
    "Your meeting with the design team is at three thirty, and the room has been moved to the second floor.",
    "Honey never really spoils, which is why jars found in old tombs were still safe to eat.",
    "The train to the airport leaves every fifteen minutes and the ride takes about forty minutes.",
    "Photosynthesis turns sunlight, water and carbon dioxide into sugar and releases oxygen as a byproduct.",
    "If the build fails again, check the compiler version first, then clear the cache and rebuild from scratch.",
    "The weather tomorrow looks mostly sunny with a light breeze from the west and a high of twenty two.",
    "Jupiter is the largest planet in the solar system and has more than ninety known moons.",
    "I found three articles about the topic and the most recent one was published earlier this week.",
    "Remember to drink water, stretch your legs, and look away from the screen every twenty minutes.",
    "The recipe needs two cups of flour, a teaspoon of salt, and about half a cup of warm water.",
    "A good password manager creates long random passwords so that you never have to remember them.",
    "The museum opens at nine in the morning and closes at five, except on Mondays when it stays shut.",
    "Sound travels faster in water than in air, which is why whales can communicate over long distances.",
    "You asked about the budget, and the total for this quarter is slightly under the original estimate.",
    "The old lighthouse on the cliff was automated in the nineteen seventies and still guides ships today.",
    "To reset the router, hold the small button for ten seconds and wait for the lights to blink twice.",
    "Mount Everest grows by a few millimetres each year as the tectonic plates keep pushing upward.",
};
constexpr size_t kSentenceCount = sizeof(kSentences) / sizeof(kSentences[0]);

struct Stats {
  int n = 0, detected = 0, early = 0;
  std::vector<double> reaction_ms;
  json to_json() const {
    json j;
    j["trials"] = n;
    j["detected"] = detected;
    j["fired_before_owner"] = early;
    if (!reaction_ms.empty()) {
      std::vector<double> r = reaction_ms;
      std::sort(r.begin(), r.end());
      double sum = 0;
      for (double v : r) sum += v;
      j["reaction_ms_mean"] = sum / static_cast<double>(r.size());
      j["reaction_ms_median"] = r[r.size() / 2];
      j["reaction_ms_max"] = r.back();
    }
    j["reaction_ms_all"] = reaction_ms;
    return j;
  }
};

}  // namespace

int run(int argc, char** argv) {
  bool use_aec = true;
  int sentences = 20, per_level = 4;
  std::vector<double> levels = {0.0, -6.0, -12.0};
  double owner_offset = 1.5;
  std::string dump_path, owner_out;
  double clip_seconds = 4.0;
  for (int i = 1; i + 1 < argc; i += 2) {
    const std::string a = argv[i], v = argv[i + 1];
    if (a == "--aec") use_aec = v != "0";
    else if (a == "--sentences") sentences = std::stoi(v);
    else if (a == "--per-level") per_level = std::stoi(v);
    else if (a == "--owner-offset") owner_offset = std::stod(v);
    else if (a == "--dump") dump_path = v;
    else if (a == "--owner-out") owner_out = v;
  }
  {
    LogOptions lo;
    lo.console = true;
    lo.level = LogLevel::Info;
    log_configure(lo);
  }
  Json cfg = config_defaults();
  cfg["audio"]["echo_aec"] = use_aec;
  cfg["stt"]["preload"] = false;
  cfg["stt"]["download_root"] = audio::default_models_dir(widen(MAX_MODELS_DIR)).string();

  audio::CaptureOptions opts;  // echo_cancel = auto: the system canceller only when Windows binds a reference (it does not here)
  opts.communications = true;
  opts.system_echo_reference = true;
  opts.require_reference = true;
  auto src = std::make_unique<MixSource>(opts);
  MixSource* sim = src.get();
  auto mic = std::make_shared<MicStream>(std::move(src));
  mic->configure_echo(EchoMode::Auto, EchoGateConfig::from_config(cfg));

  const auto vad_path = vad_model_path(cfg);
  auto vad = std::make_shared<audio::SileroVad>(vad_path);
  EarsDeps d;
  d.mic = mic;
  d.vad = [vad](const float* f) { return (*vad)(f); };
  d.vad_reset = [vad] { vad->reset(); };
  d.wake_stt = std::make_shared<NullStt>();
  d.command_stt = d.wake_stt;
  d.make_barge_vad = [vad_path] {
    auto v = std::make_shared<audio::SileroVad>(vad_path);
    return BargeVad{[v](const float* f) { return (*v)(f); }, [v] { v->reset(); }};
  };
  Ears ears(cfg, std::move(d));
  tts::Voice voice(tts::TtsSettings::from_config(cfg), std::nullopt);

  // The owner: a different voice saying a request.
  {
    std::atomic<bool> never{false};
    tts::SapiVoice owner_voice("Zira", 1, 100);
    auto r = owner_voice.render("Actually, wait. Tell me about the weather in Lisbon instead.", never);
    if (!r) r = tts::SapiVoice("", 1, 100).render("Actually, wait. Tell me about the weather in Lisbon instead.", never);
    if (!r) {
      std::cerr << "cannot render the owner clip\n";
      return 1;
    }
    std::vector<float> clip(r->pcm.size());
    for (size_t i = 0; i < clip.size(); ++i) clip[i] = static_cast<float>(r->pcm[i]) / 32768.0f;
    if (r->rate != 16000) clip = audio::resample(clip, r->rate, kRate16);
    if (!owner_out.empty()) {
      FILE* of = nullptr;
      if (fopen_s(&of, owner_out.c_str(), "wb") == 0 && of) {
        std::fwrite(clip.data(), sizeof(float), clip.size(), of);
        std::fclose(of);
      }
    }
    clip_seconds = static_cast<double>(clip.size()) / kRate16;
    sim->set_clip(std::move(clip));
  }

  std::atomic<double> first_audio{0}, fire_at{0}, arm_at{0};
  std::atomic<bool> fired{false};
  std::atomic<double> pending_gain{0};
  voice.set_on_first_audio([&] {
    first_audio = now_s();
    const double g = pending_gain.load();
    if (g > 0) sim->schedule(owner_offset, g);
  });

  // One sentence: arm, speak, disarm.  gain > 0: the owner clip starts owner_offset after the first sample of audio.
  auto trial = [&](size_t idx, double gain, bool record) {
    fired = false;
    fire_at = 0;
    first_audio = 0;
    arm_at = now_s();
    pending_gain = gain;
    if (record) sim->record(true);
    const bool armed = ears.arm_barge_in(&voice.reference(), [&] {
      fire_at = now_s();
      fired = true;
      voice.stop();
    });
    if (!armed) std::cerr << "barge-in did not arm\n";
    voice.say(kSentences[idx % kSentenceCount]);
    ears.disarm_barge_in();
    ears.pause();
    if (record) sim->record(false);
    sleep_s(0.8);
    // The owner clip is mixed in digitally whether or not Max stopped: let it end before the next sentence starts, or its tail
    // would be heard as the next sentence's "owner".
    if (gain > 0) {
      const double remaining = first_audio.load() + owner_offset + clip_seconds + 0.5 - now_s();
      if (remaining > 0) sleep_s(remaining);
    }
    return fired.load();
  };

  // Calibration: the echo's voiced level at the microphone (also trains the canceller on this room).
  std::cout << "calibrating...\n";
  mic->start();
  if (!dump_path.empty() && mic->echo_gate()) mic->echo_gate()->canceller().set_dump(true);
  sleep_s(1.0);
  double echo_db = -120.0;
  for (int i = 0; i < 2; ++i) {
    trial(static_cast<size_t>(i), 0.0, true);
    const auto rec = sim->take_recording();
    echo_db = std::max(echo_db, voiced_db(rec));
  }
  // The clip's own level, so that gain(rel) puts it `rel` dB from the echo.
  double clip_db;
  {
    // measured on a copy of the clip
    std::atomic<bool> never{false};
    tts::SapiVoice ov("Zira", 1, 100);
    auto r = ov.render("Actually, wait. Tell me about the weather in Lisbon instead.", never);
    if (!r) r = tts::SapiVoice("", 1, 100).render("Actually, wait. Tell me about the weather in Lisbon instead.", never);
    std::vector<float> c(r->pcm.size());
    for (size_t i = 0; i < c.size(); ++i) c[i] = static_cast<float>(r->pcm[i]) / 32768.0f;
    clip_db = voiced_db(c);
  }
  std::cout << "echo at the microphone " << echo_db << " dBFS (voiced), owner clip " << clip_db << " dBFS\n";

  // Phase A: nobody talks.
  int false_stops = 0;
  for (int i = 0; i < sentences; ++i) {
    if (trial(static_cast<size_t>(i + 2), 0.0, false)) {
      ++false_stops;
      std::cout << "FALSE STOP on sentence " << i << "\n";
    }
  }
  std::cout << "phase A: " << false_stops << " false stops in " << sentences << " sentences\n";

  // Phase B: the owner, at three levels.
  json by_level = json::object();
  for (double rel : levels) {
    Stats st;
    const double gain = std::pow(10.0, (echo_db + rel - clip_db) / 20.0);
    for (int k = 0; k < per_level; ++k) {
      const bool f = trial(static_cast<size_t>(k * 3 + 5), gain, false);
      const double owner_start = first_audio.load() + owner_offset;
      std::printf("  owner trial: fired %d, %.2f s after the first audio (owner clip starts at %.2f s; first audio %.2f s after arming)\n", f ? 1 : 0, f ? fire_at.load() - first_audio.load() : -1.0, owner_offset, first_audio.load() - arm_at.load());
      ++st.n;
      if (f) {
        const double rt = (fire_at.load() - owner_start) * 1000.0;
        if (rt < -50.0) {
          ++st.early;
        } else {
          ++st.detected;
          st.reaction_ms.push_back(std::max(0.0, rt));
        }
      }
    }
    char key[32];
    std::snprintf(key, sizeof key, "%+.0f dB", rel);
    by_level[key] = st.to_json();
    std::cout << "owner " << key << ": detected " << st.detected << "/" << st.n << "\n";
  }

  json r;
  r["aec"] = use_aec;
  r["echo_voiced_dbfs"] = echo_db;
  r["owner_clip_dbfs"] = clip_db;
  r["sentences_no_owner"] = sentences;
  r["false_stops"] = false_stops;
  r["owner_levels"] = by_level;
  r["mic_status"] = mic->echo_status();
  if (!dump_path.empty() && mic->echo_gate()) mic->echo_gate()->canceller().save_dump(dump_path);
  std::cout << "RESULT " << r.dump() << std::endl;
  ears.close();
  return 0;
}

int main(int argc, char** argv) {
  try {
    return run(argc, argv);
  } catch (const std::exception& e) {
    std::cerr << "max_barge_trial failed: " << e.what() << std::endl;
    return 1;
  }
}
