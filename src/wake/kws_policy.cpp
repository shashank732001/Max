#include "wake/kws.hpp"

#include <algorithm>
#include <sstream>

#include "core/text.hpp"
#include "core/util.hpp"
#include "wake/wake.hpp"

namespace max::wake {

// Words Moonshine writes for a lone, spoken "Max" ("Months", "Match" in the owner's log; "mats" / "mets" / "amex" / "amx" are the matcher's own
// short aliases) and that are not ordinary words anyone says on their own.  "Mac", "Marks", "Maximum", "Mix", "Mask" are deliberately not here:
// the owner says them too, and the matcher keeps them out of the wake phrase.
const std::vector<std::string> kDefaultKwsConfusion = {"months", "month", "match", "mats", "mets", "mass", "macs", "amex", "amx", "mex", "maths", "mags"};
// Real words that sound near enough to "Max" for the spotter to fire: a hit on them never counts as a call on its own.
const std::vector<std::string> kDefaultKwsRealWords = {"mac", "mark", "marks", "marked", "maximum", "maxine", "maxwell", "maxim", "matt", "mask", "mix", "makes", "facts",
                                                       "taxes", "tax", "wax", "back", "backs", "next", "relax", "mike", "mack",
                                                       // what a TV says all evening: never a one-word call
                                                       "thanks", "thank", "you", "okay", "oh", "yeah", "yes", "well", "so", "now"};

namespace {
std::vector<std::string> words_of(const std::string& text) {
  std::vector<std::string> out;
  std::istringstream in(normalize(text));
  for (std::string w; in >> w;) out.push_back(w);
  return out;
}

bool has_run(const std::vector<std::string>& w, std::initializer_list<const char*> run) {
  const size_t n = run.size();
  if (w.size() < n) return false;
  for (size_t i = 0; i + n <= w.size(); ++i) {
    size_t k = 0;
    for (const char* r : run) {
      if (w[i + k] != r) break;
      ++k;
    }
    if (k == n) return true;
  }
  return false;
}
}  // namespace

namespace {
bool in_list(const std::vector<std::string>& l, const std::string& w) { return std::find(l.begin(), l.end(), w) != l.end(); }
bool literal_name(const std::string& w) { return w == "max" || w == "maxx" || w == "maks"; }
// "Maxwell", "Maxine", "Maxbank", "Maxify": a longer word that starts with the name is somebody or something else.
bool max_prefixed(const std::string& w) { return w.size() > 3 && w.rfind("max", 0) == 0 && !literal_name(w); }
}  // namespace

bool kws_rejected_phrase(const std::string& transcript) {
  const auto w = words_of(transcript);
  if (w.size() < 2) return false;
  return has_run(w, {"at", "max"}) || has_run(w, {"max", "volume"}) || has_run(w, {"max", "payne"}) || has_run(w, {"a", "max", "of"}) ||
         has_run(w, {"max", "out"}) || has_run(w, {"to", "the", "max"}) || has_run(w, {"max", "speed"}) || has_run(w, {"max", "level"}) ||
         has_run(w, {"max", "capacity"}) || has_run(w, {"max", "brightness"}) || has_run(w, {"max", "power"}) || has_run(w, {"max", "setting"}) ||
         has_run(w, {"mad", "max"}) || has_run(w, {"max", "temperature"}) || has_run(w, {"maxed", "out"}) || has_run(w, {"max", "value"});
}

bool kws_enabled(const nlohmann::json& cfg) {
  if (cfg.is_object() && cfg.contains("wake") && cfg["wake"].is_object()) {
    const auto& w = cfg["wake"];
    if (w.contains("kws") && w["kws"].is_boolean()) return w["kws"].get<bool>();
  }
  return kDefaultKwsEnabled;
}

KwsPolicy KwsPolicy::from_config(const nlohmann::json& cfg) {
  KwsPolicy p;
  nlohmann::json wake = nlohmann::json::object();
  if (cfg.is_object() && cfg.contains("wake") && cfg["wake"].is_object()) wake = cfg["wake"];
  if (wake.contains("kws_mode") && wake["kws_mode"].is_string()) p.corroborate = wake["kws_mode"].get<std::string>() != "direct";
  auto num = [&](const char* k, double d) { return wake.contains(k) && wake[k].is_number() ? wake[k].get<double>() : d; };
  p.short_ms = num("kws_short_ms", p.short_ms);
  p.short_words = static_cast<int>(num("kws_short_words", p.short_words));
  p.near_miss_score = num("kws_near_miss_score", p.near_miss_score);
  if (wake.contains("kws_media_relax") && wake["kws_media_relax"].is_boolean()) p.media_relax = wake["kws_media_relax"].get<bool>();
  p.bare_max_offset_s = num("kws_bare_offset_s", p.bare_max_offset_s);
  if (wake.contains("kws_real_words") && wake["kws_real_words"].is_array()) {
    p.real_words.clear();
    for (const auto& c : wake["kws_real_words"])
      if (c.is_string()) p.real_words.push_back(narrow(text::lower(widen(c.get<std::string>()))));
  }
  if (wake.contains("kws_confusion") && wake["kws_confusion"].is_array()) {
    p.confusion.clear();
    for (const auto& c : wake["kws_confusion"])
      if (c.is_string()) p.confusion.push_back(narrow(text::lower(widen(c.get<std::string>()))));
  }
  return p;
}

const KwsHit* kws_best_hit(const std::vector<KwsHit>& hits) {
  const KwsHit* best = nullptr;
  for (const auto& h : hits) {
    const bool greet = h.keyword != "MAX";
    if (!best || (greet && best->keyword == "MAX")) best = &h;
  }
  return best;
}

bool repeat_call_allowed(const RepeatCall& r, double media_min_score) {
  if (!r.media) return true;
  return (r.kws_now || r.kws_prev) && std::max(r.score_now, r.score_prev) >= media_min_score;
}

KwsDecision kws_decide(const KwsPolicy& p, const KwsHit& hit, const std::string& transcript, double speech_s, double best_score, bool media) {
  KwsDecision d;
  const bool greeting = hit.keyword != "MAX";
  const int kw_words = greeting ? 2 : 1;
  const auto w = words_of(transcript);
  if (greeting) {
    d.wake = true;
    d.strip_words = kw_words;
    d.why = "greeting";
    return d;
  }
  if (!p.corroborate) {
    d.wake = true;
    d.strip_words = hit.offset_s <= p.bare_max_offset_s ? kw_words : 0;
    d.why = "direct";
    return d;
  }
  if (kws_rejected_phrase(transcript)) {
    d.why = "rejected phrase";
    return d;
  }
  // 2026-12-01 22:44 / 23:55: the spotter alone (empty transcript, hit at -0.29 s / +1.92 s) woke him under a film.  Genuine media wakes all had a
  // transcript wake score >= 86: while speakers play the transcript must be near the name too, and the hit must lie inside the burst.
  if (media && hit.offset_s < 0) {
    d.why = "media hit before the burst";
    return d;
  }
  if (media && best_score < p.near_miss_score) {
    d.why = "media, transcript too far from the name";
    return d;
  }
  const bool relax = media && p.media_relax;
  const bool late = hit.offset_s > p.bare_max_offset_s;
  const bool is_short = speech_s * 1000.0 <= p.short_ms && static_cast<int>(w.size()) <= p.short_words;
  // A transcript that says "Max" inside a sentence is the matcher's to judge ("Max is a good dog", "Max Payne"): a rejection there stands.
  bool named = false, real = false, all_confusion = !w.empty();
  for (const auto& x : w) {
    named = named || literal_name(x) || max_prefixed(x);
    real = real || in_list(p.real_words, x) || max_prefixed(x);
    all_confusion = all_confusion && in_list(p.confusion, x);
  }
  if (named && w.size() >= 2) {
    d.why = "transcript names Max in a sentence";
    return d;
  }
  if (late && !relax) {
    d.why = "bare name late in the burst";
    return d;
  }
  // A media chunk (3-4 s) is never "short" and the cut is arbitrary: an empty or non-sentence transcript leaves the spotter as the evidence.
  if (relax && w.empty()) d.why = "media chunk, empty transcript";
  else if (relax && all_confusion) d.why = "media chunk, confusion word";
  else if (relax && static_cast<int>(w.size()) <= p.short_words && !real && best_score >= p.near_miss_score) d.why = "media chunk, near miss";
  else if (w.empty() && speech_s * 1000.0 <= p.short_ms) d.why = "short burst, empty transcript";
  else if (is_short && all_confusion) d.why = "short burst, confusion word";
  else if (is_short && !real && best_score >= p.near_miss_score) d.why = "short burst, near miss";
  else if (!is_short && !w.empty() && in_list(p.confusion, w.front())) d.why = "confusion word first";
  else {
    d.why = real && is_short ? "real word" : "no corroboration";
    return d;
  }
  d.wake = true;
  // The keyword is the first thing said: its words lead the transcript (as "Max" or as a mishearing).
  d.strip_words = late ? 0 : std::min<int>(kw_words, static_cast<int>(w.size()));
  return d;
}

}  // namespace max::wake
