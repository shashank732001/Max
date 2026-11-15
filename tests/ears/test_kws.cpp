// maxears: the acoustic keyword spotter's decision rule and config (no model needed), the wake pass with a fake spotter (deterministic,
// frame driven), and one test with the real spotter model on a SAPI WAV (skipped when the model or the WAV is not there).
#include <doctest/doctest.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <deque>
#include <filesystem>
#include <mutex>
#include <thread>

#include "audio/kws.hpp"
#include "audio/stt.hpp"
#include "audio/vad.hpp"
#include "audio/wav.hpp"
#include "ears/ears.hpp"
#include "ears/factory.hpp"
#include "testutil.hpp"
#include "wake/kws.hpp"

using namespace max;
using namespace max::ears;
namespace fs = std::filesystem;

namespace {
wake::KwsHit hit(const std::string& kw, double offset_s = 0.3) {
  wake::KwsHit h;
  h.keyword = kw;
  h.offset_s = offset_s;
  return h;
}
// Built on first use: the default word lists are globals of another translation unit.
const wake::KwsPolicy& policy() {
  static const wake::KwsPolicy p;
  return p;
}
#define kPolicy policy()
}  // namespace

TEST_CASE("kws decision: a greeting keyword wakes by itself and takes two words of the transcript") {
  const auto d = wake::kws_decide(kPolicy, hit("HEY MAX"), "hey mix what time is it", 2.0, 10.0);
  CHECK(d.wake);
  CHECK(d.strip_words == 2);
  CHECK(wake::kws_decide(kPolicy, hit("OKAY MAX"), "", 0.8, 0).wake);
  CHECK(wake::kws_decide(kPolicy, hit("HI MAX"), "completely unrelated words here", 3.0, 0).wake);
}

TEST_CASE("kws decision: a bare MAX needs corroboration") {
  // a short burst whose transcript is only a mishearing of the name
  auto d = wake::kws_decide(kPolicy, hit("MAX"), "Months", 0.5, 20.0);
  CHECK(d.wake);
  CHECK(d.strip_words == 1);
  CHECK(d.why == "short burst, confusion word");
  CHECK(wake::kws_decide(kPolicy, hit("MAX"), "Match.", 0.6, 20.0).wake);
  CHECK(wake::kws_decide(kPolicy, hit("MAX"), "", 0.4, 0.0).wake);  // transcript empty, short burst
  // a short burst that the transcript made into something else
  d = wake::kws_decide(kPolicy, hit("MAX"), "Mecs", 0.5, 60.0);
  CHECK(d.wake);
  CHECK(d.why == "short burst, near miss");
  // ordinary words that sound like Max never wake on their own
  d = wake::kws_decide(kPolicy, hit("MAX"), "Mac", 0.5, 67.0);
  CHECK_FALSE(d.wake);
  CHECK(d.why == "real word");
  CHECK_FALSE(wake::kws_decide(kPolicy, hit("MAX"), "Maximum", 0.8, 70.0).wake);
  CHECK_FALSE(wake::kws_decide(kPolicy, hit("MAX"), "Marks", 0.5, 60.0).wake);
  CHECK_FALSE(wake::kws_decide(kPolicy, hit("MAX"), "Maxbank", 0.6, 70.0).wake);       // a longer word that starts with the name
  CHECK_FALSE(wake::kws_decide(kPolicy, hit("MAX"), "Set a Maxify", 1.0, 70.0).wake);
  // a transcript that names Max inside a sentence is the matcher's call
  d = wake::kws_decide(kPolicy, hit("MAX"), "Max is a good dog", 1.4, 100.0);
  CHECK_FALSE(d.wake);
  CHECK_FALSE(wake::kws_decide(kPolicy, hit("MAX"), "Max pain", 0.9, 100.0).wake);
  // too long, too many words, nothing else to go on
  CHECK_FALSE(wake::kws_decide(kPolicy, hit("MAX"), "oh well okay", 1.4, 0).wake);
  CHECK_FALSE(wake::kws_decide(kPolicy, hit("MAX"), "I really think we should go now", 2.5, 10.0).wake);
  CHECK_FALSE(wake::kws_decide(kPolicy, hit("MAX"), "one two three four", 1.0, 0).wake);
  CHECK_FALSE(wake::kws_decide(kPolicy, hit("MAX"), "hello", 1.8, 0).wake);
  CHECK_FALSE(wake::kws_decide(kPolicy, hit("MAX"), "please look at the match over there", 2.5, 55.0).wake);  // a confusion word only counts first
  // the command follows in the same breath: "Months what time is it"
  d = wake::kws_decide(kPolicy, hit("MAX"), "months what time is it today please", 2.5, 10.0);
  CHECK(d.wake);
  CHECK(d.why == "confusion word first");
  CHECK(d.strip_words == 1);
}

