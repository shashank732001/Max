// max_wake_bench: how often a lone "Max" / "Hey Max" wakes Max, and how often ordinary speech does, through the real chain
// (Silero VAD -> Segmenter -> optional clip conditioning -> Moonshine -> WakeMatcher).  Offline: synthetic SAPI clips
// (tools\make_wake_wavs.ps1 -> DIR\pos, DIR\neg), no microphone and no speakers.
//
//   max_wake_bench --wavs DIR [--idle old|new] [--condition 0|1] [--short default|none|a,b,c] [--anywhere 0|1] [--set pos|neg|both]
//                  [--dump FILE] [--room SECONDS] [--threads N] [--limit N] [--kws 0|1] [--kws-model DIR] [--kws-mode corroborated|direct]
//                  [--kws-thr X] [--kws-bare-thr X] [--lone] [--stream DIR MINUTES] [--noise MINUTES]
// --kws 1 (default 1 when the model is installed): every cell shows hits of the transcript alone | hits of transcript + keyword spotter.
// --lone: the focused bare-"Max" set (w01-w03 x levels normal / -12 dB / -24 dB x clean / pink noise 15 dB SNR).
// --stream DIR MIN: MIN minutes of continuous speech (DIR\*.wav sentences from tools\make_wake_stream.ps1, random order and gaps); --noise MIN: music-like noise.
// --idle old = the old VAD profile for the wake wait; --condition 0 = no padding / normalising; --short = short-utterance aliases.
// Levels: normal = peak -12 dBFS, m12 / m24 / m30 = that much quieter; pink15 / pink5 = normal level in pink noise at that SNR.
// --ref DUMP[,DUMP...] --owner DIR [--snr 6,0,-6,-12,-18] [--front none|NAME[,NAME]] [--save DIR] [--verbose]: the echo bench.  DUMPs are
//   recordings of this laptop's real microphone + speaker loopback while media played (tools\echo_bench.ps1 / max_echo_rec); DIR holds the owner
//   utterances (tools\make_echo_owner.ps1).  Each is mixed into the microphone at the given SNR relative to the echo, passed through the front
//   end, then through the wake chain: wake hits, command word accuracy, false wakes on the media alone, CPU.
// --chunk S --carry MS --crop 0|1 --gain-db X --quiet-clips 0|1: (with --ref) chunked utterances while media plays, command text cropped at the keyword hit, a quieter/louder
//   microphone, long-clip level conditioning.
// --front max|dsp|dsp1|dsp2|dsp+lift|...: max (= none) is the raw microphone as capture_mode "max" delivers it; dsp* run the product's own ears::DspAec (Voice Capture DSP,
//   AEC + NS, AES 0/1/2, loopback reference replayed with its time stamps) on the recorded microphone + reference.
// --quiet PEAK_DB[,..] [--room-db X] [--quiet-sec S]: quiet-room cases, no media: owner clips at that peak level (dBFS; -12 = normal speech) over pink room noise (default -68 dBFS RMS,
//   the recorded laptop's own noise floor), silent reference.  Reports wake hits per level and false wakes on the room alone.
// The media-alone pass also prints the echo reduction (mic vs front-end output energy, dB) per recording.
// --room N: N seconds of a noisy room (pink noise plus random negative clips) in one stream: decodes, CPU seconds per audio minute.
#include <windows.h>
#include <psapi.h>

#include <algorithm>
#include <chrono>
#include <array>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <cmath>
#include <functional>
#include <cstdio>
#include <filesystem>
#include <format>
#include <fstream>
#include <memory>
#include <map>
#include <optional>
#include <random>
#include <sstream>
#include <string>
#include <vector>

#include "audio/capture.hpp"
#include "audio/clip.hpp"
#include "audio/kws.hpp"
#include "audio/lift.hpp"
#include "audio/segmenter.hpp"
#include "audio/stt.hpp"
#include "audio/vad.hpp"
#include "audio/wav.hpp"
#include "ears/aec.hpp"
#include "ears/dsp_aec.hpp"
#include "ears/speaker_veto.hpp"
#include "core/util.hpp"
#include "wake/kws.hpp"
#include "wake/kws_pending.hpp"
#include "wake/wake.hpp"

using namespace max;
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

