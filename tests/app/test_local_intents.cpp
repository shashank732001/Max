// maxapp: local intents.  The matcher (exact, conservative: positive and negative tables) and the app's handling: no model call,
// actions through the same authorizer callback as a tool call, a stock confirmation, the exchange in memory and in the model's
// next prompt, the switch in config, and a fall-through to the model whenever there is any doubt.
#include <doctest/doctest.h>

#include <windows.h>

#include <filesystem>
#include <set>

#include "app/local_intents.hpp"
#include "fakes.hpp"
#include "tts/voice.hpp"

using namespace maxtest;
using namespace max::app;

namespace {
bool contains(const std::string& hay, const std::string& needle) { return hay.find(needle) != std::string::npos; }
bool one_of(const std::string& s, std::initializer_list<const char*> set) {
  for (const char* c : set)
    if (s == c) return true;
  return false;
}
bool done_variant(const std::string& s) { return one_of(s, {"Done.", "Sorted.", "Yep, got it.", "All set.", "There you go."}); }
bool calc_variant(const std::string& s) { return one_of(s, {"Opened Calculator.", "Calculator is up.", "Here's Calculator."}); }
}  // namespace

TEST_CASE("local intents: the known phrasings match, with the wake words, polite padding and punctuation ignored") {
  struct C {
    const char* said;
    IntentKind kind;
    const char* tool;
    const char* needle;  // somewhere in the tool input (or "")
  };
  const C table[] = {
      {"What time is it?", IntentKind::Time, "", ""},
      {"Hey Max, what time is it?", IntentKind::Time, "", ""},
      {"what's the time", IntentKind::Time, "", ""},
      {"Max, what's the time please", IntentKind::Time, "", ""},
      {"can you tell me the time", IntentKind::Time, "", ""},
      {"what is the date today", IntentKind::Date, "", ""},
      {"What's today's date?", IntentKind::Date, "", ""},
      {"what date is it", IntentKind::Date, "", ""},
      {"what day is it", IntentKind::Day, "", ""},
      {"what day of the week is it today?", IntentKind::Day, "", ""},
      {"Open Calculator.", IntentKind::OpenApp, "desktop_open_app", "calc"},
      {"open the calculator", IntentKind::OpenApp, "desktop_open_app", "calc"},
      {"Hey Max, open calculator", IntentKind::OpenApp, "desktop_open_app", "calc"},
      {"could you please open up notepad", IntentKind::OpenApp, "desktop_open_app", "notepad"},
      {"launch Chrome", IntentKind::OpenApp, "desktop_open_app", "chrome"},
      {"start the task manager", IntentKind::OpenApp, "desktop_open_app", "taskmgr"},
      {"open settings", IntentKind::OpenApp, "desktop_open_app", "ms-settings:"},
      {"open the file explorer app", IntentKind::OpenApp, "desktop_open_app", "explorer"},
      {"open YouTube", IntentKind::OpenSite, "desktop_open_app", "https://www.youtube.com"},
      {"go to youtube dot com", IntentKind::OpenSite, "desktop_open_app", "https://www.youtube.com"},
      {"open the reddit website", IntentKind::OpenSite, "desktop_open_app", "https://www.reddit.com"},
      {"take me to github", IntentKind::OpenSite, "desktop_open_app", "https://github.com"},
      {"open gmail please", IntentKind::OpenSite, "desktop_open_app", "https://mail.google.com"},
      {"volume up", IntentKind::Volume, "desktop_set_volume", ""},
      {"turn the volume down", IntentKind::Volume, "desktop_set_volume", ""},
      {"louder", IntentKind::Volume, "desktop_set_volume", ""},
      {"mute", IntentKind::Mute, "desktop_set_volume", "true"},
      {"unmute the sound", IntentKind::Mute, "desktop_set_volume", "false"},
      {"pause the music", IntentKind::Media, "desktop_press_keys", "playpause"},
      {"resume", IntentKind::Media, "desktop_press_keys", "playpause"},
      {"next song", IntentKind::Media, "desktop_press_keys", "nexttrack"},
      {"skip this song", IntentKind::Media, "desktop_press_keys", "nexttrack"},
      {"previous track", IntentKind::Media, "desktop_press_keys", "prevtrack"},
  };
  for (const auto& c : table) {
    CAPTURE(c.said);
    const LocalIntent in = match_local_intent(c.said);
    REQUIRE(static_cast<bool>(in));
    CHECK(in.kind == c.kind);
    CHECK(in.tool == c.tool);
    CHECK(in.is_action() == (c.tool[0] != '\0'));
    if (c.needle[0]) CHECK(contains(in.input.dump(), c.needle));
    if (in.is_action()) {
      CHECK_FALSE(in.spoken.empty());
      CHECK_FALSE(in.summary.empty());
    }
  }
}

