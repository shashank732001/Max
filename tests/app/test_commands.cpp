// maxapp: local spoken commands, the interruption note, timing.
#include <doctest/doctest.h>

#include "app/commands.hpp"
#include "app/timing.hpp"

using namespace max::app;

TEST_CASE("commands: exit, sleep, cancel and done are recognised; everything else goes to the model") {
  CHECK(local_command("Shut down Max") == "exit");
  CHECK(local_command("hey max, shut down max") == "exit");
  CHECK(local_command("exit max") == "exit");
  CHECK(local_command("Stop.") == "cancel");
  CHECK(local_command("Max, never mind") == "cancel");
  CHECK(local_command("cancel that please") == "cancel");
  CHECK(local_command("go to sleep") == "sleep");
  CHECK(local_command("Goodbye!") == "sleep");
  CHECK(local_command("good night max") == "sleep");
  CHECK(local_command("No thanks") == "done");
  CHECK(local_command("Thanks, that's all.") == "done");
  CHECK(local_command("ok that's it") == "done");
  CHECK(local_command("thank you so much") == "done");
  CHECK(local_command("what time is it") == "");
  CHECK(local_command("stop the timer in the kitchen") == "");
  CHECK(local_command("") == "");
  CHECK(local_command("shut down the computer") == "");
}

TEST_CASE("commands: the interruption note quotes what Max had just said") {
  CHECK(interrupt_note({}) == "[The user interrupted your previous answer. Their interruption follows.] ");
  const std::string n = interrupt_note({"First.", "  It is sunny today.  "});
  CHECK(n == "[The user interrupted your previous answer. You had just said: \"It is sunny today.\". Their interruption follows.] ");
  const std::string longs(400, 'x');
  CHECK(interrupt_note({longs}).find(std::string(160, 'x') + "\"") != std::string::npos);
  CHECK(interrupt_note({longs}).find(std::string(161, 'x')) == std::string::npos);
}

TEST_CASE("commands: pick_varied never repeats the last phrase when it has a choice") {
  const std::vector<std::string> opts = {"a", "b", "c"};
  std::string last = "a";
  for (int i = 0; i < 50; ++i) {
    std::string p = pick_varied(opts, last);
    CHECK(p != last);
    last = p;
  }
  CHECK(pick_varied({"only"}, "only") == "only");
}

TEST_CASE("timing: first mark wins; deltas follow the stage order") {
  TurnTimer t;
  t.mark("speech_end", 10.0);
  t.mark("closed", 10.5);
  t.mark("command", 10.9);
  t.mark("command", 99.0);  // ignored
  t.mark("model_first", 12.0);
  t.mark("bogus", 1.0);     // ignored
  t.mark("audio_first", 12.4);
  t.mark("done", 13.4);
  const auto d = t.deltas_ms();
  REQUIRE(d.size() == 6);
  CHECK(d[0].first == "speech_end->closed");
  CHECK(d[0].second == doctest::Approx(500));
  CHECK(d[2].first == "command->model_first");
  CHECK(d[2].second == doctest::Approx(1100));
  CHECK(d.back().first == "total");
  CHECK(d.back().second == doctest::Approx(3400));
  CHECK(t.summary().find("closed->command=400") != std::string::npos);
}
