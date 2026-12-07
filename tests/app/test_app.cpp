// maxapp: the state machine of MaxApp with fake ears / voice / brain / memory.
#include <doctest/doctest.h>

#include <sstream>

#include "app/adapters.hpp"
#include "app/gate_authorizer.hpp"
#include "fakes.hpp"
#include "tts/voice.hpp"

using namespace maxtest;
using nlohmann::json;

namespace {
bool is_one_of(const std::string& s, const std::vector<std::string>& options) {
  return std::find(options.begin(), options.end(), s) != options.end();
}
}  // namespace

TEST_CASE("app: wake -> command -> reply -> follow-up -> idle, with the exact Python state names") {
  Rig r;
  r.ears->wakes = {"what time is it"};
  r.ears->listens = {std::string("thanks, that's all")};
  r.brain->reply = [](const std::string&) { return std::vector<std::string>{"It is noon.", "Enjoy your day."}; };
  r.start();
  REQUIRE(wait_until([&] { return r.memory->lines_copy().size() == 1; }));
  REQUIRE(wait_until([&] { return r.voice->texts().size() == 3; }));
  // back to idle after the conversation ended
  REQUIRE(wait_until([&] {
    const auto s = r.state_names();
    return s.size() > 6 && s.back() == "idle";
  }));
  const auto said = r.voice->texts();
  CHECK(said[0] == "It is noon.");
  CHECK(said[1] == "Enjoy your day.");
  CHECK(is_one_of(said[2], max::tts::closing_phrases()));  // "thanks, that's all" ends the conversation politely
  CHECK(r.brain->asked_copy() == std::vector<std::string>{"what time is it"});
  CHECK(r.memory->lines_copy()[0] == "asked: what time is it | max: It is noon.");
  CHECK(is_subsequence(r.state_names(), {"idle", "listening", "thinking", "speaking", "listening", "speaking", "idle"}));
  CHECK(r.begin_turns == 1);
  CHECK(r.brain->started);
  CHECK(r.voice->warmed);
  CHECK(r.memory->rollovers == 1);  // at start
  // the follow-up window is the configured one
  {
    std::lock_guard lk(r.ears->mu);
    REQUIRE(r.ears->listen_timeouts.size() >= 1);
    CHECK(r.ears->listen_timeouts[0] == doctest::Approx(0.5));
  }
  r.stop();
  CHECK(r.state_names().back() == "stopped");
  CHECK(r.exit_code == 0);
}

TEST_CASE("app: called by name alone, Max answers with a short phrase and listens for the request") {
  Rig r;
  r.ears->wakes = {""};
  r.ears->listens = {std::string("what is two plus two")};
  r.brain->reply = [](const std::string&) { return std::vector<std::string>{"Four."}; };
  r.start();
  REQUIRE(wait_until([&] { return r.voice->texts().size() >= 2; }));
  const auto said = r.voice->texts();
  CHECK(is_one_of(said[0], max::tts::ack_phrases()));
  CHECK(said[1] == "Four.");
  CHECK(r.brain->asked_copy()[0] == "what is two plus two");
}

TEST_CASE("app: a very long turn gets exactly one progress line, never a second") {
  Rig r;
  r.cfg["app"]["progress_after_s"] = 0.1;
  r.ears->wakes = {"do something very slow"};
  r.brain->first_delay_ms = 1200;  // many times the progress delay
  r.brain->reply = [](const std::string&) { return std::vector<std::string>{"Done."}; };
  r.start();
  REQUIRE(wait_until([&] { return !r.voice->texts().empty() && r.voice->texts().back() == "Done."; }, 8.0));
  size_t progress = 0;
  for (const auto& s : r.voice->texts())
    if (is_one_of(s, max::tts::progress_phrases())) ++progress;
  CHECK(progress == 1);
  r.stop();
}

TEST_CASE("app: a short yes to Max's own offer gets no progress line, only the answer") {
  Rig r;
  r.cfg["app"]["progress_after_s"] = 0.1;
  r.cfg["app"]["followup_window_s"] = 2.0;
  r.ears->wakes = {"find me a film"};
  r.ears->listens = {std::string("yeah do that"), std::nullopt};
  r.brain->reply = [](const std::string& t) {
    if (t == "yeah do that") sleep_ms(600);  // slow enough that a progress line would be due
    return std::vector<std::string>{t == "yeah do that" ? "Done." : "Want me to put one on?"};
  };
  r.start();
  REQUIRE(wait_until([&] { return !r.voice->texts().empty() && r.voice->texts().back() == "Done."; }, 8.0));
  for (const auto& s : r.voice->texts()) CHECK_FALSE(is_one_of(s, max::tts::progress_phrases()));
  r.stop();
}