TEST_CASE("local intents: screen share phrasings") {
  struct C {
    const char* said;
    const char* action;
  };
  const C table[] = {
      {"share my screen", "share_mirror"},
      {"Max, share my screen to the TV", "share_mirror"},
      {"share my screen to Triton", "share_mirror"},
      {"mirror my laptop on the TV", "share_mirror"},
      {"cast my screen to the tv please", "share_mirror"},
      {"put my laptop on the tv", "share_mirror"},
      {"show my screen on the television", "share_mirror"},
      {"can you share my screen to the N95", "share_mirror"},
      {"share my screen to the n 95", "share_mirror"},
      {"screen share", "share_mirror"},
      {"screenshare", "share_mirror"},
      {"extend my screen to the TV", "share_extend"},
      {"extend my display", "share_extend"},
      {"use the TV as a second screen", "share_extend"},
      {"make the tv a second monitor", "share_extend"},
      {"stop sharing", "stop"},
      {"stop sharing my screen", "stop"},
      {"stop mirroring", "stop"},
      {"stop casting to the tv", "stop"},
      {"disconnect the tv", "stop"},
      {"end the screen share", "stop"},
      {"mute the TV", "sound_off"},
      {"mute the tv sound", "sound_off"},
      {"turn the tv sound off", "sound_off"},
      {"unmute the tv", "sound_on"},
      {"turn the tv sound on", "sound_on"},
      {"am I sharing my screen", "status"},
      {"is my screen on the tv", "status"},
  };
  for (const auto& c : table) {
    CAPTURE(c.said);
    const LocalIntent in = match_local_intent(c.said);
    REQUIRE(in.kind == IntentKind::ScreenShare);
    CHECK(in.tool == "screen_share");
    CHECK(in.input["action"] == c.action);
    CHECK(in.speak_tool_text);
    CHECK(in.speak_failure);
    CHECK(in.ack.empty() == !std::string(c.action).starts_with("share_"));
  }
  const char* none[] = {"share this link with Anna", "share my screen on zoom", "cast of the movie", "mirror image", "show me the tv guide",
                        "extend the deadline", "stop the music", "stop", "put the tv on", "what is screen sharing", "share my screen with Anna and Bob",
                        "stop sharing this link"};
  for (const char* s : none) {
    CAPTURE(s);
    CHECK(match_local_intent(s).kind != IntentKind::ScreenShare);
  }
  CHECK(match_local_intent("mute").kind == IntentKind::Mute);
  CHECK(match_local_intent("unmute").kind == IntentKind::Mute);
}

TEST_CASE("local intents: volume up and down are a step from the current volume, never a key press") {
  const LocalIntent up = match_local_intent("Hey Max, turn the volume up");
  const LocalIntent down = match_local_intent("quieter");
  REQUIRE(static_cast<bool>(up));
  REQUIRE(static_cast<bool>(down));
  CHECK(up.tool == "desktop_set_volume");
  CHECK(up.volume_step == 10);
  CHECK(down.volume_step == -10);
  CHECK(match_local_intent("mute").volume_step == 0);
}

