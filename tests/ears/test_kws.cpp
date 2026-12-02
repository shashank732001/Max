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
#include "wake/kws_pending.hpp"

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

TEST_CASE("kws decision (media): the hit needs a transcript near the name and must lie inside the burst; a real sentence stays rejected") {
  // 2026-12-01 22:44:07 (hit at -0.29 s) and 23:55:37 (+1.92 s): empty transcript under a film, the spotter alone woke him
  auto d = wake::kws_decide(kPolicy, hit("MAX", -0.29), "", 3.6, 0, true);
  CHECK_FALSE(d.wake);
  CHECK(d.why == "media hit before the burst");
  d = wake::kws_decide(kPolicy, hit("MAX", 1.92), "", 3.6, 0, true);
  CHECK_FALSE(d.wake);
  CHECK(d.why == "media, transcript too far from the name");
  CHECK_FALSE(wake::kws_decide(kPolicy, hit("MAX", 0.9), "", 3.4, 0, true).wake);
  CHECK_FALSE(wake::kws_decide(kPolicy, hit("MAX", 0.9), "Thank you.", 3.4, 40, true).wake);
  // genuine media wakes: 17:21 "Max" 100 + KWS, 20:09 "Amax" 86, 20:10 "A Max," 100 + KWS (the transcript matcher takes the first and the last)
  const wake::WakeMatcher m;
  CHECK(m.match("Max", 0.6).matched);
  CHECK(m.match("A Max,", 0.9).matched);
  CHECK(wake::kws_decide(kPolicy, hit("MAX", 0.8), "Max", 0.6, 100, true).wake);
  d = wake::kws_decide(kPolicy, hit("MAX", 1.1), "Amax", 0.8, 86, true);
  CHECK(d.wake);
  CHECK(d.why == "media chunk, near miss");
  CHECK(wake::kws_decide(kPolicy, hit("MAX", 2.6), "months", 3.0, 60, true).wake);
  CHECK(wake::kws_decide(kPolicy, hit("HEY MAX", -0.3), "", 3.0, 0, true).wake);  // a greeting keyword is its own evidence
  d = wake::kws_decide(kPolicy, hit("MAX", 2.6), "", 3.6, 0, false);
  CHECK_FALSE(d.wake);
  CHECK(d.why == "bare name late in the burst");
  CHECK_FALSE(wake::kws_decide(kPolicy, hit("MAX", 2.6), "Mac", 3.0, 60, true).wake);
  CHECK_FALSE(wake::kws_decide(kPolicy, hit("MAX", 2.6), "Maximum", 3.0, 70, true).wake);
  CHECK_FALSE(wake::kws_decide(kPolicy, hit("MAX", 3.5), "I really think we should go now", 3.5, 10, true).wake);
  CHECK_FALSE(wake::kws_decide(kPolicy, hit("MAX", 2.0), "at max volume", 3.0, 80, true).wake);
  CHECK_FALSE(wake::kws_decide(kPolicy, hit("MAX", 2.0), "Max is a good dog", 3.0, 100, true).wake);
  CHECK_FALSE(wake::kws_decide(kPolicy, hit("MAX", 2.0), "the match was great today", 3.0, 55, true).wake);
  wake::KwsPolicy off;
  off.media_relax = false;  // the kill switch restores the old result
  CHECK_FALSE(wake::kws_decide(off, hit("MAX", 2.6), "months", 3.6, 60, true).wake);
  CHECK_FALSE(wake::kws_decide(off, hit("MAX", 0.9), "", 3.4, 0, true).wake);
}

TEST_CASE("kws decision: the near-miss clause needs a closer score and no TV word") {
  CHECK_FALSE(wake::kws_decide(kPolicy, hit("MAX"), "Femat", 0.5, 50).wake);
  const auto d = wake::kws_decide(kPolicy, hit("MAX"), "Thanks", 0.5, 60);
  CHECK_FALSE(d.wake);
  CHECK(d.why == "real word");
  CHECK(wake::kws_decide(kPolicy, hit("MAX"), "Mecs", 0.5, 60).wake);
  CHECK_FALSE(wake::kws_decide(kPolicy, hit("MAX"), "Mecs", 0.5, 54).wake);
}