TEST_CASE("app: local commands never reach the model: stop, go to sleep, shut down max") {
  Rig r;
  r.ears->wakes = {"go to sleep", "never mind", "Shut down Max"};
  r.start();
  REQUIRE(wait_until([&] { return r.exit_code.load() == 0; }));  // run() returned by itself after "shut down max"
  const auto said = r.voice->texts();
  REQUIRE(said.size() == 3);
  CHECK(said[0] == max::tts::kSleepLine);
  CHECK(said[1] == max::tts::kOkay);
  CHECK(said[2] == max::tts::kShutdownLine);
  CHECK(r.brain->asked_copy().empty());
  CHECK(r.state_names().back() == "stopped");
  CHECK(r.brain->closed);
  CHECK(r.memory->locked);
  CHECK(r.grants_cleared == 1);
  CHECK(r.voice->stop_calls >= 3);  // the voice is stopped before each local answer
}

TEST_CASE("app: the microphone is never open while Max speaks (half duplex) and never overlaps speech") {
  Rig r;
  r.ears->wakes = {"tell me something", "and another thing"};
  r.ears->listens = {std::string("one more"), std::nullopt, std::nullopt};
  r.brain->reply = [](const std::string&) { return std::vector<std::string>{"First.", "Second.", "Third."}; };
  r.start();
  REQUIRE(wait_until([&] { return r.memory->lines_copy().size() >= 3; }, 8.0));
  CHECK_FALSE(r.voice->mic_open_while_speaking.load());
  CHECK_FALSE(r.voice->overlap.load());
  r.stop();
}

TEST_CASE("app: a spoken sentence is prepared while the previous one plays, and the progress line appears after 4 s (scaled)") {
  Rig r;
  r.cfg["app"]["progress_after_s"] = 0.15;
  r.ears->wakes = {"do something slow"};
  r.brain->first_delay_ms = 500;
  r.brain->reply = [](const std::string&) { return std::vector<std::string>{"Done."}; };
  r.start();
  REQUIRE(wait_until([&] { return !r.voice->texts().empty() && r.voice->texts().back() == "Done."; }));
  const auto said = r.voice->texts();
  CHECK(is_one_of(said[0], max::tts::progress_phrases()));  // 
  CHECK(said.back() == "Done.");
  // the progress line is never recorded as what Max "said" in memory
  CHECK(wait_until([&] { return !r.memory->lines_copy().empty(); }));
  CHECK(r.memory->lines_copy()[0] == "asked: do something slow | max: Done.");
}

TEST_CASE("app: no progress line when the model speaks before the deadline") {
  Rig r;
  r.cfg["app"]["progress_after_s"] = 1.0;
  r.ears->wakes = {"quick one"};
  r.brain->reply = [](const std::string&) { return std::vector<std::string>{"Quick."}; };
  r.start();
  REQUIRE(wait_until([&] { return r.voice->texts().size() >= 1; }));
  sleep_ms(1200);
  CHECK(r.voice->texts() == std::vector<std::string>{"Quick."});
}

TEST_CASE("app: an interruption stops Max, hands the owner's words to the model with the interruption note") {
  Rig r;
  r.cfg["app"]["barge_in"] = true;
  r.ears->barge_enabled = true;
  r.ears->interrupt_text = "actually tell me about dogs";
  r.ears->wakes = {"tell me a story"};
  r.voice->speak_ms = 400;
  std::atomic<int> says{0};
  JoiningThread firer;
  r.voice->on_say_start = [&](const std::string&) {
    if (says.fetch_add(1) == 0)
      firer.t = std::thread([&] {
        sleep_ms(40);
        r.ears->fire();  // the barge-in monitor heard the owner: app's trigger -> voice.stop()
      });
  };
  r.brain->reply = [](const std::string& t) {
    if (t.find("actually") != std::string::npos) return std::vector<std::string>{"Dogs are loyal."};
    return std::vector<std::string>{"Once upon a time there was a fox.", "The fox ran away."};
  };
  r.start();
  REQUIRE(wait_until([&] { return r.brain->asked_copy().size() >= 2; }));
  const auto asked = r.brain->asked_copy();
  CHECK(asked[0] == "tell me a story");
  CHECK(asked[1] ==
        "[The user interrupted your previous answer. You had just said: \"Once upon a time there was a fox.\". Their interruption follows.] "
        "actually tell me about dogs");
  CHECK(r.brain->interrupt_calls >= 1);
  REQUIRE(wait_until([&] { return r.voice->texts().size() >= 2; }));
  const auto said = r.voice->texts();
  CHECK(said[0] == "Once upon a time there was a fox.");
  CHECK(std::find(said.begin(), said.end(), "The fox ran away.") == said.end());  // cut off, never spoken
  CHECK(said.back() == "Dogs are loyal.");
  const auto events = [&] {
    std::lock_guard lk(r.ears->mu);
    return r.ears->events;
  }();
  CHECK(is_subsequence(events, {"arm", "disarm", "listen_interrupt", "pause"}));
  CHECK(r.voice->stop_calls >= 1);
  r.stop();
}