TEST_CASE("kws decision: a bare MAX is never a call inside a rejected phrase, or late in a long burst") {
  CHECK_FALSE(wake::kws_decide(kPolicy, hit("MAX"), "at max volume", 1.0, 80.0).wake);
  CHECK_FALSE(wake::kws_decide(kPolicy, hit("MAX"), "Max Payne", 1.0, 80.0).wake);
  CHECK_FALSE(wake::kws_decide(kPolicy, hit("MAX"), "a max of five", 1.2, 80.0).wake);
  CHECK_FALSE(wake::kws_decide(kPolicy, hit("MAX"), "turn it to the max", 1.2, 80.0).wake);
  CHECK(wake::kws_rejected_phrase("Set it at MAX volume, please."));
  CHECK_FALSE(wake::kws_rejected_phrase("Max"));
  CHECK_FALSE(wake::kws_rejected_phrase("Max what time is it"));
  const auto late = wake::kws_decide(kPolicy, hit("MAX", 3.0), "months", 0.5, 80.0);  // the keyword ended 3 s into the burst
  CHECK_FALSE(late.wake);
  // a greeting is not rejected by the transcript
  CHECK(wake::kws_decide(kPolicy, hit("HEY MAX"), "at max volume", 1.0, 0).wake);
}

TEST_CASE("kws decision: direct mode lets a bare MAX wake without corroboration") {
  wake::KwsPolicy p;
  p.corroborate = false;
  const auto d = wake::kws_decide(p, hit("MAX"), "I really think we should go now", 3.0, 0);
  CHECK(d.wake);
  CHECK(d.why == "direct");
}

TEST_CASE("kws decision: best hit prefers a greeting over a bare name") {
  std::vector<wake::KwsHit> hits = {hit("MAX"), hit("HEY MAX")};
  REQUIRE(wake::kws_best_hit(hits) != nullptr);
  CHECK(wake::kws_best_hit(hits)->keyword == "HEY MAX");
  CHECK(wake::kws_best_hit({}) == nullptr);
}

TEST_CASE("kws config: defaults, keys, and the keywords file text") {
  Json cfg = config_defaults();
  CHECK(wake::kws_enabled(cfg) == wake::kDefaultKwsEnabled);
  CHECK(wake::KwsPolicy::from_config(cfg).corroborate);
  cfg["wake"]["kws"] = true;
  cfg["wake"]["kws_mode"] = "direct";
  cfg["wake"]["kws_short_ms"] = 900.0;
  cfg["wake"]["kws_confusion"] = Json::array({"Months", "MATCH"});
  cfg["wake"]["kws_bare_threshold"] = 0.4;
  cfg["wake"]["kws_threshold"] = 5.0;  // clamped
  CHECK(wake::kws_enabled(cfg));
  const auto p = wake::KwsPolicy::from_config(cfg);
  CHECK_FALSE(p.corroborate);
  CHECK(p.short_ms == 900.0);
  REQUIRE(p.confusion.size() == 2);
  CHECK(p.confusion[1] == "match");
  const auto k = audio::KwsConfig::from_config(cfg);
  CHECK(k.bare_threshold == doctest::Approx(0.4));
  CHECK(k.threshold <= 0.99);
  cfg["wake"]["kws"] = false;
  CHECK_FALSE(wake::kws_enabled(cfg));

  const std::string text = audio::kws_keywords_text(audio::KwsConfig());
  CHECK(text.find("@MAX\n") != std::string::npos);
  CHECK(text.find("@HEY_MAX\n") != std::string::npos);
  CHECK(text.find("@OKAY_MAX\n") != std::string::npos);
  CHECK(text.find("@HI_MAX\n") != std::string::npos);
  CHECK(text.find("\xE2\x96\x81MA X") != std::string::npos);  // "MAX" is "▁MA X" in this model's vocabulary
  CHECK(text.find('#') != std::string::npos);                   // per-keyword threshold
  CHECK(text.find(':') != std::string::npos);                   // per-keyword boost
}

TEST_CASE("kws model folder lookup: missing, incomplete and complete folders") {
  maxtest::TempDir t;
  CHECK_FALSE(audio::find_kws_dir(t.path).has_value());
  const fs::path d = t.path / "sherpa-onnx-kws-test-model";
  fs::create_directories(d);
  maxtest::write_file(d / "tokens.txt", {});
  CHECK_FALSE(audio::find_kws_dir(t.path).has_value());  // no onnx files
  for (const char* f : {"encoder-x.int8.onnx", "decoder-x.onnx", "joiner-x.int8.onnx"}) maxtest::write_file(d / f, {});
  const auto found = audio::find_kws_dir(t.path);
  REQUIRE(found.has_value());
  CHECK(found->filename() == "sherpa-onnx-kws-test-model");
  CHECK(audio::find_kws_dir(t.path, d).has_value());
  CHECK_FALSE(audio::find_kws_dir(t.path, t.path / "nope").has_value());
}

