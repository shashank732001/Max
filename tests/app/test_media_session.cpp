// maxaudio pause-on-wake: PauseEngine against a fake session manager (no GSMTC, no real media), the ledger, crash recovery, on_wake parsing.
#include <doctest/doctest.h>

#include <filesystem>

#include "audio/media_session.hpp"

using max::audio::CombinedDucker;
using max::audio::IDucker;
using max::audio::IMediaBackend;
using max::audio::MediaSession;
using max::audio::OnWake;
using max::audio::PauseEngine;
using max::audio::PauseRow;
using max::audio::PauseSettings;

namespace {

struct FakeMedia final : IMediaBackend {
  std::vector<MediaSession> sessions;
  std::vector<std::string> log;  // "pause:id" / "play:id"
  bool refuse_pause = false;
  std::vector<MediaSession> list() override { return sessions; }
  MediaSession* find(const std::string& id) {
    for (auto& s : sessions)
      if (s.id == id) return &s;
    return nullptr;
  }
  bool pause(const std::string& id) override {
    auto* s = find(id);
    if (!s || refuse_pause) return false;
    log.push_back("pause:" + id);
    s->playing = false;
    s->paused = true;
    return true;
  }
  bool play(const std::string& id) override {
    auto* s = find(id);
    if (!s) return false;
    log.push_back("play:" + id);
    s->playing = true;
    s->paused = false;
    return true;
  }
  void add(const std::string& id, bool playing, bool paused = false, bool can_pause = true) {
    MediaSession s;
    s.id = id;
    s.playing = playing;
    s.paused = paused;
    s.can_pause = can_pause;
    s.track = "song-" + id;
    sessions.push_back(s);
  }
  // What the owner doing something looks like to the backend.
  void owner_plays(const std::string& id) {
    auto* s = find(id);
    s->playing = true;
    s->paused = false;
    ++s->plays;
  }
  void owner_pauses(const std::string& id) {
    auto* s = find(id);
    s->playing = false;
    s->paused = true;
  }
};

PauseEngine make(FakeMedia& m, int64_t* clock = nullptr) {
  static int64_t fixed = 1000;
  return PauseEngine(m, PauseSettings{}, [clock] { return clock ? *clock : fixed; });
}

}  // namespace

TEST_CASE("pause: only sessions that are Playing and can pause are paused, and only those are resumed") {
  FakeMedia m;
  m.add("music", true);
  m.add("owner_paused", false, true);
  m.add("stopped", false, false);
  m.add("nocontrol", true, false, false);
  PauseEngine e = make(m);
  e.duck(0);
  CHECK(m.log == std::vector<std::string>{"pause:music"});
  e.restore(10);
  CHECK(m.log == std::vector<std::string>{"pause:music", "play:music"});
  CHECK(m.find("owner_paused")->paused);
  CHECK(e.rows().empty());
}

TEST_CASE("pause: a refused pause leaves no row (the ducker covers it)") {
  FakeMedia m;
  m.add("m", true);
  m.refuse_pause = true;
  PauseEngine e = make(m);
  e.duck(0);
  CHECK(e.rows().empty());
  e.restore(1);
  CHECK(m.log.empty());
}

TEST_CASE("pause: owner changes during the conversation are never overridden") {
  FakeMedia m;
  m.add("a", true);
  m.add("b", true);
  m.add("c", true);
  m.add("d", true);
  m.add("e", true);
  PauseEngine e = make(m);
  e.duck(0);
  m.log.clear();
  m.owner_plays("a");                                // owner pressed play: it plays, nothing to resume
  m.owner_plays("b");                                // owner pressed play, then pause again: net Paused but changed
  m.owner_pauses("b");
  m.find("c")->track = "other";                      // owner switched track while paused
  m.sessions.erase(m.sessions.begin() + 3);          // d vanished
  m.find("e")->playing = false, m.find("e")->paused = false;  // e was stopped meanwhile
  e.restore(5);
  CHECK(m.log.empty());
  CHECK(e.rows().empty());
}