namespace {
constexpr double kRate = 16000.0;

std::vector<std::string> split(const std::string& s, char sep) {
  std::vector<std::string> out;
  std::stringstream in(s);
  for (std::string w; std::getline(in, w, sep);)
    if (!w.empty()) out.push_back(w);
  return out;
}

std::vector<float> pink(size_t n, std::mt19937& rng) {
  std::normal_distribution<double> g(0.0, 1.0);
  double b0 = 0, b1 = 0, b2 = 0, b3 = 0, b4 = 0, b5 = 0, b6 = 0;
  std::vector<float> out(n);
  for (auto& v : out) {
    const double w = g(rng);
    b0 = 0.99886 * b0 + w * 0.0555179;
    b1 = 0.99332 * b1 + w * 0.0750759;
    b2 = 0.96900 * b2 + w * 0.1538520;
    b3 = 0.86650 * b3 + w * 0.3104856;
    b4 = 0.55000 * b4 + w * 0.5329522;
    b5 = -0.7616 * b5 - w * 0.0168980;
    v = static_cast<float>(b0 + b1 + b2 + b3 + b4 + b5 + b6 + w * 0.5362);
    b6 = w * 0.115926;
  }
  return out;
}

double rms_active(const std::vector<float>& x, float gate) {
  double s = 0;
  size_t n = 0;
  for (float v : x)
    if (std::fabs(v) > gate) {
      s += static_cast<double>(v) * v;
      ++n;
    }
  return n ? std::sqrt(s / static_cast<double>(n)) : 1e-4;
}

double rms_all(const std::vector<float>& x) {
  double s = 0;
  for (float v : x) s += static_cast<double>(v) * v;
  return x.empty() ? 1e-9 : std::sqrt(s / static_cast<double>(x.size()));
}

double db_gain(double db) { return std::pow(10.0, db / 20.0); }

// 0.8 s of faint room tone, the clip at the given level (peak -12 dBFS + level_db), optional pink noise at snr_db, 1.6 s of room tone.
std::vector<float> make_input(const std::vector<float>& clean, double level_db, std::optional<double> snr_db, unsigned seed) {
  std::mt19937 rng(seed);
  float peak = 0;
  for (float v : clean) peak = std::max(peak, std::fabs(v));
  const float g = static_cast<float>(db_gain(-12.0 + level_db) / std::max(peak, 1e-4f));
  std::vector<float> x(static_cast<size_t>(0.8 * kRate), 0.0f);
  for (float v : clean) x.push_back(v * g);
  x.resize(x.size() + static_cast<size_t>(1.6 * kRate), 0.0f);
  std::normal_distribution<float> floor_noise(0.0f, 0.0003f);  // about -70 dBFS
  for (auto& v : x) v += floor_noise(rng);
  if (snr_db) {
    std::vector<float> speech(x.begin() + static_cast<std::ptrdiff_t>(0.8 * kRate), x.end() - static_cast<std::ptrdiff_t>(1.6 * kRate));
    const double sp = rms_active(speech, 0.1f * *std::max_element(speech.begin(), speech.end()));
    std::vector<float> n = pink(x.size(), rng);
    const double ng = sp / db_gain(*snr_db) / rms_all(n);
    for (size_t i = 0; i < x.size(); ++i) x[i] += static_cast<float>(n[i] * ng);
  }
  return x;
}

struct Setup {
  audio::SileroVad* vad = nullptr;
  audio::MoonshineTranscriber* stt = nullptr;
  nlohmann::json cfg;
  bool idle_old = false, condition = true;
  wake::WakeMatcher matcher;
  audio::ClipConfig clip;
  size_t decodes = 0;
  double decode_audio_s = 0;
  audio::KeywordSpotter* kws = nullptr;
  wake::KwsPolicy kpol;
  double chunk_s = 0, carry_ms = 1000;  // --ref mode: loud media (chunked utterances), see Segmenter::set_chunking
  bool crop_cmd = false;                // command text from the audio after the spotter's hit
  bool second_look = true;              // --second-look 0: off
  size_t second_looks = 0;              // media hits the second look woke
  bool quiet_case = false;              // the quiet-room cases: no speakers, so no media chunking / media rules (as Ears::update_media_mode)
  bool standalone = false;              // --standalone 1: a spotter hit no utterance covered becomes a ~2 s confirmation clip (M2)
  double in_gain_db = 0;                // --ref mode: the whole microphone signal (echo and owner) is made this much quieter / louder
  std::map<std::string, int> kws_hits;     // keyword -> hits that were seen at all
  std::map<std::string, int> kws_reject;   // why a hit did not wake
  // --veto 1: the speaker-voice veto (ears/speaker_veto.hpp) judges every wake the chain made; --speaker 1: the owner clips are "played by the speakers" instead
  // (into the loopback, and into the microphone through a delayed, filtered, clipped path), so every hit left after the veto is an act on the speakers' voice.
  bool veto = false, speaker_clips = false;
  ears::SpeakerVetoConfig vcfg;
  size_t veto_checked = 0, veto_vetoed = 0;
  std::vector<double> corr_owner, corr_alone;  // envelope correlation of the candidates that sat on an owner (or speaker) utterance / on the media alone
};

struct Heard {
  std::string text;
  bool matched = false;
  std::string via;
  bool remainder = false;
  double speech_ms = 0;
  bool kmatched = false;  // transcript or keyword spotter
  std::string ktag = "none";
  size_t end_sample = 0;  // --ref mode: where the utterance ended in the stream, and how long it was
  double dur_ms = 0;
  std::string command;    // what follows the wake phrase (the command), when it woke
  bool vetoed = false;    // the speaker veto dropped it (kmatched was cleared)
  double vcorr = -1;      // its envelope correlation when the loopback played
};

// What Ears::wait_for_wake does with one stream: feed frames, take utterances, condition, transcribe, match.
std::vector<Heard> run_stream(Setup& s, const std::vector<float>& x, size_t* discards, size_t* opened) {
  audio::SegmenterConfig sc = audio::SegmenterConfig::from_config(s.cfg);
  if (s.idle_old) sc.idle_like_command();
  audio::Segmenter seg([&](const float* f) { return (*s.vad)(f); }, sc, [&] { s.vad->reset(); });
  seg.hold_short = true;
  const bool media = s.chunk_s > 0 && !s.quiet_case;
  seg.set_media(media);
  if (media) seg.set_chunking(s.chunk_s, s.carry_ms);
  s.vad->reset();
  std::vector<Heard> out;
  if (s.kws) s.kws->reset();
  const bool sa = s.standalone && s.kws;
  wake::KwsPending pend;
  // One burst (an utterance, or the confirmation clip around a hit no utterance covered): condition, transcribe, match, ask the spotter's policy.
  auto judge = [&](const std::vector<float>& u, size_t span_b, size_t span_e, double dur_ms, std::vector<wake::KwsHit> hits, size_t end_sample) {
    audio::WakeClip clip;
    if (s.condition) {
      clip = audio::prepare_wake_clip(u, span_b, span_e, s.clip);
    } else {
      clip.samples = u;
      clip.speech_ms = span_e > span_b ? static_cast<double>(span_e - span_b) * 1000.0 / kRate : 0;
    }
    Heard h;
    h.text = s.stt->transcribe(clip.samples.data(), clip.samples.size());
    ++s.decodes;
    s.decode_audio_s += static_cast<double>(clip.samples.size()) / kRate;
    h.speech_ms = clip.speech_ms;
    const auto m = s.matcher.match(h.text, clip.speech_ms / 1000.0);
    h.matched = m.matched;
    h.via = m.via;
    h.remainder = m.matched && !m.remainder.empty();
    h.kmatched = m.matched;
    h.end_sample = end_sample;
    h.dur_ms = dur_ms;
    h.command = m.remainder;
    if (const wake::KwsHit* hit = wake::kws_best_hit(hits)) {
      h.ktag = hit->keyword;
      ++s.kws_hits[hit->keyword];
      if (!m.matched) {
        const auto dec = wake::kws_decide(s.kpol, *hit, h.text, clip.speech_ms / 1000.0, m.best_score, media);
        if (dec.wake) {
          h.kmatched = true;
          h.command = wake::strip_leading_words(h.text, dec.strip_words);
          if (s.crop_cmd) {
            const size_t a = std::min(clip.samples.size(), static_cast<size_t>(std::max(0.0, hit->offset_s - 0.9) * kRate));
            const std::vector<float> crop(clip.samples.begin() + static_cast<std::ptrdiff_t>(a), clip.samples.end());
            const std::string t2 = s.stt->transcribe(crop.data(), crop.size());
            ++s.decodes;
            const auto m2 = s.matcher.match(t2, clip.speech_ms / 1000.0);
            h.command = m2.matched ? m2.remainder : wake::strip_leading_words(t2, dec.strip_words);
          }
          h.via = "kws:" + hit->keyword + ":" + dec.why;
          h.ktag += "(" + dec.why + ")";
        } else {
          ++s.kws_reject[dec.why];
          h.ktag += "(rejected:" + dec.why + ")";
          if (s.second_look && media && sa) {  // as Ears: the clip around the hit gets its own wake check
            if (const auto c = pend.clip_at(*hit)) {
              const auto cc = s.condition ? audio::prepare_wake_clip(c->samples, c->span_begin, c->span_end, s.clip) : audio::WakeClip{c->samples, static_cast<double>(c->span_end - c->span_begin) * 1000.0 / kRate, false, 0};
              const std::string t2 = s.stt->transcribe(cc.samples.data(), cc.samples.size());
              ++s.decodes;
              const auto m2 = s.matcher.match(t2, cc.speech_ms / 1000.0);
              const auto d2 = wake::kws_decide(s.kpol, c->hit, t2, cc.speech_ms / 1000.0, m2.best_score, true);
              if (m2.matched || d2.wake) {
                h.kmatched = true;
                h.command = m2.matched ? m2.remainder : wake::strip_leading_words(t2, d2.strip_words);
                h.via = "kws:second look";
                h.ktag += "[second look ok]";
                ++s.second_looks;
              }
            }
          }
        }
      }
    }
    out.push_back(std::move(h));
  };
  size_t frame_no = 0;
  for (size_t i = 0; i + audio::kFrameSamples <= x.size(); i += audio::kFrameSamples, ++frame_no) {
    if (s.kws) s.kws->feed(x.data() + i, audio::kFrameSamples);
    if (sa) pend.frame(x.data() + i, audio::kFrameSamples, s.kws->fed_samples());
    auto u = seg.feed(x.data() + i);
    if (sa && (u || frame_no % 2 == 0)) {  // the product polls the spotter's hits while it listens
      s.kws->sync(5.0);
      pend.add(s.kws->take_hits(0));
    }
    if (!u) {
      if (sa) {
        if (auto c = pend.mature(s.kws->fed_samples(), seg.speaking() || media)) {  // media: the second look covers it
          std::vector<wake::KwsHit> hits{c->hit};
          judge(c->samples, c->span_begin, c->span_end, static_cast<double>(c->samples.size()) / 16.0, std::move(hits), i + audio::kFrameSamples);
        }
      }
      continue;
    }
    if (opened) ++*opened;
    const auto st = seg.last_stats;
    std::vector<wake::KwsHit> hits;
    if (s.kws) {
      s.kws->sync(5.0);
      const int64_t fed = s.kws->fed_samples();
      const int64_t burst = static_cast<int64_t>(st.duration_ms * 16.0);
      hits = sa ? pend.take_since(std::max<int64_t>(0, fed - burst - 8000)) : s.kws->take_hits(std::max<int64_t>(0, fed - burst - 8000));
      for (auto& k : hits) k.offset_s = static_cast<double>(k.end_sample - (fed - burst)) / 16000.0;
    }
    judge(*u, st.span_begin, st.span_end, st.duration_ms, std::move(hits), i + audio::kFrameSamples);
  }
  if (discards) *discards += seg.discarded();
  return out;
}

// --probe: transcripts of one clip under different conditioning variants (development aid).
void probe(Setup& s, const std::string& label, const std::vector<float>& x) {
  audio::SegmenterConfig sc = audio::SegmenterConfig::from_config(s.cfg);
  audio::Segmenter seg([&](const float* f) { return (*s.vad)(f); }, sc, [&] { s.vad->reset(); });
  seg.hold_short = true;
  s.vad->reset();
  for (size_t i = 0; i + audio::kFrameSamples <= x.size(); i += audio::kFrameSamples) {
    auto u = seg.feed(x.data() + i);
    if (!u) continue;
    const auto st = seg.last_stats;
    auto dec = [&](const std::vector<float>& v) { return s.stt->transcribe(v.data(), v.size()); };
    std::printf("%-34s dur %4.0f speech %4.0f span %4zu-%4zu peak %6.1f vadmax %.2f |", label.c_str(), st.duration_ms, st.speech_ms, st.span_begin / 16, st.span_end / 16, st.peak_db, st.max_prob);
    std::printf(" raw[%s]", dec(*u).c_str());
    for (double tgt : {-3.0, -10.0, -20.0}) {
      audio::ClipConfig c;
      c.target_peak_db = tgt;
      auto cl = audio::prepare_wake_clip(*u, st.span_begin, st.span_end, c);
      std::printf(" boost%.0f[%s]", tgt, dec(cl.samples).c_str());
    }
    {
      audio::ClipConfig c;
      c.max_speech_ms = 5000;
      c.enabled = false;
      auto cl = audio::prepare_wake_clip(*u, st.span_begin, st.span_end, c);
      std::vector<float> gain = *u;
      float pk = 0;
      for (float v : gain) pk = std::max(pk, std::fabs(v));
      const float g = std::min(10.0f, 0.7f / std::max(pk, 1e-4f));
      for (float& v : gain) v *= g;
      std::printf(" wholeBoost[%s]", dec(gain).c_str());
    }
    std::printf("\n");
    return;
  }
  std::printf("%-34s no utterance\n", label.c_str());
}

double working_set_mb() {
  PROCESS_MEMORY_COUNTERS pmc{};
  GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc));
  return static_cast<double>(pmc.WorkingSetSize) / (1024.0 * 1024.0);
}

double cpu_seconds() {
  FILETIME c, e, k, u;
  GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u);
  auto t = [](const FILETIME& f) { return static_cast<double>((static_cast<uint64_t>(f.dwHighDateTime) << 32) | f.dwLowDateTime) / 1e7; };
  return t(k) + t(u);
}

std::map<std::string, std::string> read_phrases(const fs::path& f) {
  std::map<std::string, std::string> m;
  std::ifstream in(f);
  for (std::string line; std::getline(in, line);) {
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
    const auto tab = line.find('\t');
    if (tab != std::string::npos) m[line.substr(0, tab)] = line.substr(tab + 1);
  }
  return m;
}

