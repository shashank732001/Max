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

TEST_CASE("wake: utterance_completeness (adaptive end-of-utterance silence)") {
  using C = Completeness;
  // finished requests
  CHECK(utterance_completeness("What's on my calendar tomorrow?") == C::Complete);
  CHECK(utterance_completeness("what time is it") == C::Complete);
  CHECK(utterance_completeness("Set the volume to 30%.") == C::Complete);
  CHECK(utterance_completeness("Open YouTube and play lo-fi music.") == C::Complete);
  CHECK(utterance_completeness("And tomorrow?") == C::Complete);
  CHECK(utterance_completeness("Yes.") == C::Complete);
  CHECK(utterance_completeness("no, cancel that") == C::Complete);
  // stops on a word that continues, or on a comma
  CHECK(utterance_completeness("Open YouTube and") == C::Unfinished);
  CHECK(utterance_completeness("What is the capital of") == C::Unfinished);
  CHECK(utterance_completeness("remind me to") == C::Unfinished);
  CHECK(utterance_completeness("what time is it in") == C::Unfinished);
  CHECK(utterance_completeness("I want to, um") == C::Unfinished);
  CHECK(utterance_completeness("Well,") == C::Unfinished);
  CHECK(utterance_completeness("tell me about...") == C::Unfinished);
  // not a recognisable request form: the normal silence applies
  CHECK(utterance_completeness("") == C::Neutral);
  CHECK(utterance_completeness("lo-fi music") == C::Neutral);
  CHECK(utterance_completeness("Tomorrow.") == C::Neutral);
  CHECK(utterance_completeness("the weather forecast for tomorrow") == C::Neutral);
}

TEST_CASE("wake: more noisy-room mis-hearings of 'Hey Max' wake him, ordinary speech with the same words does not") {
  CHECK(match_wake_detail("A mask set the volume to 30%.").matched);
  CHECK(match_wake_detail("Paymax, turn the brightness up.").matched);
  CHECK(match_wake_detail("Kmax open notepad").matched);
  CHECK_FALSE(match_wake_detail("I wore a mask to the shop").matched);
  CHECK_FALSE(match_wake_detail("Please pay max attention to this").matched);
  CHECK_FALSE(match_wake_detail("At max volume it distorts").matched);
}

TEST_CASE("wake: 'Max, Max' and 'Hey Max Max' are one call; the second name is not a command") {
  const WakeMatcher m;
  for (const char* t : {"Max, Max", "max max", "Max! Max!", "Hey Max Max", "Hey Max, Max?"}) {
    const auto r = m.match(t, -1.0);
    INFO(t);
    CHECK(r.matched);
    CHECK(r.remainder.empty());
  }
  const auto r = m.match("Max, max, open Chrome", -1.0);
  CHECK(r.matched);
  CHECK(r.remainder == "open Chrome");
  CHECK(m.match("Hey Max Max, what time is it", -1.0).remainder == "what time is it");
  CHECK(m.match("Max, open Chrome", -1.0).remainder == "open Chrome");        // unchanged
  CHECK(m.match("Max Payne is a game", -1.0).matched == false);               // unchanged
  CHECK(m.match("Max Max Payne", -1.0).remainder == "Max Payne");             // the second Max belongs to the game
  CHECK(m.match("Max, Max").remainder == "Max");                              // the plain matcher is the Python one
}

TEST_CASE("wake: a short clip of lone-word mis-hearings of 'Max' wakes him; sentences and longer clips do not") {
  const WakeMatcher m;
  // short clip (speech 0.3-1.2 s), one or two words, all of them known mis-hearings
  for (const char* t : {"Mets", "mets.", "Amex", "Mats", "Mets mats", "Amx"}) {
    const auto r = m.match(t, 0.35);
    INFO(t);
    CHECK(r.matched);
    CHECK(r.via == "short alias");
    CHECK(r.remainder.empty());
  }
  // without the clip length (or with a long clip) the strict rules stay
  CHECK_FALSE(m.match("Mets").matched);
  CHECK_FALSE(m.match("Mets", 0.0).matched);
  CHECK_FALSE(m.match("Mets", 2.5).matched);
  // words people say alone, and sentences
  for (const char* t : {"Next", "Thanks", "Match", "Mask", "Marks", "Matt", "Yes", "Mac", "Mac and cheese", "at max volume", "my Mac is slow", "Max Payne",
                        "set a max of 5", "Mets Mets Mets"}) {
    INFO(t);
    CHECK_FALSE(m.match(t, 0.4).matched);
  }
  // the real matches still say how they matched; the score is there for the log
  const auto hey = m.match("Hey Max, open Chrome", 2.0);
  CHECK(hey.matched);
  CHECK(hey.via == "alias");
  CHECK(hey.best_score == doctest::Approx(100.0));
  CHECK(m.match("Max, open Chrome", 2.0).via == "name");
  const auto near = m.match("Hey Maxim", 0.5);
  CHECK_FALSE(near.matched);
  CHECK(near.best_score > 80.0);
  CHECK(near.best_alias == "hey max");
  // configurable / switched off
  nlohmann::json cfg = {{"wake", {{"short_aliases", nlohmann::json::array({"marks"})}, {"short_max_ms", 800}, {"short_max_words", 1}}}};
  const auto custom = WakeMatcher::from_config(cfg);
  CHECK(custom.match("Marks", 0.5).matched);
  CHECK_FALSE(custom.match("Mac", 0.5).matched);
  CHECK_FALSE(custom.match("Marks", 0.9).matched);
  CHECK_FALSE(custom.match("Marks marks", 0.5).matched);
  CHECK_FALSE(WakeMatcher::from_config({{"wake", {{"short_aliases", nlohmann::json::array()}}}}).match("Mets", 0.5).matched);
}