TEST_CASE("local intents: anything that is not exactly a known request is left to the model") {
  const char* none[] = {
      "",
      "Max",
      "hey max",
      "what time is the meeting",
      "what time is the meeting tomorrow",
      "what time is it in Tokyo",
      "what time does the store close",
      "what's the date of the next full moon",
      "what day is the party",
      "what day is it in Australia",
      "open the pod bay doors",
      "open the door",
      "open my documents folder",
      "open calculator and divide 12 by 4",
      "open chrome and go to youtube",
      "open a new tab",
      "open the calculator app and the notepad app",
      "open",
      "open the",
      "launch the missiles",
      "start a timer for ten minutes",
      "start the car",
      "go to sleep",
      "go to the store",
      "take me to the airport",
      "open youtube and play lo-fi",
      "play",
      "play some jazz",
      "play the next song by queen",
      "turn the volume up to 80",
      "set the volume to 30",
      "mute yourself",
      "mute the meeting",
      "pause the timer",
      "skip",
      "next",
      "next slide",
      "tell me the time in Paris",
      "is it a good time to call",
      "open facebook and delete my account",
      "open spotify and play something",
      "open powershell",
      "open the command prompt",
      "delete the calculator",
      "close the calculator",
      "what is two plus two",
  };
  for (const char* s : none) {
    CAPTURE(s);
    CHECK_FALSE(static_cast<bool>(match_local_intent(s)));
  }
}

TEST_CASE("local intents: the spoken answers for the time, date and day") {
  LocalClock c;
  c.year = 2026;
  c.month = 11;
  c.day = 15;
  c.weekday = 0;
  c.hour = 15;
  c.minute = 7;
  CHECK(local_answer(IntentKind::Time, c) == "It's 3:07 PM.");
  CHECK(local_answer(IntentKind::Date, c) == "It's Sunday, November 15th.");
  CHECK(local_answer(IntentKind::Day, c) == "It's Sunday.");
  c.hour = 0;
  c.minute = 0;
  CHECK(local_answer(IntentKind::Time, c) == "It's 12 AM.");
  c.hour = 12;
  c.minute = 30;
  CHECK(local_answer(IntentKind::Time, c) == "It's 12:30 PM.");
  c.hour = 9;
  c.minute = 5;
  CHECK(local_answer(IntentKind::Time, c) == "It's 9:05 AM.");
  for (const auto& [day, suffix] : std::vector<std::pair<int, const char*>>{{1, "1st"}, {2, "2nd"}, {3, "3rd"}, {4, "4th"}, {11, "11th"}, {12, "12th"}, {13, "13th"}, {21, "21st"}, {22, "22nd"}, {23, "23rd"}, {30, "30th"}}) {
    c.day = day;
    CHECK(contains(local_answer(IntentKind::Date, c), std::string(" ") + suffix + "."));
  }
  CHECK(local_answer(IntentKind::OpenApp, c).empty());
}

namespace {
struct Calls {
  std::mutex mu;
  std::vector<std::pair<std::string, std::string>> list;
};

void use_intents(Rig& r, const std::shared_ptr<Calls>& calls, LocalToolResult result = {true, true, "Opened."}) {
  r.cfg["app"]["local_intents"] = true;
  r.opt.local_clock = [] {
    LocalClock c;
    c.year = 2026;
    c.month = 11;
    c.day = 15;
    c.weekday = 0;
    c.hour = 15;
    c.minute = 7;
    return c;
  };
  r.opt.local_tool = [calls, result](const std::string& tool, const nlohmann::ordered_json& input) {
    std::lock_guard lk(calls->mu);
    calls->list.emplace_back(tool, input.dump());
    return result;
  };
}
}  // namespace

