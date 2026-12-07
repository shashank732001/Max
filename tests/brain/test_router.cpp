#include <doctest/doctest.h>

#include "brain/router.hpp"

using namespace max::brain;

namespace {
struct Case {
  const char* text;
  Tier want;
};
}  // namespace

TEST_CASE("router: fresh utterances land on the right tier") {
  const Case cases[] = {
      {"open Chrome", Tier::Light},
      {"what time is it", Tier::Light},
      {"turn the volume down", Tier::Light},
      {"how tall is Mount Everest", Tier::Light},
      {"thanks Max", Tier::Light},
      {"play some jazz", Tier::Light},
      {"create a file called notes dot txt on my desktop", Tier::Light},
      {"rename old notes to new notes", Tier::Light},
      {"list the files in my documents folder", Tier::Light},
      {"open calculator", Tier::Light},
      {"open notepad and then close it", Tier::Light},
      {"copy this folder to the desktop", Tier::Light},
      {"open calculator and notepad", Tier::Light},
      {"explain how a hash map works", Tier::Standard},
      {"who wrote Hamlet", Tier::Light},
      {"I want to know why the sky is blue", Tier::Standard},
      {"how does a fridge work", Tier::Standard},
      {"write an email to my landlord about the broken heater", Tier::Standard},
      {"fix the bug in my python script", Tier::Standard},
      {"open the downloads folder and then rename the newest file to invoice", Tier::Standard},
      {"summarize this page for me", Tier::Standard},
      {"find my tax documents, copy them to a new folder, and zip it", Tier::Standard},
      {"do some research on the best laptops for video editing", Tier::Deep},
      {"give me a deep dive on how transformers work", Tier::Deep},
      {"analyse this thoroughly and tell me what is wrong with the design", Tier::Deep},
      {"compare these two frameworks in detail", Tier::Deep},
      {"investigate why my laptop is slow", Tier::Deep},
      {"I need a comprehensive overview of the options", Tier::Deep},
      {"use Opus for this", Tier::Deep},
      {"use Sonnet for this one", Tier::Standard},
      {"quick answer, what is the capital of France", Tier::Light},
      {"quick answer: explain quantum entanglement in depth", Tier::Light},
      {"explain how a hash map works briefly", Tier::Light},
      {"in one sentence, research the history of tea", Tier::Light},
      {"play Opus by Eric Prydz", Tier::Light},
      {"[It is now Friday 1 May.]\nopen notepad", Tier::Light},
      {"[Earlier fragments of this request were cut off and are superseded: ignore them.]\nresearch the history of tea", Tier::Deep},
  };
  for (const auto& c : cases) {
    CAPTURE(c.text);
    CHECK(route_tier(c.text, Tier::Light, false).tier == c.want);
  }
}

TEST_CASE("router: a long multi-part request is standard, not deep") {
  std::string t;
  for (int i = 0; i < 12; ++i) t += "first part of the question number " + std::to_string(i) + ", ";
  CHECK(route_tier(t, Tier::Light, false).tier == Tier::Standard);
}

TEST_CASE("router: a long plain request without a depth cue is standard") {
  const std::string t =
      "I was just sitting in the kitchen this morning looking out at the garden where the old apple tree still stands, "
      "and honestly it made me happy to see the birds come back after such a cold winter, so maybe we can get some seed "
      "for the window that faces south later on today if the shop is open";
  CHECK(route_tier(t, Tier::Light, false).tier == Tier::Standard);
}

TEST_CASE("router: a long request with a depth cue is deep") {
  const std::string t =
      "I was just sitting in the kitchen this morning looking out at the garden where the old apple tree still stands, "
      "and I want you to do some research on why those birds come back after such a cold winter, so maybe we can get "
      "some seed for the window that faces south later on today if the shop is open";
  CHECK(route_tier(t, Tier::Light, false).tier == Tier::Deep);
}

TEST_CASE("router: follow-ups stay on the tier of the topic unless they are a trivial command") {
  CHECK(route_tier("and what about the second one", Tier::Deep, true).tier == Tier::Deep);
  CHECK(route_tier("and what about the second one", Tier::Standard, true).tier == Tier::Standard);
  CHECK(route_tier("why is that", Tier::Deep, true).tier == Tier::Deep);
  CHECK(route_tier("thanks", Tier::Deep, true).tier == Tier::Light);
  CHECK(route_tier("volume up", Tier::Standard, true).tier == Tier::Light);
  CHECK(route_tier("stop", Tier::Deep, true).tier == Tier::Light);
  // not a follow-up (a new exchange): back to what the text itself says
  CHECK(route_tier("what is the capital of Peru", Tier::Deep, false).tier == Tier::Light);
  // an explicit cue beats stickiness, both ways
  CHECK(route_tier("quick answer please", Tier::Deep, true).tier == Tier::Light);
  CHECK(route_tier("use opus for this", Tier::Light, true).tier == Tier::Deep);
}

TEST_CASE("router: think harder goes one level up") {
  CHECK(route_tier("think harder", Tier::Light, true).tier == Tier::Standard);
  CHECK(route_tier("think harder about it", Tier::Standard, true).tier == Tier::Deep);
  CHECK(route_tier("think harder", Tier::Deep, true).tier == Tier::Deep);
}

TEST_CASE("router: tier names") {
  CHECK(std::string(tier_name(Tier::Deep)) == "deep");
  CHECK(parse_tier("Opus") == Tier::Deep);
  CHECK(parse_tier("standard") == Tier::Standard);
  CHECK_FALSE(parse_tier("fast").has_value());
}

TEST_CASE("router: a brevity cue sets the quick flag and beats depth cues") {
  for (const char* t : {"quick answer: explain quantum entanglement in depth", "briefly, how does a hash map work", "explain DNS in one sentence",
                        "give me the short answer on tea research"}) {
    CAPTURE(t);
    const auto d = route_tier(t, Tier::Deep, true);
    CHECK(d.tier == Tier::Light);
    CHECK(d.quick);
  }
  CHECK_FALSE(route_tier("do some research on tea", Tier::Light, false).quick);
  CHECK_FALSE(route_tier("open notepad", Tier::Light, false).quick);
}

TEST_CASE("router: stickiness only applies to a follow-up about the same topic") {
  // unrelated trivial question right after a deep answer re-routes from scratch
  CHECK(route_tier("what is Japan's capital in Spanish", Tier::Deep, true).tier == Tier::Light);
  CHECK(route_tier("how tall is Mount Everest", Tier::Deep, true).tier == Tier::Light);
  CHECK(route_tier("who wrote Hamlet", Tier::Standard, true).tier == Tier::Light);
  // continuations and pronouns keep the tier
  CHECK(route_tier("tell me more", Tier::Deep, true).tier == Tier::Deep);
  CHECK(route_tier("why", Tier::Deep, true).tier == Tier::Deep);
  CHECK(route_tier("is that right", Tier::Deep, true).tier == Tier::Deep);
  CHECK(route_tier("what about the first one", Tier::Standard, true).tier == Tier::Standard);
  CHECK(route_tier("go deeper on that", Tier::Deep, true).tier == Tier::Deep);
}