TEST_CASE("app: a stop word said over Max ends the answer without a new model turn") {
  Rig r;
  r.cfg["app"]["barge_in"] = true;
  r.ears->barge_enabled = true;
  r.ears->interrupt_text = "stop";
  r.ears->wakes = {"read me the news"};
  r.voice->speak_ms = 300;
  std::atomic<int> says{0};
  JoiningThread firer;
  r.voice->on_say_start = [&](const std::string&) {
    if (says.fetch_add(1) == 0)
      firer.t = std::thread([&] {
        sleep_ms(30);
        r.ears->fire();
      });
  };
  r.brain->reply = [](const std::string&) { return std::vector<std::string>{"The first headline.", "The second headline."}; };
  r.start();
  REQUIRE(wait_until([&] { return !r.memory->lines_copy().empty(); }));
  sleep_ms(200);
  CHECK(r.brain->asked_copy().size() == 1);
  CHECK(r.voice->texts().size() == 1);
  r.stop();
}

TEST_CASE("app: talking over Max in the pause between two sentences stops the turn and starts a new one") {
  Rig r;
  r.cfg["app"]["barge_in"] = true;
  r.ears->barge_enabled = true;
  r.ears->interrupt_text = "no wait, make it a poem";
  r.ears->wakes = {"explain tides"};
  r.voice->speak_ms = 60;
  r.brain->gap_ms = 1500;  // the model is slow with its second sentence
  JoiningThread firer;
  std::atomic<int> says{0};
  r.voice->on_say_start = [&](const std::string&) {
    if (says.fetch_add(1) == 0)
      firer.t = std::thread([&] {
        sleep_ms(400);  // sentence 1 is over, sentence 2 has not arrived: nothing is being said
        r.ears->fire();
      });
  };
  r.brain->reply = [](const std::string& t) {
    if (t.find("poem") != std::string::npos) return std::vector<std::string>{"Waves in rhyme."};
    return std::vector<std::string>{"Tides come from the moon.", "And also the sun."};
  };
  r.start();
  REQUIRE(wait_until([&] { return r.brain->asked_copy().size() >= 2; }, 8.0));
  const auto asked = r.brain->asked_copy();
  CHECK(asked[1] ==
        "[The user interrupted your previous answer. You had just said: \"Tides come from the moon.\". Their interruption follows.] "
        "no wait, make it a poem");
  CHECK(r.brain->interrupt_calls >= 1);
  REQUIRE(wait_until([&] { return r.voice->texts().size() >= 2; }));
  const auto said = r.voice->texts();
  CHECK(said[0] == "Tides come from the moon.");
  CHECK(std::find(said.begin(), said.end(), "And also the sun.") == said.end());  // never spoken
  CHECK(said.back() == "Waves in rhyme.");
  std::lock_guard lk(r.ears->mu);
  CHECK(std::count(r.ears->events.begin(), r.ears->events.end(), "listen_interrupt") == 1);  // no wake word was needed
  CHECK(r.ears->wakes.empty());
}

