// Phone pairing: code (6 digits, 5 minutes, single use, 5 wrong tries), device store (token only as SHA-256), verify.
#include <doctest/doctest.h>

#include <windows.h>

#include <atomic>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>

#include "ask/http.hpp"
#include "ask/phone_pair.hpp"
#include "ask/tls.hpp"

using namespace max::ask;
namespace fs = std::filesystem;

namespace {
struct TmpDir {
  fs::path p;
  TmpDir() {
    static std::atomic<int> n{0};
    p = fs::temp_directory_path() / ("max_phone_pair_" + std::to_string(GetCurrentProcessId()) + "_" + std::to_string(n++));
    fs::create_directories(p);
  }
  ~TmpDir() {
    std::error_code ec;
    fs::remove_all(p, ec);
  }
};
std::string slurp(const fs::path& f) {
  std::ifstream in(f, std::ios::binary);
  std::stringstream ss;
  ss << in.rdbuf();
  return ss.str();
}
}  // namespace

TEST_CASE("phone pair: code is 6 digits, random, valid 5 minutes") {
  TmpDir d;
  int64_t t = 1'000'000;
  PhonePairing p(d.p, [&] { return t; });
  CHECK(p.code_expires_at() == 0);
  std::set<std::string> seen;
  for (int i = 0; i < 20; ++i) {
    const std::string c = p.new_code();
    REQUIRE(c.size() == 6);
    CHECK(c.find_first_not_of("0123456789") == std::string::npos);
    seen.insert(c);
  }
  CHECK(seen.size() > 15);  // not constant
  const std::string c = p.new_code();
  CHECK(p.code_expires_at() == t + 300);
  t += 299;
  CHECK(p.code_expires_at() == t + 1);
  t += 1;  // exactly 300 s: gone
  CHECK(p.code_expires_at() == 0);
  const auto r = p.redeem(c, "iPhone");
  CHECK(!r.ok);
  CHECK(p.device_count() == 0);
}

TEST_CASE("phone pair: single use, token returned once, only its SHA-256 on disk") {
  TmpDir d;
  PhonePairing p(d.p);
  const std::string code = p.new_code();
  const PairResult r = p.redeem(code, "  Sam's iPhone\x01  ");
  REQUIRE(r.ok);
  CHECK(is_valid_token(r.token));
  CHECK(r.device_id.size() == 16);
  CHECK(!p.redeem(code, "again").ok);  // used up
  CHECK(p.code_expires_at() == 0);
  CHECK(p.device_count() == 1);
  CHECK(p.list()[0].name == "Sam's iPhone");

  const std::string file = slurp(d.p / "phone_devices.json");
  CHECK(file.find(r.token) == std::string::npos);
  CHECK(file.find(sha256_hex(r.token.data(), r.token.size())) != std::string::npos);
  CHECK(file.find("token_sha256") != std::string::npos);
  CHECK(file.find(code) == std::string::npos);

  // a restart reads the store
  PhonePairing again(d.p);
  CHECK(again.device_count() == 1);
  const auto dev = again.verify(r.token);
  REQUIRE(dev);
  CHECK(dev->name == "Sam's iPhone");
  CHECK(dev->id == r.device_id);
  CHECK(!again.verify(std::string(64, 'a')));
  CHECK(!again.verify(""));
  CHECK(!again.verify(r.token.substr(1)));
}

TEST_CASE("phone pair: five wrong tries lock out that peer only; 20 overall kill the code") {
  TmpDir d;
  PhonePairing p(d.p);
  const std::string code = p.new_code();
  const std::string wrong = code == "000000" ? "000001" : "000000";
  for (int i = 0; i < 5; ++i) CHECK(!p.redeem(wrong, "x", 1).ok);
  CHECK(p.code_expires_at() != 0);        // one noisy host cannot burn the code
  CHECK(!p.redeem(code, "x", 1).ok);      // but it is locked out, even with the right code
  for (uint32_t ip = 2; ip <= 4; ++ip)    // 5 + 15 = 20 wrong overall: the backstop kills it
    for (int i = 0; i < 5; ++i) CHECK(!p.redeem(wrong, "x", ip).ok);
  CHECK(p.code_expires_at() == 0);
  CHECK(!p.redeem(code, "x", 9).ok);
  CHECK(p.device_count() == 0);
  const std::string c1 = p.new_code();    // a legitimate phone on another address still pairs
  for (int i = 0; i < 5; ++i) CHECK(!p.redeem(c1 == wrong ? "999999" : wrong, "x", 1).ok);
  CHECK(p.redeem(c1, "x", 2).ok);
  p.forget_all();
  // a fresh code starts clean
  const std::string c2 = p.new_code();
  CHECK(!p.redeem(wrong == c2 ? "999999" : wrong, "x").ok);
  CHECK(p.redeem(c2, "x").ok);
}

