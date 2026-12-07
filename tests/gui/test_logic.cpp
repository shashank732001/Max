// max_gui_tests: the logic of MaxApp that needs no display: state names and colours, conversation lines, the command line,
// the worker-to-UI queue (also across threads), secret wiping, the single-instance mutex.
#include <doctest/doctest.h>

#include <windows.h>

#include <atomic>
#include <ctime>
#include <filesystem>
#include <future>
#include <thread>
#include <vector>

#include "gui/gui_logic.hpp"

using namespace max::gui;
namespace fs = std::filesystem;

TEST_CASE("gui: state words are the Python app's words") {
  CHECK(state_label("idle") == "Listening for \u201cMax\u201d");
  CHECK(state_label("listening") == "Listening");
  CHECK(state_label("thinking") == "Thinking");
  CHECK(state_label("speaking") == "Speaking");
  CHECK(state_label("confirming") == "Waiting for your confirmation");
  CHECK(state_label("locked") == "Locked");
  CHECK(state_label("error") == "Error");
  CHECK(state_label("loading_models") == "Loading speech models\u2026");
  CHECK(state_label("something_new") == "Something new");
  CHECK(tray_tooltip("listening") == "Max - Listening");
}

TEST_CASE("gui: each state has an orb animation and a colour") {
  CHECK(presence_for("idle").orb == Orb::Sleep);
  CHECK(presence_for("idle").tone == Tone::Accent);
  CHECK(presence_for("listening").orb == Orb::Listen);
  CHECK(presence_for("thinking").orb == Orb::Think);
  CHECK(presence_for("speaking").orb == Orb::Speak);
  CHECK(presence_for("confirming").orb == Orb::Confirm);
  CHECK(presence_for("confirming").tone == Tone::Amber);
  CHECK(presence_for("locked").orb == Orb::Locked);
  CHECK(presence_for("locked").tone == Tone::Grey);
  CHECK(presence_for("error").orb == Orb::Error);
  CHECK(presence_for("error").tone == Tone::Red);
  CHECK(presence_for("stopped").tone == Tone::Grey);
}

TEST_CASE("gui: tray icon follows the state") {
  CHECK(tray_icon_for("idle") == TrayIcon::Idle);
  CHECK(tray_icon_for("listening") == TrayIcon::Listening);
  CHECK(tray_icon_for("thinking") == TrayIcon::Busy);
  CHECK(tray_icon_for("speaking") == TrayIcon::Busy);
  CHECK(tray_icon_for("confirming") == TrayIcon::Confirm);
  CHECK(tray_icon_for("error") == TrayIcon::Error);
  CHECK(tray_icon_for("locked") == TrayIcon::Off);
  CHECK(tray_icon_for("stopped") == TrayIcon::Off);
}

TEST_CASE("gui: conversation lines of a state report") {
  auto one = [](const char* state, const char* detail) { return conversation_lines(state, detail); };
  REQUIRE(one("listening", "hello").size() == 1);
  CHECK(one("listening", "hello")[0].kind == LineKind::Heard);
  CHECK(one("speaking", "hi there")[0].kind == LineKind::Max);
  CHECK(one("confirming", "Open Notepad?")[0].kind == LineKind::Confirm);
  CHECK(one("error", "Config problem")[0].kind == LineKind::System);
  CHECK(one("idle", "").empty());
  CHECK(one("idle", "ignored").empty());
  CHECK(one("thinking", "").empty());
  CHECK(one("listening", "").empty());
}

TEST_CASE("gui: prompts are recognised by their words") {
  CHECK(is_passphrase_prompt("Passphrase: "));
  CHECK(is_passphrase_prompt("Repeat new passphrase: "));
  CHECK_FALSE(is_passphrase_prompt("ElevenLabs API key: "));
  CHECK(is_elevenlabs_prompt("ElevenLabs API key (visible; paste ...): "));
  CHECK_FALSE(is_elevenlabs_prompt("Passphrase for ElevenLabs"));
  CHECK(prompt_title("Passphrase: ") == "Max - passphrase");
  CHECK(prompt_title("ElevenLabs API key: ") == "Max - ElevenLabs key");
  CHECK(prompt_title("Anything: ") == "Max");
  CHECK(prompt_label("Passphrase: ") == "Passphrase");
  CHECK(is_important("Config problem: x"));
  CHECK(is_important("Max's memory could not be opened."));
  CHECK_FALSE(is_important("Max is ready. Just say 'Max'."));
}

