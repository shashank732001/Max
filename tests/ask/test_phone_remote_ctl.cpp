// The control PIN and the remote session manager (docs/PHONE_PLAN.md "Remote screen"), with a fake PC and a fake clock.
#include <doctest/doctest.h>

#include <windows.h>

#include <atomic>
#include <filesystem>
#include <fstream>
#include <sstream>

#include <nlohmann/json.hpp>

#include "ask/phone_remote_ctl.hpp"

using namespace max::ask;
namespace fs = std::filesystem;

namespace {
struct Dir {
  fs::path p;
  Dir() {
    static std::atomic<int> n{0};
    p = fs::temp_directory_path() / ("max_remote_ctl_" + std::to_string(GetCurrentProcessId()) + "_" + std::to_string(n++));
    fs::create_directories(p);
  }
  ~Dir() {
    std::error_code ec;
    fs::remove_all(p, ec);
  }
};

struct Desk : RemoteDesktop {
  std::atomic<int> releases{0};
  std::optional<Frame> frame(int, uint64_t, std::string&) override { return std::nullopt; }
  Sent input(const nlohmann::json&, std::string&) override { return {}; }
  void release_all() override { ++releases; }
  std::optional<std::string> clipboard_get(std::string&) override { return std::nullopt; }
  bool clipboard_set(const std::string&) override { return true; }
  bool lock() override { return true; }
};

struct Rig {
  Dir dir;
  double t = 1000;
  std::shared_ptr<ControlPin> pin = std::make_shared<ControlPin>(dir.p);
  std::shared_ptr<Desk> desk = std::make_shared<Desk>();
  std::shared_ptr<RemoteSessions> rs;
  std::vector<std::pair<bool, std::string>> changes;
  PhoneDevice a{"devA", "Alice phone", "", ""}, b{"devB", "Bob phone", "", ""};
  explicit Rig(bool enabled = true, bool set_pin = true) {
    RemoteSessions::Opts o;
    o.enabled = enabled;
    o.now = [this] { return t; };
    rs = std::make_shared<RemoteSessions>(o, pin, desk);
    rs->on_change = [this](bool on, const std::string& n) { changes.emplace_back(on, n); };
    if (set_pin) REQUIRE(pin->set("482916"));
  }
};
}  // namespace

TEST_CASE("control pin: stored as salted PBKDF2, never in clear; format is checked") {
  Dir d;
  ControlPin p(d.p);
  CHECK_FALSE(p.is_set());
  CHECK_FALSE(p.check("482916"));
  for (const char* bad : {"", "12345", "1234567890123", "12345a", "12 456"}) CHECK_FALSE(p.set(bad));
  CHECK_FALSE(p.is_set());
  REQUIRE(p.set("482916"));
  CHECK(p.check("482916"));
  CHECK_FALSE(p.check("482917"));
  CHECK_FALSE(p.check(""));
  std::stringstream ss;
  {
    std::ifstream f(d.p / ControlPin::file_name(), std::ios::binary);
    ss << f.rdbuf();
  }
  const auto j = nlohmann::json::parse(ss.str());
  CHECK(j["v"] == 1);
  CHECK(j["iter"] == 310000);
  CHECK(j["salt"].get<std::string>().size() == 32);
  CHECK(j["hash"].get<std::string>().size() == 64);
  CHECK(ss.str().find("482916") == std::string::npos);
  ControlPin again(d.p);  // survives a restart
  CHECK(again.check("482916"));
  CHECK_FALSE(again.check("111111"));
  const std::string old_hash = j["hash"];
  REQUIRE(p.set("482916"));  // a new salt every time
  std::ifstream f2(d.p / ControlPin::file_name(), std::ios::binary);
  CHECK(nlohmann::json::parse(f2)["hash"].get<std::string>() != old_hash);
}