TEST_CASE("phone pair: forget_all empties the store and the file; list, last_seen, name defaults") {
  TmpDir d;
  int64_t t = 1'700'000'000;  // 2023-11-14T22:13:20Z
  PhonePairing p(d.p, [&] { return t; });
  const PairResult a = p.redeem(p.new_code(), "");
  REQUIRE(a.ok);
  CHECK(p.list()[0].name == "iPhone");
  CHECK(p.list()[0].created == "2023-11-14T22:13:20Z");
  const PairResult b = p.redeem(p.new_code(), std::string(200, 'x'));
  REQUIRE(b.ok);
  CHECK(p.list()[1].name.size() == 40);
  CHECK(p.device_count() == 2);
  t += 120;
  REQUIRE(p.verify(a.token));
  CHECK(p.list()[0].last_seen == "2023-11-14T22:15:20Z");
  p.forget_all();
  CHECK(p.device_count() == 0);
  CHECK(!p.verify(a.token));
  CHECK(slurp(d.p / "phone_devices.json").find("token_sha256") == std::string::npos);
  PhonePairing again(d.p);
  CHECK(again.device_count() == 0);
}

TEST_CASE("phone pair: a corrupt device file means nobody is paired") {
  TmpDir d;
  { std::ofstream(d.p / "phone_devices.json") << "{ not json"; }
  PhonePairing p(d.p);
  CHECK(p.device_count() == 0);
  CHECK(!p.verify(std::string(64, '0')));
}

TEST_CASE("phone pair: idle expiry") {
  const int64_t day = 86400;
  TmpDir d;
  int64_t t = 1'700'000'000;
  PhonePairing p(d.p, [&] { return t; }, 30);
  const PairResult a = p.redeem(p.new_code(), "A");
  const PairResult b = p.redeem(p.new_code(), "B");
  REQUIRE(a.ok);
  REQUIRE(b.ok);
  t += 29 * day;
  CHECK(p.verify(a.token));  // inside the window, and refreshes last_seen
  t += 29 * day;             // 58 days since pairing, 29 since A's last use
  CHECK(p.verify(a.token));
  CHECK(!p.verify(b.token));  // 58 days idle: expired and removed
  CHECK(p.device_count() == 1);
  CHECK(p.list()[0].name == "A");
  t += 31 * day;
  CHECK(!p.verify(a.token));
  CHECK(p.device_count() == 0);
  PhonePairing again(d.p, [&] { return t; }, 30);
  CHECK(again.device_count() == 0);  // removal was saved
}

TEST_CASE("phone pair: idle expiry 0 never expires; bad date fails closed; missing last_seen counts as now") {
  TmpDir d;
  int64_t t = 1'700'000'000;
  std::string tok;
  {
    PhonePairing p(d.p, [&] { return t; }, 0);
    const PairResult a = p.redeem(p.new_code(), "A");
    REQUIRE(a.ok);
    tok = a.token;
    t += 3650LL * 86400;
    CHECK(p.verify(tok));
  }
  // damage last_seen
  auto edit = [&](const std::string& val) {
    std::string s = slurp(d.p / "phone_devices.json");
    const size_t k = s.find("\"last_seen\"");
    const size_t q1 = s.find('"', k + 11), q2 = s.find('"', q1 + 1);
    s.replace(q1 + 1, q2 - q1 - 1, val);
    std::ofstream(d.p / "phone_devices.json", std::ios::binary | std::ios::trunc) << s;
  };
  edit("garbage");
  PhonePairing bad(d.p, [&] { return t; }, 30);
  CHECK(!bad.verify(tok));
  CHECK(bad.device_count() == 0);
  // old file without a usable last_seen: counts as used at load time
  TmpDir d2;
  int64_t t2 = 1'700'000'000;
  std::string tok2;
  {
    PhonePairing p(d2.p, [&] { return t2; });
    tok2 = p.redeem(p.new_code(), "A").token;
  }
  {
    std::string s = slurp(d2.p / "phone_devices.json");
    const size_t k = s.find("\"last_seen\"");
    const size_t q1 = s.find('"', k + 11), q2 = s.find('"', q1 + 1);
    s.erase(q1 + 1, q2 - q1 - 1);  // last_seen = ""
    std::ofstream(d2.p / "phone_devices.json", std::ios::binary | std::ios::trunc) << s;
  }
  t2 += 400LL * 86400;
  PhonePairing old(d2.p, [&] { return t2; }, 30);
  REQUIRE(old.device_count() == 1);
  CHECK(old.verify(tok2));
}