TEST_CASE("local intents (app): the time is answered from the clock, with no model call, and is remembered") {
  Rig r;
  auto calls = std::make_shared<Calls>();
  use_intents(r, calls);
  r.ears->wakes = {"what time is it"};
  r.start();
  REQUIRE(wait_until([&] { return r.memory->lines_copy().size() == 1; }));
  CHECK(r.voice->texts() == std::vector<std::string>{"It's 3:07 PM."});
  CHECK(r.brain->asked_copy().empty());
  CHECK(calls->list.empty());  // no tool for an answer
  CHECK(r.memory->lines_copy()[0] == "asked: what time is it | max: It's 3:07 PM.");
  CHECK(r.begin_turns == 0);  // no tool, nothing for the gate to reset
}

TEST_CASE("local intents (app): an action goes through the tool callback (the risk gate's route), is confirmed from the stock phrases, and is remembered") {
  Rig r;
  auto calls = std::make_shared<Calls>();
  use_intents(r, calls);
  r.ears->wakes = {"Open Calculator."};
  r.start();
  REQUIRE(wait_until([&] { return r.memory->lines_copy().size() == 1; }));
  REQUIRE(calls->list.size() == 1);
  CHECK(calls->list[0].first == "desktop_open_app");
  CHECK(calls->list[0].second == R"({"target":"calc"})");
  REQUIRE(r.voice->texts().size() == 1);
  CHECK(calc_variant(r.voice->texts()[0]));
  CHECK(r.brain->asked_copy().empty());
  CHECK(r.begin_turns == 1);  // the gate's per-request state is reset exactly as for a model turn
  CHECK(contains(r.memory->lines_copy()[0], "asked: Open Calculator. | max: "));
  const auto stock = max::tts::stock_phrases();
  CHECK(std::find(stock.begin(), stock.end(), "Done.") != stock.end());
}

TEST_CASE("local intents (app): a two-part command runs both actions in order through the tool callback, one spoken reply, no model call") {
  Rig r;
  auto calls = std::make_shared<Calls>();
  use_intents(r, calls);
  r.ears->wakes = {"open chrome and then open youtube"};
  r.start();
  REQUIRE(wait_until([&] { return r.memory->lines_copy().size() == 1; }));
  CHECK(calls->list.size() == 2);
  CHECK(r.voice->texts().size() == 1);
  CHECK(r.brain->asked_copy().empty());
}

TEST_CASE("local intents (app): a two-part command stops at the first failing part and says so") {
  Rig r;
  auto calls = std::make_shared<Calls>();
  use_intents(r, calls, LocalToolResult{true, false, "no"});
  r.ears->wakes = {"open chrome and then open youtube"};
  r.start();
  REQUIRE(wait_until([&] { return r.memory->lines_copy().size() == 1; }));
  CHECK(calls->list.size() == 1);
  CHECK(r.voice->texts() == std::vector<std::string>{"I couldn't finish that, so I stopped."});
  CHECK(r.brain->asked_copy().empty());
}

TEST_CASE("local intents (app): the next model turn is told what was done locally, so a follow-up makes sense") {
  Rig r;
  auto calls = std::make_shared<Calls>();
  use_intents(r, calls);
  r.ears->wakes = {"open calculator"};
  r.ears->listens = {std::string("and what is two plus two in it")};
  r.brain->reply = [](const std::string&) { return std::vector<std::string>{"Four."}; };
  r.start();
  REQUIRE(wait_until([&] { return r.brain->asked_copy().size() == 1; }));
  REQUIRE(wait_until([&] { return r.voice->texts().size() == 2; }));
  const auto asked = r.brain->asked_copy()[0];
  CHECK(contains(asked, "Handled on the device without you"));
  CHECK(contains(asked, "open calculator"));
  CHECK(contains(asked, "opened Calculator"));
  CHECK(contains(asked, "and what is two plus two in it"));
  CHECK(asked.find("Handled on the device") < asked.find("and what is two"));  // the note comes first, the request last
  REQUIRE(r.voice->texts().size() == 2);
  CHECK(calc_variant(r.voice->texts()[0]));
  CHECK(r.voice->texts()[1] == "Four.");
}

