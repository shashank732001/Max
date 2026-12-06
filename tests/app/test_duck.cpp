// maxaudio media ducking: the restore logic against a fake session list (no Core Audio), and the app's hooks with a fake ducker.
#include <doctest/doctest.h>

#include <algorithm>
#include <cmath>
#include <map>

#include "audio/duck.hpp"
#include "fakes.hpp"

using namespace maxtest;
using max::audio::DuckEngine;
using max::audio::DuckSettings;
using max::audio::IDucker;
using max::audio::ISessionBackend;
using max::audio::LedgerRow;
using max::audio::SessionInfo;

namespace {

struct FakeBackend final : ISessionBackend {
  std::vector<SessionInfo> sessions;
  int writes = 0;
  float master = 1.0f;  // the endpoint volume: what a "volume to 30" / "mute" command changes; independent of every session
  std::vector<SessionInfo> list() override { return sessions; }
  bool set_volume(const std::string& key, float v) override {
    for (auto& s : sessions)
      if (s.key == key) {
        s.volume = v;
        ++writes;
        return true;
      }
    return false;
  }
  SessionInfo* find(const std::string& key) {
    for (auto& s : sessions)
      if (s.key == key) return &s;
    return nullptr;
  }
  void add(const std::string& key, float volume, float peak = 0.5f, uint32_t pid = 1000, const std::string& app = "") {
    SessionInfo s;
    s.key = key;
    s.app_id = app.empty() ? key : app;
    s.pid = pid;
    s.volume = volume;
    s.peak = peak;
    s.active = true;
    sessions.push_back(s);
  }
  void remove(const std::string& key) {
    sessions.erase(std::remove_if(sessions.begin(), sessions.end(), [&](const SessionInfo& s) { return s.key == key; }), sessions.end());
  }
};

DuckSettings settings() {
  DuckSettings s;
  s.level = 0.15;
  s.min_peak = 0.02;
  s.fade_ms = 150;
  s.cap_s = 60;
  s.own_pid = 4242;
  return s;
}

/// Ticks every 20 ms from `from` to `to` (inclusive); returns `to`.
double run_to(DuckEngine& e, double from, double to) {
  for (double t = from; t <= to; t += 20) e.tick(t);
  e.tick(to);
  return to;
}

}  // namespace

TEST_CASE("duck: another program's session fades down to 15% in 150 ms and back to exactly what it was") {
  FakeBackend b;
  b.add("yt", 0.8f);
  DuckEngine e(b, settings());
  e.duck(0);
  e.tick(0);
  CHECK(b.find("yt")->volume == doctest::Approx(0.8f));  // the fade has not moved yet
  e.tick(75);
  CHECK(b.find("yt")->volume == doctest::Approx(0.8f - (0.8f - 0.12f) * 0.5f).epsilon(0.01));  // halfway
  run_to(e, 80, 200);
  CHECK(b.find("yt")->volume == doctest::Approx(0.12f));
  CHECK(e.managed() == 1);
  e.restore(1000);
  run_to(e, 1000, 1200);
  CHECK(b.find("yt")->volume == 0.8f);  // exactly
  CHECK(e.managed() == 0);
  CHECK(e.next_tick_ms() < 0);          // idle again: no polling
}

TEST_CASE("duck: only loud, active, other-process, non-system sessions on the default device") {
  FakeBackend b;
  b.add("quiet", 0.9f, 0.001f);
  b.add("own", 0.9f, 0.5f, 4242);
  b.add("paused", 0.9f, 0.5f);
  b.find("paused")->active = false;
  b.add("muted", 0.9f, 0.5f);
  b.find("muted")->muted = true;
  b.add("system", 0.9f, 0.5f, 0);
  b.find("system")->system_sounds = true;
  b.add("elsewhere", 0.9f, 0.5f);
  b.find("elsewhere")->on_default = false;
  b.add("loud", 0.9f, 0.5f);
  DuckEngine e(b, settings());
  e.duck(0);
  run_to(e, 0, 300);
  for (const char* k : {"quiet", "own", "paused", "muted", "system", "elsewhere"}) CHECK(b.find(k)->volume == 0.9f);
  CHECK(b.find("loud")->volume == doctest::Approx(0.135f));
  // The quiet one gets loud while Max is still listening: it is ducked then.
  b.find("quiet")->peak = 0.4f;
  run_to(e, 320, 600);
  CHECK(b.find("quiet")->volume == doctest::Approx(0.135f));
  e.restore(700);
  run_to(e, 700, 900);
  CHECK(b.find("quiet")->volume == 0.9f);
  CHECK(b.find("loud")->volume == 0.9f);
}