TEST_CASE("gui: command line") {
  const CliOptions a = parse_command_line({L"--minimized", L"--config", L"C:\\m\\config.toml", L"--data-dir", L"C:\\m\\data"});
  CHECK(a.error.empty());
  CHECK(a.minimized);
  CHECK_FALSE(a.demo);
  REQUIRE(a.config.has_value());
  CHECK(a.config->wstring() == L"C:\\m\\config.toml");
  REQUIRE(a.data_dir.has_value());
  CHECK(a.data_dir->wstring() == L"C:\\m\\data");
  CHECK_FALSE(a.startup_dir.has_value());

  const CliOptions d = parse_command_line({L"--demo", L"--startup-dir", L"T", L"--log-file", L"L.log"});
  CHECK(d.error.empty());
  CHECK(d.demo);
  CHECK(d.startup_dir->wstring() == L"T");
  CHECK(d.log_file->wstring() == L"L.log");

  CHECK(parse_command_line({}).error.empty());
  CHECK_FALSE(parse_command_line({L"--bogus"}).error.empty());
  CHECK_FALSE(parse_command_line({L"--config"}).error.empty());
  CHECK(parse_command_line({L"--help"}).help);
}

TEST_CASE("gui: the queue keeps order for one producer") {
  UiQueue q;
  for (int i = 0; i < 5; ++i) {
    UiEvent e;
    e.kind = EventKind::Line;
    e.text = std::to_string(i);
    q.push(std::move(e));
  }
  CHECK(q.size() == 5);
  auto batch = q.take_all();
  REQUIRE(batch.size() == 5);
  for (int i = 0; i < 5; ++i) CHECK(batch[static_cast<std::size_t>(i)].text == std::to_string(i));
  CHECK(q.size() == 0);
  CHECK(q.take_all().empty());
}

TEST_CASE("gui: the queue is safe with several threads (no lost or reordered events)") {
  UiQueue q;
  constexpr int kThreads = 4;
  constexpr int kEach = 2000;
  std::vector<std::thread> producers;
  for (int t = 0; t < kThreads; ++t) {
    producers.emplace_back([&q, t] {
      for (int i = 0; i < kEach; ++i) {
        UiEvent e;
        e.kind = EventKind::State;
        e.text = std::to_string(t);
        e.code = i;
        q.push(std::move(e));
      }
    });
  }
  std::vector<int> next(kThreads, 0);
  std::size_t total = 0;
  bool ordered = true;
  while (total < static_cast<std::size_t>(kThreads * kEach)) {
    for (const UiEvent& e : q.take_all()) {
      const int t = std::stoi(e.text);
      if (e.code != next[static_cast<std::size_t>(t)]++) ordered = false;
      ++total;
    }
  }
  for (auto& th : producers) th.join();
  CHECK(total == static_cast<std::size_t>(kThreads * kEach));
  CHECK(ordered);
  CHECK(q.size() == 0);
}

TEST_CASE("gui: a prompt request is answered through its promise") {
  auto req = std::make_shared<PromptRequest>();
  req->prompt = "Passphrase: ";
  std::future<PromptAnswer> f = req->answer.get_future();
  std::thread ui([req] {
    PromptAnswer a;
    a.text = "typed";
    req->answer.set_value(std::move(a));
  });
  const PromptAnswer got = f.get();
  ui.join();
  CHECK_FALSE(got.cancelled);
  CHECK(got.text == "typed");
}

