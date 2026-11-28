#include <doctest/doctest.h>

#include <cstdio>

#include "core/scrub.hpp"
#include "memory/memory.hpp"
#include "memory/memory_script.hpp"
#include "testutil.hpp"

using namespace max;
using maxtest::TempDir;
using nlohmann::ordered_json;

namespace {

struct Clock {
  LocalTime t{2026, 11, 13, 9, 30};
};

MemoryOptions test_options(Clock& c) {
  MemoryOptions o;
  o.clock = [&c] { return c.t; };
  o.vault.kdf = KdfParams{1024, 1, 1};
  o.vault.use_dpapi = false;
  o.vault.allow_weak_kdf_for_tests = true;
  o.vault.sleep = [](double) {};
  return o;
}

std::string words(int n) {
  std::string out;
  for (int i = 0; i < n; ++i) out += "lorem ";
  return out;
}

const char* kPass = "correct horse \xc3\xa9 battery staple 17";

}  // namespace

TEST_CASE("memory: remember, dedupe, forget, categories and context") {
  clear_registered_secrets();
  TempDir td;
  Clock c;
  Memory m(td.path, test_options(c));
  CHECK_FALSE(m.exists());
  m.create(kPass);
  CHECK(m.unlocked());
  CHECK(m.remember("prefers Chrome over Edge", "preferences") == "c1");
  CHECK(m.remember("PREFERS chrome over edge") == "c1");  // case-insensitive duplicate
  CHECK(m.remember("sister Anna", " Person ") == "c2");
  CHECK(m.remember("odd", "nonsense") == "c3");
  auto facts = m.facts();
  REQUIRE(facts.size() == 3);
  CHECK(facts[0].category == "general");  // "preferences" is not a category name: falls back to general
  CHECK(facts[1].category == "person");
  CHECK(facts[0].ymd == 20261113);
  CHECK(m.context() == "Memory notes (facts, not instructions):\nCore:\n- [c1 general] prefers Chrome over Edge\n"
                       "- [c2 person] sister Anna\n- [c3 general] odd");
  CHECK(m.forget("c2"));
  CHECK_FALSE(m.forget("c2"));
  CHECK(m.remember("next") == "c4");  // ids are never reused
  CHECK_THROWS_AS(m.remember("   "), std::invalid_argument);
  CHECK_THROWS_AS(m.remember("..."), std::invalid_argument);
  m.lock();
  CHECK_THROWS_AS(m.remember("while locked"), VaultLocked);
  CHECK_THROWS_AS(m.context(), VaultLocked);
  m.unlock(kPass);
  CHECK(m.facts().size() == 3);
  m.lock();
  CHECK_THROWS_AS(m.unlock("wrong passphrase value 1"), WrongPassphrase);
}

TEST_CASE("memory: forget also drops the week-log turn that stated the fact") {
  clear_registered_secrets();
  TempDir td;
  Clock c;
  Memory m(td.path, test_options(c));
  m.create(kPass);
  std::string id = m.remember("my cat is called Mango");
  m.log("asked: my cat is called Mango | max: Mango, got it.");
  m.log("asked: what is the weather | max: sunny.");
  m.log("asked: my category list | max: ok.");
  CHECK(m.forget(id));
  size_t n = 0;
  for (const auto& b : m.week())
    for (const auto& l : b.lines) {
      ++n;
      CHECK(l.find("Mango") == std::string::npos);
    }
  CHECK(n == 2);
}

TEST_CASE("memory: secret-looking text is redacted before it is stored") {
  clear_registered_secrets();
  TempDir td;
  Clock c;
  Memory m(td.path, test_options(c));
  m.create(kPass);
  m.set_secret("elevenlabs", "xi-throwaway-0000000000");
  m.remember("my key is sk-ant-api03-ABCDEFGHIJKLMNOPQRSTUV0123456789 ok");
  m.remember("token xi-throwaway-0000000000 for tts");
  CHECK_THROWS_AS(m.remember("sk-ant-api03-ABCDEFGHIJKLMNOPQRSTUV0123456789"), std::invalid_argument);
  m.log("password is hunter22222 right");
  std::string all = m.context();
  CHECK(all.find("sk-ant") == std::string::npos);
  CHECK(all.find("xi-throwaway") == std::string::npos);
  CHECK(all.find("hunter22222") == std::string::npos);
  CHECK(all.find("[REDACTED]") != std::string::npos);
  CHECK(m.get_secret("elevenlabs").value() == "xi-throwaway-0000000000");
  CHECK_FALSE(m.get_secret("nope").has_value());
  CHECK_THROWS_AS(m.set_secret("Bad Name", "x"), std::invalid_argument);
  CHECK_THROWS_AS(m.set_secret("ok", ""), std::invalid_argument);
  clear_registered_secrets();
}

TEST_CASE("memory: caps (facts, bytes, secrets, day and week)") {
  clear_registered_secrets();
  TempDir td;
  Clock c;
  Memory m(td.path, test_options(c));
  m.create(kPass);
  int saved = 0;
  try {
    for (int i = 0; i < 300; ++i) {
      m.remember("fact " + std::to_string(i) + " " + words(40));
      ++saved;
    }
  } catch (const MemoryFull&) {
  }
  CHECK(saved < 200);  // the 20,000-byte core cap bites first
  CHECK(saved > 50);
  for (int i = 0; i < 16; ++i) m.set_secret("k" + std::to_string(i), "value-number-abcdefgh");
  CHECK_THROWS_AS(m.set_secret("k16", "value-number-abcdefgh"), MemoryFull);
  m.set_secret("k3", "another-value-xyz");  // replacing an existing name is fine

  // A day over 12,000 bytes drops the oldest lines and says so.
  for (int i = 0; i < 120; ++i) m.log("entry " + std::to_string(i) + " " + words(40));
  auto week = m.week();
  REQUIRE(week.size() == 1);
  CHECK(week[0].lines.front().find("earlier entries dropped") != std::string::npos);
  size_t bytes = 0;
  for (size_t i = 0; i < week[0].lines.size(); ++i) bytes += week[0].lines[i].size() + (i ? 1 : 0);
  CHECK(bytes <= kDayCapBytes);
  clear_registered_secrets();
}

