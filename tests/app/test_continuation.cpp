// maxapp: the continuation window.  The owner paused for longer than the closing silence; the utterance closed and the model
// started on the first part.  Until Max starts to speak (or an action goes through) the microphone stays open: if the owner goes on,
// the turn is cancelled like a speculative one and a new turn starts on the whole sentence.
#include <doctest/doctest.h>

#include "fakes.hpp"

using namespace maxtest;

namespace {
bool contains(const std::string& hay, const std::string& needle) { return hay.find(needle) != std::string::npos; }

// A brain whose reply asks for one tool first, then confirms briefly (an action turn: "open youtube").
void tool_then_done(Rig& r) {
  r.brain->reply = [b = r.brain.get()](const std::string&) {
    const bool ran = b->try_tool();
    return std::vector<std::string>{ran ? "Done." : "Held."};
  };
}
}  // namespace

TEST_CASE("continuation: the owner goes on while Max is still thinking; the model gets the whole sentence, nothing about the first part is spoken or remembered") {
  Rig r;
  r.cfg["app"]["continue_grace_ms"] = 600;
  r.brain->reply = [](const std::string& p) {
    return std::vector<std::string>{contains(p, "Germany") ? "Paris and Berlin." : "Paris."};
  };
  r.brain->first_delay_ms = 700;  // the model is slow: the continuation arrives while it thinks
  r.ears->wakes = {"what is the capital of France"};
  r.ears->owner_resumes_after(150, "and of Germany?", 100);
  r.start();
  REQUIRE(wait_until([&] { return r.voice->texts().size() == 1; }));
  REQUIRE(wait_until([&] { return r.memory->lines_copy().size() == 1; }));
  CHECK(r.voice->texts()[0] == "Paris and Berlin.");  // only the real turn is spoken
  const auto asked = r.brain->asked_copy();
  REQUIRE(asked.size() == 2);
  CHECK(contains(asked[1], "superseded"));
  CHECK(contains(asked[1], "what is the capital of France and of Germany?"));
  CHECK(r.memory->lines_copy()[0] == "asked: what is the capital of France and of Germany? | max: Paris and Berlin.");
  CHECK(r.brain->interrupt_calls >= 1);
  CHECK(r.ears->missed == 0);
  CHECK(r.begin_turns == 2);
}

TEST_CASE("continuation: tools stay held; an action is never run on half a sentence") {
  Rig r;
  r.cfg["app"]["continue_grace_ms"] = 600;
  tool_then_done(r);
  r.ears->wakes = {"open youtube"};
  r.ears->owner_resumes_after(150, "and play lo-fi", 100);
  r.start();
  REQUIRE(wait_until([&] { return r.voice->texts().size() == 1; }));
  REQUIRE(wait_until([&] { return r.memory->lines_copy().size() == 1; }));
  CHECK(r.brain->tools_denied == 1);  // the first turn's tool request was answered "denied", never run
  CHECK(r.brain->tools_run == 1);     // only the whole request ran its tool
  const auto asked = r.brain->asked_copy();
  REQUIRE(asked.size() == 2);
  CHECK(contains(asked[1], "open youtube and play lo-fi"));
  CHECK(r.memory->lines_copy()[0] == "asked: open youtube and play lo-fi | max: Done.");
}

TEST_CASE("continuation: with nothing added, a tool request waits for the grace period and then goes on; the answer is spoken") {
  Rig r;
  r.cfg["app"]["continue_grace_ms"] = 400;
  tool_then_done(r);
  r.ears->wakes = {"open youtube"};
  const double t0 = monotonic_seconds();
  r.start();
  REQUIRE(wait_until([&] { return r.voice->texts().size() == 1; }));
  CHECK(r.voice->texts()[0] == "Done.");
  CHECK(r.brain->tools_run == 1);
  CHECK(r.brain->tools_denied == 0);
  CHECK(monotonic_seconds() - t0 >= 0.35);  // the tool request was held for about the grace period
  CHECK(r.brain->asked_copy().size() == 1);
}

TEST_CASE("continuation: a noise or a filler transcript does not cancel the turn") {
  for (const char* heard : {"", "hmm"}) {
    Rig r;
    r.cfg["app"]["continue_grace_ms"] = 600;
    r.brain->first_delay_ms = 500;
    r.ears->wakes = {"what is the capital of France"};
    r.ears->owner_resumes_after(100, heard, 100);
    r.start();
    REQUIRE(wait_until([&] { return r.voice->texts().size() == 1; }));
    REQUIRE(wait_until([&] { return r.memory->lines_copy().size() == 1; }));
    CHECK(r.brain->asked_copy().size() == 1);
    CHECK(r.memory->lines_copy()[0] == "asked: what is the capital of France | max: Okay then.");
    CHECK(r.ears->missed == 0);
  }
}

TEST_CASE("continuation: a stop word while Max is thinking cancels the turn and speaks nothing") {
  Rig r;
  r.cfg["app"]["continue_grace_ms"] = 600;
  r.brain->first_delay_ms = 700;
  r.ears->wakes = {"what is the capital of France"};
  r.ears->owner_resumes_after(100, "stop", 100);
  r.start();
  REQUIRE(wait_until([&] { return r.brain->interrupt_calls >= 1; }));
  sleep_ms(400);
  CHECK(r.voice->texts().empty());
  CHECK(r.brain->asked_copy().size() == 1);
  CHECK(r.memory->lines_copy().empty());
}