TEST_CASE("local intents (app): a denial by the risk gate is spoken and the model is not asked to try again") {
  Rig r;
  auto calls = std::make_shared<Calls>();
  use_intents(r, calls, LocalToolResult{false, false, "That was blocked by the safety system."});
  r.ears->wakes = {"open calculator"};
  r.start();
  REQUIRE(wait_until([&] { return r.memory->lines_copy().size() == 1; }));
  CHECK(r.voice->texts() == std::vector<std::string>{"That was blocked by the safety system."});
  CHECK(r.brain->asked_copy().empty());
  CHECK(calls->list.size() == 1);
}

TEST_CASE("local intents (app): a tool that fails (app not installed) hands the request to the model") {
  Rig r;
  auto calls = std::make_shared<Calls>();
  use_intents(r, calls, LocalToolResult{true, false, "Could not open 'spotify'"});
  r.ears->wakes = {"open spotify"};
  r.brain->reply = [](const std::string&) { return std::vector<std::string>{"I couldn't find Spotify."}; };
  r.start();
  REQUIRE(wait_until([&] { return r.voice->texts().size() == 1; }));
  CHECK(r.voice->texts() == std::vector<std::string>{"I couldn't find Spotify."});
  CHECK(r.brain->asked_copy().size() == 1);
  CHECK(contains(r.brain->asked_copy()[0], "open spotify"));
  CHECK(calls->list.size() == 1);
}

TEST_CASE("local intents (app): [app] local_intents = false sends everything to the model") {
  Rig r;
  auto calls = std::make_shared<Calls>();
  use_intents(r, calls);
  r.cfg["app"]["local_intents"] = false;
  r.ears->wakes = {"what time is it"};
  r.brain->reply = [](const std::string&) { return std::vector<std::string>{"It is noon."}; };
  r.start();
  REQUIRE(wait_until([&] { return r.voice->texts().size() == 1; }));
  CHECK(r.voice->texts() == std::vector<std::string>{"It is noon."});
  CHECK(r.brain->asked_copy() == std::vector<std::string>{"what time is it"});
  CHECK(calls->list.empty());
}

TEST_CASE("local intents (app): without computer control an action goes to the model, the time is still answered locally") {
  Rig r;
  auto calls = std::make_shared<Calls>();
  use_intents(r, calls);
  r.opt.local_tool = nullptr;
  r.ears->wakes = {"open calculator", "what day is it"};
  r.brain->reply = [](const std::string&) { return std::vector<std::string>{"Done."}; };
  r.start();
  REQUIRE(wait_until([&] { return r.voice->texts().size() == 2; }));
  CHECK(r.voice->texts() == std::vector<std::string>{"Done.", "It's Sunday."});
  CHECK(r.brain->asked_copy().size() == 1);
}

TEST_CASE("local intents (app): near misses reach the model untouched") {
  Rig r;
  auto calls = std::make_shared<Calls>();
  use_intents(r, calls);
  r.ears->wakes = {"what time is the meeting", "open the pod bay doors"};
  r.brain->reply = [](const std::string&) { return std::vector<std::string>{"Okay then."}; };
  r.start();
  REQUIRE(wait_until([&] { return r.voice->texts().size() == 2; }));
  CHECK(r.brain->asked_copy() == std::vector<std::string>{"what time is the meeting", "open the pod bay doors"});
  CHECK(calls->list.empty());
}