// ------------------------------------------------------------------------------------------------------------------ --ref: the echo bench
// A recording of this laptop's REAL echo path (max_echo_rec: microphone frames + WASAPI loopback packets, with their time stamps) is replayed
// through a front end exactly as the microphone thread would see it, with "owner" utterances mixed digitally into the microphone at a chosen
// SNR relative to the echo, and the result goes through the wake chain above (VAD, segmenter, conditioning, Moonshine, matcher, spotter).
struct DumpRec {
  bool ref;
  double ts;
  std::vector<float> x;
};

std::vector<DumpRec> read_dump(const fs::path& path) {
  std::vector<DumpRec> recs;
  FILE* f = nullptr;
  if (fopen_s(&f, path.string().c_str(), "rb") != 0 || !f) return recs;
  for (;;) {
    uint8_t type;
    double ts;
    uint32_t n;
    if (std::fread(&type, 1, 1, f) != 1 || std::fread(&ts, sizeof ts, 1, f) != 1 || std::fread(&n, sizeof n, 1, f) != 1) break;
    DumpRec r{type == 1, ts, std::vector<float>(n)};
    if (std::fread(r.x.data(), sizeof(float), n, f) != n) break;
    recs.push_back(std::move(r));
  }
  std::fclose(f);
  return recs;
}

struct OwnerClip {
  std::string name, id, command;
  bool has_command = false;
  std::vector<float> x;
};

std::string norm_text(const std::string& in) {
  static const std::map<std::string, std::string> nums = {{"one", "1"}, {"two", "2"}, {"three", "3"}, {"four", "4"}, {"five", "5"},
                                                           {"six", "6"}, {"seven", "7"}, {"eight", "8"}, {"nine", "9"}, {"ten", "10"}};
  std::string t;
  for (unsigned char c : in) t += std::isalnum(c) ? static_cast<char>(std::tolower(c)) : ' ';
  std::string out;
  for (const auto& w : split(t, ' ')) {
    auto it = nums.find(w);
    out += (out.empty() ? "" : " ") + (it != nums.end() ? it->second : w);
  }
  return out;
}

size_t edit_distance_words(const std::vector<std::string>& a, const std::vector<std::string>& b) {
  std::vector<size_t> prev(b.size() + 1), cur(b.size() + 1);
  for (size_t j = 0; j <= b.size(); ++j) prev[j] = j;
  for (size_t i = 1; i <= a.size(); ++i) {
    cur[0] = i;
    for (size_t j = 1; j <= b.size(); ++j) cur[j] = std::min({prev[j] + 1, cur[j - 1] + 1, prev[j - 1] + (a[i - 1] == b[j - 1] ? 0 : 1)});
    std::swap(prev, cur);
  }
  return prev[b.size()];
}

// The front end under test: reference packets in, microphone frames in and out (512 samples).
struct Front {
  virtual ~Front() = default;
  virtual void push_reference(const float* x, size_t n, double end_ts) = 0;
  virtual void process(const float* mic, double ts, float* out) = 0;
};
struct PassFront final : Front {
  void push_reference(const float*, size_t, double) override {}
  void process(const float* mic, double, float* out) override { std::copy(mic, mic + 512, out); }
};
std::unique_ptr<Front> make_front(const std::string& name);  // defined below (needs maxears)

// Fixed filters for the experiments: "hpNNN" = 2nd-order Butterworth high-pass at NNN Hz, "preNN" = first-order pre-emphasis with coefficient 0.NN.
struct FilterFront final : Front {
  FilterFront(double hp_hz, double pre) : pre_(pre) {
    if (hp_hz > 0) {
      const double w0 = 2.0 * 3.14159265358979 * hp_hz / kRate, c = std::cos(w0), al = std::sin(w0) / std::sqrt(2.0), a0 = 1.0 + al;
      b0_ = (1.0 + c) / 2.0 / a0;
      b1_ = -(1.0 + c) / a0;
      b2_ = b0_;
      a1_ = -2.0 * c / a0;
      a2_ = (1.0 - al) / a0;
      hp_ = true;
    }
  }
  void push_reference(const float*, size_t, double) override {}
  void process(const float* mic, double, float* out) override {
    for (size_t i = 0; i < 512; ++i) {
      double x = mic[i];
      if (hp_) {
        const double y = b0_ * x + z1_;
        z1_ = b1_ * x - a1_ * y + z2_;
        z2_ = b2_ * x - a2_ * y;
        x = y;
      }
      if (pre_ > 0) {
        const double y = x - pre_ * last_;
        last_ = x;
        x = y;
      }
      out[i] = static_cast<float>(x);
    }
  }
  double pre_ = 0, b0_ = 1, b1_ = 0, b2_ = 0, a1_ = 0, a2_ = 0, z1_ = 0, z2_ = 0, last_ = 0;
  bool hp_ = false;
};

struct Event {
  size_t start = 0, end = 0;  // samples in the stream
  const OwnerClip* clip = nullptr;
  bool hit = false;
  bool cmd_exact = false;
  double cmd_wer = 1.0;
  std::string heard_cmd;
  std::string why;  // verbose: the utterances that overlapped the event
  bool vetoed = false;    // a wake candidate here was dropped by the speaker veto
  bool excluded = false;  // the media alone woke Max here: this event cannot be scored
  double latency_s = 0;   // from the end of the owner's utterance to the end of the audio the wake was decided on
};

struct RunResult {
  std::vector<Event> events;
  size_t false_wakes = 0;
  std::vector<std::string> false_texts;
  std::vector<std::pair<size_t, size_t>> wake_spans;  // where (samples) the utterances that woke Max were
  double front_cpu_s = 0, audio_s = 0;
  std::vector<double> blk_erle;  // per 32 ms block, dB, same span as e_in / e_out (the median is printed next to the energy ratio)
  double e_in = 0, e_out = 0;  // energy of the microphone and of the front end output while the media plays (echo reduction = 10 log10(e_in / e_out))
};