TEST_CASE("duck: a volume the owner or the app changed meanwhile is left alone") {
  FakeBackend b;
  b.add("a", 0.8f);
  b.add("b", 0.6f);
  b.add("c", 1.0f);
  DuckEngine e(b, settings());
  e.duck(0);
  run_to(e, 0, 300);
  b.find("a")->volume = 0.5f;  // the owner moved the slider in the mixer while ducked
  e.tick(320);
  b.find("c")->volume = 0.9f;  // an app set its own volume mid-way
  run_to(e, 340, 400);
  e.restore(500);
  run_to(e, 500, 800);
  CHECK(b.find("a")->volume == 0.5f);
  CHECK(b.find("c")->volume == 0.9f);
  CHECK(b.find("b")->volume == 0.6f);  // the untouched one is back to exactly what it was
  CHECK(e.managed() == 0);
}

TEST_CASE("duck: a change made while the session is fading back up is left alone too") {
  FakeBackend b;
  b.add("a", 0.8f);
  DuckEngine e(b, settings());
  e.duck(0);
  run_to(e, 0, 300);
  e.restore(400);
  e.tick(400);
  e.tick(440);  // mid fade-up
  b.find("a")->volume = 0.55f;
  run_to(e, 460, 800);
  CHECK(b.find("a")->volume == 0.55f);
}

TEST_CASE("duck: sessions that vanish do no harm; the program's next session that starts at the ducked volume is put back") {
  FakeBackend b;
  b.add("a1", 0.8f, 0.5f, 1000, "player");
  b.add("b", 0.7f);
  DuckEngine e(b, settings());
  e.duck(0);
  run_to(e, 0, 300);
  b.remove("a1");  // the tab was closed while Max listened
  e.tick(320);
  CHECK(e.managed() == 1);
  // ... and the program opens a new session; Windows starts it at the volume the last one had (the ducked one)
  b.add("a2", 0.12f, 0.5f, 1000, "player");
  run_to(e, 340, 600);
  e.restore(700);
  run_to(e, 700, 900);
  CHECK(b.find("a2")->volume == 0.8f);
  CHECK(b.find("b")->volume == 0.7f);
}

TEST_CASE("duck: a new session of the same program at some other volume is not ours") {
  FakeBackend b;
  b.add("a1", 0.8f, 0.5f, 1000, "player");
  DuckEngine e(b, settings());
  e.duck(0);
  run_to(e, 0, 300);
  b.remove("a1");
  e.tick(320);
  b.add("a2", 0.55f, 0.001f, 1000, "player");  // came up at its own volume, silent
  run_to(e, 340, 500);
  e.restore(600);
  run_to(e, 600, 800);
  CHECK(b.find("a2")->volume == 0.55f);
}

TEST_CASE("duck: master volume commands do not fight the restore (the session slider is a different knob)") {
  FakeBackend b;
  b.add("yt", 0.8f);
  auto effective = [&] { return b.master * b.find("yt")->volume; };
  b.master = 0.5f;
  DuckEngine e(b, settings());
  e.duck(0);
  run_to(e, 0, 300);
  CHECK(effective() == doctest::Approx(0.5f * 0.12f));
  // "turn the volume down" / "volume to 20" / "mute" while ducked: desktop_set_volume moves the endpoint volume only
  b.master = 0.2f;
  e.tick(320);
  e.tick(340);
  CHECK(b.find("yt")->volume == doctest::Approx(0.12f));  // nothing treated it as a user change of the session
  e.restore(500);
  run_to(e, 500, 800);
  CHECK(b.find("yt")->volume == 0.8f);
  CHECK(effective() == doctest::Approx(0.2f * 0.8f));  // the new master level applies to the original session level: the command stuck
  // "mute": the master is muted, the sessions still come back, and unmuting gives the original balance
  b.master = 0.0f;
  e.duck(900);
  run_to(e, 900, 1200);
  e.restore(1300);
  run_to(e, 1300, 1600);
  CHECK(b.find("yt")->volume == 0.8f);
  CHECK(effective() == 0.0f);
}

