// max_stt_eval: word error rate, command-level exact-intent rate and decode speed of the Moonshine ears on the fixed SAPI
// evaluation set (tools\make_eval_wavs.ps1 -> build\eval_wavs; phrases in tools\eval\phrases.tsv).  Offline, no microphone.
//
//   max_stt_eval --wavs DIR --phrases FILE [--size base|tiny] [--threads N] [--cond clean,noise,quiet]
//                [--verbose] [--limit N]
// Conditions (each clip is padded with 0.3 s before and 0.5 s of silence after, as the segmenter hands it over):
//   clean = as synthesised; noise = pink noise at 10 dB SNR (fixed seed); quiet = 30 dB down with a faint noise floor.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <random>
#include <sstream>
#include <string>
#include <vector>

#include "audio/stt.hpp"
#include "audio/vad.hpp"
#include "audio/wav.hpp"
#include "core/util.hpp"
#include "wake/wake.hpp"

using namespace max;
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

namespace {
const std::map<std::string, int> kUnits = {{"zero", 0}, {"one", 1}, {"two", 2}, {"three", 3}, {"four", 4}, {"five", 5}, {"six", 6},
                                            {"seven", 7}, {"eight", 8}, {"nine", 9}, {"ten", 10}, {"eleven", 11}, {"twelve", 12},
                                            {"thirteen", 13}, {"fourteen", 14}, {"fifteen", 15}, {"sixteen", 16}, {"seventeen", 17},
                                            {"eighteen", 18}, {"nineteen", 19}};
const std::map<std::string, int> kTens = {{"twenty", 20}, {"thirty", 30}, {"forty", 40}, {"fifty", 50},
                                           {"sixty", 60},  {"seventy", 70}, {"eighty", 80}, {"ninety", 90}};

std::vector<std::string> split(const std::string& s) {
  std::vector<std::string> out;
  std::istringstream in(s);
  for (std::string w; in >> w;) out.push_back(w);
  return out;
}

// Comparable form: lower case, digits for spelled numbers, "percent" for %, no punctuation, "github.com" == "github dot com".
std::vector<std::string> norm_words(const std::string& text) {
  std::string t;
  for (size_t i = 0; i < text.size(); ++i) {
    const unsigned char c = static_cast<unsigned char>(text[i]);
    if (c == '%') {
      t += " percent ";
    } else if (c == '.' && i > 0 && i + 1 < text.size() && std::isalpha(static_cast<unsigned char>(text[i - 1])) &&
               std::isalpha(static_cast<unsigned char>(text[i + 1]))) {
      t += " dot ";
    } else if (c == '-' || c == '\'') {
      continue;
    } else if (std::isalnum(c)) {
      t += static_cast<char>(std::tolower(c));
    } else {
      t += ' ';
    }
  }
  std::vector<std::string> w = split(t), out;
  for (size_t i = 0; i < w.size(); ++i) {
    auto tens = kTens.find(w[i]);
    if (tens != kTens.end()) {
      int v = tens->second;
      if (i + 1 < w.size()) {
        auto u = kUnits.find(w[i + 1]);
        if (u != kUnits.end() && u->second >= 1 && u->second <= 9) {
          v += u->second;
          ++i;
        }
      }
      out.push_back(std::to_string(v));
    } else if (auto u = kUnits.find(w[i]); u != kUnits.end()) {
      out.push_back(std::to_string(u->second));
    } else {
      out.push_back(w[i]);
    }
  }
  return out;
}

size_t edit_distance(const std::vector<std::string>& a, const std::vector<std::string>& b) {
  std::vector<size_t> prev(b.size() + 1), cur(b.size() + 1);
  for (size_t j = 0; j <= b.size(); ++j) prev[j] = j;
  for (size_t i = 1; i <= a.size(); ++i) {
    cur[0] = i;
    for (size_t j = 1; j <= b.size(); ++j) cur[j] = std::min({prev[j] + 1, cur[j - 1] + 1, prev[j - 1] + (a[i - 1] == b[j - 1] ? 0 : 1)});
    std::swap(prev, cur);
  }
  return prev[b.size()];
}

std::vector<float> pink(size_t n, std::mt19937& rng) {
  std::normal_distribution<double> g(0.0, 1.0);
  double b0 = 0, b1 = 0, b2 = 0, b3 = 0, b4 = 0, b5 = 0, b6 = 0;  // Paul Kellet's filter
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

double rms_of(const std::vector<float>& x, float gate) {
  double s = 0;
  size_t n = 0;
  for (float v : x)
    if (std::fabs(v) > gate) {
      s += static_cast<double>(v) * v;
      ++n;
    }
  return n ? std::sqrt(s / static_cast<double>(n)) : 1e-4;
}

std::vector<float> make_condition(const std::vector<float>& clean, const std::string& cond, unsigned seed) {
  std::vector<float> x(4800, 0.0f);  // 0.3 s lead
  x.insert(x.end(), clean.begin(), clean.end());
  x.resize(x.size() + 8000, 0.0f);  // 0.5 s trail
  std::mt19937 rng(seed);
  float peak = 0;
  for (float v : clean) peak = std::max(peak, std::fabs(v));
  const double speech = rms_of(clean, peak * 0.1f);
  if (cond == "noise") {
    std::vector<float> n = pink(x.size(), rng);
    const double nr = rms_of(n, 0.0f);
    const double gain = speech / std::pow(10.0, 10.0 / 20.0) / nr;
    for (size_t i = 0; i < x.size(); ++i) x[i] += static_cast<float>(n[i] * gain);
  } else if (cond == "quiet") {
    std::normal_distribution<float> g(0.0f, 1.0f);
    for (auto& v : x) v = v * 0.03f + g(rng) * 0.0002f;
  }
  return x;
}

struct Phrase {
  std::string id, text;
};
}  // namespace

int main(int argc, char** argv) {
  fs::path wavs, phrases_file;
  std::string size = "base", conds = "clean noise quiet";
  int threads = 4, limit = 0;
  bool verbose = false;
  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    auto next = [&]() -> std::string { return i + 1 < argc ? argv[++i] : std::string(); };
    if (a == "--wavs") wavs = next();
    else if (a == "--phrases") phrases_file = next();
    else if (a == "--size") size = next();
    else if (a == "--threads") threads = std::stoi(next());
    else if (a == "--cond") {
      conds = next();
      std::replace(conds.begin(), conds.end(), ',', ' ');
    } else if (a == "--limit") limit = std::stoi(next());
    else if (a == "--verbose") verbose = true;
  }
  if (wavs.empty() || phrases_file.empty()) {
    std::fprintf(stderr, "usage: max_stt_eval --wavs DIR --phrases FILE [--size base|tiny] [--threads N] [--cond ...] [--verbose]\n");
    return 2;
  }
  std::vector<Phrase> phrases;
  {
    std::ifstream in(phrases_file);
    for (std::string line; std::getline(in, line);) {
      while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
      const auto tab = line.find('\t');
      if (tab != std::string::npos) phrases.push_back({line.substr(0, tab), line.substr(tab + 1)});
    }
  }
  const fs::path models = audio::default_models_dir(widen(MAX_MODELS_DIR));
  audio::MoonshineTranscriber stt(models, size, threads);
  const wake::WakeMatcher matcher;
  {
    std::vector<float> warm(16000, 0.0f);  // load + first-run cost out of the timings
    stt.transcribe(warm.data(), warm.size());
  }
  std::vector<fs::path> files;
  for (const auto& e : fs::directory_iterator(wavs))
    if (e.path().extension() == ".wav") files.push_back(e.path());
  std::sort(files.begin(), files.end());

