// maxwake: wake-phrase matching, a port of the matching half of maxbot/wake.py (names, greetings, fuzzy score).
#pragma once
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

namespace max::wake {

extern const std::vector<std::string> kDefaultAliases;
extern const std::vector<std::string> kDefaultNames;
extern const std::vector<std::string> kDefaultStrictAliases;  // noisy-room mis-hearings of "Hey Max", exact match only
extern const std::vector<std::string> kDefaultShortAliases;  // lone-word mis-hearings of "Max"; only for a short idle clip
inline constexpr double kDefaultThreshold = 88.0;
inline constexpr double kDefaultShortMaxMs = 1200.0;
inline constexpr int kDefaultShortMaxWords = 2;
inline constexpr int kDefaultMaxLeadWords = 1;
inline constexpr int kDefaultTrailingMaxWords = 8;
inline constexpr double kDefaultNearMissScore = 40.0;
inline constexpr double kDefaultRepeatWindowS = 10.0;

struct WakeMatch {
  bool matched = false;
  std::string remainder;  // UTF-8
  int words = 0;
  bool trailing = false;
  // Diagnostics (WakeMatcher::match fills them): the best fuzzy score of any greeting / name window, the alias it was against, and how a
  // match was made ("alias", "strict alias", "name", "trailing name", "short alias").
  double best_score = 0;
  std::string best_alias;
  std::string via;
};

struct WakeMatcher {
  std::vector<std::string> aliases = kDefaultAliases;
  double threshold = kDefaultThreshold;
  int max_lead_words = kDefaultMaxLeadWords;
  std::vector<std::string> names = kDefaultNames;
  int trailing_max_words = kDefaultTrailingMaxWords;
  std::vector<std::string> strict_aliases = kDefaultStrictAliases;
  std::vector<std::string> short_aliases = kDefaultShortAliases;  // single words; [] = off
  double short_max_ms = kDefaultShortMaxMs;
  int short_max_words = kDefaultShortMaxWords;
  bool name_anywhere = true;        // [wake] name_anywhere: "Thanks, Max. Open Chrome", "so hey Max what time is it" (the two-argument match)
  double near_miss_score = 40.0;    // [wake] repeat_min_score: a short clip this close to the name counts toward a repeated call
  bool repeat_wake = true;          // [wake] repeat_wake: two short near-misses in repeat_window_s = "Max, Max" the transcriber could not read
  double repeat_window_s = 10.0;    // [wake] repeat_window_s

  /// From the config's [wake] section (same rules as WakeMatcher.from_config in Python).
  static WakeMatcher from_config(const nlohmann::json& cfg);
  /// The plain matcher (the Python behaviour, pinned by the exported corpus).
  WakeMatch match(std::string_view transcript) const;
  /// What the ears use: also drops a repeated name ("Max, Max" / "Hey Max Max" is one call, the remainder is what follows), and with
  /// the length of the speech (seconds) of the clip the transcript came from: a short clip (<= short_max_ms) of at most
  /// short_max_words words that are all short_aliases ("mac", "marks", ...) is a bare "Max" the transcriber misheard.  speech_s <= 0 =
  /// unknown: no short rule.  Longer sentences keep the strict rules ("at max volume", "Max Payne" stay rejected).
  WakeMatch match(std::string_view transcript, double speech_s) const;
  /// A short idle clip (<= short_max_ms of speech, <= short_max_words words) that did not match but whose first words score at least
  /// near_miss_score against the name ("Match", "Months" for "Max"): evidence for a repeated call, see Ears::wait_for_wake.
  bool is_short_near_miss(const WakeMatch& m, std::string_view transcript, double speech_s) const;
};

/// Lowercase, drop punctuation/apostrophes, collapse whitespace.
std::string normalize(std::string_view text);

/// rapidfuzz fuzz.ratio: 100 * (1 - Indel distance / (len a + len b)).
double fuzzy_ratio(std::wstring_view a, std::wstring_view b);

WakeMatch match_wake_detail(std::string_view transcript, const std::vector<std::string>& aliases = kDefaultAliases,
                            double threshold = kDefaultThreshold, int max_lead_words = kDefaultMaxLeadWords,
                            const std::vector<std::string>& names = kDefaultNames,
                            int trailing_max_words = kDefaultTrailingMaxWords,
                            const std::vector<std::string>& strict_aliases = kDefaultStrictAliases);

/// True if the text stops on a word that normally continues ("open", "to", "and", ...).
bool ends_with_dangling_word(std::string_view text, const std::vector<std::string>& extra = {});

enum class Completeness { Unfinished, Neutral, Complete };
/// How finished a request looks (the text after the wake phrase), for the adaptive end-of-utterance silence.  Complete: at least two
/// words (or a bare yes/no/stop), opens like a question, command or confirmation, and does not stop on a word that continues
/// ("and", "to", "the", "in", "um", ...).  Unfinished: stops on such a word or on a comma/colon/ellipsis.  Neutral: anything else.
Completeness utterance_completeness(std::string_view text);

/// Drop the first n words (used when only the wake model matched).
std::string strip_leading_words(std::string_view text, int n);

}  // namespace max::wake
