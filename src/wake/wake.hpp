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
inline constexpr double kDefaultThreshold = 88.0;
inline constexpr int kDefaultMaxLeadWords = 1;
inline constexpr int kDefaultTrailingMaxWords = 8;

struct WakeMatch {
  bool matched = false;
  std::string remainder;  // UTF-8
  int words = 0;
  bool trailing = false;
};

struct WakeMatcher {
  std::vector<std::string> aliases = kDefaultAliases;
  double threshold = kDefaultThreshold;
  int max_lead_words = kDefaultMaxLeadWords;
  std::vector<std::string> names = kDefaultNames;
  int trailing_max_words = kDefaultTrailingMaxWords;
  std::vector<std::string> strict_aliases = kDefaultStrictAliases;

  /// From the config's [wake] section (same rules as WakeMatcher.from_config in Python).
  static WakeMatcher from_config(const nlohmann::json& cfg);
  WakeMatch match(std::string_view transcript) const;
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