// One pass over one recording.  snr_db: owner utterances at that SNR relative to the echo (none = the media alone).
RunResult run_ref_case(Setup& s, const std::string& front_name, const std::vector<DumpRec>& recs, const std::vector<OwnerClip>& owners, std::optional<double> snr_db,
                       int run_idx, const fs::path& save_wav, const std::vector<std::pair<size_t, size_t>>* exclude = nullptr,
                       std::optional<double> abs_peak_db = std::nullopt) {
  RunResult res;
  // microphone sample count and the echo level (frames above -50 dBFS = the media is playing)
  std::vector<double> frame_ms;
  for (const auto& r : recs) {
    if (r.ref) continue;
    double e = 0;
    for (float v : r.x) e += static_cast<double>(v) * v;
    frame_ms.push_back(e / static_cast<double>(r.x.size()));
  }
  size_t first = 0, last = 0;
  double sum = 0;
  size_t cnt = 0;
  bool found = false;
  for (size_t i = 0; i < frame_ms.size(); ++i)
    if (frame_ms[i] > std::pow(10.0, -5.0)) {  // -50 dBFS
      if (!found) first = i;
      found = true;
      last = i;
    }
  for (size_t i = first; i <= last && i < frame_ms.size(); ++i) {
    sum += frame_ms[i];
    ++cnt;
  }
  const double echo_ms = cnt ? sum / static_cast<double>(cnt) : 1e-6;
  size_t play_start = first * 512, play_end = (last + 1) * 512;
  if (abs_peak_db) {  // quiet room: owner clips at an absolute level over the whole recording
    play_start = 0;
    play_end = frame_ms.size() * 512;
  }

  std::vector<Event> evs;
  if (snr_db && !owners.empty()) {
    size_t at = play_start + static_cast<size_t>((5.0 + static_cast<double>((run_idx * 7) % 10) / 10.0) * kRate);
    int k = 0;
    while (true) {
      const OwnerClip& c = owners[static_cast<size_t>(run_idx * 9 + k * 7) % owners.size()];
      if (at + c.x.size() + static_cast<size_t>(3.0 * kRate) > play_end) break;
      Event e;
      e.start = at;
      e.end = at + c.x.size();
      e.clip = &c;
      evs.push_back(e);
      at += static_cast<size_t>((4.6 + static_cast<double>((k * 3) % 10) / 10.0) * kRate);
      ++k;
    }
  }
  // --speaker 1: the clips are played by the speakers.  Loopback: the clip at the level the echo has relative to the loopback; microphone: the same, 80 ms
  // later, high-passed and soft-clipped (the vendor path is nonlinear), at `snr_db` relative to the echo like an owner clip.
  std::vector<DumpRec> modrecs;
  if (s.speaker_clips && snr_db && !evs.empty()) {
    modrecs = recs;
    double t0 = 0, ref_ms = 0;
    size_t ref_n = 0;
    for (const auto& r : recs) {
      if (!r.ref && t0 == 0) t0 = r.ts - 512.0 / kRate;
      if (r.ref)
        for (float v : r.x)
          if (static_cast<double>(v) * v > 1e-5) {
            ref_ms += static_cast<double>(v) * v;
            ++ref_n;
          }
    }
    ref_ms = ref_n ? ref_ms / static_cast<double>(ref_n) : 1e-6;
    const double echo_gain = std::sqrt(echo_ms / std::max(ref_ms, 1e-9));
    // the recording's own echo delay (envelope lag over its loudest 6 s), so the played clip reaches the microphone on the same path as the media does
    double path_delay_s = 0.08;
    {
      std::vector<float> mflat;
      double mend = 0;
      size_t k = 0;
      for (const auto& r : recs) {
        if (r.ref) continue;
        if (k >= first + 100 && mflat.size() < static_cast<size_t>(6 * kRate)) {
          mflat.insert(mflat.end(), r.x.begin(), r.x.end());
          mend = r.ts;
        }
        ++k;
      }
      ears::LoopbackRing ring(static_cast<double>(frame_ms.size()) * 512.0 / kRate + 5.0);
      for (const auto& r : recs)
        if (r.ref) ring.push(r.x.data(), r.x.size(), r.ts);
      std::vector<float> rf;
      const double dur = static_cast<double>(mflat.size()) / kRate;
      if (!mflat.empty() && ring.copy(mend - dur - ears::kVetoLeadS, static_cast<size_t>((ears::kVetoLeadS + dur + ears::kVetoTailS) * kRate), rf)) {
        const auto sc = ears::envelope_correlation(mflat.data(), mflat.size(), rf.data(), rf.size(), static_cast<size_t>(ears::kVetoLeadS * kRate));
        if (sc.corr > 0.3 && sc.lag_ms > 0) path_delay_s = sc.lag_ms / 1000.0;
        std::printf("  (speaker clips: echo path delay %.0f ms, envelope correlation of the media itself %.2f)\n", sc.lag_ms, sc.corr);
      }
    }
    std::vector<std::pair<float, double>> ev_gain;  // per event: clip peak, microphone gain
    for (const auto& e : evs) {
      const float peak = *std::max_element(e.clip->x.begin(), e.clip->x.end());
      ev_gain.push_back({peak, std::sqrt(echo_ms) * db_gain(*snr_db) / std::max(rms_active(e.clip->x, 0.1f * peak), 1e-6)});
    }
    for (auto& r : modrecs) {
      const size_t n = r.x.size();
      for (size_t j = 0; j < n; ++j) {
        const double t = r.ts - static_cast<double>(n - 1 - j) / kRate;
        for (size_t ei = 0; ei < evs.size(); ++ei) {
          const auto& e = evs[ei];
          const double T = t0 + static_cast<double>(e.start) / kRate;
          if (t < T - 0.2 || t > T + static_cast<double>(e.clip->x.size()) / kRate + 0.2) continue;
          const float peak = ev_gain[ei].first;
          const double g_mic = ev_gain[ei].second;
          const auto at = [&](double tt) { return static_cast<long>(std::lround((tt - T) * kRate)); };
          const auto cl = [&](long i) { return i >= 0 && i < static_cast<long>(e.clip->x.size()) ? static_cast<double>(e.clip->x[static_cast<size_t>(i)]) : 0.0; };
          if (r.ref) {
            r.x[j] += static_cast<float>(g_mic / echo_gain * cl(at(t)));
          } else {
            const long i = at(t - path_delay_s);
            const double hp = cl(i) - 0.9 * cl(i - 1);
            const double A = std::max(1e-4, g_mic * peak);
            r.x[j] += static_cast<float>(A * std::tanh(1.5 * g_mic * hp / A) / 1.5);
          }
        }
      }
    }
  }
  const std::vector<DumpRec>& use = modrecs.empty() ? recs : modrecs;
  auto front = make_front(front_name);
  std::vector<float> x;
  x.reserve(frame_ms.size() * 512);
  std::vector<float> mic(512), outf(512);
  size_t pos = 0;
  std::vector<double> frame_ts;
  for (const auto& r : use) {
    if (r.ref) {
      front->push_reference(r.x.data(), r.x.size(), r.ts);
      continue;
    }
    frame_ts.push_back(r.ts);
    std::copy(r.x.begin(), r.x.end(), mic.begin());
    for (const auto& e : evs) {
      if (s.speaker_clips) break;
      if (pos + 512 <= e.start || pos >= e.end) continue;
      const float peak = *std::max_element(e.clip->x.begin(), e.clip->x.end());
      const double rms = rms_active(e.clip->x, 0.1f * peak);
      const float g = abs_peak_db ? static_cast<float>(db_gain(*abs_peak_db) / std::max(peak, 1e-4f))
                                  : static_cast<float>(std::sqrt(echo_ms) * db_gain(*snr_db) / std::max(rms, 1e-6));
      for (size_t i = 0; i < 512; ++i)
        if (pos + i >= e.start && pos + i < e.end) mic[i] += g * e.clip->x[pos + i - e.start];
    }
    if (s.in_gain_db != 0) {
      const auto ig = static_cast<float>(db_gain(s.in_gain_db));
      for (float& v : mic) v *= ig;
    }
    const auto c0 = Clock::now();
    front->process(mic.data(), r.ts, outf.data());
    res.front_cpu_s += std::chrono::duration<double>(Clock::now() - c0).count();
    if (pos >= play_start + 3 * 16000 && pos < play_end)  // skip the first 3 s: the canceller is still converging
    {
      double bi = 0, bo = 0;
      for (size_t i = 0; i < 512; ++i) {
        bi += static_cast<double>(mic[i]) * mic[i];
        bo += static_cast<double>(outf[i]) * outf[i];
      }
      res.e_in += bi;
      res.e_out += bo;
      if (bi > 5e-4) res.blk_erle.push_back(10.0 * std::log10(bi / std::max(bo, 1e-12)));  // loud blocks only (mic above about -60 dBFS RMS)
    }
    x.insert(x.end(), outf.begin(), outf.end());
    pos += 512;
  }
  res.audio_s = static_cast<double>(x.size()) / kRate;
  if (!save_wav.empty()) audio::write_wav16(save_wav, x, 16000);
  auto heard = run_stream(s, x, nullptr, nullptr);
  if (s.veto) {  // the product's veto point A: every wake the chain made, judged on its microphone span and the loopback of the same time
    ears::LoopbackRing ring(res.audio_s + 5.0);
    for (const auto& r : use)
      if (r.ref) ring.push(r.x.data(), r.x.size(), r.ts);
    for (auto& h : heard) {
      if (!h.kmatched || h.end_sample < 512 || h.end_sample / 512 > frame_ts.size()) continue;
      const size_t n = std::min(h.end_sample, static_cast<size_t>(h.dur_ms * 16.0));
      const double end_ts = frame_ts[h.end_sample / 512 - 1], dur = static_cast<double>(n) / kRate;
      std::vector<float> ref;
      if (!ring.copy(end_ts - dur - ears::kVetoLeadS, static_cast<size_t>((ears::kVetoLeadS + dur + ears::kVetoTailS) * kRate), ref)) continue;
      ears::VetoQuery q;
      q.mic = x.data() + (h.end_sample - n);
      q.nm = n;
      q.ref = ref.data();
      q.nr = ref.size();
      q.wake_point = true;
      q.mic_text = h.text;
      ears::VetoHooks hooks;
      hooks.transcribe = [&](const float* p, size_t m) {
        std::vector<float> seg(p, p + m);
        float pk = 1e-6f;
        for (float v : seg) pk = std::max(pk, std::fabs(v));
        for (float& v : seg) v *= 0.3f / pk;
        ++s.decodes;
        return s.stt->transcribe(seg.data(), seg.size());
      };
      hooks.is_wake = [&](const std::string& t) { return s.matcher.match(t, dur).matched; };
      const auto vr = ears::speaker_veto(s.vcfg, q, hooks);
      if (!vr.checked) continue;
      ++s.veto_checked;
      h.vcorr = vr.corr;
      if (vr.veto) {
        h.vetoed = true;
        h.kmatched = false;
        ++s.veto_vetoed;
      }
    }
  }
  std::vector<bool> used(heard.size(), false);
  const size_t pre = static_cast<size_t>(0.4 * kRate), post = static_cast<size_t>(1.2 * kRate);
  for (const auto& h : heard)
    if (h.kmatched) res.wake_spans.push_back({h.end_sample - std::min(h.end_sample, static_cast<size_t>(h.dur_ms * 16.0)), h.end_sample});
  for (auto& e : evs) {
    if (exclude)
      for (const auto& [a, b] : *exclude)
        if (a < e.end + pre + post && b + pre > e.start) e.excluded = true;
    if (e.excluded) continue;
    for (size_t i = 0; i < heard.size(); ++i) {
      const Heard& h = heard[i];
      const size_t hs = h.end_sample - std::min(h.end_sample, static_cast<size_t>(h.dur_ms * 16.0));
      if (h.end_sample + pre < e.start || hs > e.end + post) continue;
      used[i] = true;
      if (h.vetoed) e.vetoed = true;
      if (h.vcorr >= 0) s.corr_owner.push_back(h.vcorr);
      e.why += std::format(" <{:.0f}ms {}{} kws={} \"{}\">", h.dur_ms, h.matched ? "T" : "", h.kmatched ? "K" : "-", h.ktag, h.text.substr(0, 50));
      if (h.kmatched && !e.hit) {
        e.hit = true;
        e.latency_s = (static_cast<double>(h.end_sample) - static_cast<double>(e.end)) / kRate;
        e.heard_cmd = h.command;
      }
    }
    if (e.hit && e.clip->has_command) {
      const auto want = split(norm_text(e.clip->command), ' ');
      const auto got = split(norm_text(e.heard_cmd), ' ');
      e.cmd_exact = want == got;
      e.cmd_wer = static_cast<double>(edit_distance_words(want, got)) / static_cast<double>(std::max<size_t>(1, want.size()));
      e.cmd_wer = std::min(1.0, e.cmd_wer);
    }
  }
  for (size_t i = 0; i < heard.size(); ++i) {
    if (!used[i] && heard[i].vcorr >= 0) s.corr_alone.push_back(heard[i].vcorr);
    if (heard[i].kmatched && !used[i]) {
      ++res.false_wakes;
      res.false_texts.push_back(heard[i].text.substr(0, 60));
    }
  }
  res.events = std::move(evs);
  return res;
}