TEST_CASE("duck: pausing the media (a media key) while ducked still restores the volume") {
  FakeBackend b;
  b.add("yt", 0.8f);
  DuckEngine e(b, settings());
  e.duck(0);
  run_to(e, 0, 300);
  b.find("yt")->active = false;  // paused: the session goes inactive, its volume untouched
  b.find("yt")->peak = 0;
  e.tick(320);
  e.restore(400);
  run_to(e, 400, 700);
  CHECK(b.find("yt")->volume == 0.8f);
}

TEST_CASE("duck: nested duck calls need as many restores; a stray restore is harmless") {
  FakeBackend b;
  b.add("yt", 0.8f);
  DuckEngine e(b, settings());
  e.restore(0);  // nothing ducked: no-op
  CHECK(e.depth() == 0);
  e.duck(0);
  e.duck(10);
  run_to(e, 0, 300);
  e.restore(310);
  run_to(e, 320, 600);
  CHECK(e.depth() == 1);
  CHECK(b.find("yt")->volume == doctest::Approx(0.12f));  // still down
  e.restore(610);
  run_to(e, 620, 900);
  CHECK(b.find("yt")->volume == 0.8f);
  e.restore(1000);
  CHECK(e.depth() == 0);
}

TEST_CASE("duck: ducking again while fading back up keeps the original volume, not the half-way one") {
  FakeBackend b;
  b.add("yt", 0.8f);
  DuckEngine e(b, settings());
  e.duck(0);
  run_to(e, 0, 300);
  e.restore(400);
  e.tick(400);
  e.tick(460);  // part of the way up
  const float mid = b.find("yt")->volume;
  CHECK(mid > 0.13f);
  CHECK(mid < 0.79f);
  e.duck(470);
  run_to(e, 480, 700);
  CHECK(b.find("yt")->volume == doctest::Approx(0.12f));  // the original (0.8), not mid, is what 15% is taken of
  e.restore(800);
  run_to(e, 800, 1000);
  CHECK(b.find("yt")->volume == 0.8f);
}

TEST_CASE("duck: the safety cap releases ducking nobody ended; extend() moves it; a late restore is harmless") {
  FakeBackend b;
  b.add("yt", 0.8f);
  auto s = settings();
  s.cap_s = 60;
  DuckEngine e(b, s);
  e.duck(0);
  run_to(e, 0, 300);
  e.tick(30000);
  CHECK(e.depth() == 1);
  e.extend(40000);  // the turn is alive (a state change)
  e.tick(70000);
  CHECK(e.depth() == 1);
  CHECK(b.find("yt")->volume == doctest::Approx(0.12f));
  e.tick(100001);  // 60 s after the last sign of life
  CHECK(e.depth() == 0);
  run_to(e, 100020, 100300);
  CHECK(b.find("yt")->volume == 0.8f);
  e.restore(101000);  // the turn finally ends
  CHECK(e.depth() == 0);
  e.extend(101100);  // no effect when not ducked
  e.tick(200000);
  CHECK(b.find("yt")->volume == 0.8f);
}

TEST_CASE("duck: restore_all puts back at once what is still where Max left it, and only that") {
  FakeBackend b;
  b.add("a", 0.8f);
  b.add("b", 0.6f);
  DuckEngine e(b, settings());
  e.duck(0);
  e.duck(5);
  run_to(e, 0, 300);
  b.find("b")->volume = 0.4f;
  e.restore_all();
  CHECK(b.find("a")->volume == 0.8f);
  CHECK(b.find("b")->volume == 0.4f);
  CHECK(e.depth() == 0);
  CHECK(e.managed() == 0);
}