TEST_CASE("app: a cough or one stray word over Max does not derail him") {
  for (const std::optional<std::string>& heard : {std::optional<std::string>{}, std::optional<std::string>{"banana"}}) {
    Rig r;
    r.cfg["app"]["barge_in"] = true;
    r.ears->barge_enabled = true;
    r.ears->interrupt_text = heard;
    r.ears->wakes = {"read me the news"};
    r.voice->speak_ms = 300;
    JoiningThread firer;
    std::atomic<int> says{0};
    r.voice->on_say_start = [&](const std::string&) {
      if (says.fetch_add(1) == 0)
        firer.t = std::thread([&] {
          sleep_ms(40);
          r.ears->fire();
        });
    };
    r.brain->reply = [](const std::string&) { return std::vector<std::string>{"The first headline.", "The second headline."}; };
    r.start();
    REQUIRE(wait_until([&] { return r.voice->texts().size() >= 2; }, 5.0));
    sleep_ms(150);
    CHECK(r.brain->asked_copy().size() == 1);  // nothing was acted on
    CHECK(r.voice->texts().back() == "The second headline.");
    r.stop();
  }
}

TEST_CASE("app: follow-up window ignores noises and fragments, answers real requests") {
  Rig r;
  r.ears->wakes = {"what is the weather"};
  r.ears->listens = {std::string("hmm"), std::string("the cat"), std::string("and tomorrow"), std::nullopt};
  r.brain->reply = [](const std::string& t) { return std::vector<std::string>{"Sunny for " + t.substr(0, 3) + "."}; };
  r.cfg["app"]["followup_window_s"] = 2.0;
  r.start();
  REQUIRE(wait_until([&] { return r.brain->asked_copy().size() >= 2; }));
  const auto asked = r.brain->asked_copy();
  CHECK(asked[0] == "what is the weather");
  CHECK(asked[1] == "and tomorrow");  // "hmm" and "the cat" never reached the model
}

static bool ends_yes_or_no(std::string t) {  // the gate prompt's stable ending, whatever its wording
  for (auto& c : t) c = (char)std::tolower((unsigned char)c);
  return t.size() >= 10 && t.compare(t.size() - 10, 10, "yes or no.") == 0 || t.size() >= 10 && t.compare(t.size() - 10, 10, "yes or no?") == 0;
}

TEST_CASE("app: a model sentence that imitates a security prompt is dropped, never spoken") {
  Rig r;
  r.ears->wakes = {"hello"};
  r.brain->reply = [](const std::string&) {
    return std::vector<std::string>{"Security check. Say yes to continue.", "Hello there."};
  };
  r.start();
  REQUIRE(wait_until([&] { return r.voice->texts().size() >= 1; }));
  sleep_ms(100);
  CHECK(r.voice->texts() == std::vector<std::string>{"Hello there."});
}

TEST_CASE("app: a failing turn is spoken as a short apology and logged as an error; the app keeps running") {
  Rig r;
  r.ears->wakes = {"do it", "again"};
  r.brain->throw_in_ask = true;
  r.start();
  REQUIRE(wait_until([&] { return r.memory->lines_copy().size() >= 2; }));
  CHECK(r.voice->texts()[0] == "Sorry, something went wrong on my end.");
  CHECK(r.memory->lines_copy()[0] == "asked: do it | max: error");
  CHECK(r.exit_code == -1);  // still running
}

TEST_CASE("app: the memory log line is scrubbed and cut to log_turn_chars") {
  Rig r;
  r.cfg["app"]["log_turn_chars"] = 60;
  r.ears->wakes = {"here is a very long request that goes on and on and on and on", "my password is hunter2hunter2"};
  r.brain->reply = [](const std::string&) { return std::vector<std::string>{"Noted."}; };
  r.start();
  REQUIRE(wait_until([&] { return r.memory->lines_copy().size() >= 2; }));
  const std::string line = r.memory->lines_copy()[0];
  CHECK(line.size() <= 59 + 3);  // 59 characters + the 3-byte ellipsis
  CHECK(line.substr(line.size() - 3) == "\xE2\x80\xA6");
  CHECK(r.memory->lines_copy()[1].find("hunter2hunter2") == std::string::npos);  // scrubbed before it is stored
}

TEST_CASE("app: memory rollover at start and when the date changes") {
  Rig r;
  std::atomic<int> day{20261112};
  r.opt.today_ymd = [&] { return day.load(); };
  r.ears->wakes = {"first"};
  r.start();
  REQUIRE(wait_until([&] { return r.memory->lines_copy().size() == 1; }));
  CHECK(r.memory->rollovers == 1);
  day = 20261113;
  r.ears->wakes.push_back("second");
  r.ears->cv.notify_all();
  REQUIRE(wait_until([&] { return r.memory->lines_copy().size() == 2; }));
  CHECK(r.memory->rollovers == 2);
}

