// max_aec_replay: the echo canceller and the near-end detector on a recording of the REAL loopback packets and REAL microphone
// frames of this laptop (max_barge_trial --dump FILE --per-level 0: Max speaking sentence after sentence, nobody talking).  No
// sound is played.
//   max_aec_replay FILE [--owner OWNER.f32 --owner-offset 1.5] [--aec 0|1] [--mu 0.5] [--margin-db 4] [--min-ms 192]
// Pass 1: the detector over every sentence as recorded (any stop is a false stop).  Pass 2, 3, 4 (with --owner): the owner clip
// (16 kHz float32, from max_barge_trial --owner-out) is mixed digitally into each sentence's microphone frames, `offset` seconds
// after the sentence's first frame, at 0, -6 and -12 dB relative to the echo's voiced level (measured on the first two
// sentences); prints the detection rate and the reaction time.  --aec 0 judges the plain microphone (no echo canceller).
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "audio/stt.hpp"
#include "audio/vad.hpp"
#include "core/util.hpp"
#include "ears/aec.hpp"
#include "ears/factory.hpp"
#include "ears/near_end.hpp"

using namespace max;
using namespace max::ears;

namespace {

struct Rec {
  bool ref;
  double ts;
  std::vector<float> x;
};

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

struct Result {
  int runs = 0, fired = 0, early = 0;
  std::vector<double> latency_ms;
};

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    std::fprintf(stderr, "usage: max_aec_replay FILE [--owner F --owner-offset 1.5] [--aec 0|1] [--mu 0.5] [--margin-db 4] [--min-ms 192]\n");
    return 2;
  }
  AecConfig acfg;
  NearEndConfig ncfg;
  bool use_aec = true;
  std::string owner_path;
  double owner_offset = 1.5, min_ms = 192.0;
  for (int i = 2; i + 1 < argc; i += 2) {
    const std::string a = argv[i], v = argv[i + 1];
    if (a == "--mu") acfg.mu = std::stod(v);
    else if (a == "--partitions") acfg.partitions = static_cast<size_t>(std::stoi(v));
    else if (a == "--aec") use_aec = v != "0";
    else if (a == "--margin-db") ncfg.margin_db = std::stod(v);
    else if (a == "--min-ms") min_ms = std::stod(v);
    else if (a == "--window") ncfg.window = static_cast<size_t>(std::stoi(v));
    else if (a == "--quantile") ncfg.quantile = std::stod(v);
    else if (a == "--min-bands") ncfg.min_bands = static_cast<size_t>(std::stoi(v));
    else if (a == "--vad") ncfg.vad_threshold = std::stod(v);
    else if (a == "--owner") owner_path = v;
    else if (a == "--owner-offset") owner_offset = std::stod(v);
  }
  ncfg.need = static_cast<size_t>(std::ceil(min_ms / 32.0));

  std::vector<Rec> recs;
  FILE* f = nullptr;
  if (fopen_s(&f, argv[1], "rb") != 0 || !f) {
    std::fprintf(stderr, "cannot open %s\n", argv[1]);
    return 1;
  }
  for (;;) {
    uint8_t type;
    double ts;
    uint32_t n;
    if (std::fread(&type, 1, 1, f) != 1 || std::fread(&ts, sizeof ts, 1, f) != 1 || std::fread(&n, sizeof n, 1, f) != 1) break;
    Rec r{type == 1, ts, std::vector<float>(n)};
    if (std::fread(r.x.data(), sizeof(float), n, f) != n) break;
    recs.push_back(std::move(r));
  }
  std::fclose(f);
  // sentence runs: consecutive microphone frames without a gap
  std::vector<size_t> run_of(recs.size(), 0);
  size_t runs = 0;
  double last_mic = -1;
  std::vector<size_t> run_first_rec;
  for (size_t i = 0; i < recs.size(); ++i) {
    if (recs[i].ref) continue;
    if (last_mic < 0 || recs[i].ts - last_mic > 0.05) {
      ++runs;
      run_first_rec.push_back(i);
    }
    run_of[i] = runs - 1;
    last_mic = recs[i].ts;
  }
  std::printf("%zu records, %zu sentences\n", recs.size(), runs);

  std::vector<float> owner;
  if (!owner_path.empty()) {
    FILE* of = nullptr;
    if (fopen_s(&of, owner_path.c_str(), "rb") == 0 && of) {
      float v;
      while (std::fread(&v, sizeof v, 1, of) == 1) owner.push_back(v);
      std::fclose(of);
    }
  }
  // echo level from the first two sentences, owner clip level
  std::vector<float> first_mic;
  for (size_t i = 0; i < recs.size(); ++i)
    if (!recs[i].ref && run_of[i] < 2) first_mic.insert(first_mic.end(), recs[i].x.begin(), recs[i].x.end());
  const double echo_db = voiced_db(first_mic);
  const double clip_db = owner.empty() ? 0.0 : voiced_db(owner);
  std::printf("echo %.1f dBFS (voiced), owner clip %.1f dBFS, aec %d, margin %.1f dB, need %zu frames\n", echo_db, clip_db, use_aec ? 1 : 0,
              ncfg.margin_db, ncfg.need);

  const auto vad_path = vad_model_path(Json{{"stt", {{"download_root", audio::default_models_dir(widen(MAX_MODELS_DIR)).string()}}}});

  auto evaluate = [&](double rel_db, bool with_owner) {
    EchoCanceller aec(acfg);
    auto vad = std::make_shared<audio::SileroVad>(vad_path);
    NearEndDetector det(ncfg, [vad](const float* fr) { return (*vad)(fr); }, [vad] { vad->reset(); });
    const double gain = with_owner ? std::pow(10.0, (echo_db + rel_db - clip_db) / 20.0) : 0.0;
    auto out = std::make_unique<EchoCanceller::Out>();
    Result res;
    res.runs = static_cast<int>(runs);
    size_t cur = static_cast<size_t>(-1);
    double run_t0 = 0, first_fire = -1;
    auto close_run = [&] {
      if (cur == static_cast<size_t>(-1) || cur < 2) return;  // the first two are calibration
      const double onset = owner_offset;
      if (first_fire >= 0) {
        if (!with_owner || first_fire < onset - 0.05) ++res.early;
        else {
          ++res.fired;
          res.latency_ms.push_back((first_fire - onset) * 1000.0);
        }
      }
    };
    size_t frame_in_run = 0;
    for (size_t i = 0; i < recs.size(); ++i) {
      const Rec& r = recs[i];
      if (r.ref) {
        aec.push_reference(r.x.data(), r.x.size(), r.ts);
        continue;
      }
      if (run_of[i] != cur) {
        close_run();
        cur = run_of[i];
        run_t0 = r.ts;
        first_fire = -1;
        frame_in_run = 0;
        det.begin();
      }
      std::vector<float> mic = r.x;
      if (with_owner) {
        const size_t start = static_cast<size_t>(owner_offset * 16000.0) + 0;
        for (size_t k = 0; k < mic.size(); ++k) {
          const size_t pos = frame_in_run * 512 + k;
          if (pos >= start && pos - start < owner.size()) mic[k] += static_cast<float>(gain * owner[pos - start]);
        }
      }
      ++frame_in_run;
      NearEndDetector::Input in;
      if (use_aec) {
        aec.process(mic.data(), r.ts, *out);
        in.residual = out->residual;
        in.ref = out->ref;
        in.ref_ms = out->ref_ms;
        in.ref_recent_ms = out->ref_recent_ms;
        in.ref_tail_ms = out->ref_tail_ms;
        in.echo_corr = out->echo_corr;
        in.delay_known = out->delay_known;
        in.epoch = out->epoch;
      } else {
        aec.process(mic.data(), r.ts, *out);  // keeps the delay estimate and the aligned reference; the residual is not used
        in.residual = mic.data();
        in.ref = out->ref;
        in.ref_ms = out->ref_ms;
        in.ref_recent_ms = out->ref_recent_ms;
        in.ref_tail_ms = out->ref_tail_ms;
        in.echo_corr = 0;
        in.delay_known = out->delay_known;
        in.epoch = 0;
      }
      in.ts = r.ts;
      if (det.feed(in) && first_fire < 0 && cur >= 2) first_fire = r.ts - run_t0;
    }
    close_run();
    std::printf("  final canceller: delay %.0f ms, ERLE %.1f dB, active blocks %llu, frozen %llu\n", aec.delay_ms(), aec.erle_db(),
                static_cast<unsigned long long>(aec.active_blocks()), static_cast<unsigned long long>(aec.frozen_blocks()));
    return res;
  };

  const Result a = evaluate(0, false);
  std::printf("nobody talking: %d false stops in %d sentences\n", a.early + a.fired, a.runs - 2);
  if (!owner.empty()) {
    for (double rel : {0.0, -6.0, -12.0}) {
      const Result b = evaluate(rel, true);
      double mean = 0, worst = 0;
      for (double v : b.latency_ms) {
        mean += v;
        worst = std::max(worst, v);
      }
      if (!b.latency_ms.empty()) mean /= static_cast<double>(b.latency_ms.size());
      std::printf("owner %+.0f dB: detected %d/%d (before the owner: %d), reaction mean %.0f ms, worst %.0f ms\n", rel, b.fired, b.runs - 2,
                  b.early, mean, worst);
    }
  }
  return 0;
}