TEST_CASE("duck: nothing is loud, nothing is touched; no polling when idle") {
  FakeBackend b;
  b.add("quiet", 0.9f, 0.0f);
  DuckEngine e(b, settings());
  CHECK(e.next_tick_ms() < 0);
  e.duck(0);
  run_to(e, 0, 1000);
  CHECK(b.writes == 0);
  e.restore(1100);
  e.tick(1100);
  CHECK(b.writes == 0);
  CHECK(e.next_tick_ms() < 0);
}

TEST_CASE("duck: the ledger names what is lowered, and an earlier run's leftovers are put back") {
  FakeBackend b;
  b.add("a", 0.8f);
  DuckEngine e(b, settings());
  e.duck(0);
  run_to(e, 0, 300);
  const std::vector<LedgerRow> rows = e.ledger();
  REQUIRE(rows.size() == 1);
  CHECK(rows[0].orig == doctest::Approx(0.8f));
  CHECK(rows[0].target == doctest::Approx(0.12f));
  // Max was killed here.  A new engine finds the row and the session still lowered:
  FakeBackend b2;
  b2.add("a", 0.12f);
  b2.add("c", 0.5f);
  CHECK(DuckEngine::recover(b2, rows) == 1);
  CHECK(b2.find("a")->volume == 0.8f);
  CHECK(b2.find("c")->volume == 0.5f);
  // ... but a session the owner has moved since is not touched
  FakeBackend b3;
  b3.add("a", 0.05f);
  CHECK(DuckEngine::recover(b3, rows) == 0);
  FakeBackend b4;
  b4.add("a", 0.8f);
  CHECK(DuckEngine::recover(b4, rows) == 0);
  // The program restarted: new session key, same program, Windows kept its lowered volume.
  FakeBackend b5;
  b5.add("a2", 0.12f, 0.5f, 1000, "a");
  b5.add("c", 0.12f);
  CHECK(DuckEngine::recover(b5, rows) == 1);
  CHECK(b5.find("a2")->volume == 0.8f);
  CHECK(b5.find("c")->volume == 0.12f);
}

TEST_CASE("duck: settings come from [audio] with the defaults in code, out-of-range values clamped") {
  max::Json cfg = max::config_defaults();
  auto d = DuckSettings::from_config(cfg);
  CHECK(d.enabled);
  CHECK(d.level == doctest::Approx(0.15));
  CHECK(d.min_peak == doctest::Approx(0.02));
  cfg["audio"]["duck_media"] = false;
  cfg["audio"]["duck_level"] = 4.0;
  cfg["audio"]["duck_min_level"] = "loud";
  d = DuckSettings::from_config(cfg);
  CHECK_FALSE(d.enabled);
  CHECK(d.level == 1.0);
  CHECK(d.min_peak == doctest::Approx(0.02));
}

// ---------------------------------------------------------------------------------------------- the app's hooks

namespace {
struct FakeDucker final : IDucker {
  std::mutex mu;
  std::vector<std::string> events;
  int depth = 0, max_depth = 0, restore_nows = 0;
  size_t chimes_at_duck = 99, said_at_duck = 99;
  FakeVoice* voice = nullptr;
  void duck() override {
    std::lock_guard lk(mu);
    if (events.empty() && voice) {
      chimes_at_duck = voice->chimes.size();
      said_at_duck = voice->texts().size();
    }
    events.push_back("duck");
    max_depth = std::max(max_depth, ++depth);
  }
  void restore() override {
    std::lock_guard lk(mu);
    events.push_back("restore");
    --depth;
  }
  void restore_now() override {
    std::lock_guard lk(mu);
    ++restore_nows;
  }
  std::vector<std::string> ev() {
    std::lock_guard lk(mu);
    return events;
  }
};
}  // namespace