TEST_CASE("gui: wiping overwrites the text before it is emptied") {
  std::string s = "a-passphrase-of-sufficient-length-1234567890";
  const char* p = s.data();
  const std::size_t n = s.size();
  wipe_string(s);
  CHECK(s.empty());
  for (std::size_t i = 0; i < n; ++i) CHECK(p[i] == '\0');

  std::wstring w = L"another-secret-value-that-is-long-enough-for-the-heap";
  const wchar_t* wp = w.data();
  const std::size_t wn = w.size();
  wipe_wstring(w);
  CHECK(w.empty());
  for (std::size_t i = 0; i < wn; ++i) CHECK(wp[i] == L'\0');
}

TEST_CASE("gui: single-instance mutex naming and exclusivity") {
  CHECK(single_instance_mutex_name() == L"Local\\MaxApp.SingleInstance.v1");
  CHECK(main_window_class_name() == L"MaxAppWindow");
  const std::wstring name = L"Local\\MaxAppTest." + std::to_wstring(GetTickCount64());
  {
    SingleInstance first(name);
    CHECK(first.first());
    SingleInstance second(name);
    CHECK_FALSE(second.first());
  }
  SingleInstance again(name);
  CHECK(again.first());
}

TEST_CASE("gui: the push-to-talk hotkey spec") {
  auto h = parse_hotkey("ctrl+alt+m");
  REQUIRE(h);
  CHECK(h->mods == (MOD_CONTROL | MOD_ALT));
  CHECK(h->vk == static_cast<unsigned>('M'));
  auto f = parse_hotkey("Ctrl + Shift+F9");
  REQUIRE(f);
  CHECK(f->mods == (MOD_CONTROL | MOD_SHIFT));
  CHECK(f->vk == static_cast<unsigned>(VK_F1 + 8));
  CHECK(parse_hotkey("win+space")->vk == static_cast<unsigned>(VK_SPACE));
  CHECK_FALSE(parse_hotkey(""));
  CHECK_FALSE(parse_hotkey("m"));            // no modifier
  CHECK_FALSE(parse_hotkey("ctrl+alt"));     // no key
  CHECK_FALSE(parse_hotkey("ctrl+a+b"));     // two keys
  CHECK_FALSE(parse_hotkey("ctrl+f25"));
  CHECK_FALSE(parse_hotkey("ctrl+enter"));
}

TEST_CASE("pairing dialog text: countdown and the grouped code") {
  CHECK(format_countdown(300) == "5:00");
  CHECK(format_countdown(272) == "4:32");
  CHECK(format_countdown(59) == "0:59");
  CHECK(format_countdown(0).empty());
  CHECK(format_countdown(-3).empty());
  CHECK(group_code("123456") == "123 456");
  CHECK(group_code("12345") == "12345");
  CHECK(group_code("12a456") == "12a456");
}

namespace {
std::int64_t local_unix(int y, int mo, int d, int h, int mi) {
  std::tm t{};
  t.tm_year = y - 1900;
  t.tm_mon = mo - 1;
  t.tm_mday = d;
  t.tm_hour = h;
  t.tm_min = mi;
  t.tm_isdst = -1;
  return static_cast<std::int64_t>(std::mktime(&t));
}
}  // namespace

TEST_CASE("gui: pause tray label shows the resume time in local time") {
  const auto now = local_unix(2026, 12, 7, 14, 0);
  CHECK(pause_label(local_unix(2026, 12, 7, 14, 30), now) == "Resume now (paused until 14:30)");
  CHECK(pause_label(local_unix(2026, 12, 7, 9, 5), local_unix(2026, 12, 7, 8, 35)) == "Resume now (paused until 09:05)");
}

TEST_CASE("gui: pause tray label across midnight says tomorrow") {
  CHECK(pause_label(local_unix(2026, 12, 8, 0, 20), local_unix(2026, 12, 7, 23, 50)) == "Resume now (paused until 00:20 tomorrow)");
  CHECK(pause_label(local_unix(2027, 1, 1, 0, 10), local_unix(2026, 12, 31, 23, 40)) == "Resume now (paused until 00:10 tomorrow)");
}
