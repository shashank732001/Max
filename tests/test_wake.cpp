#include <doctest/doctest.h>

#include <map>

#include <nlohmann/json.hpp>

#include "testutil.hpp"
#include "wake/wake.hpp"

using namespace max::wake;

namespace {
WakeMatcher matcher_for(const nlohmann::json& params) {
  nlohmann::json cfg = {{"wake", params}};
  WakeMatcher m = WakeMatcher::from_config(cfg);
  m.strict_aliases.clear();  // the exported corpus predates the noisy-room aliases
  return m;
}
}  // namespace

TEST_CASE("wake: 100% agreement with the Python matcher on the exported corpus") {
  auto corpus = maxtest::load_json(maxtest::source_dir() / "tests/corpus/wake_corpus.json");
  std::map<std::string, WakeMatcher> matchers;
  for (auto it = corpus["params"].begin(); it != corpus["params"].end(); ++it) matchers.emplace(it.key(), matcher_for(*it));
  size_t total = 0, bad = 0, matched = 0;
  for (const auto& c : corpus["cases"]) {
    const std::string text = c["text"];
    auto m = matchers.at(c["p"].get<std::string>()).match(text);
    ++total;
    matched += m.matched ? 1 : 0;
    const bool same = m.matched == c["matched"].get<bool>() && m.remainder == c["remainder"].get<std::string>() &&
                      m.words == c["words"].get<int>() && m.trailing == c["trailing"].get<bool>();
    if (!same) {
      ++bad;
      if (bad <= 10)
        MESSAGE("MISMATCH [" << c["p"].get<std::string>() << "] '" << text << "' python: matched=" << c["matched"] << " rest='"
                             << c["remainder"].get<std::string>() << "' words=" << c["words"] << " trailing=" << c["trailing"]
                             << " | c++: matched=" << m.matched << " rest='" << m.remainder << "' words=" << m.words
                             << " trailing=" << m.trailing);
    }
  }
  MESSAGE("wake corpus: " << total << " cases (" << matched << " matched), " << bad << " mismatches");
  CHECK(total >= 15000);
  CHECK(bad == 0);
}

TEST_CASE("wake: normalize, strip_leading_words, ends_with_dangling_word, fuzzy ratio match Python") {
  auto corpus = maxtest::load_json(maxtest::source_dir() / "tests/corpus/wake_corpus.json");
  for (const auto& c : corpus["normalize"]) CHECK(normalize(c["text"].get<std::string>()) == c["out"].get<std::string>());
  for (const auto& c : corpus["strip_leading"])
    CHECK(strip_leading_words(c["text"].get<std::string>(), c["n"].get<int>()) == c["out"].get<std::string>());
  for (const auto& c : corpus["dangling"]) CHECK(ends_with_dangling_word(c["text"].get<std::string>()) == c["out"].get<bool>());
  for (const auto& c : corpus["dangling_extra"])
    CHECK(ends_with_dangling_word(c["text"].get<std::string>(), c["extra"].get<std::vector<std::string>>()) == c["out"].get<bool>());
  for (const auto& c : corpus["fuzzy"]) {
    CAPTURE(c["a"].get<std::string>());
    CHECK(fuzzy_ratio(max::widen(c["a"].get<std::string>()), max::widen(c["b"].get<std::string>())) == doctest::Approx(c["out"].get<double>()).epsilon(1e-12));
  }
}

TEST_CASE("wake: the behaviours documented by the Python tests") {
  CHECK(match_wake_detail("hey max").matched);
  CHECK(match_wake_detail("Hey Max, what's the weather?").remainder == "what's the weather?");
  CHECK_FALSE(match_wake_detail("hey maxine").matched);
  CHECK_FALSE(match_wake_detail("Max is a good dog").matched);
  CHECK(match_wake_detail("what time is it, Max?").trailing);
  CHECK(match_wake_detail("what time is it, Max?").remainder == "what time is it");
  CHECK_FALSE(match_wake_detail("it is at the max").matched);
  CHECK(match_wake_detail("what is that, Max").matched);
  CHECK_FALSE(WakeMatcher::from_config(nlohmann::json{{"wake", {{"names", nlohmann::json::array()}}}}).match("Max, open Chrome").matched);
  CHECK_FALSE(WakeMatcher::from_config(nlohmann::json{{"wake", {{"aliases", {"hey jarvis"}}}}}).match("Max, open Chrome").matched);
  CHECK(WakeMatcher::from_config(nlohmann::json{{"wake", {{"aliases", {"hey jarvis"}}, {"names", {"jarvis"}}}}}).match("Jarvis, lights").remainder == "lights");
  CHECK(strip_leading_words("Hey, Max. Turn it on", 2) == "Turn it on");
  CHECK(strip_leading_words("hey max", 2).empty());
  CHECK(normalize("Hey, Max's  Mac!") == "hey maxs mac");
  CHECK(ends_with_dangling_word("Max, open the"));
  CHECK_FALSE(ends_with_dangling_word("turn it up"));
}

TEST_CASE("wake: Moonshine mis-hearings of 'Hey Max' in noise still wake, ordinary sentences do not") {
  CHECK(match_wake_detail("A Max open notepad").remainder == "open notepad");
  CHECK(match_wake_detail("Amax, what time is it?").remainder == "what time is it?");
  CHECK(match_wake_detail("Amax").matched);
  CHECK(match_wake_detail("Hey mask, what time is it?").remainder == "what time is it?");
  CHECK_FALSE(match_wake_detail("At max volume play some music").matched);
  CHECK_FALSE(match_wake_detail("okay mas are you there").matched);
  CHECK_FALSE(WakeMatcher::from_config(nlohmann::json{{"wake", {{"aliases", {"hey jarvis"}}}}}).match("Amax, hello").matched);
  CHECK(match_wake_detail("Okay, mask, play some music.").remainder == "play some music.");
  // "a max" is the greeting only at the very start of the utterance
  CHECK_FALSE(match_wake_detail("set a max of five items").matched);
  CHECK_FALSE(match_wake_detail("what is a max value").matched);
  CHECK_FALSE(match_wake_detail("the mask is on the table next to the maps").matched);
  CHECK_FALSE(match_wake_detail("I think the macs at work are faster").matched);
  // "Max Payne" as Moonshine spells it is the game, not a call
  CHECK_FALSE(match_wake_detail("Max pane is a great game").matched);
  CHECK_FALSE(match_wake_detail("Max pain is a great game").matched);
  CHECK_FALSE(match_wake_detail("Max paint is a great game.").matched);
  CHECK(match_wake_detail("Max, pain relief tips").matched);  // an explicit vocative comma still calls him
}