  std::printf("model=%s threads=%d clips=%zu\n", size.c_str(), threads, files.size());
  for (const std::string& cond : split(conds)) {
    size_t words = 0, errs = 0, clips = 0, intents = 0, wake_hits = 0, wake_total = 0, false_wakes = 0, plain_total = 0;
    double dec_ms = 0, audio_s = 0, worst_ms = 0;
    for (const auto& f : files) {
      const std::string name = f.stem().string();
      const std::string id = name.substr(0, name.find('_'));
      auto it = std::find_if(phrases.begin(), phrases.end(), [&](const Phrase& p) { return p.id == id; });
      if (it == phrases.end()) continue;
      if (limit && static_cast<int>(clips) >= limit) break;
      const audio::WavData w = audio::read_wav(f);
      const std::vector<float> x = make_condition(w.mono, cond, static_cast<unsigned>(std::hash<std::string>{}(name)));
      const auto t0 = Clock::now();
      const std::string hyp = stt.transcribe(x.data(), x.size());
      const double ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
      dec_ms += ms;
      worst_ms = std::max(worst_ms, ms);
      audio_s += static_cast<double>(x.size()) / 16000.0;
      ++clips;
      const auto ref_m = matcher.match(it->text);
      const auto hyp_m = matcher.match(hyp);
      words += norm_words(it->text).size();
      const size_t e = edit_distance(norm_words(it->text), norm_words(hyp));
      errs += e;
      const bool has_wake = ref_m.matched;
      if (has_wake) {
        ++wake_total;
        wake_hits += hyp_m.matched ? 1 : 0;
      } else {
        ++plain_total;
        false_wakes += hyp_m.matched ? 1 : 0;
      }
      const std::string ref_cmd = has_wake ? ref_m.remainder : it->text;
      const std::string hyp_cmd = has_wake ? (hyp_m.matched ? hyp_m.remainder : std::string()) : hyp;
      const bool ok = norm_words(ref_cmd) == norm_words(hyp_cmd);
      intents += ok ? 1 : 0;
      if (verbose && (!ok || e)) std::printf("  [%s %s] ref: %s | hyp: %s\n", cond.c_str(), name.c_str(), it->text.c_str(), hyp.c_str());
    }
    std::printf("%-5s WER %5.2f%%  intent-exact %5.1f%% (%zu/%zu)  wake hit %zu/%zu  false wake %zu/%zu  decode mean %.0f ms worst %.0f ms  RTF %.3f\n",
                cond.c_str(), 100.0 * static_cast<double>(errs) / static_cast<double>(std::max<size_t>(1, words)),
                100.0 * static_cast<double>(intents) / static_cast<double>(std::max<size_t>(1, clips)), intents, clips, wake_hits, wake_total,
                false_wakes, plain_total, dec_ms / static_cast<double>(std::max<size_t>(1, clips)), worst_ms, dec_ms / 1000.0 / std::max(audio_s, 1e-9));
  }
  return 0;
}