TEST_CASE("remote sessions: off, no PIN, wrong PINs, lockout and reset") {
  {
    Rig r(false);
    const auto s = r.rs->start(r.a, "482916");
    CHECK((s.status == 403 && s.code == "off"));
  }
  {
    Rig r(true, false);
    const auto s = r.rs->start(r.a, "482916");
    CHECK((s.status == 403 && s.code == "no_pin"));
  }
  Rig r;
  for (int i = 1; i <= 4; ++i) {
    const auto s = r.rs->start(r.a, "000000");
    CHECK(s.code == "bad_pin");
    CHECK(s.tries_left == 5 - i);
  }
  auto s = r.rs->start(r.b, "000000");  // the counter is shared by every device
  CHECK((s.status == 429 && s.code == "locked_out" && s.retry_after_s == 900));
  s = r.rs->start(r.a, "482916");  // even the right PIN waits
  CHECK(s.code == "locked_out");
  CHECK(r.rs->status(r.a.id).locked_out_s > 0);
  r.t += 899;
  CHECK(r.rs->start(r.a, "482916").code == "locked_out");
  r.t += 2;
  s = r.rs->start(r.a, "482916");
  CHECK(s.ok);
  CHECK(s.session.size() == 64);
  CHECK(r.changes.size() == 1);
  CHECK(r.changes[0].first);
  r.rs->end_all("test");

  // 15 wrong in total disables it until the PIN is set again at the PC
  Rig q;
  for (int round = 0; round < 3; ++round) {
    RemoteStartResult last;
    for (int i = 0; i < 5; ++i) last = q.rs->start(q.a, "000000");
    CHECK((last.code == "locked_out" || last.code == "pin_reset_needed"));
    q.t += 1000;
  }
  CHECK(q.rs->start(q.a, "482916").code == "pin_reset_needed");
  CHECK(q.pin->set("135790"));
  CHECK(q.rs->start(q.a, "135790").ok);
}

TEST_CASE("remote sessions: one at a time, restart replaces, device and session must match") {
  Rig r;
  const auto sa = r.rs->start(r.a, "482916");
  REQUIRE(sa.ok);
  const auto busy = r.rs->start(r.b, "482916");
  CHECK((busy.status == 409 && busy.code == "busy" && busy.holder == "Alice phone"));
  CHECK(r.rs->touch(r.a.id, sa.session));
  CHECK_FALSE(r.rs->touch(r.b.id, sa.session));
  CHECK_FALSE(r.rs->touch(r.a.id, std::string(64, 'a')));
  const auto st = r.rs->status(r.b.id);
  CHECK((st.active && !st.mine && st.holder == "Alice phone"));
  CHECK(r.rs->status(r.a.id).mine);
  const auto again = r.rs->start(r.a, "482916");
  REQUIRE(again.ok);
  CHECK(again.session != sa.session);
  CHECK_FALSE(r.rs->touch(r.a.id, sa.session));
  CHECK(r.desk->releases == 1);
  r.rs->end(r.b.id, again.session, "phone");  // not the holder: nothing happens
  CHECK(r.rs->touch(r.a.id, again.session));
  r.rs->end(r.a.id, again.session, "phone");
  CHECK_FALSE(r.rs->touch(r.a.id, again.session));
  CHECK(r.desk->releases == 2);
  CHECK(r.changes.back() == std::pair<bool, std::string>{false, "Alice phone"});
}

TEST_CASE("remote sessions: idle limit, hard cap and stop on the PC") {
  Rig r;
  auto s = r.rs->start(r.a, "482916");
  REQUIRE(s.ok);
  r.t += 299;
  CHECK(r.rs->touch(r.a.id, s.session));  // refreshes
  r.t += 299;
  CHECK(r.rs->touch(r.a.id, s.session));
  r.t += 299;
  CHECK(r.rs->touch(r.a.id, s.session, false));  // polling the screen does not keep the session alive
  r.t += 2;
  r.rs->expire();
  CHECK_FALSE(r.rs->status(r.a.id).active);
  CHECK(r.desk->releases == 1);
  CHECK_FALSE(r.changes.back().first);

  s = r.rs->start(r.a, "482916");
  REQUIRE(s.ok);
  for (int i = 0; i < 13; ++i) {  // busy the whole time: only the 60 minute cap ends it
    r.t += 290;
    if (i < 12) CHECK(r.rs->touch(r.a.id, s.session));
  }
  CHECK_FALSE(r.rs->touch(r.a.id, s.session));
  CHECK(r.desk->releases == 2);

  s = r.rs->start(r.a, "482916");
  REQUIRE(s.ok);
  r.rs->stop_on_pc();
  CHECK_FALSE(r.rs->touch(r.a.id, s.session));
  CHECK(r.desk->releases == 3);
  auto refused = r.rs->start(r.a, "482916");
  CHECK((refused.status == 403 && refused.code == "stopped_on_pc"));
  CHECK(r.rs->status(r.a.id).stopped_on_pc);
  r.rs->allow_again();
  CHECK(r.rs->start(r.a, "482916").ok);
  r.rs->end_all("server stop");
  CHECK(r.desk->releases == 4);
}
