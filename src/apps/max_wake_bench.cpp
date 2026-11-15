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
// --room N: N seconds of a noisy room (pink noise plus random negative clips) in one stream: decodes, CPU seconds per audio minute.
#include <windows.h>
#include <psapi.h>

#include <algorithm>
#include <chrono>
#include <array>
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
#include "audio/segmenter.hpp"
#include "audio/stt.hpp"
#include "audio/vad.hpp"
#include "audio/wav.hpp"
#include "core/util.hpp"
#include "wake/kws.hpp"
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
  std::map<std::string, int> kws_hits;     // keyword -> hits that were seen at all
  std::map<std::string, int> kws_reject;   // why a hit did not wake
};

struct Heard {
  std::string text;
  bool matched = false;
  std::string via;
  bool remainder = false;
  double speech_ms = 0;
  bool kmatched = false;  // transcript or keyword spotter
  std::string ktag = "none";
};

// What Ears::wait_for_wake does with one stream: feed frames, take utterances, condition, transcribe, match.
std::vector<Heard> run_stream(Setup& s, const std::vector<float>& x, size_t* discards, size_t* opened) {
  audio::SegmenterConfig sc = audio::SegmenterConfig::from_config(s.cfg);
  if (s.idle_old) sc.idle_like_command();
  audio::Segmenter seg([&](const float* f) { return (*s.vad)(f); }, sc, [&] { s.vad->reset(); });
  seg.hold_short = true;
  s.vad->reset();
  std::vector<Heard> out;
  if (s.kws) s.kws->reset();
  for (size_t i = 0; i + audio::kFrameSamples <= x.size(); i += audio::kFrameSamples) {
    if (s.kws) s.kws->feed(x.data() + i, audio::kFrameSamples);
    auto u = seg.feed(x.data() + i);
    if (!u) continue;
    if (opened) ++*opened;
    const auto st = seg.last_stats;
    audio::WakeClip clip;
    if (s.condition) {
      clip = audio::prepare_wake_clip(*u, st.span_begin, st.span_end, s.clip);
    } else {
      clip.samples = *u;
      clip.speech_ms = st.span_end > st.span_begin ? static_cast<double>(st.span_end - st.span_begin) * 1000.0 / kRate : 0;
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
    if (s.kws) {
      s.kws->sync(5.0);
      const int64_t fed = s.kws->fed_samples();
      const int64_t burst = static_cast<int64_t>(st.duration_ms * 16.0);
      auto hits = s.kws->take_hits(std::max<int64_t>(0, fed - burst - 8000));
      for (auto& k : hits) k.offset_s = static_cast<double>(k.end_sample - (fed - burst)) / 16000.0;
      if (const wake::KwsHit* hit = wake::kws_best_hit(hits)) {
        h.ktag = hit->keyword;
        ++s.kws_hits[hit->keyword];
        if (!m.matched) {
          const auto dec = wake::kws_decide(s.kpol, *hit, h.text, clip.speech_ms / 1000.0, m.best_score);
          if (dec.wake) {
            h.kmatched = true;
            h.via = "kws:" + hit->keyword + ":" + dec.why;
            h.ktag += "(" + dec.why + ")";
          } else {
            ++s.kws_reject[dec.why];
            h.ktag += "(rejected:" + dec.why + ")";
          }
        }
      }
    }
    out.push_back(std::move(h));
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

struct Cond {
  std::string name;
  double level_db;
  std::optional<double> snr;
};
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
    else if (a == "--stream") {
      stream_dir = next();
      stream_min = std::stod(next());
    } else if (a == "--noise") noise_min = std::stod(next());
  }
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
  s.idle_old = idle == "old";
  s.matcher.name_anywhere = anywhere;
  s.condition = condition;
  s.clip = audio::ClipConfig();
  std::unique_ptr<audio::KeywordSpotter> kws;
  const double ws_before_kws = working_set_mb();
  if (use_kws) {
    nlohmann::json kc = nlohmann::json::object();
    kc["wake"] = nlohmann::json::object();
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