TEST_CASE("pause: nesting like DuckEngine, restore_all at once, safety cap") {
  FakeMedia m;
  m.add("a", true);
  PauseEngine e = make(m);
  e.duck(0);
  e.duck(10);
  CHECK(e.depth() == 2);
  e.restore(20);
  CHECK(m.log == std::vector<std::string>{"pause:a"});  // one more restore needed
  e.restore(30);
  CHECK(m.log == std::vector<std::string>{"pause:a", "play:a"});
  e.restore(40);  // extra restore: no-op
  CHECK(e.depth() == 0);

  m.log.clear();
  m.owner_plays("a");  // plays again (new pause cycle)
  e.duck(100);
  e.duck(101);
  e.restore_all();
  CHECK(e.depth() == 0);
  CHECK(m.log == std::vector<std::string>{"pause:a", "play:a"});

  m.log.clear();
  e.duck(1000);
  e.tick(1000 + 59'000);
  CHECK(e.depth() == 1);
  e.extend(1000 + 59'000);
  e.tick(1000 + 100'000);
  CHECK(e.depth() == 1);
  e.tick(1000 + 59'000 + 61'000);  // nobody extended: released
  CHECK(e.depth() == 0);
  CHECK(m.log == std::vector<std::string>{"pause:a", "play:a"});
}

TEST_CASE("pause: a session that starts playing mid-conversation is not ours") {
  FakeMedia m;
  m.add("a", true);
  PauseEngine e = make(m);
  e.duck(0);
  m.add("late", true);
  e.duck(5);  // nested duck (a follow-up turn) does not scan again
  e.restore(6);
  e.restore(7);
  CHECK(m.find("late")->playing);
  CHECK(m.log == std::vector<std::string>{"pause:a", "play:a"});
}

TEST_CASE("pause ledger: round trip, deleted when empty") {
  const auto p = std::filesystem::temp_directory_path() / "max_media_pause_test.tsv";
  std::filesystem::remove(p);
  max::audio::write_pause_ledger(p, {{"app.one", 123, "t", 4}, {"app.two|1", 456, {}, 0}});
  const auto rows = max::audio::read_pause_ledger(p);
  REQUIRE(rows.size() == 2);
  CHECK(rows[0].id == "app.one");
  CHECK(rows[0].paused_at == 123);
  CHECK(rows[1].id == "app.two|1");
  CHECK(rows[1].paused_at == 456);
  max::audio::write_pause_ledger(p, {});
  CHECK_FALSE(std::filesystem::exists(p));
  CHECK(max::audio::read_pause_ledger(p).empty());
}

TEST_CASE("pause: crash recovery resumes young Paused rows only") {
  FakeMedia m;
  m.add("young", false, true);
  m.add("old", false, true);
  m.add("playing", true);
  m.add("gone_playing", false, false);
  const int64_t now = 10'000;
  std::vector<PauseRow> rows = {{"young", now - 60}, {"old", now - 301}, {"playing", now - 10}, {"missing", now - 10}, {"gone_playing", now - 10}};
  CHECK(PauseEngine::recover(m, rows, now) == 1);
  CHECK(m.log == std::vector<std::string>{"play:young"});
  CHECK(m.find("old")->paused);
  CHECK(PauseEngine::recover(m, {}, now) == 0);
}

TEST_CASE("pause: a ledger written by an engine survives a crash into recovery") {
  FakeMedia m;
  m.add("a", true);
  int64_t clock = 5000;
  PauseEngine e = make(m, &clock);
  e.duck(0);
  const auto p = std::filesystem::temp_directory_path() / "max_media_pause_test2.tsv";
  max::audio::write_pause_ledger(p, e.rows());
  // Max is killed; a new run finds the session still Paused
  clock = 5100;
  CHECK(PauseEngine::recover(m, max::audio::read_pause_ledger(p), clock) == 1);
  CHECK(m.find("a")->playing);
  std::filesystem::remove(p);
}

TEST_CASE("pause: on_wake parses, default duck, junk is duck") {
  max::Json cfg = max::config_defaults();
  CHECK(max::audio::parse_on_wake(cfg) == OnWake::Duck);
  cfg["audio"]["on_wake"] = "pause";
  CHECK(max::audio::parse_on_wake(cfg) == OnWake::Pause);
  cfg["audio"]["on_wake"] = "PAUSE";
  CHECK(max::audio::parse_on_wake(cfg) == OnWake::Pause);
  cfg["audio"]["on_wake"] = "mute";
  CHECK(max::audio::parse_on_wake(cfg) == OnWake::Duck);
  cfg["audio"]["on_wake"] = 3;
  CHECK(max::audio::parse_on_wake(cfg) == OnWake::Duck);
}

TEST_CASE("pause: CombinedDucker drives both, tolerates a null second") {
  struct Count final : IDucker {
    int d = 0, r = 0, x = 0, n = 0;
    void duck() override { ++d; }
    void restore() override { ++r; }
    void extend() override { ++x; }
    void restore_now() override { ++n; }
  };
  auto a = std::make_shared<Count>(), b = std::make_shared<Count>();
  CombinedDucker c(a, b);
  c.duck();
  c.extend();
  c.restore();
  c.restore_now();
  CHECK(a->d + a->r + a->x + a->n == 4);
  CHECK(b->d + b->r + b->x + b->n == 4);
  CombinedDucker solo(a, nullptr);
  solo.duck();
  CHECK(a->d == 2);
}
