#include <doctest/doctest.h>

#include <cstring>
#include <fstream>

#include "core/config.hpp"
#include "core/log.hpp"
#include "core/scrub.hpp"
#include "core/text.hpp"
#include "core/util.hpp"
#include "testutil.hpp"

using namespace max;
using maxtest::TempDir;

TEST_CASE("util: hex and base64 round trips, secure_zero, widen/narrow") {
  Bytes b{0, 1, 2, 250, 255};
  CHECK(hex(b.data(), b.size()) == "000102faff");
  CHECK(from_hex("000102FAff") == b);
  CHECK_THROWS(from_hex("abc"));
  for (size_t n = 0; n < 12; ++n) {
    Bytes x(n);
    for (size_t i = 0; i < n; ++i) x[i] = static_cast<uint8_t>(i * 37 + 5);
    CHECK(base64_decode(base64_encode(x.data(), x.size())) == x);
  }
  CHECK(base64_encode(reinterpret_cast<const uint8_t*>("Man"), 3) == "TWFu");
  CHECK(narrow(widen("h\xc3\xa9llo \xf0\x9f\x98\x80")) == "h\xc3\xa9llo \xf0\x9f\x98\x80");
  uint8_t buf[16];
  std::memset(buf, 0xAB, sizeof buf);
  secure_zero(buf, sizeof buf);
  for (uint8_t c : buf) CHECK(c == 0);
  SecureBytes sb(32, 7);
  CHECK(sb.size() == 32);
}

TEST_CASE("text: python-like unicode helpers") {
  using namespace max::text;
  CHECK(lower(L"HeLLo \u00c9") == L"hello \u00e9");
  CHECK(strip(L" \t x y \n") == L"x y");
  CHECK(collapse_ws(L"  a   b\tc ") == L"a b c");
  CHECK(is_word_char(L'_'));
  CHECK(is_word_char(L'\u00e9'));
  CHECK_FALSE(is_word_char(L'-'));
  CHECK(nfc(L"e\u0301") == L"\u00e9");
  CHECK(rstrip_chars(L"abc,;", L",;") == L"abc");
}

TEST_CASE("scrub: identical to the Python scrub() on the exported corpus") {
  auto corpus = maxtest::load_json(maxtest::source_dir() / "tests/corpus/scrub_corpus.json");
  size_t n = 0;
  for (const auto& c : corpus["cases"]) {
    clear_registered_secrets();
    if (c["registered"].get<bool>())
      for (const auto& r : corpus["registered"]) register_secret(r.get<std::string>());
    const std::string text = c["text"];
    CAPTURE(text);
    CHECK(scrub(text) == c["out"].get<std::string>());
    ++n;
  }
  clear_registered_secrets();
  CHECK(n >= 80);
  MESSAGE("scrub parity cases: " << n);
}

TEST_CASE("scrub: registered secrets are redacted case-insensitively, short ones ignored") {
  clear_registered_secrets();
  register_secret("correcthorse");
  register_secret("abc");
  CHECK(scrub("say CorrectHorse now abc") == "say [REDACTED] now abc");
  clear_registered_secrets();
  CHECK(scrub("say correcthorse") == "say correcthorse");
}

TEST_CASE("log: writes scrubbed lines, filters by level, rotates") {
  TempDir td;
  auto file = td.path / "max.log";
  LogOptions o;
  o.file = file;
  o.max_bytes = 400;
  o.backups = 2;
  o.level = LogLevel::Info;
  log_configure(o);
  log_debug("t", "hidden");
  log_info("t", "the password is hunter2 and that is all");
  log_close();
  auto text = maxtest::read_file(file);
  std::string s(text.begin(), text.end());
  CHECK(s.find("hunter2") == std::string::npos);
  CHECK(s.find("password [REDACTED]") != std::string::npos);
  CHECK(s.find("hidden") == std::string::npos);
  CHECK(s.find(" INFO t: ") != std::string::npos);

  log_configure(o);
  for (int i = 0; i < 30; ++i) log_info("t", "line number {} with some padding text to fill the file up", i);
  log_close();
  CHECK(std::filesystem::exists(td.path / "max.log.1"));
  CHECK(std::filesystem::exists(td.path / "max.log.2"));
  CHECK_FALSE(std::filesystem::exists(td.path / "max.log.3"));
  CHECK(std::filesystem::file_size(file) <= 400);
  CHECK(parse_log_level("warning") == LogLevel::Warning);
  CHECK(parse_log_level("nope", LogLevel::Error) == LogLevel::Error);
}

TEST_CASE("config: TOML subset and deep merge match tomllib + config.py") {
  auto corpus = maxtest::load_json(maxtest::source_dir() / "tests/corpus/config_corpus.json");
  CHECK(config_defaults() == corpus["defaults"]);
  for (const auto& c : corpus["cases"]) {
    const std::string toml = c["toml"];
    CAPTURE(toml);
    Json parsed = toml_to_json(toml);
    CHECK(parsed == c["raw"]);
    CHECK(deep_merge(config_defaults(), parsed) == c["merged"]);
  }
}

TEST_CASE("config: the original owner config.toml (committed copy) loads identically") {
  auto corpus = maxtest::load_json(maxtest::source_dir() / "tests/corpus/config_corpus.json");
  std::filesystem::path real = maxtest::source_dir() / "tests/corpus/python_max_config.toml";
  Json cfg = load_config(real);
  CHECK(cfg["_root"].get<std::string>() == narrow(std::filesystem::weakly_canonical(real).parent_path().wstring()));
  cfg.erase("_root");
  CHECK(cfg == corpus["real_merged"]);
  Json fresh = load_config(real);
  CHECK(data_dir(fresh) == (std::filesystem::weakly_canonical(real).parent_path() / L"data"));
}

TEST_CASE("config: missing file gives defaults; malformed file raises; paths resolve against the root") {
  TempDir td;
  Json cfg = load_config(td.path / "nope.toml", td.path);
  CHECK(cfg["brain"]["model"] == "claude-sonnet-5-5");
  CHECK(data_dir(cfg) == std::filesystem::weakly_canonical(td.path / "data"));
  CHECK(resolve_path(cfg, "C:\\abs\\x").wstring() == L"C:\\abs\\x");
  maxtest::write_file(td.path / "bad.toml", Bytes{'[', 'x', '\n', 'y', '=', '\n'});
  CHECK_THROWS_AS(load_config(td.path / "bad.toml"), ConfigError);
  CHECK(section(cfg, "audio").is_object());
  CHECK(section(cfg, "nonexistent").empty());
}