TEST_CASE("repeat call: speakers playing needs the spotter on one clip and a close transcript") {
  CHECK_FALSE(wake::repeat_call_allowed({true, false, false, 44, 62}, 55.0));  // 19:37 "Thank you." / "Oh, okay."
  CHECK(wake::repeat_call_allowed({true, true, false, 80, 57}, 55.0));         // 11-26
  CHECK(wake::repeat_call_allowed({true, false, true, 50, 89}, 55.0));         // 11-28
  CHECK_FALSE(wake::repeat_call_allowed({true, true, false, 44, 46}, 55.0));
  CHECK(wake::repeat_call_allowed({false, false, false, 46, 71}, 55.0));       // 11-30 13:15, no media: unchanged
}

TEST_CASE("kws config: the media and near-miss keys") {
  Json cfg = config_defaults();
  auto p = wake::KwsPolicy::from_config(cfg);
  CHECK(p.media_relax);
  CHECK(p.near_miss_score == 55.0);
  cfg["wake"]["kws_media_relax"] = false;
  cfg["wake"]["kws_near_miss_score"] = 48.0;
  cfg["wake"]["repeat_min_score"] = 30.0;  // the repeated call's own knob, no longer the spotter's
  p = wake::KwsPolicy::from_config(cfg);
  CHECK_FALSE(p.media_relax);
  CHECK(p.near_miss_score == 48.0);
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
  float level = 0.1f;  // a frame louder than this makes the hit (the voice detector of the harness opens at 0.1)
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
    if (!armed.empty() && std::fabs(s[0]) > level) {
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

  explicit Harness(bool with_kws = true, bool standalone = true) {
    cfg["wake"]["dangling_wait_ms"] = 0.0;
    cfg["wake"]["kws_standalone"] = standalone;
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

TEST_CASE("ears + kws: 'Thank you.' then 'Oh, okay.' with speakers playing do not wake; without speakers a repeated call still does") {
  {
    Harness h;
    wake::WakeMatcher m = wake::WakeMatcher::from_config(h.cfg);
    // the transcripts must be near misses at all, else this test proves nothing
    REQUIRE(m.is_short_near_miss(m.match("Thank you.", 0.2), "Thank you.", 0.2));
    REQUIRE(m.is_short_near_miss(m.match("Oh, okay.", 0.2), "Oh, okay.", 0.2));
    h.mic->set_media_db_for_test(-30.0);
    h.stt->texts = {"Thank you.", "Oh, okay."};
    Async<std::string> a([&] { return h.ears->wait_for_wake(); });
    h.utterance(10, 40);
    h.utterance(10, 40);
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    CHECK_FALSE(a.done.load());
    h.ears->close();
  }
  {
    Harness h;
    h.stt->texts = {"Months.", "Match."};
    Async<std::string> a([&] { return h.ears->wait_for_wake(); });
    h.utterance(10, 40);
    h.utterance(10, 40);
    const bool woke = wait_until([&] { return a.done.load(); });
    h.ears->close();
    CHECK(woke);
    CHECK(a.error.empty());
  }
}

TEST_CASE("ears + kws: a 4 s media chunk with a MAX hit and an empty transcript does not wake (12-01 22:44 / 23:55); neither does the same burst in a quiet room") {
  for (const bool media : {true, false}) {
    Harness h;
    if (media) h.mic->set_media_db_for_test(-30.0);
    h.stt->texts = {""};
    h.kws->arm("MAX");
    Async<std::string> a([&] { return h.ears->wait_for_wake(); });
    if (media) h.frames(0.5f, 130);
    else h.utterance(130, 40);
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    CHECK_FALSE(a.done.load());
    h.ears->close();
  }
}

TEST_CASE("ears + kws: a hit that no utterance covered (a quiet call the voice detector never opened on) is judged on a clip around it") {
  // The harness voice detector opens at 0.1; the call is at 0.05, the spotter hears it (level 0.02).  Then 2 s of silence.
  auto quiet_call = [](Harness& h) {
    h.kws->level = 0.02f;
    h.kws->arm("MAX");
    h.frames(0.0f, 5);
    h.frames(0.05f, 8);
    h.frames(0.0f, 70);
  };
  SUBCASE("quiet room, empty transcript") {
    Harness h;  // quiet room, empty transcript: the spotter's hit is the evidence
    h.stt->texts = {""};
    Async<std::string> a([&] { return h.ears->wait_for_wake(); });
    quiet_call(h);
    const bool woke = wait_until([&] { return a.done.load(); });
    if (!woke) h.ears->close();  // else the helper thread never returns
    REQUIRE(woke);
    CHECK(a.error.empty());
  }
  SUBCASE("Months") {
    Harness h;  // "Months" is what Moonshine writes for a lone Max
    h.stt->texts = {"Months."};
    Async<std::string> a([&] { return h.ears->wait_for_wake(); });
    quiet_call(h);
    const bool woke = wait_until([&] { return a.done.load(); });
    if (!woke) h.ears->close();  // else the helper thread never returns
    REQUIRE(woke);
    CHECK(a.error.empty());
  }
  SUBCASE("Mac is a real word") {
    Harness h;  // a real word that sounds like Max never wakes on a hit alone
    h.stt->texts = {"Mac."};
    Async<std::string> a([&] { return h.ears->wait_for_wake(); });
    quiet_call(h);
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    CHECK_FALSE(a.done.load());
    h.ears->close();
  }
  SUBCASE("speakers playing, empty transcript") {
    Harness h;  // speakers playing: the transcript has to be near the name, an empty one is not
    h.mic->set_media_db_for_test(-30.0);
    h.stt->texts = {""};
    Async<std::string> a([&] { return h.ears->wait_for_wake(); });
    quiet_call(h);
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    CHECK_FALSE(a.done.load());
    h.ears->close();
  }
  SUBCASE("kws_standalone off") {
    Harness h(true, false);  // [wake] kws_standalone = false: hits are read only when an utterance closes (the old behaviour)
    h.stt->texts = {""};
    Async<std::string> a([&] { return h.ears->wait_for_wake(); });
    quiet_call(h);
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    CHECK_FALSE(a.done.load());
    h.ears->close();
  }
}

TEST_CASE("kws pending: a hit older than 0.7 s becomes a ~2 s clip around it; hits inside an open utterance are left to it") {
  wake::KwsPending p;
  std::vector<float> f(512, 0.01f);
  int64_t fed = 0;
  auto feed = [&](int frames) {
    for (int i = 0; i < frames; ++i) {
      fed += 512;
      p.frame(f.data(), f.size(), fed);
    }
  };
  feed(100);  // 3.2 s
  wake::KwsHit h;
  h.keyword = "MAX";
  h.end_sample = fed;
  p.add({h});
  CHECK(p.has_hits());
  feed(10);
  CHECK_FALSE(p.mature(fed, false).has_value());  // too young
  feed(20);
  CHECK_FALSE(p.mature(fed, true).has_value());   // the voice detector is open: the utterance takes it
  const auto c = p.mature(fed, false);
  REQUIRE(c.has_value());
  CHECK(c->samples.size() == doctest::Approx(32000).epsilon(0.02));
  CHECK(c->hit.offset_s == doctest::Approx(1.3).epsilon(0.01));
  CHECK(c->span_end - c->span_begin == doctest::Approx(12800).epsilon(0.01));
  CHECK_FALSE(p.has_hits());
  // an utterance that closes takes the hits from its start on, and the rest is forgotten
  h.end_sample = fed + 1000;
  p.add({h});
  CHECK(p.take_since(fed + 2000).empty());
  CHECK_FALSE(p.has_hits());
  p.add({h});
  p.clear();
  CHECK_FALSE(p.has_hits());
}

TEST_CASE("ears + kws: under media the chunk's transcript is the film's, but the clip around the hit says Max: second look wakes him") {
  Harness h;
  h.mic->set_media_db_for_test(-30.0);
  h.stt->texts = {"", "Max"};  // the 4 s chunk (nothing readable), then the ~2 s clip around the hit
  h.kws->arm("MAX");
  Async<std::string> a([&] { return h.ears->wait_for_wake(); });
  h.frames(0.5f, 130);
  const bool woke = wait_until([&] { return a.done.load(); });
  if (!woke) h.ears->close();
  REQUIRE(woke);
  CHECK(a.error.empty());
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
