// maxears: stop words and the conversation-mode fragment filter (same decisions as app.py).
#include <doctest/doctest.h>

#include "ears/fragments.hpp"

using namespace max::ears;

TEST_CASE("fragments: normalise keeps letters, digits and apostrophes and drops a leading wake phrase") {
  CHECK(normalise_heard("  Hey Max, STOP!! ") == "stop");
  CHECK(normalise_heard("Okay Max what\xE2\x80\x99s up") == "what's up");
  CHECK(normalise_heard("hey max ok max go") == "go");
  CHECK(normalise_heard("...") == "");
}

TEST_CASE("fragments: stop words, with or without please / Max around them") {
  for (const char* t : {"stop", "Stop.", "Max, stop", "wait", "hold on", "Hold on, Max", "please stop", "stop please", "hang on", "one sec",
                        "be quiet", "enough", "pause", "shush"})
    CHECK_MESSAGE(is_stop_word(t), t);
  for (const char* t : {"stop the music", "wait for me tomorrow", "what time is it", "", "stopwatch"})
    CHECK_MESSAGE(!is_stop_word(t), t);
}

TEST_CASE("fragments: side talk is noises and one- or two-word fragments that are not plausible replies") {
  for (const char* t : {"", "hmm", "uh um", "Mm-hm", "the cat", "nice weather", "oh"})
    CHECK_MESSAGE(is_side_talk(t), t);
  for (const char* t : {"yes", "no thanks", "why", "more", "Max", "hey max", "what is the weather like today", "tell me more please",
                        "open Chrome", "hmm Max"})
    CHECK_MESSAGE(!is_side_talk(t), t);
}

TEST_CASE("fragments: a bare name is the name with at most a greeting, nothing else") {
  const std::vector<std::string> names = {"max", "maxx", "maks"};
  CHECK(is_bare_name("Max.", names));
  CHECK(is_bare_name("Hey Max?", names));
  CHECK(is_bare_name("okay, max", names));
  CHECK(is_bare_name("maxx", names));
  CHECK_FALSE(is_bare_name("Max, tell me a joke.", names));
  CHECK_FALSE(is_bare_name("hey", names));
  CHECK_FALSE(is_bare_name("", names));
  CHECK_FALSE(is_bare_name("what time is it", names));
  CHECK_FALSE(is_bare_name("hey there max", names));
}

TEST_CASE("fragments: a short affirmative is a brief yes to Max's offer") {
  for (const char* t : {"yes", "Yeah, do that.", "sure go ahead", "yes please", "do it", "Okay."})
    CHECK_MESSAGE(is_short_affirmative(t), t);
  for (const char* t : {"", "no", "yes and then open the browser and search", "what time is it", "thanks", "hmm"})
    CHECK_MESSAGE(!is_short_affirmative(t), t);
}
