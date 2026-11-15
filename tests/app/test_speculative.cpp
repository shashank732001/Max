// maxapp: speculative turns.  The ears report a pause inside an utterance ("early"); the app starts the model on what was
// said so far.  Until the utterance is final nothing may run, be spoken, chime or be remembered.
#include <doctest/doctest.h>

#include "fakes.hpp"
#include "tts/voice.hpp"

using namespace maxtest;

namespace {
bool contains(const std::string& hay, const std::string& needle) { return hay.find(needle) != std::string::npos; }

// A brain whose reply asks for one tool first (as "open YouTube" would), then confirms briefly.
void tool_then_done(Rig& r) {
  r.brain->reply = [b = r.brain.get()](const std::string&) {
    const bool ran = b->try_tool();
    return std::vector<std::string>{ran ? "Done." : "Held."};
  };
}
}  // namespace

TEST_CASE("speculative: the early text starts the model; nothing runs, is spoken or remembered until the utterance is final") {
  Rig r;
  tool_then_done(r);
  r.ears->wakes = {"open youtube and play lo-fi"};
  r.ears->early_scripts = {"open youtube and play lo-fi"};
  r.ears->early_gap_ms = 500;  // the owner is still "inside" the silence window
  r.start();
  // the model has the prompt before the ears have returned the final text ...
  REQUIRE(wait_until([&] { return r.brain->asked_copy().size() == 1; }));
  sleep_ms(120);
  // ... but during speculation: no tool ran, nothing was said, no chime, no memory entry, no turn announced
  CHECK(r.brain->tools_run == 0);
  CHECK(r.voice->texts().empty());
  CHECK(r.voice->chimes.empty());
  CHECK(r.memory->lines_copy().empty());
  CHECK(r.begin_turns == 0);
  CHECK_FALSE(r.saw_state_after("thinking", 0));
  CHECK_FALSE(r.saw_state_after("speaking", 0));
  // final text equals the early text: the speculative turn is the real one; the held tool now goes on
  REQUIRE(wait_until([&] { return r.voice->texts().size() == 1; }));
  CHECK(r.voice->texts()[0] == "Done.");
  CHECK(r.brain->tools_run == 1);
  CHECK(r.brain->tools_denied == 0);
  CHECK(r.brain->asked_copy().size() == 1);  // one model turn, not two
  CHECK(contains(r.brain->asked_copy()[0], "open youtube and play lo-fi"));
  CHECK_FALSE(contains(r.brain->asked_copy()[0], "superseded"));
  CHECK(r.begin_turns == 1);
  REQUIRE(wait_until([&] { return r.memory->lines_copy().size() == 1; }));
  CHECK(r.memory->lines_copy()[0] == "asked: open youtube and play lo-fi | max: Done.");
}

TEST_CASE("speculative: more speech after the pause cancels the speculative turn; the complete utterance starts a fresh one") {
  Rig r;
  tool_then_done(r);
  r.ears->wakes = {"open youtube and play lo-fi"};
  r.ears->early_scripts = {"open youtube"};
  r.start();
  REQUIRE(wait_until([&] { return r.voice->texts().size() == 1; }));
  REQUIRE(wait_until([&] { return r.memory->lines_copy().size() == 1; }));
  const auto asked = r.brain->asked_copy();
  REQUIRE(asked.size() == 2);
  CHECK(asked[0] == "open youtube");  // the speculative prompt
  CHECK(contains(asked[1], "superseded"));  // the real one says the earlier fragment no longer counts ...
  CHECK(contains(asked[1], "open youtube and play lo-fi"));  // ... and carries everything
  CHECK(r.brain->tools_denied == 1);  // the speculative turn's tool request was answered "denied", never run
  CHECK(r.brain->tools_run == 1);     // only the real turn's tool ran
  CHECK(r.brain->interrupt_calls >= 1);  // thrown away through the interrupt path
  CHECK(r.voice->texts() == std::vector<std::string>{"Done."});  // only the real turn was spoken
  CHECK(r.memory->lines_copy()[0] == "asked: open youtube and play lo-fi | max: Done.");  // nothing about the fragment
  CHECK(r.begin_turns == 1);
}

TEST_CASE("speculative: a later pause replaces an earlier speculative turn; only the last, confirmed one runs its tool") {
  Rig r;
  tool_then_done(r);
  r.ears->wakes = {"open youtube and play lo-fi"};
  r.ears->early_scripts = {"open youtube", "open youtube and play lo-fi"};
  r.start();
  REQUIRE(wait_until([&] { return r.memory->lines_copy().size() == 1; }));
  CHECK(r.brain->asked_copy().size() == 2);
  CHECK(r.brain->tools_denied == 1);
  CHECK(r.brain->tools_run == 1);
  CHECK(r.voice->texts() == std::vector<std::string>{"Done."});
}