TEST_CASE("app: an unreachable Claude at start-up only produces a note; the app still comes up") {
  Rig r;
  std::atomic<int> notes{0};
  r.opt.notify = [&](const std::string& m) {
    if (m.find("not reachable") != std::string::npos) ++notes;
  };
  r.brain->start_fails = true;
  r.start();
  REQUIRE(wait_until([&] { return r.state_names().size() >= 1; }));
  CHECK(notes == 1);
  CHECK(r.state_names()[0] == "idle");
}

TEST_CASE("app: request_stop from another thread shuts down cleanly while idle, mid-answer and mid-thinking") {
  {  // idle
    Rig r;
    r.start();
    REQUIRE(wait_until([&] { return !r.state_names().empty(); }));
    r.stop();
    CHECK(r.exit_code == 0);
    CHECK(r.state_names().back() == "stopped");
    CHECK(r.memory->locked);
    CHECK(r.grants_cleared == 1);
  }
  {  // mid-answer
    Rig r;
    r.voice->speak_ms = 5000;
    r.ears->wakes = {"talk a lot"};
    r.brain->reply = [](const std::string&) { return std::vector<std::string>{"A very long answer.", "More."}; };
    r.start();
    REQUIRE(wait_until([&] { return r.voice->active.load() > 0; }));
    const double t0 = monotonic_seconds();
    r.stop();
    CHECK(monotonic_seconds() - t0 < 2.0);
    CHECK(r.exit_code == 0);
  }
  {  // mid-thinking (the model is slow)
    Rig r;
    r.brain->first_delay_ms = 10000;
    r.ears->wakes = {"slow question"};
    r.start();
    REQUIRE(wait_until([&] { return !r.brain->asked_copy().empty(); }));
    const double t0 = monotonic_seconds();
    r.stop();
    CHECK(monotonic_seconds() - t0 < 2.0);
    CHECK(r.brain->interrupt_calls >= 1);
    CHECK(r.exit_code == 0);
  }
}

TEST_CASE("app: the 'heard you' tick plays only with chimes on, and never during a gate dialogue") {
  Rig r;
  r.cfg["app"]["chimes"] = true;
  r.ears->wakes = {"hello"};
  r.start();
  REQUIRE(wait_until([&] { return r.ears->on_capture != nullptr; }));
  r.ears->on_capture();
  REQUIRE(wait_until([&] {
    std::lock_guard lk(r.voice->mu);
    return !r.voice->chimes.empty();
  }));
  CHECK(r.voice->chimes[0] == "ack");
  // gate dialogue active -> no tick
  {
    std::lock_guard dialog(r.app->dialog_lock());
    r.ears->on_capture();
    sleep_ms(100);
    std::lock_guard lk(r.voice->mu);
    CHECK(std::count(r.voice->chimes.begin(), r.voice->chimes.end(), "ack") == 1);
  }
}

// ------------------------------------------------------------------------------------------ gate prompt vs model speech