TEST_CASE("local intents (app): the stop words and 'never mind' still win over every intent") {
  Rig r;
  auto calls = std::make_shared<Calls>();
  use_intents(r, calls);
  r.ears->wakes = {"never mind"};
  r.start();
  REQUIRE(wait_until([&] { return r.voice->texts().size() == 1; }));
  CHECK(r.voice->texts() == std::vector<std::string>{max::tts::kOkay});
  CHECK(r.brain->asked_copy().empty());
  CHECK(calls->list.empty());
}

TEST_CASE("local intents (app): volume up reads the volume, then sets it ten points higher, both calls through the tool callback") {
  Rig r;
  auto calls = std::make_shared<Calls>();
  use_intents(r, calls);
  r.opt.local_tool = [calls](const std::string& tool, const nlohmann::ordered_json& input) {
    std::lock_guard lk(calls->mu);
    calls->list.emplace_back(tool, input.dump());
    LocalToolResult out{true, true, "Volume is 95%."};
    if (input.contains("level")) out.text = "Volume is now 100%.";
    return out;
  };
  r.ears->wakes = {"turn the volume up"};
  r.start();
  REQUIRE(wait_until([&] { return r.voice->texts().size() == 1; }));
  REQUIRE(calls->list.size() == 2);
  CHECK(calls->list[0] == std::make_pair(std::string("desktop_set_volume"), std::string("{}")));
  CHECK(calls->list[1] == std::make_pair(std::string("desktop_set_volume"), std::string(R"({"level":100})")));  // 95 + 10, capped
  REQUIRE(r.voice->texts().size() == 1);
  CHECK(done_variant(r.voice->texts()[0]));
  CHECK(r.brain->asked_copy().empty());
}

TEST_CASE("local intents (app): if the volume cannot be read the model takes the request") {
  Rig r;
  auto calls = std::make_shared<Calls>();
  use_intents(r, calls, LocalToolResult{true, true, "No audio device."});
  r.ears->wakes = {"volume down"};
  r.brain->reply = [](const std::string&) { return std::vector<std::string>{"I couldn't change it."}; };
  r.start();
  REQUIRE(wait_until([&] { return r.voice->texts().size() == 1; }));
  CHECK(r.voice->texts() == std::vector<std::string>{"I couldn't change it."});
  CHECK(calls->list.size() == 1);  // only the read happened
}

TEST_CASE("local intents (app): a screen share is acknowledged, the tool's sentence is spoken verbatim, the model is not asked") {
  Rig r;
  auto calls = std::make_shared<Calls>();
  use_intents(r, calls, LocalToolResult{true, true, "Sharing your screen to the TV."});
  r.ears->wakes = {"share my screen to the TV"};
  r.start();
  REQUIRE(wait_until([&] { return r.memory->lines_copy().size() == 1; }));
  REQUIRE(calls->list.size() == 1);
  CHECK(calls->list[0] == std::make_pair(std::string("screen_share"), std::string(R"({"action":"share_mirror"})")));
  CHECK(r.voice->texts() == std::vector<std::string>{"Connecting to the TV.", "Sharing your screen to the TV."});
  CHECK(r.brain->asked_copy().empty());
}

TEST_CASE("local intents (app): a failed screen share is spoken here and never reaches the model") {
  Rig r;
  auto calls = std::make_shared<Calls>();
  use_intents(r, calls, LocalToolResult{true, false, "I can't see the TV. It needs to be in Show here."});
  r.ears->wakes = {"share my screen to the TV"};
  r.start();
  REQUIRE(wait_until([&] { return r.memory->lines_copy().size() == 1; }));
  CHECK(r.voice->texts() == std::vector<std::string>{"Connecting to the TV.", "I can't see the TV. It needs to be in Show here."});
  CHECK(r.brain->asked_copy().empty());
  CHECK(calls->list.size() == 1);
}

