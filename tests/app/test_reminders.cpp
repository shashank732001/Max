// maxapp: reminders.  Fake clock (local wall time via mktime) and fake storage; the engine is driven with tick().
#include <doctest/doctest.h>

#include <chrono>

#include "app/reminders.hpp"

using namespace max::app;

namespace {
time_t local(int y, int mo, int d, int h, int mi) {
  tm t{};
  t.tm_year = y - 1900;
  t.tm_mon = mo - 1;
  t.tm_mday = d;
  t.tm_hour = h;
  t.tm_min = mi;
  t.tm_isdst = -1;
  return mktime(&t);
}
struct RRig {
  time_t now = local(2026, 12, 4, 17, 0);  // a Friday
  std::vector<std::pair<std::string, std::string>> fires;
  std::optional<std::string> stored;
  int corrupt = 0;
  std::string last;
  ReminderDeps deps() {
    ReminderDeps d;
    d.now = [this] { return now; };
    d.on_fire = [this](const std::string& l, const std::string& t) { fires.emplace_back(l, t); };
    d.load = [this] { return stored; };
    d.save = [this](const std::string& s) { stored = s; };
    d.on_corrupt = [this] { ++corrupt; };
    return d;
  }
  std::unique_ptr<ReminderManager> m = std::make_unique<ReminderManager>(deps());
  bool add(ReminderSpec s) {
    bool ok = false;
    last = m->add(s, ok);
    return ok;
  }
};
ReminderSpec in(int min, std::string text = "stretch") {
  ReminderSpec s;
  s.text = std::move(text);
  s.in_minutes = min;
  return s;
}
ReminderSpec at(std::string when, std::string repeat = "") {
  ReminderSpec s;
  s.text = "briefing";
  s.at = std::move(when);
  s.repeat = std::move(repeat);
  return s;
}
}  // namespace

TEST_CASE("reminders: in_minutes fires at the right time, once") {
  RRig r;
  REQUIRE(r.add(in(5)));
  r.now += 299;
  r.m->tick();
  CHECK(r.fires.empty());
  r.now += 1;
  r.m->tick();
  REQUIRE(r.fires.size() == 1);
  CHECK(r.fires[0].first == "Reminder: stretch");
  r.now += 600;
  r.m->tick();
  CHECK(r.fires.size() == 1);
  CHECK(r.m->count() == 0);
}

TEST_CASE("reminders: HH:MM rolls over to tomorrow, full dates in the past are refused") {
  RRig r;  // 17:00
  REQUIRE(r.add(at("08:00")));
  r.now = local(2026, 12, 5, 7, 59);
  r.m->tick();
  CHECK(r.fires.empty());
  r.now = local(2026, 12, 5, 8, 0);
  r.m->tick();
  CHECK(r.fires.size() == 1);
  CHECK_FALSE(r.add(at("2026-12-04T09:00")));
  CHECK(r.last == "That time has passed.");
  CHECK_FALSE(r.add(at("25:00")));
}

TEST_CASE("reminders: daily and weekdays advance, Friday to Monday") {
  RRig r;
  REQUIRE(r.add(at("2026-12-04T18:00", "weekdays")));
  REQUIRE(r.add(at("2026-12-04T18:00", "daily")));
  r.now = local(2026, 12, 4, 18, 0);
  r.m->tick();
  CHECK(r.fires.size() == 2);
  CHECK(r.m->count() == 2);
  r.now = local(2026, 12, 5, 18, 0);  // Saturday: only the daily one
  r.m->tick();
  CHECK(r.fires.size() == 3);
  r.now = local(2026, 12, 6, 18, 0);  // Sunday
  r.m->tick();
  CHECK(r.fires.size() == 4);
  r.now = local(2026, 12, 7, 18, 0);  // Monday: both
  r.m->tick();
  CHECK(r.fires.size() == 6);
  r.m->tick();
  CHECK(r.fires.size() == 6);  // never twice for one slot
}

TEST_CASE("reminders: a cancelled reminder never fires") {
  RRig r;
  REQUIRE(r.add(in(1)));
  REQUIRE(r.add(in(1, "keep")));
  CHECK(r.m->cancel("1") == "Cancelled #1.");
  r.now += 60;
  r.m->tick();
  REQUIRE(r.fires.size() == 1);
  CHECK(r.fires[0].first == "Reminder: keep");
  REQUIRE(r.add(in(1)));
  CHECK(r.m->cancel("all") == "Cancelled 1 reminder(s).");
}

TEST_CASE("reminders: save and load round-trip, a corrupt blob is quarantined") {
  RRig r;
  ReminderSpec s = in(30);
  s.then = "open the preview";
  REQUIRE(r.add(s));
  REQUIRE(r.stored.has_value());
  ReminderManager m2(r.deps());
  m2.load();
  CHECK(m2.count() == 1);
  CHECK(m2.list().find("with follow-up") != std::string::npos);
  r.stored = "not json {";
  ReminderManager m3(r.deps());
  m3.load();
  CHECK(m3.count() == 0);
  CHECK(r.corrupt == 1);
}

TEST_CASE("reminders: late within grace fires, beyond grace drops the follow-up") {
  RRig r;
  ReminderSpec s = in(10);
  s.then = "do the thing";
  REQUIRE(r.add(s));
  REQUIRE(r.add(s));
  ReminderManager m2(r.deps());  // Max restarted
  m2.load();
  r.now += 600 + 9 * 60;
  m2.tick();
  REQUIRE(r.fires.size() == 2);
  CHECK(r.fires[0].second == "do the thing");

  RRig r2;
  REQUIRE(r2.add(s));
  ReminderSpec rep = at("2026-12-04T18:00", "daily");
  rep.then = "x";
  REQUIRE(r2.add(rep));
  r2.now = local(2026, 12, 4, 20, 0);  // way past both
  r2.m->tick();
  REQUIRE(r2.fires.size() == 1);  // the repeat skipped silently
  CHECK(r2.fires[0].first.rfind("Missed earlier at ", 0) == 0);
  CHECK(r2.fires[0].second.empty());
  CHECK(r2.m->count() == 1);
}

TEST_CASE("reminders: caps, validation and secrets") {
  RRig r;
  auto d = r.deps();
  d.max_active = 2;
  ReminderManager m(d);
  bool ok = false;
  m.add(in(1), ok);
  m.add(in(2), ok);
  CHECK(ok);
  m.add(in(3), ok);
  CHECK_FALSE(ok);
  CHECK_FALSE(r.add(in(0)));
  CHECK_FALSE(r.add(in(10081)));
  ReminderSpec both = in(5);
  both.at = "09:00";
  CHECK_FALSE(r.add(both));
  CHECK_FALSE(r.add(in(5, std::string(201, 'a'))));
  ReminderSpec sec = in(5);
  sec.then = "use sk-ant-api03-abcdefghijklmnopqrstuvwxyz0123456789ABCDEF to log in";
  CHECK_FALSE(r.add(sec));
  CHECK(r.m->count() == 0);
}

TEST_CASE("reminders: stop() while waiting returns promptly") {
  RRig r;
  r.m->start();
  const auto t0 = std::chrono::steady_clock::now();
  r.m->stop();
  CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(2));
}