audio::LiftConfig g_lift;  // --lift-engage / --lift-floor / --lift-max

struct Cond {
  std::string name;
  double level_db;
  std::optional<double> snr;
};
// Slow automatic gain: lifts a quiet stream so its recent loudest level sits near target_db, never above max_gain_db, never lowering it.
struct AgcFront final : Front {
  AgcFront(double target_db, double max_gain_db, double floor_db = -70.5, double engage_db = 0.0)
      : target_(db_gain(target_db)), max_gain_(db_gain(max_gain_db)), floor_(db_gain(floor_db)), engage_(db_gain(engage_db)) {}
  void push_reference(const float*, size_t, double) override {}
  void process(const float* mic, double, float* out) override {
    float pk = 0;
    for (size_t i = 0; i < 512; ++i) pk = std::max(pk, std::fabs(mic[i]));
    env_ = pk > env_ ? 0.5 * env_ + 0.5 * pk : env_ * 0.9995;  // fast attack, ~1 s decay
    const double want = env_ > floor_ && env_ < engage_ ? std::clamp(target_ / env_, 1.0, max_gain_) : 1.0;  // under the floor: noise, left alone; above engage: loud enough
    gain_ += (want < gain_ ? 0.3 : 0.003) * (want - gain_);
    for (size_t i = 0; i < 512; ++i) out[i] = static_cast<float>(std::clamp(static_cast<double>(mic[i]) * gain_, -1.0, 1.0));
  }
  double target_, max_gain_, floor_, engage_, env_ = 0, gain_ = 1;
};

struct LiftFront final : Front {  // the product's QuietLift ([audio] mic_lift)
  void push_reference(const float*, size_t, double) override {}
  void process(const float* mic, double, float* out) override {
    std::copy(mic, mic + 512, out);
    lift_.process(out, 512);
  }
  audio::QuietLift lift_{g_lift};
};

struct DspFront final : Front {  // the product's dsp_aec front end, fed the recorded microphone and reference
  DspFront(int aes, bool lift) : use_lift_(lift) {
    std::string err;
    auto b = ears::make_voice_capture_backend(aes, err);
    if (!b) {
      std::fprintf(stderr, "Voice Capture DSP unavailable: %s\n", err.c_str());
      std::exit(2);
    }
    dsp_ = std::make_unique<ears::DspAec>(std::move(b));
  }
  void push_reference(const float* x, size_t n, double end_ts) override { dsp_->push_reference(x, n, end_ts); }
  void process(const float* mic, double ts, float* out) override {
    std::copy(mic, mic + 512, out);
    dsp_->process(out, 512, ts);
    if (use_lift_) lift_.process(out, 512);
  }
  std::unique_ptr<ears::DspAec> dsp_;
  audio::QuietLift lift_{g_lift};
  bool use_lift_;
};

struct AecFront final : Front {  // the product's NLMS EchoCanceller on every frame (what capture_mode raw_aec runs)
  void push_reference(const float* x, size_t n, double end_ts) override { aec_.push_reference(x, n, end_ts); }
  void process(const float* mic, double ts, float* out) override {
    aec_.process(mic, ts, o_);
    std::copy(o_.residual, o_.residual + 512, out);
  }
  ears::EchoCanceller aec_;
  ears::EchoCanceller::Out o_;
};

std::unique_ptr<Front> make_front(const std::string& name) {
  if (name == "aec") return std::make_unique<AecFront>();
  if (name == "max") return std::make_unique<PassFront>();
  if (name.rfind("dsp", 0) == 0) {
    const bool lift = name.find("+lift") != std::string::npos;
    return std::make_unique<DspFront>(name.size() > 3 && std::isdigit(static_cast<unsigned char>(name[3])) ? name[3] - '0' : 0, lift);
  }
  if (name == "agc") return std::make_unique<AgcFront>(-12.0, 30.0);
  if (name == "lift") return std::make_unique<LiftFront>();
  if (name == "none") return std::make_unique<PassFront>();
  if (name.rfind("hp", 0) == 0 || name.rfind("pre", 0) == 0) {
    double hp = 0, pre = 0;
    for (const auto& part : split(name, '+')) {
      if (part.rfind("hp", 0) == 0) hp = std::stod(part.substr(2));
      if (part.rfind("pre", 0) == 0) pre = std::stod(part.substr(3)) / 100.0;
    }
    return std::make_unique<FilterFront>(hp, pre);
  }
  std::fprintf(stderr, "unknown front %s\n", name.c_str());
  std::exit(2);
}
}  // namespace