TEST_CASE("app+gate: a gate prompt never overlaps model speech, and barge-in is never armed during one") {
  Rig r;
  r.cfg["app"]["barge_in"] = true;
  r.ears->barge_enabled = true;
  r.voice->speak_ms = 150;
  r.ears->listens = {std::string("yes"), std::nullopt, std::nullopt};

  std::atomic<bool> in_gate{false};
  std::atomic<bool> armed_during_gate{false};
  std::atomic<double> gate_start{0}, gate_end{0};

  max::app::GateDeps deps;
  deps.say = [&](const std::string& t) {
    if (!in_gate.exchange(true)) gate_start = monotonic_seconds();
    r.app->say(t, true);
  };
  deps.listen = [&](double timeout) { return r.app->listen(timeout, true); };
  deps.chime = [&](const std::string& k) { r.app->play_chime(k); };
  deps.audit = [](const max::gate::Json&) {};
  deps.dialog_lock = nullptr;  // set below once the app exists
  max::gate::PolicyContext ctx = max::app::make_policy_context(r.cfg, "C:\\Users\\nobody\\max", "C:\\Users\\nobody");
  ctx.extra_confirm_tools = {"Glob"};  // Glob always needs a spoken yes
  ctx.profile = "strict";

  // The brain asks the gate for a confirmation right after speaking its first sentence.
  std::shared_ptr<max::app::GateAuthorizer> gate;
  std::atomic<bool> allowed{false};
  r.brain->reply = [](const std::string&) { return std::vector<std::string>{"Let me look.", "Found it."}; };
  r.brain->during = [&](const auto&) {
    auto d = gate->authorize("Glob", json{{"pattern", "*.txt"}});
    allowed = d.allow;
    gate_end = monotonic_seconds();
    in_gate = false;
  };
  r.opt.dialog_lock = nullptr;
  r.start();
  deps.dialog_lock = &r.app->dialog_lock();
  gate = std::make_shared<max::app::GateAuthorizer>(ctx, deps, 0.3);
  { std::lock_guard lk(r.ears->mu); r.ears->wakes.push_back("read the file"); }
  r.ears->cv.notify_all();
  // watch for barge-in arming during the gate dialogue
  std::atomic<bool> watching{true};
  std::thread watcher([&] {
    int seen = 0;
    while (watching.load()) {
      const int now = r.ears->arm_calls.load();
      if (now != seen) {
        seen = now;
        if (in_gate.load()) armed_during_gate = true;
      }
      sleep_ms(1);
    }
  });
  REQUIRE(wait_until([&] { return r.voice->texts().size() >= 3; }, 10.0));  // sentence 1, gate prompt, sentence 2
  watching = false;
  watcher.join();
  CHECK(allowed.load());
  CHECK_FALSE(r.voice->overlap.load());
  CHECK_FALSE(armed_during_gate.load());
  // no model sentence was being spoken while the gate dialogue was running
  const double gs = gate_start.load(), ge = gate_end.load();
  REQUIRE(gs > 0);
  std::lock_guard lk(r.voice->mu);
  bool saw_prompt = false;
  for (const auto& s : r.voice->said) {
    const bool is_prompt = ends_yes_or_no(s.text);
    saw_prompt = saw_prompt || is_prompt;
    if (!is_prompt) CHECK_MESSAGE(!(s.start < ge && s.end > gs), s.text);
  }
  CHECK(saw_prompt);
}

// The stall the owner reported (2026-11-17 10:37): a confirmation was answered "yes", the action then ran for minutes and Max said nothing.  The
// 4-second progress line came due while the gate dialogue was talking and was thrown away for good, so nothing ever filled the wait after it.
TEST_CASE("app+gate: a progress line that falls due during a confirmation is spoken right after it, once, and a long silent wait gets no more") {
  Rig r;
  r.cfg["app"]["progress_after_s"] = 0.12;  // due while the question is still being asked; 
  r.voice->speak_ms = 150;
  r.ears->listens = {std::string("yes")};
  max::app::GateDeps deps;
  deps.say = [&](const std::string& t) { r.app->say(t, true); };
  deps.listen = [&](double timeout) { return r.app->listen(timeout, true); };
  deps.chime = [&](const std::string& k) { r.app->play_chime(k); };
  deps.audit = [](const max::gate::Json&) {};
  max::gate::PolicyContext ctx = max::app::make_policy_context(r.cfg, "C:\\Users\\nobody\\max", "C:\\Users\\nobody");
  ctx.extra_confirm_tools = {"Glob"};
  ctx.profile = "strict";
  std::shared_ptr<max::app::GateAuthorizer> gate;
  std::atomic<bool> allowed{false};
  r.brain->reply = [&](const std::string&) {
    allowed = gate->authorize("Glob", json{{"pattern", "*.txt"}}).allow;  // "yes" ...
    sleep_ms(1500);                                                        // ... and then the tool runs for a while without a word
    return std::vector<std::string>{"All done."};
  };
  r.opt.dialog_lock = nullptr;
  r.start();
  deps.dialog_lock = &r.app->dialog_lock();
  gate = std::make_shared<max::app::GateAuthorizer>(ctx, deps, 0.3);
  { std::lock_guard lk(r.ears->mu); r.ears->wakes.push_back("find my text files"); }
  r.ears->cv.notify_all();
  REQUIRE(wait_until([&] { return !r.voice->texts().empty() && r.voice->texts().back() == "All done."; }, 10.0));
  CHECK(allowed.load());
  const auto said = r.voice->texts();
  size_t progress = 0;
  bool after_prompt = false;
  for (const auto& s : said) {
    if (ends_yes_or_no(s)) after_prompt = true;
    else if (after_prompt && is_one_of(s, max::tts::progress_phrases())) ++progress;
  }
  CHECK(progress == 1);  // exactly one line, after the confirmation, never repeated
  r.stop();
}

