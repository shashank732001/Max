// maxapp: DPAPI passphrase memory (remember.hpp).  Uses a fresh temp folder only, never the real data folder.
#include <doctest/doctest.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>

#include "app/remember.hpp"

using namespace max::app;
namespace fs = std::filesystem;

namespace {
struct TempDir {
  fs::path dir;
  TempDir() {
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    dir = fs::temp_directory_path() / ("max-remember-test-" + std::to_string(stamp));
    fs::create_directories(dir);
  }
  ~TempDir() {
    std::error_code ec;
    fs::remove_all(dir, ec);
  }
};

std::string read_file(const fs::path& p) {
  std::ifstream f(p, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
}
}  // namespace

TEST_CASE("remember: save then load returns the same passphrase") {
  TempDir t;
  const std::string pass = "correct horse battery staple";
  REQUIRE(save_passphrase(t.dir, pass));
  auto loaded = load_passphrase(t.dir);
  REQUIRE(loaded.has_value());
  CHECK(*loaded == pass);
}

TEST_CASE("remember: the file on disk does not contain the plaintext") {
  TempDir t;
  const std::string pass = "tangerine-lantern-quarry-meadow";
  REQUIRE(save_passphrase(t.dir, pass));
  const fs::path file = t.dir / "unlock.dpapi";
  REQUIRE(fs::exists(file));
  CHECK(read_file(file).find(pass) == std::string::npos);
  CHECK(!fs::exists(t.dir / "unlock.dpapi.tmp"));
}

TEST_CASE("remember: forget removes the file and load returns nullopt") {
  TempDir t;
  REQUIRE(save_passphrase(t.dir, "forget-me-four-words"));
  forget_passphrase(t.dir);
  CHECK(!fs::exists(t.dir / "unlock.dpapi"));
  CHECK(!load_passphrase(t.dir).has_value());
}

TEST_CASE("remember: load on a missing file returns nullopt") {
  TempDir t;
  CHECK(!load_passphrase(t.dir).has_value());
}

TEST_CASE("remember: load on a corrupted file returns nullopt") {
  TempDir t;
  {
    std::ofstream f(t.dir / "unlock.dpapi", std::ios::binary);
    f << "this is not a DPAPI blob at all";
  }
  CHECK(!load_passphrase(t.dir).has_value());
  {
    std::ofstream f(t.dir / "unlock.dpapi", std::ios::binary | std::ios::trunc);
  }
  CHECK(!load_passphrase(t.dir).has_value());
}

TEST_CASE("remember: a remembered wrong passphrase falls back and is forgotten") {
  TempDir t;
  REQUIRE(save_passphrase(t.dir, "stale-passphrase-after-change"));
  int calls = 0;
  auto fake_unlock = [&](const std::string& p) {
    ++calls;
    return p == "the-right-one";  // the vault only accepts this one
  };
  CHECK_FALSE(unlock_with_remembered(t.dir, fake_unlock));
  CHECK(calls == 1);
  CHECK(!fs::exists(t.dir / "unlock.dpapi"));
}

TEST_CASE("remember: a remembered right passphrase unlocks without a prompt and is kept") {
  TempDir t;
  REQUIRE(save_passphrase(t.dir, "the-right-one"));
  CHECK(unlock_with_remembered(t.dir, [](const std::string& p) { return p == "the-right-one"; }));
  CHECK(fs::exists(t.dir / "unlock.dpapi"));
}

TEST_CASE("remember: with nothing remembered the unlock is not tried") {
  TempDir t;
  int calls = 0;
  CHECK_FALSE(unlock_with_remembered(t.dir, [&](const std::string&) {
    ++calls;
    return true;
  }));
  CHECK(calls == 0);
}

TEST_CASE("remember: an exception from the unlock (instance busy, throttle) keeps the remembered file and propagates") {
  TempDir t;
  REQUIRE(save_passphrase(t.dir, "the-right-one"));
  CHECK_THROWS_AS(unlock_with_remembered(t.dir, [](const std::string&) -> bool { throw std::runtime_error("busy"); }), std::runtime_error);
  CHECK(fs::exists(t.dir / "unlock.dpapi"));
}