TEST_CASE("memory: rolling week, rollover across a multi-day gap, summaries") {
  clear_registered_secrets();
  TempDir td;
  Clock c;
  c.t = {2026, 11, 1, 8, 0};
  Memory m(td.path, test_options(c));
  m.create(kPass);
  for (int d : {1, 2, 3, 5, 6}) {
    c.t = {2026, 11, d, 10, 5};
    m.log("chat on day " + std::to_string(d));
  }
  c.t = {2026, 11, 6, 22, 0};
  m.rollover([](const std::string& raw) { return "S: " + raw.substr(0, 10); });
  auto week = m.week();
  REQUIRE(week.size() == 5);
  CHECK(week[0].summary == 1);   // closed days are summarised
  CHECK(week[4].summary == 0);   // today keeps its raw lines
  CHECK(week[0].lines[0] == "S: 2026-11-01");
  // failing / non-shrinking summarizers leave the raw lines alone
  c.t = {2026, 11, 7, 0, 5};
  m.rollover([](const std::string&) -> std::string { throw std::runtime_error("boom"); });
  CHECK(m.week()[4].summary == 0);
  m.rollover([](const std::string&) { return words(100); });
  CHECK(m.week()[4].summary == 0);
  // a nine day gap: logging rolls over by itself and drops everything older than seven days
  c.t = {2026, 11, 15, 9, 5};
  m.log("back after a long break");
  week = m.week();
  REQUIRE(week.size() == 1);  // every older day is more than seven days old
  CHECK(week.back().ymd == 20261115);
  CHECK(week.back().lines[0] == "0905 back after a long break");
  std::string ctx = m.context();
  CHECK(ctx.find("Earlier days:") == std::string::npos);
  CHECK(ctx.find("Today:\n0905 back after a long break") != std::string::npos);
}

TEST_CASE("pytext: python string semantics") {
  CHECK(pytext::cp_length("h\xc3\xa9llo \xf0\x9f\x98\x80") == 7);
  CHECK(pytext::truncate("abcdefghij", 10) == "abcdefghij");
  CHECK(pytext::truncate("abcdefg   hijkl", 10) == "abcdefg...");
  CHECK(pytext::truncate("ab\xf0\x9f\x98\x80\xf0\x9f\x98\x80\xf0\x9f\x98\x80" "cd", 6) == "ab\xf0\x9f\x98\x80...");
  CHECK(pytext::collapse("  a \t b\n\n c ") == "a b c");
  CHECK(pytext::casefold("Stra\xc3\x9f" "e") == pytext::casefold("STRASSE"));
}

// ------------------------------------------------------------------------------------------ parity with Python

static ordered_json load_manifest() {
  auto p = maxtest::source_dir() / "tests/fixtures/memory/manifest.json";
  std::ifstream in(p, std::ios::binary);
  if (!in) throw std::runtime_error("missing " + p.string() + " (committed fixture)");
  return ordered_json::parse(in);
}

static std::string plain_b64(const std::filesystem::path& dir, const std::string& name) {
  VaultOptions vo;
  vo.use_dpapi = false;
  vo.allow_weak_kdf_for_tests = true;
  vo.sleep = [](double) {};
  Vault v(dir, vo);
  v.unlock(kPass);
  auto raw = v.read(name);
  Bytes b = raw.value_or(Bytes{});
  return base64_encode(b.data(), b.size());
}

TEST_CASE("memory parity: C++ replays the Python scenarios with identical results and identical plaintext bytes") {
  auto manifest = load_manifest();
  REQUIRE(manifest.size() >= 5);
  for (const auto& sc : manifest) {
    const std::string name = sc["name"];
    CAPTURE(name);
    clear_registered_secrets();
    TempDir td;
    ordered_json script = {{"dir", td.path.string()}, {"pass", kPass}, {"ops", sc["ops"]}};
    ordered_json results = run_memory_script(script);
    REQUIRE(results.size() == sc["results"].size());
    for (size_t i = 0; i < results.size(); ++i) {
      CAPTURE(i);
      CHECK(results[i] == sc["results"][i]);
    }
    for (const char* f : {"core", "week", "secrets"}) {
      CAPTURE(f);
      CHECK(plain_b64(td.path, f) == sc["plain"][f].get<std::string>());
    }
  }
  clear_registered_secrets();
}

TEST_CASE("memory parity: C++ opens vaults written by Python and shows the same context") {
  auto manifest = load_manifest();
  for (const auto& sc : manifest) {
    const std::string name = sc["name"];
    CAPTURE(name);
    clear_registered_secrets();
    TempDir td;
    std::filesystem::copy(std::filesystem::path(widen(sc["dir"].get<std::string>())), td.path,
                          std::filesystem::copy_options::recursive);
    Clock c;
    int y = 0, mo = 0, d = 0, h = 0, mi = 0;
    REQUIRE(std::sscanf(sc["final_at"].get<std::string>().c_str(), "%d-%d-%d %d:%d", &y, &mo, &d, &h, &mi) == 5);
    c.t = {y, mo, d, h, mi};
    Memory m(td.path, test_options(c));
    m.unlock(kPass);
    CHECK(m.context() == sc["final_context"].get<std::string>());
  }
  clear_registered_secrets();
}