// --------------------------------------------------------------------------------------------- the wake pass with a fake spotter
namespace {
struct FakeTranscriber final : ITranscriber {
  std::mutex mu;
  std::deque<std::string> texts;
  std::string transcribe(const float*, size_t) override {
    std::lock_guard lk(mu);
    if (texts.empty()) return {};
    std::string t = std::move(texts.front());
    texts.pop_front();
    return t;
  }
};

/// Reports `keyword` for the first loud frame fed after arm().
struct FakeKws final : wake::IKeywordSpotter {
  std::mutex mu;
  int64_t fed = 0;
  std::string armed;
  std::vector<wake::KwsHit> pending;
  std::atomic<int> resets{0}, feeds{0};
  void arm(const std::string& kw) {
    std::lock_guard lk(mu);
    armed = kw;
  }
  void feed(const float* s, size_t n) override {
    std::lock_guard lk(mu);
    fed += static_cast<int64_t>(n);
    ++feeds;
    if (!armed.empty() && std::fabs(s[0]) > 0.1f) {
      wake::KwsHit h;
      h.keyword = armed;
      h.end_sample = fed;
      pending.push_back(h);
      armed.clear();
    }
  }
  void sync(double) override {}
  std::vector<wake::KwsHit> take_hits(int64_t since) override {
    std::lock_guard lk(mu);
    std::vector<wake::KwsHit> out;
    for (auto& h : pending)
      if (h.end_sample >= since) out.push_back(h);
    pending.clear();
    return out;
  }
  int64_t fed_samples() const override { return fed; }
  void reset() override {
    std::lock_guard lk(mu);
    fed = 0;
    pending.clear();
    ++resets;
  }
};

struct Harness {
  Json cfg = config_defaults();
  std::shared_ptr<MicStream> mic;
  std::shared_ptr<FakeTranscriber> stt = std::make_shared<FakeTranscriber>();
  std::shared_ptr<FakeKws> kws = std::make_shared<FakeKws>();
  std::unique_ptr<Ears> ears;
  double ts = 0.0;