TEST_CASE("local intents: \"open my uploads folder\" and its phrasings; near misses are left to the model") {
  const char* yes[] = {"open my uploads folder", "Open the uploads folder.", "open max uploads", "Show my uploads", "open the photos I sent",
                       "Max, open my uploads folder please", "please open the uploads folder", "can you open my uploads folder",
                       "open my uploads folder for me", "open the uploads folder, Max"};
  for (const char* t : yes) {
    const LocalIntent in = match_local_intent(t);
    INFO(t);
    REQUIRE(in.kind == IntentKind::OpenUploads);
    CHECK(in.tool == "desktop_open_app");
    CHECK(in.spoken == "Opened your uploads folder.");
    CHECK(in.is_action());
  }
  const char* no[] = {"upload a photo", "open my downloads folder", "open my documents folder", "open my pictures folder", "show my photos",
                      "open the uploads folder and delete everything", "how do I upload photos", "uploads folder", "delete my uploads",
                      "open my uploads folder on the phone", "open the photos", "show me my downloads", "send the photos I uploaded"};
  for (const char* t : no) {
    INFO(t);
    CHECK(match_local_intent(t).kind != IntentKind::OpenUploads);
  }
}

TEST_CASE("local intents (app): open my uploads folder creates the folder and opens it through the tool callback, with a short spoken reply") {
  namespace fs = std::filesystem;
  Rig r;
  auto calls = std::make_shared<Calls>();
  use_intents(r, calls);
  const fs::path dir = fs::temp_directory_path() / ("max_uploads_intent_" + std::to_string(GetCurrentProcessId())) / "Max uploads";
  std::error_code ec;
  fs::remove_all(dir.parent_path(), ec);
  r.opt.uploads_dir = [dir] { return dir; };
  r.ears->wakes = {"open my uploads folder"};
  r.start();
  REQUIRE(wait_until([&] { return r.memory->lines_copy().size() == 1; }));
  REQUIRE(calls->list.size() == 1);
  CHECK(calls->list[0].first == "desktop_open_app");
  const auto j = nlohmann::json::parse(calls->list[0].second);
  CHECK(fs::path(j["target"].get<std::string>()) == dir);
  CHECK(fs::is_directory(dir));
  CHECK(r.voice->texts() == std::vector<std::string>{"Opened your uploads folder."});
  CHECK(r.brain->asked_copy().empty());
  fs::remove_all(dir.parent_path(), ec);
}

TEST_CASE("local intents: two- and three-part commands, one unknown part, single commands, varied replies") {
  seed_local_replies(0);
  auto two = match_local_compound("Open Chrome and then open YouTube.");
  REQUIRE(two.size() == 2);
  CHECK(two[0].kind == IntentKind::OpenApp);
  CHECK(two[1].kind == IntentKind::OpenSite);
  CHECK(one_of(compound_spoken(two), {"Opened Chrome and YouTube.", "Chrome and YouTube is up.", "Here's Chrome and YouTube."}));

  auto three = match_local_compound("open chrome, then open youtube and mute");
  REQUIRE(three.size() == 3);
  CHECK(three[2].kind == IntentKind::Mute);
  CHECK(done_variant(compound_spoken(three)));  // not all opens: a plain done line
  CHECK(match_local_compound("open chrome then open youtube then open github and mute").empty());  // 4 clauses

  CHECK(match_local_compound("open chrome and then open blorp").empty());  // unknown clause: the model takes the whole text
  CHECK(match_local_compound("open chrome and what time is it").empty());  // answers are not chained
  CHECK(match_local_compound("open chrome and").empty());
  CHECK(match_local_compound("open chrome").empty());  // single command: not a compound, match_local_intent handles it
  CHECK(static_cast<bool>(match_local_intent("open chrome")));

  std::set<std::string> seen;
  for (int k = 0; k < 15; ++k) {
    const auto in = match_local_intent("mute");
    CHECK(done_variant(in.spoken));
    seen.insert(in.spoken);
    const auto op = match_local_intent("open calculator");
    CHECK(calc_variant(op.spoken));
    seen.insert(op.spoken);
  }
  CHECK(seen.size() > 5);
}