TEST_CASE("app: media is ducked the moment Max is called, before any chime or word, and restored when he is idle again") {
  Rig r;
  auto d = std::make_shared<FakeDucker>();
  d->voice = r.voice.get();
  r.opt.duck = d;
  r.cfg["app"]["chimes"] = true;
  r.cfg["app"]["ack_chime"] = false;
  r.ears->wakes = {"", "tell me a joke"};  // the hotkey / the name alone, then a whole request
  r.ears->listens = {std::string("what time is it"), std::nullopt, std::nullopt};
  r.brain->reply = [](const std::string&) { return std::vector<std::string>{"Noon."}; };
  r.start();
  REQUIRE(wait_until([&] { return r.brain->asked_copy().size() >= 2; }));
  REQUIRE(wait_until([&] {
    const auto e = d->ev();
    return e.size() >= 4 && e.back() == "restore";
  }));
  r.stop();
  const auto e = d->ev();
  CHECK(e == std::vector<std::string>{"duck", "restore", "duck", "restore"});  // one pair per conversation, balanced
  CHECK(d->chimes_at_duck == 0);  // ducked before the wake chime ...
  CHECK(d->said_at_duck == 0);    // ... and before "Yeah?"
  CHECK(d->max_depth == 1);
  CHECK(d->depth == 0);
  CHECK(d->restore_nows >= 1);  // shutdown restores for good
}

TEST_CASE("app: media stays ducked through the model's turn and the follow-up window") {
  Rig r;
  auto d = std::make_shared<FakeDucker>();
  r.opt.duck = d;
  r.ears->wakes = {"tell me a joke"};
  r.ears->listens = {std::string("and another"), std::nullopt};
  std::atomic<int> depth_while_thinking{-1};
  r.brain->reply = [&](const std::string&) {
    depth_while_thinking = d->depth;
    return std::vector<std::string>{"Ha."};
  };
  r.start();
  REQUIRE(wait_until([&] { return r.brain->asked_copy().size() >= 2; }));
  CHECK(depth_while_thinking.load() == 1);
  REQUIRE(wait_until([&] { return d->ev().size() >= 2; }));
  r.stop();
  CHECK(d->ev() == std::vector<std::string>{"duck", "restore"});  // one pair for the whole conversation, follow-up included
}

TEST_CASE("app: a phone turn (spoken or not) never ducks the owner's media, a later microphone turn still does") {
  Rig r;
  auto d = std::make_shared<FakeDucker>();
  r.opt.duck = d;
  r.brain->reply = [](const std::string&) { return std::vector<std::string>{"Ok."}; };
  r.start();
  for (bool speak : {true, false}) {
    sleep_ms(200);  // let the app park in its wake wait: a turn posted mid-cycle also queues a hotkey-style "" wake (a mic wake, which ducks)
    std::atomic<bool> done{false};
    max::app::RemoteTurn t;
    t.text = "tell me a joke";
    t.speak = speak;
    t.on_done = [&](bool) { done = true; };
    std::string why;
    REQUIRE(r.app->post_remote_turn(std::move(t), why));
    REQUIRE(wait_until([&] { return done.load(); }));
  }
  CHECK(d->ev().empty());
  { std::lock_guard lk(r.ears->mu); r.ears->wakes.push_back("what time is it"); }
  r.ears->cv.notify_all();
  REQUIRE(wait_until([&] { return d->ev().size() >= 2; }));
  r.stop();
  CHECK(d->ev() == std::vector<std::string>{"duck", "restore"});
  CHECK(d->depth == 0);
}

TEST_CASE("app: a phone turn posted mid-cycle queues no extra mic wake, so media is never ducked (no settle wait)") {
  Rig r;
  auto d = std::make_shared<FakeDucker>();
  r.opt.duck = d;
  r.brain->reply = [](const std::string&) { return std::vector<std::string>{"Ok."}; };
  r.start();
  for (int i = 0; i < 3; ++i) {  // posted right away, back to back: sometimes mid-cycle, sometimes parked
    std::atomic<bool> done{false};
    max::app::RemoteTurn t;
    t.text = "tell me a joke";
    t.on_done = [&](bool) { done = true; };
    std::string why;
    REQUIRE(r.app->post_remote_turn(std::move(t), why));
    REQUIRE(wait_until([&] { return done.load(); }));
  }
  sleep_ms(300);  // an extra "" wake, if one were queued, would run a mic conversation by now
  r.stop();
  CHECK(d->ev().empty());
}