int main(int argc, char** argv) {
  fs::path wavs;
  std::string idle = "new", shortl = "default", set = "both", dump;
  bool condition = true, anywhere = true;
  int threads = 4, limit = 0;
  double room_s = 0;
  bool do_probe = false, use_kws = true, lone = false;
  std::string kws_model, kws_mode = "corroborated", stream_dir;
  double kws_thr = -1, kws_bare_thr = -1, kws_bare_boost = -1, stream_min = 0, noise_min = 0;
  std::vector<std::string> refs;
  std::vector<double> snrs = {6, 0, -6, -12, -18};
  std::string front_names = "none";
  std::vector<std::string> quiet_levels;
  double room_db = -68, quiet_sec = 120;
  fs::path owner_dir, save_dir;
  bool verbose = false, crop_cmd = false, quiet_clips = true;
  double chunk_s = 0, carry_ms = 1000, in_gain_db = 0, clip_floor = 1e9;
  std::string cfg_over;
  bool standalone = false, no_media = false, second_look_opt = true, veto_opt = false, speaker_opt = false;
  ears::SpeakerVetoConfig vcfg_opt;  // the product defaults
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    auto next = [&]() -> std::string { return i + 1 < argc ? argv[++i] : std::string(); };
    if (a == "--wavs") wavs = next();
    else if (a == "--idle") idle = next();
    else if (a == "--condition") condition = next() != "0";
    else if (a == "--short") shortl = next();
    else if (a == "--anywhere") anywhere = next() != "0";
    else if (a == "--set") set = next();
    else if (a == "--dump") dump = next();
    else if (a == "--room") room_s = std::stod(next());
    else if (a == "--threads") threads = std::stoi(next());
    else if (a == "--probe") do_probe = true;
    else if (a == "--limit") limit = std::stoi(next());
    else if (a == "--kws") use_kws = next() != "0";
    else if (a == "--kws-model") kws_model = next();
    else if (a == "--kws-mode") kws_mode = next();
    else if (a == "--kws-thr") kws_thr = std::stod(next());
    else if (a == "--kws-bare-thr") kws_bare_thr = std::stod(next());
    else if (a == "--kws-bare-boost") kws_bare_boost = std::stod(next());
    else if (a == "--lone") lone = true;
    else if (a == "--cfg") cfg_over = next();  // wake.key=number,... : config overrides for the segmenter / spotter policy (the product's config keys)
    else if (a == "--second-look") second_look_opt = next() != "0";
    else if (a == "--veto") veto_opt = next() != "0";
    else if (a == "--speaker") speaker_opt = next() != "0";
    else if (a == "--veto-corr") vcfg_opt.corr = std::stod(next());
    else if (a == "--veto-text") vcfg_opt.text = std::stod(next());
    else if (a == "--veto-assist") vcfg_opt.assist = std::stod(next());
    else if (a == "--no-media") no_media = true;  // skip the media recordings (quiet-room cases only)
    else if (a == "--standalone") standalone = next() != "0";
    else if (a == "--lift-engage") g_lift.engage_db = std::stod(next());
    else if (a == "--lift-floor") g_lift.floor_db = std::stod(next());
    else if (a == "--lift-max") g_lift.max_gain_db = std::stod(next());
    else if (a == "--clip-floor") clip_floor = std::stod(next());
    else if (a == "--ref") refs = split(next(), ',');
    else if (a == "--owner") owner_dir = next();
    else if (a == "--snr") {
      snrs.clear();
      for (const auto& v : split(next(), ',')) snrs.push_back(std::stod(v));
    } else if (a == "--front") front_names = next();
    else if (a == "--chunk") chunk_s = std::stod(next());
    else if (a == "--carry") carry_ms = std::stod(next());
    else if (a == "--crop") crop_cmd = next() != "0";
    else if (a == "--gain-db") in_gain_db = std::stod(next());
    else if (a == "--quiet-clips") quiet_clips = next() != "0";
    else if (a == "--save") save_dir = next();
    else if (a == "--verbose") verbose = true;
    else if (a == "--quiet") quiet_levels = split(next(), ',');
    else if (a == "--room-db") room_db = std::stod(next());
    else if (a == "--quiet-sec") quiet_sec = std::stod(next());
    else if (a == "--stream") {
      stream_dir = next();
      stream_min = std::stod(next());
    } else if (a == "--noise") noise_min = std::stod(next());
  }
  if (wavs.empty() && !refs.empty()) wavs = ".";
  if (wavs.empty()) {
    std::fprintf(stderr, "usage: max_wake_bench --wavs DIR [--idle old|new] [--condition 0|1] [--short default|none|a,b] [--set pos|neg|both] [--dump FILE] [--room S]\n");
    return 2;
  }
  const fs::path models = audio::default_models_dir(widen(MAX_MODELS_DIR));
  audio::SileroVad vad(audio::find_silero_model(models));
  audio::MoonshineTranscriber stt(models, "base", threads);
  {
    std::vector<float> warm(16000, 0.0f);
    stt.transcribe(warm.data(), warm.size());
  }
  Setup s;
  s.vad = &vad;
  s.stt = &stt;
  s.cfg = nlohmann::json::object();
  s.cfg["wake"] = nlohmann::json::object();
  for (const auto& kv : split(cfg_over, ',')) {
    const auto eq = kv.find('=');
    if (eq == std::string::npos) continue;
    std::string k = kv.substr(0, eq);
    if (k.rfind("wake.", 0) == 0) k = k.substr(5);
    const std::string v = kv.substr(eq + 1);
    if (v == "true" || v == "false") s.cfg["wake"][k] = v == "true";
    else s.cfg["wake"][k] = std::stod(v);
  }
  s.standalone = standalone;
  s.second_look = second_look_opt;
  s.idle_old = idle == "old";
  s.matcher.name_anywhere = anywhere;
  s.condition = condition;
  s.clip = audio::ClipConfig();
  s.clip.boost_quiet_long = quiet_clips;
  if (clip_floor < 1e8) s.clip.floor_db = clip_floor;
  s.chunk_s = chunk_s;
  s.carry_ms = carry_ms;
  s.crop_cmd = crop_cmd;
  s.in_gain_db = in_gain_db;
  s.veto = veto_opt;
  s.speaker_clips = speaker_opt;
  s.vcfg = vcfg_opt;
  std::unique_ptr<audio::KeywordSpotter> kws;
  const double ws_before_kws = working_set_mb();
  if (use_kws) {
    nlohmann::json kc = nlohmann::json::object();
    kc["wake"] = nlohmann::json::object();
    kc["wake"] = s.cfg["wake"];
    kc["wake"]["kws_mode"] = kws_mode;
    if (kws_thr > 0) kc["wake"]["kws_threshold"] = kws_thr;
    if (kws_bare_thr > 0) kc["wake"]["kws_bare_threshold"] = kws_bare_thr;
    if (kws_bare_boost >= 0) kc["wake"]["kws_bare_boost"] = kws_bare_boost;
    const auto dir = audio::find_kws_dir(models, kws_model);
    if (dir) {
      kws = std::make_unique<audio::KeywordSpotter>(*dir, audio::KwsConfig::from_config(kc));
      s.kws = kws.get();
      s.kpol = wake::KwsPolicy::from_config(kc);
      std::printf("working set: %.0f MB before the spotter, %.0f MB after (+%.0f MB)\n", ws_before_kws, working_set_mb(), working_set_mb() - ws_before_kws);
      std::printf("keyword spotter: %s mode=%s\n", narrow(dir->filename().wstring()).c_str(), kws_mode.c_str());
    } else {
      std::printf("keyword spotter model not found: transcript only\n");
    }
  }
  if (shortl == "none") s.matcher.short_aliases.clear();
  else if (shortl != "default") s.matcher.short_aliases = split(shortl, ',');
  std::printf("idle=%s condition=%d name_anywhere=%d short=[", idle.c_str(), condition ? 1 : 0, anywhere ? 1 : 0);
  for (const auto& a : s.matcher.short_aliases) std::printf("%s ", a.c_str());
  std::printf("]\n");

  std::ofstream dumpf;
  if (!dump.empty()) dumpf.open(dump);

  auto run_set = [&](const std::string& which, const std::vector<Cond>& conds, const std::function<bool(const std::string&)>& keep_id = {}) {
    const fs::path dir = wavs / which;
    const auto phrases = read_phrases(fs::path(MAXCPP_SOURCE_DIR) / "tools" / "eval" / ("wake_" + which + ".tsv"));
    std::vector<fs::path> files;
    for (const auto& e : fs::directory_iterator(dir))
      if (e.path().extension() == ".wav") files.push_back(e.path());
    std::sort(files.begin(), files.end());
    if (keep_id) {
      std::vector<fs::path> kept;
      for (const auto& f : files) {
        const std::string n = f.stem().string();
        if (keep_id(n.substr(0, n.find('_')))) kept.push_back(f);
      }
      files = kept;
    }
    if (limit > 0 && static_cast<int>(files.size()) > limit) files.resize(static_cast<size_t>(limit));
    std::map<std::string, std::map<std::string, std::array<int, 3>>> table;  // phrase -> cond -> transcript hits, transcript+kws hits, total
    std::map<std::string, std::array<int, 3>> by_cond;
    std::map<std::string, std::map<std::string, int>> missed;  // phrase -> transcript -> n (positives) / false wake texts (negatives)
    std::map<std::string, int> no_open;
    for (const auto& f : files) {
      const std::string name = f.stem().string();
      const std::string id = name.substr(0, name.find('_'));
      const std::string text = phrases.count(id) ? phrases.at(id) : id;
      const audio::WavData w = audio::read_wav(f);
      const std::vector<float> clean = w.sample_rate == 16000 ? w.mono : std::vector<float>();
      for (const auto& c : conds) {
        const auto x = make_input(clean, c.level_db, c.snr, static_cast<unsigned>(std::hash<std::string>{}(name + c.name)));
        size_t disc = 0, opened = 0;
        const auto heard = run_stream(s, x, &disc, &opened);
        bool hit = false, khit = false;
        std::string texts;
        for (const auto& h : heard) {
          hit = hit || h.matched;
          khit = khit || h.kmatched;
          texts += (texts.empty() ? "" : " / ") + h.text;
        }
        auto& cell = table[text][c.name];
        cell[0] += hit ? 1 : 0;
        cell[1] += khit ? 1 : 0;
        cell[2] += 1;
        auto& bc = by_cond[c.name];
        bc[0] += hit ? 1 : 0;
        bc[1] += khit ? 1 : 0;
        bc[2] += 1;
        if (which == "pos" && !khit) {
          const std::string key = heard.empty() ? (disc ? "<discarded: too little speech>" : "<VAD never opened>") : texts;
          ++missed[text][key];
        }
        if (which == "neg" && khit) ++missed[text][texts + (s.kws ? " {kws " + heard.front().ktag + "}" : std::string())];
        if (dumpf) {
          std::string via;
          for (const auto& h : heard) via += (h.kmatched ? h.via : std::string()) + (h.remainder ? "+rem" : "") + "[" + h.ktag + "]";
          dumpf << which << '\t' << name << '\t' << c.name << '\t' << (hit ? 1 : 0) << '\t' << (khit ? 1 : 0) << '\t' << (heard.empty() ? std::string("<none>") : texts) << '\t' << via << '\t' << opened << '\t' << disc << '\n';
        }
      }
    }
    std::printf("\n== %s set: %s per condition (%zu clips x %zu conditions)\n", which.c_str(), which == "pos" ? "wake hits" : "FALSE WAKES", files.size(), conds.size());
    std::printf("%-28s", "phrase");
    for (const auto& c : conds) std::printf(" %11s", c.name.c_str());
    std::printf("\n");
    if (which == "pos") {
      for (const auto& [phrase, row] : table) {
        std::printf("%-28s", phrase.c_str());
        for (const auto& c : conds) std::printf(" %3d|%3d/%-3d", row.at(c.name)[0], row.at(c.name)[1], row.at(c.name)[2]);
        std::printf("\n");
      }
    }
    std::printf("%-28s", "TOTAL");
    int th = 0, tk = 0, tt = 0;
    for (const auto& c : conds) {
      std::printf(" %3d|%3d/%-3d", by_cond[c.name][0], by_cond[c.name][1], by_cond[c.name][2]);
      th += by_cond[c.name][0];
      tk += by_cond[c.name][1];
      tt += by_cond[c.name][2];
    }
    std::printf("   = transcript %d/%d (%.1f%%) | transcript+kws %d/%d (%.1f%%)\n", th, tt, 100.0 * th / std::max(1, tt), tk, tt, 100.0 * tk / std::max(1, tt));
    if (s.kws) {
      std::printf("kws hits seen:");
      for (const auto& [k, n] : s.kws_hits) std::printf(" %s=%d", k.c_str(), n);
      std::printf("; hits that did not wake:");
      for (const auto& [k, n] : s.kws_reject) std::printf(" [%s]=%d", k.c_str(), n);
      std::printf("\n");
      s.kws_hits.clear();
      s.kws_reject.clear();
    }
    th = tk;
    if (which == "neg" && th > 0) {
      std::printf("false wakes by phrase:\n");
      for (const auto& [phrase, m] : missed) {
        int n = 0;
        for (const auto& [t, c] : m) n += c;
        std::printf("  %-40s %d  heard: ", phrase.c_str(), n);
        for (const auto& [t, c] : m) std::printf("[%s]x%d ", t.c_str(), c);
        std::printf("\n");
      }
    }
    if (which == "pos") {
      std::map<std::string, int> all;
      for (const auto& [phrase, m] : missed)
        for (const auto& [t, c] : m) all[t] += c;
      std::vector<std::pair<int, std::string>> v;
      for (const auto& [t, c] : all) v.push_back({c, t});
      std::sort(v.rbegin(), v.rend());
      std::printf("what the misses came out as:\n");
      for (size_t i = 0; i < v.size() && i < 40; ++i) std::printf("  %4d  %s\n", v[i].first, v[i].second.c_str());
    }
  };


  if (!refs.empty()) {
    std::vector<OwnerClip> owners;
    {
      std::map<std::string, std::pair<std::string, std::string>> tsv;  // id -> text, command
      std::ifstream in(fs::path(MAXCPP_SOURCE_DIR) / "tools" / "eval" / "echo_owner.tsv");
      for (std::string line; std::getline(in, line);) {
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
        const auto p = line.find('\t');
        if (p == std::string::npos) continue;
        const auto q = line.find('\t', p + 1);
        tsv[line.substr(0, p)] = {line.substr(p + 1, q == std::string::npos ? std::string::npos : q - p - 1), q == std::string::npos ? std::string() : line.substr(q + 1)};
      }
      std::vector<fs::path> files;
      for (const auto& e : fs::directory_iterator(owner_dir))
        if (e.path().extension() == ".wav") files.push_back(e.path());
      std::sort(files.begin(), files.end());
      for (const auto& f : files) {
        OwnerClip c;
        c.name = f.stem().string();
        c.id = c.name.substr(0, c.name.find('_'));
        const auto w = audio::read_wav(f);
        c.x = w.mono;
        if (tsv.count(c.id)) {
          c.command = tsv[c.id].second;
          c.has_command = !c.command.empty();
        }
        owners.push_back(std::move(c));
      }
      // an order that mixes the phrases: clips of one phrase are not neighbours
      std::stable_sort(owners.begin(), owners.end(), [](const OwnerClip& a, const OwnerClip& b) {
        const auto ka = a.name.substr(a.name.find('_')), kb = b.name.substr(b.name.find('_'));
        return ka != kb ? ka < kb : a.id < b.id;
      });
    }
    std::vector<std::pair<std::string, std::vector<DumpRec>>> recordings;
    for (const auto& p : refs) {
      auto r = read_dump(p);
      if (r.empty()) {
        std::fprintf(stderr, "cannot read %s\n", p.c_str());
        return 1;
      }
      recordings.push_back({fs::path(p).stem().string(), std::move(r)});
    }
    std::printf("echo bench: %zu recordings, %zu owner clips, snr list [", recordings.size(), owners.size());
    for (double d : snrs) std::printf("%g ", d);
    std::printf("]\n");
    for (const auto& fname : split(front_names, ',')) {
      struct Cell {
        int events = 0, hits = 0, cmd_events = 0, cmd_hits = 0, cmd_exact = 0;
        double wer_sum = 0;
        std::vector<double> lat;
      };
      std::map<std::string, Cell> by_level_snr;  // "level|snr"
      std::map<double, Cell> by_snr;
      size_t alone_wakes = 0;
      double alone_s = 0, front_cpu = 0, audio_total = 0;
      std::vector<std::string> alone_texts, erle_lines;
      struct QCell {
        int events = 0, hits = 0;
        size_t false_wakes = 0;
      };
      std::vector<std::pair<std::string, QCell>> quiet_cells;
      const double cpu0 = cpu_seconds();
      const auto wall0 = Clock::now();
      for (size_t ri = 0; ri < (no_media ? 0 : recordings.size()); ++ri) {
        const auto& [rname, recs] = recordings[ri];
        const bool music_only = rname.find("music") != std::string::npos;
        std::vector<std::pair<size_t, size_t>> alone_spans;
        {
          auto r = run_ref_case(s, fname, recs, owners, std::nullopt, 0, {});
          alone_spans = r.wake_spans;
          alone_wakes += r.false_wakes;
          alone_s += r.audio_s;
          front_cpu += r.front_cpu_s;
          audio_total += r.audio_s;
          for (const auto& t : r.false_texts) alone_texts.push_back(rname + ": " + t);
          std::sort(r.blk_erle.begin(), r.blk_erle.end());
          erle_lines.push_back(std::format("{} {:+.1f} dB (median loud block {:+.1f} dB over {})", rname, 10.0 * std::log10(std::max(r.e_in, 1e-12) / std::max(r.e_out, 1e-12)),
                                           r.blk_erle.empty() ? 0.0 : r.blk_erle[r.blk_erle.size() / 2], r.blk_erle.size()));
        }
        if (music_only) continue;
        for (size_t si = 0; si < snrs.size(); ++si) {
          fs::path save;
          if (!save_dir.empty()) {
            fs::create_directories(save_dir);
            save = save_dir / (fname + "_" + rname + "_snr" + std::to_string(static_cast<int>(snrs[si])) + ".wav");
          }
          auto r = run_ref_case(s, fname, recs, owners, snrs[si], static_cast<int>(ri * 11 + si), save, &alone_spans);
          front_cpu += r.front_cpu_s;
          audio_total += r.audio_s;
          for (const auto& e : r.events) {
            if (e.excluded) continue;
            for (Cell* c : {&by_level_snr[rname + "|" + std::to_string(static_cast<int>(snrs[si]))], &by_snr[snrs[si]]}) {
              ++c->events;
              c->hits += e.hit ? 1 : 0;
              if (e.hit) c->lat.push_back(std::max(0.0, e.latency_s));
              if (e.clip->has_command) {
                ++c->cmd_events;
                c->cmd_hits += e.hit ? 1 : 0;
                c->cmd_exact += e.cmd_exact ? 1 : 0;
                c->wer_sum += e.hit ? e.cmd_wer : 1.0;
              }
            }
            if (verbose) std::printf("  [%s snr %+g] %-26s hit=%d cmd=[%s] want=[%s]%s\n", rname.c_str(), snrs[si], e.clip->name.c_str(), e.hit ? 1 : 0, e.heard_cmd.substr(0, 60).c_str(), e.clip->command.c_str(), e.why.c_str());
          }
          if (r.false_wakes) std::printf("  note: %zu wake(s) outside the owner's utterances in %s at snr %+g\n", r.false_wakes, rname.c_str(), snrs[si]);
        }
      }
      if (!quiet_levels.empty() && !owners.empty()) {
        s.quiet_case = true;
        std::mt19937 rng(4242);
        const size_t nfr = static_cast<size_t>(quiet_sec * kRate) / 512;
        std::vector<float> room = pink(nfr * 512, rng);
        const double rg = db_gain(room_db) / std::max(rms_all(room), 1e-9);
        std::vector<DumpRec> quiet;
        for (size_t k = 0; k < nfr; ++k) {
          DumpRec r{false, 5000.0 + static_cast<double>((k + 1) * 512) / kRate, std::vector<float>(512)};
          for (size_t i = 0; i < 512; ++i) r.x[i] = static_cast<float>(room[k * 512 + i] * rg);
          quiet.push_back(std::move(r));
        }
        auto ra = run_ref_case(s, fname, quiet, owners, std::nullopt, 0, {});
        quiet_cells.push_back({"room alone", QCell{0, 0, ra.false_wakes}});
        for (const auto& lv : quiet_levels) {
          auto r = run_ref_case(s, fname, quiet, owners, 0.0, 3, {}, nullptr, std::stod(lv));
          QCell c;
          for (const auto& e : r.events) {
            ++c.events;
            c.hits += e.hit ? 1 : 0;
          }
          c.false_wakes = r.false_wakes;
          quiet_cells.push_back({"peak " + lv + " dBFS", c});
        }
        s.quiet_case = false;
      }
      const double cpu = cpu_seconds() - cpu0;
      const double wall = std::chrono::duration<double>(Clock::now() - wall0).count();
      std::printf("\n== front=%s ==\n", fname.c_str());
      std::printf("%8s | %-14s | %-26s | %s\n", "SNR dB", "wake hits", "command exact / WER", "per media level hits (full m10 m20)");
      for (double snr : snrs) {
        const Cell& c = by_snr[snr];
        std::printf("%+8g | %3d/%-3d %5.1f%% | %3d/%-3d %5.1f%%  WER %5.1f%% | ", snr, c.hits, c.events, 100.0 * c.hits / std::max(1, c.events), c.cmd_exact, c.cmd_events,
                    100.0 * c.cmd_exact / std::max(1, c.cmd_events), 100.0 * c.wer_sum / std::max(1, c.cmd_events));
        {
          std::vector<double> l = c.lat;
          std::sort(l.begin(), l.end());
          std::printf(" delay med %4.1fs p90 %4.1fs |", l.empty() ? 0.0 : l[l.size() / 2], l.empty() ? 0.0 : l[static_cast<size_t>(0.9 * static_cast<double>(l.size() - 1))]);
        }
        for (const char* lv : {"rec_full", "rec_m10", "rec_m20"}) {
          const Cell& l = by_level_snr[std::string(lv) + "|" + std::to_string(static_cast<int>(snr))];
          std::printf(" %2d/%-2d", l.hits, l.events);
        }
        std::printf("\n");
      }
      for (const auto& l : erle_lines) std::printf("echo reduction (media alone, after 3 s): %s\n", l.c_str());
      for (const auto& [n, c] : quiet_cells)
        std::printf("quiet room %-18s hits %3d/%-3d %5.1f%%  wakes outside owner utterances %zu\n", n.c_str(), c.hits, c.events, c.events ? 100.0 * c.hits / c.events : 0.0, c.false_wakes);
      std::printf("false wakes, media alone (%zu recordings, %.0f s): %zu\n", recordings.size(), alone_s, alone_wakes);
      for (const auto& t : alone_texts) std::printf("   false wake: %s\n", t.c_str());
      if (s.veto || s.speaker_clips) {
        auto pct = [](std::vector<double> v, double p) { std::sort(v.begin(), v.end()); return v.empty() ? -1.0 : v[static_cast<size_t>(p * static_cast<double>(v.size() - 1))]; };
        std::printf("speaker veto %s (corr %.2f, assist %.2f), clips played by the %s: wake candidates judged %zu, vetoed %zu\n", s.veto ? "ON" : "off", s.vcfg.corr, s.vcfg.assist,
                    s.speaker_clips ? "SPEAKERS" : "owner", s.veto_checked, s.veto_vetoed);
        std::printf("  envelope correlation of candidates on utterances: n=%zu min %.2f p25 %.2f median %.2f p75 %.2f max %.2f; on the media alone: n=%zu max %.2f\n", s.corr_owner.size(),
                    pct(s.corr_owner, 0), pct(s.corr_owner, 0.25), pct(s.corr_owner, 0.5), pct(s.corr_owner, 0.75), pct(s.corr_owner, 1), s.corr_alone.size(), pct(s.corr_alone, 1));
      }
      std::printf("CPU: front end %.1f s over %.0f s of audio = %.2f%% of one core; whole bench %.1f s CPU, %.1f s wall\n", front_cpu, audio_total, 100.0 * front_cpu / std::max(1.0, audio_total), cpu, wall);
    }
    return 0;
  }

  if (do_probe) {
    for (const auto& e : fs::directory_iterator(wavs / "pos")) {
      const std::string name = e.path().stem().string();
      if (name.rfind("w01_", 0) != 0 && name.rfind("w04_", 0) != 0) continue;
      const audio::WavData w = audio::read_wav(e.path());
      for (const auto& c : std::vector<Cond>{{"m30", -30, std::nullopt}, {"pink5", 0, 5.0}})
        probe(s, name + " " + c.name, make_input(w.mono, c.level_db, c.snr, static_cast<unsigned>(std::hash<std::string>{}(name + c.name))));
    }
    return 0;
  }
  if (lone) {
    run_set("pos", {{"normal", 0, std::nullopt}, {"m12", -12, std::nullopt}, {"m24", -24, std::nullopt}, {"pink15", 0, 15.0}, {"m12_pink15", -12, 15.0}, {"m24_pink15", -24, 15.0}},
            [](const std::string& id) { return id == "w01" || id == "w02" || id == "w03"; });
    return 0;
  }
  if (stream_min > 0 || noise_min > 0) {
    std::mt19937 rng(777);
    std::vector<float> x;
    size_t sentences = 0;
    double speech_s = 0;
    if (stream_min > 0) {
      std::vector<fs::path> files;
      for (const auto& e : fs::directory_iterator(stream_dir))
        if (e.path().extension() == ".wav") files.push_back(e.path());
      std::sort(files.begin(), files.end());
      x.assign(static_cast<size_t>(2 * kRate), 0.0f);
      while (speech_s < stream_min * 60.0) {
        const auto w = audio::read_wav(files[rng() % files.size()]);
        float peak = 0;
        for (float v : w.mono) peak = std::max(peak, std::fabs(v));
        const double lvl = -12.0 - static_cast<double>(rng() % 13);  // -12 .. -24 dBFS peak
        const float g = static_cast<float>(db_gain(lvl) / std::max(peak, 1e-4f));
        for (float v : w.mono) x.push_back(v * g);
        speech_s += static_cast<double>(w.mono.size()) / kRate;
        x.resize(x.size() + static_cast<size_t>((0.4 + static_cast<double>(rng() % 3600) / 1000.0) * kRate), 0.0f);
        ++sentences;
      }
      std::normal_distribution<float> floor_noise(0.0f, 0.0004f);
      for (auto& v : x) v += floor_noise(rng);
    } else {
      // music-like: slow chord changes of harmonic tones with a tremolo, over pink noise at -35 dBFS
      const size_t total = static_cast<size_t>(noise_min * 60.0 * kRate);
      x = pink(total, rng);
      const double gp = db_gain(-35.0) / rms_all(x);
      const double chords[4][3] = {{220.0, 277.2, 329.6}, {196.0, 246.9, 293.7}, {174.6, 220.0, 261.6}, {196.0, 246.9, 392.0}};
      for (size_t i = 0; i < total; ++i) {
        const double t = static_cast<double>(i) / kRate;
        const auto& ch = chords[static_cast<size_t>(t / 2.0) % 4];
        double v = 0;
        for (double f : ch)
          for (int h = 1; h <= 4; ++h) v += std::sin(2 * 3.14159265358979 * f * h * t) / h;
        v *= 0.04 * (0.7 + 0.3 * std::sin(2 * 3.14159265358979 * 5.0 * t));
        x[i] = static_cast<float>(x[i] * gp + v);
      }
      speech_s = noise_min * 60.0;
    }
    const double c0 = cpu_seconds();
    size_t disc = 0, opened = 0;
    const auto heard = run_stream(s, x, &disc, &opened);
    size_t wakes = 0, kwakes = 0, kwhits = 0;
    for (const auto& h : heard) {
      wakes += h.matched ? 1 : 0;
      kwakes += h.kmatched ? 1 : 0;
      kwhits += h.ktag != "none" ? 1 : 0;
      if (h.kmatched) std::printf("  false wake: [%s] via %s kws=%s\n", h.text.c_str(), h.via.c_str(), h.ktag.c_str());
    }
    std::printf("%s: %.1f min of audio (%.1f min of speech, %zu sentences); utterances opened %zu, decodes %zu; false wakes: transcript %zu, transcript+kws %zu; kws hits %zu (%.2f per 10 min)\n",
                stream_min > 0 ? "continuous speech" : "music-like noise", static_cast<double>(x.size()) / kRate / 60.0, speech_s / 60.0, sentences, opened, s.decodes, wakes, kwakes, kwhits,
                static_cast<double>(kwakes) * 10.0 / (static_cast<double>(x.size()) / kRate / 60.0));
    std::printf("kws hits seen:");
    for (const auto& [k, n] : s.kws_hits) std::printf(" %s=%d", k.c_str(), n);
    std::printf("; did not wake:");
    for (const auto& [k, n] : s.kws_reject) std::printf(" [%s]=%d", k.c_str(), n);
    std::printf("\n");
    std::printf("working set at the end: %.0f MB\n", working_set_mb());
    std::printf("process CPU %.1f s for %.0f s of audio%s\n", cpu_seconds() - c0, static_cast<double>(x.size()) / kRate, kws ? std::format(" (kws worker {:.1f} s)", kws->worker_cpu_s()).c_str() : "");
    return 0;
  }
  if (room_s <= 0) {
    if (set == "pos" || set == "both")
      run_set("pos", {{"normal", 0, std::nullopt}, {"m12", -12, std::nullopt}, {"m24", -24, std::nullopt}, {"m30", -30, std::nullopt}, {"pink15", 0, 15.0}, {"pink5", 0, 5.0}});
    if (set == "neg" || set == "both") run_set("neg", {{"normal", 0, std::nullopt}, {"m24", -24, std::nullopt}, {"pink15", 0, 15.0}});
    return 0;
  }

  // Noisy room: pink noise at -45 dBFS, and every 1-8 s one random negative clip at a random level.
  std::vector<fs::path> neg;
  for (const auto& e : fs::directory_iterator(wavs / "neg"))
    if (e.path().extension() == ".wav") neg.push_back(e.path());
  std::sort(neg.begin(), neg.end());
  std::mt19937 rng(12345);
  const size_t total = static_cast<size_t>(room_s * kRate);
  std::vector<float> room = pink(total, rng);
  {
    const double g = db_gain(-45.0) / rms_all(room);
    for (auto& v : room) v *= static_cast<float>(g);
  }
  size_t at = static_cast<size_t>(2 * kRate), clips = 0;
  while (at < total) {
    const auto w = audio::read_wav(neg[rng() % neg.size()]);
    float peak = 0;
    for (float v : w.mono) peak = std::max(peak, std::fabs(v));
    const double lvl = -12.0 - static_cast<double>(rng() % 19);  // -12 .. -30 dBFS peak
    const float g = static_cast<float>(db_gain(lvl) / std::max(peak, 1e-4f));
    for (size_t i = 0; i < w.mono.size() && at + i < total; ++i) room[at + i] += w.mono[i] * g;
    at += w.mono.size() + static_cast<size_t>((1.0 + static_cast<double>(rng() % 7000) / 1000.0) * kRate);
    ++clips;
  }
  const double c0 = cpu_seconds();
  const auto t0 = Clock::now();
  size_t disc = 0, opened = 0;
  const auto heard = run_stream(s, room, &disc, &opened);
  const double wall = std::chrono::duration<double>(Clock::now() - t0).count();
  const double cpu = cpu_seconds() - c0;
  size_t wakes = 0;
  for (const auto& h : heard) wakes += h.kmatched ? 1 : 0;
  const double minutes = room_s / 60.0;
  std::printf("room: %.0f s of audio, %zu speech clips in it; utterances opened %zu, discarded %zu, decodes %zu (%.1f per minute), decoded audio %.1f s, false wakes %zu\n",
              room_s, clips, opened, disc, s.decodes, static_cast<double>(s.decodes) / minutes, s.decode_audio_s, wakes);
  std::printf("room: CPU %.1f s (wall %.1f s) -> %.2f CPU-s per audio minute = %.1f%% of one core when run live\n", cpu, wall, cpu / minutes, 100.0 * cpu / room_s);
  return 0;
}