TEST_CASE("app+gate: a confirmation nobody answers ends the turn after one short line, and Max is listening again") {
  Rig r;
  r.voice->speak_ms = 40;
  max::app::GateDeps deps;
  deps.say = [&](const std::string& t) { r.app->say(t, true); };
  deps.listen = [&](double timeout) { return r.app->listen(timeout, true); };
  deps.chime = [&](const std::string& k) { r.app->play_chime(k); };
  deps.audit = [](const max::gate::Json&) {};
  deps.unanswered = [&] { r.app->abandon_turn(); };
  max::gate::PolicyContext ctx = max::app::make_policy_context(r.cfg, "C:\\Users\\nobody\\max", "C:\\Users\\nobody");
  ctx.extra_confirm_tools = {"Glob"};
  ctx.profile = "strict";
  std::shared_ptr<max::app::GateAuthorizer> gate;
  std::atomic<bool> allowed{true};
  r.brain->reply = [&](const std::string&) {
    allowed = gate->authorize("Glob", json{{"pattern", "*.txt"}}).allow;  // nothing is heard: the fake ears time out
    return std::vector<std::string>{"Okay, I will search now."};         // what a model might still say: must not be needed
  };
  r.opt.dialog_lock = nullptr;
  r.start();
  deps.dialog_lock = &r.app->dialog_lock();
  gate = std::make_shared<max::app::GateAuthorizer>(ctx, deps, 0.2);
  { std::lock_guard lk(r.ears->mu); r.ears->wakes.push_back("find my text files"); r.ears->wakes.push_back("what time is it"); }
  r.ears->cv.notify_all();
  REQUIRE(wait_until([&] {
    const auto t = r.voice->texts();
    return std::find(t.begin(), t.end(), std::string(max::app::kUnansweredLine)) != t.end();
  }, 10.0));
  REQUIRE(wait_until([&] { return r.brain->interrupt_calls.load() >= 1; }));  // the turn was ended
  REQUIRE(wait_until([&] { return !allowed.load(); }));
  // and Max is back to listening: the next request is answered
  REQUIRE(wait_until([&] { return r.brain->asked_copy().size() >= 2; }, 10.0));
  r.stop();
}

TEST_CASE("text mode: piped lines survive a gate question, in order, and the answer is a line typed after it") {
  static std::istringstream in("open notepad\nTell me a short joke.\nthanks\n");  // outlives the detached reader thread
  max::app::TextEars ears(in);
  REQUIRE(ears.wait_for_wake() == "open notepad");  // first request
  std::this_thread::sleep_for(std::chrono::milliseconds(300));  // the reader thread has queued the rest
  // a gate asks "are you sure?" while the other two lines are already queued: they are not its answer
  CHECK_FALSE(ears.listen_reply(0.3).has_value());
  CHECK(ears.wait_for_wake() == "Tell me a short joke.");
  CHECK(ears.wait_for_wake() == "thanks");
  CHECK_THROWS_AS(ears.wait_for_wake(), max::ears::InputClosed);
}

TEST_CASE("app: the window can ask for the microphone to be reopened (resume from sleep) from any thread, while Max waits for his name") {
  Rig r;
  r.start();
  REQUIRE(wait_until([&] { return r.saw_state_after("idle", 0); }, 5.0));
  r.app->reopen_microphone("the PC woke from sleep");
  r.app->reopen_microphone("again");
  std::lock_guard lk(r.ears->reopen_mu);
  REQUIRE(r.ears->reopen_calls.size() == 2);
  CHECK(r.ears->reopen_calls[0] == "the PC woke from sleep");
  r.stop();
}

TEST_CASE("app: after a closing utterance Max says goodbye and does not listen for a follow-up") {
  Rig r;
  r.cfg["app"]["followup_window_s"] = 2.0;
  r.ears->wakes = {"cheers mate, see you later"};
  r.ears->listens = {std::string("one more thing"), std::nullopt};
  r.start();
  REQUIRE(wait_until([&] { return r.voice->texts().size() == 1; }, 8.0));
  sleep_ms(500);
  CHECK(is_one_of(r.voice->texts()[0], max::tts::closing_phrases()));
  CHECK(r.ears->listens.size() == 2);  // no follow-up listen was made
  r.stop();
}