TEST_CASE("wake: the name anywhere in the sentence (two-argument match, what the ears use)") {
  const WakeMatcher m = WakeMatcher::from_config(nlohmann::json::object());
  auto w = [&](const char* t) { return m.match(t, 3.0); };
  CHECK(w("Thanks Max! You can just close the cone now").matched);
  CHECK(w("Thanks Max! You can just close the cone now").remainder == "Thanks You can just close the cone now");
  CHECK(w("so hey Max what time is it").matched);
  CHECK(w("so hey Max what time is it").remainder == "what time is it");  // the greeting form already allowed one word before it
  CHECK(w("I was wondering, Max, what is the weather like").remainder == "I was wondering what is the weather like");
  CHECK(w("what is the weather like in London right now Max").matched);  // longer than the 8 words of the trailing form
  CHECK(w("what is the weather like in London right now Max").remainder == "what is the weather like in London right now");
  CHECK(w("what time is it, Max?").remainder == "what time is it");
  CHECK(w("Max what time is it").remainder == "what time is it");
  // still a noun, not a call
  CHECK_FALSE(w("set a max of five items please").matched);
  CHECK_FALSE(w("turn the volume to max please").matched);
  CHECK_FALSE(w("at max volume this thing is loud and really annoying").matched);
  CHECK_FALSE(w("I think mad max is a great movie and I like it").matched);
  CHECK_FALSE(w("tell me about the max payne game series please").matched);
  CHECK_FALSE(w("the speed is at the max and we cannot go faster").matched);
  CHECK_FALSE(w("my friend max said that he is coming later").matched);
  CHECK_FALSE(w("go and see max then come back here again").matched);  // no punctuation, no greeting: ambiguous
  // off by config, and the plain one-argument matcher (the Python corpus) is untouched
  const WakeMatcher off = WakeMatcher::from_config(nlohmann::json{{"wake", {{"name_anywhere", false}}}});
  CHECK_FALSE(off.match("Thanks Max! You can just close the cone now", 3.0).matched);
  CHECK_FALSE(m.match("Thanks Max! You can just close the cone now").matched);
}

TEST_CASE("wake: a short near-miss of the name counts toward a repeated call") {
  const WakeMatcher m = WakeMatcher::from_config(nlohmann::json::object());
  auto near = [&](const char* t, double speech_s) { return m.is_short_near_miss(m.match(t, speech_s), t, speech_s); };
  CHECK(near("Months", 0.5));   // the real 2026-11-15 log: "Max" heard as "Months" and "Match"
  CHECK(near("Match", 0.58));
  CHECK_FALSE(near("Nice", 0.45));          // nothing like the name
  CHECK_FALSE(near("Max", 0.5));            // matched: not a near miss
  CHECK_FALSE(near("Months", 2.5));         // not a short clip
  CHECK_FALSE(near("Months and years", 0.5));
  CHECK_FALSE(near("Months", 0.0));         // length unknown
  const WakeMatcher off = WakeMatcher::from_config(nlohmann::json{{"wake", {{"repeat_wake", false}}}});
  CHECK_FALSE(off.is_short_near_miss(off.match("Months", 0.5), "Months", 0.5));
}

TEST_CASE("wake: a short filler lead ('In Max', 'And Max', 'Um, Max', 'Oh, Max') is still a call; 'in max' inside a phrase is not") {
  const WakeMatcher m;
  for (const char* t : {"In Max", "In Max.", "And Max", "Um, Max", "Oh, Max", "In Max, what time is it"}) {
    INFO(t);
    CHECK(m.match(t, 0.8).matched);
  }
  CHECK(m.match("In Max, what time is it", 1.5).remainder == "what time is it");
  CHECK_FALSE(m.match("In Max Payne the bullet time is cool", 3.0).matched);
  CHECK_FALSE(m.match("In max volume mode it distorts", 3.0).matched);
  CHECK_FALSE(m.match("Put it in the box", 1.0).matched);
}