  explicit Harness(bool with_kws = true) {
    cfg["wake"]["dangling_wait_ms"] = 0.0;
    cfg["app"]["barge_in"] = false;
    mic = std::make_shared<MicStream>(nullptr, 400, 250.0);
    EarsDeps d;
    d.mic = mic;
    d.vad = [](const float* f) { return std::fabs(f[0]) > 0.1f ? 1.0f : 0.0f; };
    d.vad_reset = [] {};
    d.wake_stt = stt;
    d.command_stt = stt;
    if (with_kws) d.kws = kws;
    ears = std::make_unique<Ears>(cfg, std::move(d));
  }
  void frames(float level, int n) {
    for (int i = 0; i < n; ++i) {
      Frame f;
      f.samples.assign(kFrame, level);
      ts += static_cast<double>(kFrame) / kRate;
      f.ts = ts;
      mic->push(std::move(f));
    }
  }
  void utterance(int speech, int silence) {
    frames(0.5f, speech);
    frames(0.0f, silence);
  }
};

template <class T>
struct Async {
  std::thread t;
  std::atomic<bool> done{false};
  std::optional<T> value;
  std::string error;
  template <class F>
  explicit Async(F fn) {
    t = std::thread([this, fn = std::move(fn)]() mutable {
      try {
        value = fn();
      } catch (const std::exception& e) {
        error = e.what();
      }
      done = true;
    });
  }
  ~Async() {
    if (t.joinable()) t.join();
  }
};

template <class F>
bool wait_until(F&& pred, double timeout_s = 5.0) {
  const double end = monotonic_seconds() + timeout_s;
  while (monotonic_seconds() < end) {
    if (pred()) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  return pred();
}
}  // namespace

TEST_CASE("ears + kws: a short 'Months' that the spotter heard as MAX wakes him; the same burst without a hit does not") {
  Harness h;
  h.stt->texts = {"Months.", "Months."};
  Async<std::string> a([&] { return h.ears->wait_for_wake(); });
  h.utterance(10, 40);  // no hit: the transcript alone is a single near miss
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  CHECK_FALSE(a.done.load());
  h.kws->arm("MAX");
  h.utterance(10, 40);
  REQUIRE(wait_until([&] { return a.done.load(); }));
  CHECK(a.error.empty());
  CHECK(*a.value == "");
  CHECK(h.kws->feeds.load() > 0);
}

TEST_CASE("ears + kws: a bare MAX hit inside 'at max volume' does not wake") {
  Harness h;
  h.stt->texts = {"at max volume"};
  Async<std::string> a([&] { return h.ears->wait_for_wake(); });
  h.kws->arm("MAX");
  h.utterance(10, 40);
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  CHECK_FALSE(a.done.load());
  h.ears->close();
}

TEST_CASE("ears + kws: a long sentence with a bare MAX hit and no corroboration does not wake") {
  Harness h;
  h.stt->texts = {"I was just wondering whether we should go out tonight"};
  Async<std::string> a([&] { return h.ears->wait_for_wake(); });
  h.kws->arm("MAX");
  h.utterance(70, 40);
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  CHECK_FALSE(a.done.load());
  h.ears->close();
}

TEST_CASE("ears + kws: 'Hey Max what time is it' heard as 'Hey mix ...' wakes and keeps the command") {
  Harness h;
  h.stt->texts = {"Hey mix what time is it"};
  Async<std::string> a([&] { return h.ears->wait_for_wake(); });
  h.kws->arm("HEY MAX");
  h.utterance(40, 40);
  REQUIRE(wait_until([&] { return a.done.load(); }));
  CHECK(*a.value == "what time is it");
}

TEST_CASE("ears + kws: the transcript path still wakes without a spotter, and with a spotter that heard nothing") {
  {
    Harness h(false);
    h.stt->texts = {"Hey Max, what time is it?"};
    Async<std::string> a([&] { return h.ears->wait_for_wake(); });
    h.utterance(30, 40);
    REQUIRE(wait_until([&] { return a.done.load(); }));
    CHECK(*a.value == "what time is it?");
  }
  {
    Harness h;
    h.stt->texts = {"Hey Max, what time is it?"};
    Async<std::string> a([&] { return h.ears->wait_for_wake(); });
    h.utterance(30, 40);
    REQUIRE(wait_until([&] { return a.done.load(); }));
    CHECK(*a.value == "what time is it?");
  }
}

TEST_CASE("ears + kws: pause and resume reset the spotter (whatever it holds is from before)") {
  Harness h;
  h.stt->texts = {"Max, hello"};
  Async<std::string> a([&] { return h.ears->wait_for_wake(); });
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  h.ears->pause();
  CHECK(wait_until([&] { return h.kws->resets.load() >= 1; }));
  const int after_pause = h.kws->resets.load();
  h.ears->resume();
  CHECK(wait_until([&] { return h.kws->resets.load() > after_pause; }));
  h.ears->close();
}

// --------------------------------------------------------------------------------------------- the real model
TEST_CASE("kws (real model): the spotter hears the name in a SAPI 'Hey Max' clip and not in a pure-noise stream") {
  const fs::path models = audio::default_models_dir(widen(MAX_MODELS_DIR));
  const auto dir = audio::find_kws_dir(models);
  const fs::path wav = maxtest::build_dir() / "app_wavs" / "app_hey_only_16k.wav";
  if (!dir || !fs::exists(wav)) {
    WARN_MESSAGE(false, "skipped: keyword spotter model or SAPI fixture not available");
    return;
  }
  audio::KeywordSpotter k(*dir, audio::KwsConfig());
  const audio::WavData w = audio::read_wav(wav);
  REQUIRE(w.sample_rate == 16000);
  std::vector<float> x(8000, 0.0f);
  x.insert(x.end(), w.mono.begin(), w.mono.end());
  x.resize(x.size() + 24000, 0.0f);
  for (size_t i = 0; i < x.size(); i += 512) k.feed(x.data() + i, std::min<size_t>(512, x.size() - i));
  k.sync(10.0);
  const auto hits = k.take_hits(0);
  REQUIRE_FALSE(hits.empty());
  bool named = false;
  for (const auto& h : hits) named = named || h.keyword.find("MAX") != std::string::npos;
  CHECK(named);

  k.reset();
  CHECK(k.fed_samples() == 0);
  std::vector<float> quiet(16000 * 5, 0.0f);
  for (size_t i = 0; i < quiet.size(); ++i) quiet[i] = 0.01f * std::sin(0.05f * static_cast<float>(i));
  for (size_t i = 0; i < quiet.size(); i += 512) k.feed(quiet.data() + i, std::min<size_t>(512, quiet.size() - i));
  k.sync(10.0);
  CHECK(k.take_hits(0).empty());
}