TEST_CASE("continuation: once Max has started to speak the window is closed (the barge-in takes over)") {
  Rig r;
  r.cfg["app"]["continue_grace_ms"] = 600;
  r.ears->wakes = {"what is the capital of France"};
  r.start();
  REQUIRE(wait_until([&] { return r.voice->texts().size() == 1; }));
  CHECK(r.ears->watch_calls == 1);
  CHECK_FALSE(r.ears->watching.load());  // ended before the first sentence was spoken
  r.ears->owner_resumes_after(10, "and of Germany", 50);
  sleep_ms(200);
  CHECK(r.brain->asked_copy().size() == 1);  // a late continuation did not reach the model through this path
}

TEST_CASE("continuation: continue_grace_ms = 0 switches it off; the ears are never asked") {
  Rig r;
  r.cfg["app"]["continue_grace_ms"] = 0;
  r.ears->wakes = {"open youtube"};
  r.start();
  REQUIRE(wait_until([&] { return r.voice->texts().size() == 1; }));
  CHECK(r.ears->watch_calls == 0);
}

TEST_CASE("continuation: ears without a watch (keyboard) release the tools at once") {
  Rig r;
  r.cfg["app"]["continue_grace_ms"] = 600;
  r.ears->watch_supported = false;
  tool_then_done(r);
  r.ears->wakes = {"open youtube"};
  const double t0 = monotonic_seconds();
  r.start();
  REQUIRE(wait_until([&] { return r.voice->texts().size() == 1; }));
  CHECK(r.brain->tools_run == 1);
  CHECK(monotonic_seconds() - t0 < 0.5);
}

TEST_CASE("continuation: the owner goes on twice; the request is the three parts joined") {
  Rig r;
  r.cfg["app"]["continue_grace_ms"] = 600;
  r.brain->first_delay_ms = 600;
  r.ears->wakes = {"what is the capital of France"};
  r.ears->owner_resumes_after(100, "and of Germany", 50);
  r.start();
  REQUIRE(wait_until([&] { return r.brain->asked_copy().size() == 2; }));
  r.ears->owner_resumes_after(150, "and of Spain", 50);
  REQUIRE(wait_until([&] { return r.memory->lines_copy().size() == 1; }, 8.0));
  const auto asked = r.brain->asked_copy();
  REQUIRE(asked.size() == 3);
  CHECK(contains(asked[2], "what is the capital of France and of Germany and of Spain"));
  CHECK(r.voice->texts().size() == 1);
}

TEST_CASE("follow-up: the name alone waits for the request that follows; the model gets only the request, no 'I'm here' turn") {
  Rig r;
  r.cfg["app"]["continue_grace_ms"] = 600;
  r.cfg["app"]["followup_window_s"] = 2.0;
  r.ears->wakes = {"what time is it"};
  r.ears->listens = {std::optional<std::string>("Max.")};
  r.ears->on_watch = [&] {
    if (r.ears->watch_calls == 2) r.ears->owner_resumes_after(100, "tell me a short joke", 50);
  };
  r.brain->reply = [](const std::string& p) { return std::vector<std::string>{contains(p, "joke") ? "Why did the chicken cross the road?" : "Noon."}; };
  r.start();
  REQUIRE(wait_until([&] { return r.voice->texts().size() == 2; }, 8.0));
  const auto asked = r.brain->asked_copy();
  REQUIRE(asked.size() == 2);  // the question and the joke: the bare "Max." never reached the model
  CHECK(contains(asked[1], "tell me a short joke"));
  CHECK_FALSE(contains(asked[1], "Max."));
  CHECK(r.voice->texts() == std::vector<std::string>{"Noon.", "Why did the chicken cross the road?"});  // no acknowledgement either
}

TEST_CASE("follow-up: the name alone with nothing after it is answered like a call from idle (one short acknowledgement, then listening)") {
  Rig r;
  r.cfg["app"]["continue_grace_ms"] = 600;
  r.cfg["app"]["followup_window_s"] = 2.0;
  r.ears->wakes = {"what time is it"};
  r.ears->listens = {std::optional<std::string>("Max."), std::optional<std::string>("tell me a short joke")};
  r.brain->reply = [](const std::string& p) { return std::vector<std::string>{contains(p, "joke") ? "A joke." : "Noon."}; };
  r.start();
  REQUIRE(wait_until([&] { return r.voice->texts().size() == 3; }, 8.0));
  const auto texts = r.voice->texts();
  CHECK(texts[0] == "Noon.");
  CHECK(texts[2] == "A joke.");
  CHECK(r.brain->asked_copy().size() == 2);  // the acknowledgement was Max's own word, not a model turn
}

TEST_CASE("speculative: the bare name is not thought about; only the real request starts a model turn") {
  Rig r;
  r.ears->wakes = {"tell me a joke"};
  r.ears->early_scripts = {"Max"};
  r.ears->early_gap_ms = 100;
  r.start();
  REQUIRE(wait_until([&] { return r.voice->texts().size() == 1; }));
  REQUIRE(wait_until([&] { return r.memory->lines_copy().size() == 1; }));
  const auto asked = r.brain->asked_copy();
  REQUIRE(asked.size() == 1);
  CHECK_FALSE(contains(asked[0], "superseded"));
  CHECK(contains(asked[0], "tell me a joke"));
}