TEST_CASE("speculative: the final utterance being a local command drops the speculative turn without running anything") {
  Rig r;
  tool_then_done(r);
  r.ears->wakes = {"go to sleep"};
  r.ears->early_scripts = {"turn everything off"};
  r.start();
  REQUIRE(wait_until([&] { return r.voice->texts().size() == 1; }));
  CHECK(r.voice->texts()[0] == max::tts::kSleepLine);
  r.stop();
  CHECK(r.brain->tools_run == 0);
  CHECK(r.brain->tools_denied == 1);
  CHECK(r.memory->lines_copy().empty());
  CHECK(r.begin_turns == 0);
}

TEST_CASE("speculative: local commands and stop words never start a speculative turn") {
  Rig r;
  tool_then_done(r);
  r.ears->wakes = {"go to sleep"};
  r.ears->early_scripts = {"go to sleep", "stop"};
  r.start();
  REQUIRE(wait_until([&] { return r.voice->texts().size() == 1; }));
  r.stop();
  CHECK(r.brain->asked_copy().empty());
}

TEST_CASE("speculative: a follow-up exchange still works with speculation enabled") {
  Rig r;
  tool_then_done(r);
  r.ears->wakes = {"hello there"};
  r.ears->listens = {std::string("play some music")};
  r.start();
  REQUIRE(wait_until([&] { return r.voice->texts().size() >= 1; }));
  // after the first reply the follow-up listen runs; give it an early pause too
  REQUIRE(wait_until([&] { return r.voice->texts().size() >= 2; }, 8.0));
  const auto asked = r.brain->asked_copy();
  REQUIRE(asked.size() == 2);
  CHECK(contains(asked[1], "play some music"));
  CHECK(r.brain->tools_denied == 0);
}

TEST_CASE("speculative: early_think_ms = 0 switches it off (the ears are never asked)") {
  Rig r;
  r.cfg["app"]["early_think_ms"] = 0;
  tool_then_done(r);
  r.ears->wakes = {"open youtube"};
  r.ears->early_scripts = {"open youtube"};
  r.start();
  REQUIRE(wait_until([&] { return r.voice->texts().size() == 1; }));
  CHECK(r.brain->asked_copy().size() == 1);
  CHECK(r.brain->tools_denied == 0);
  CHECK_FALSE(static_cast<bool>(r.ears->on_early));
}

// ------------------------------------------------------------------------------------------ speculative synthesis (spec_tts)

TEST_CASE("spec_tts: audio fetched ahead is the audio played for the confirmed sentence; audio fetched for a dropped sentence is discarded") {
  Rig r;
  r.voice->fetch_ahead = true;
  r.brain->offer_provisional = true;
  r.brain->dropped = {"Opening it now."};  // narration before a tool call: offered while its message is open, then dropped
  r.brain->reply = [](const std::string&) { return std::vector<std::string>{"Done."}; };
  r.ears->wakes = {"open youtube"};
  r.start();
  REQUIRE(wait_until([&] { return r.voice->texts().size() == 1; }));
  REQUIRE(wait_until([&] { return r.memory->lines_copy().size() == 1; }));
  CHECK(r.voice->texts() == std::vector<std::string>{"Done."});  // the narration is never spoken
  std::lock_guard lk(r.voice->mu);
  CHECK(r.voice->prepared_texts == std::vector<std::string>{"Opening it now.", "Done."});  // each fetched once, ahead of time
  CHECK(r.voice->discarded_texts == std::vector<std::string>{"Opening it now."});
  CHECK(r.voice->played_prepared == std::vector<std::string>{"Done."});  // the sentence that came is played from what was fetched
}

TEST_CASE("spec_tts: a speculative turn fetches nothing ahead until it is confirmed") {
  Rig r;
  r.voice->fetch_ahead = true;
  r.brain->offer_provisional = true;
  r.brain->reply = [](const std::string&) { return std::vector<std::string>{"Why did the chicken cross the road?"}; };
  r.ears->wakes = {"tell me a joke"};
  r.ears->early_scripts = {"tell me a joke"};
  r.ears->early_gap_ms = 400;  // the owner is still "inside" the silence window
  r.start();
  REQUIRE(wait_until([&] { return r.brain->asked_copy().size() == 1; }));
  sleep_ms(150);
  {
    std::lock_guard lk(r.voice->mu);
    CHECK(r.voice->prepared_texts.empty());  // speculative: nothing prepared, and (like before) nothing spoken
  }
  CHECK(r.voice->texts().empty());
  REQUIRE(wait_until([&] { return r.voice->texts().size() == 1; }));
  std::lock_guard lk(r.voice->mu);
  CHECK(r.voice->prepared_texts == std::vector<std::string>{"Why did the chicken cross the road?"});  // once confirmed
  CHECK(r.voice->played_prepared.size() == 1);
}
