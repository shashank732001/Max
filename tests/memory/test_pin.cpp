// Memory that sticks (save, restart, recall, forget, compression) and the PIN vault (Windows-bound, throttled, recoverable).
#include <doctest/doctest.h>

#include <filesystem>

#include "core/scrub.hpp"
#include "memory/memory.hpp"
#include "testutil.hpp"
#include "vault/crypto.hpp"

using namespace max;
using maxtest::TempDir;

namespace {

// No Windows binding, cheapest Argon2.
MemoryOptions plain_options() {
  MemoryOptions o;
  o.clock = [] { return LocalTime{2026, 11, 13, 9, 30}; };
  o.vault.kdf = KdfParams{1024, 1, 1};
  o.vault.use_dpapi = false;
  o.vault.allow_weak_kdf_for_tests = true;
  o.vault.sleep = [](double) {};
  o.vault.audit_enabled = false;
  return o;
}

// Real DPAPI (this Windows account), cheapest Argon2, a clock that always moves far ahead (no throttle waits).
MemoryOptions pin_options() {
  MemoryOptions o = plain_options();
  o.vault.use_dpapi = true;
  o.vault.clock = [] {
    static double t = 1.7e9;
    return t += 1000.0;
  };
  return o;
}

const char* kPass = "maple river lantern quartz";
const char* kPin = "4821";
const char* kRecovery = "orange harbor violin quartz 77";

// What a copy on another PC looks like: DPAPI cannot open the pepper blob.
void tamper_blob(const std::filesystem::path& vault_key) {
  Bytes b = maxtest::read_file(vault_key);
  b[38] ^= 0xFF;
  maxtest::write_file(vault_key, b);
}

}  // namespace

TEST_CASE("memory: a fact saved in one session is recalled after a restart") {
  clear_registered_secrets();
  TempDir td;
  {
    Memory m(td.path, plain_options());
    m.create(kPass);
    m.remember("owner's dog is called Biscuit", "person");
    m.lock();
  }
  Memory again(td.path, plain_options());
  again.unlock(kPass);
  CHECK(again.context().find("owner's dog is called Biscuit") != std::string::npos);
  clear_registered_secrets();
}

TEST_CASE("memory: forget one fact, then forget everything (facts and daily notes; secrets stay)") {
  clear_registered_secrets();
  TempDir td;
  {
    Memory m(td.path, plain_options());
    m.create(kPass);
    m.remember("likes jazz");
    m.remember("lives in Oslo");
    m.log("asked: play jazz | max: playing");
    m.set_secret("elevenlabs_api_key", "sk_testtesttest");
    CHECK(m.forget("c1"));
    CHECK(m.facts().size() == 1);
    CHECK(m.forget_all() == 1);
    CHECK(m.facts().empty());
    CHECK(m.week().empty());
    CHECK(m.get_secret("elevenlabs_api_key").has_value());
    m.lock();
  }
  Memory again(td.path, plain_options());
  again.unlock(kPass);
  CHECK(again.facts().empty());
  CHECK(again.remember("fresh start") == "c3");  // ids keep counting: an old id never points at a new fact
  clear_registered_secrets();
}

TEST_CASE("memory: personal statements are picked out of what the owner said") {
  auto f = personal_facts("Hey Max, my name is Sam. I like jazz! What time is it? I'm tired. I love it. I live in Oslo");
  REQUIRE(f.size() == 3);
  CHECK(f[0].first == "Owner said: Hey Max, my name is Sam");
  CHECK(f[0].second == "person");
  CHECK(f[1].second == "preference");
  CHECK(f[2].first == "Owner said: I live in Oslo");
  auto r = personal_facts("Remember that the gate code is in the blue folder");
  REQUIRE(r.size() == 1);
  CHECK(r[0].first == "the gate code is in the blue folder");
  CHECK(personal_facts("Do you know if I like jazz?").empty());
  CHECK(personal_facts("open notepad").empty());
}

TEST_CASE("memory: credentials and usable numbers the owner says are never kept by the safety net") {
  for (const char* said : {"My email password is hunter2", "Remember that my PIN is 4821", "remember the door code is 4821",
                           "My laptop login is sam and the password is tulip", "Remember my card number is 4111 1111 1111 1111",
                           "Note that my bank account number is 12345678", "My phone number is 0612 345 678",
                           "Remember that the alarm combination is 12 34 56", "remember my api key is abc", "I always use 7391 for my bike lock",
                           "Remember my secret answer is Rex"}) {
    CAPTURE(said);
    CHECK(personal_facts(said).empty());
  }
  // ordinary facts with small numbers or a year still count
  CHECK(personal_facts("I'm 34 years old").size() == 1);
  CHECK(personal_facts("I was born in 1990 in Oslo").size() == 1);
  CHECK(personal_facts("My name is Sam. My PIN is 4821. I like jazz").size() == 2);
}

TEST_CASE("pin: the recovery passphrase must be long (it has no Windows binding and can be guessed offline)") {
  CHECK(check_recovery_passphrase(kRecovery).empty());
  for (const char* weak : {"Summer2024!x", "0612345678912345678", "correcthorse", "aaaaaaaaaaaaaaaaaaaa", "abababababababababab"}) {
    CAPTURE(weak);
    CHECK_FALSE(check_recovery_passphrase(weak).empty());
  }
  clear_registered_secrets();
  TempDir td;
  Memory m(td.path, pin_options());
  m.create(kPin);
  CHECK_THROWS_AS(m.set_recovery(kPin, "Summer2024!x"), WeakPassphrase);  // passes the plain 10-character rule, not this one
  CHECK_FALSE(m.has_recovery());
  clear_registered_secrets();
}

TEST_CASE("memory: the vault is compressed before it is encrypted") {
  clear_registered_secrets();
  TempDir td;
  Memory m(td.path, plain_options());
  m.create(kPass);
  size_t plain = 0;
  for (int i = 0; i < 100; ++i) {
    const std::string t = "owner usually drinks green tea in the morning, number " + std::to_string(i);
    m.remember(t);
    plain += t.size();
  }
  CHECK(std::filesystem::file_size(td.path / "core.mem") < plain / 2);  // JSON text deflates well
  clear_registered_secrets();
}

TEST_CASE("pin: a PIN needs the Windows binding and must not be guessable") {
  CHECK(check_credential("4821", true).empty());
  CHECK(check_credential("48210397", true).empty());
  CHECK_FALSE(check_credential("4821", false).empty());
  for (const char* weak : {"1234", "0000", "1212", "4321", "12345678"}) CHECK_FALSE(check_credential(weak, true).empty());
  CHECK_FALSE(check_credential("123", true).empty());  // not a PIN: the passphrase rules apply (too short)
  CHECK(validate_credential("4821").empty());
  CHECK_FALSE(validate_credential("1234").empty());
}

TEST_CASE("pin: create, unlock; a wrong PIN is slowed down and remembered on disk") {
  clear_registered_secrets();
  TempDir td;
  double now = 1.7e9;
  MemoryOptions o = pin_options();
  o.vault.clock = [&now] { return now; };
  {
    Memory m(td.path, o);
    m.create(kPin);
    m.remember("likes jazz");
    m.lock();
  }
  Memory m(td.path, o);
  CHECK_THROWS_AS(m.unlock("1593"), WrongPassphrase);
  CHECK(std::filesystem::exists(td.path / "unlock.fail"));
  CHECK_THROWS_AS(m.unlock(kPin), TooManyAttempts);  // the right PIN too, until the delay has passed
  now += 100;
  m.unlock(kPin);
  CHECK(m.facts().size() == 1);
  CHECK_FALSE(std::filesystem::exists(td.path / "unlock.fail"));
  clear_registered_secrets();
}

TEST_CASE("pin: a copied vault is useless without this Windows account, even with the right PIN") {
  clear_registered_secrets();
  TempDir a, b;
  {
    Memory m(a.path, pin_options());
    m.create(kPin);
    m.remember("likes jazz");
    m.lock();
  }
  for (const auto& e : std::filesystem::directory_iterator(a.path)) std::filesystem::copy_file(e.path(), b.path / e.path().filename());
  tamper_blob(b.path / "vault.key");
  Memory stolen(b.path, pin_options());
  CHECK_THROWS_AS(stolen.unlock(kPin), VaultUnavailable);
  // The attacker's own DPAPI secret in place of the real pepper does not help either.
  Bytes key = maxtest::read_file(a.path / "vault.key");
  const Bytes own = crypto::dpapi_protect(crypto::random_bytes(32));
  const size_t old_len = key[36] | (key[37] << 8);
  key.erase(key.begin() + 38, key.begin() + 38 + static_cast<std::ptrdiff_t>(old_len));
  key.insert(key.begin() + 38, own.begin(), own.end());
  key[36] = static_cast<uint8_t>(own.size() & 0xFF);
  key[37] = static_cast<uint8_t>(own.size() >> 8);
  maxtest::write_file(b.path / "vault.key", key);
  CHECK_THROWS(stolen.unlock(kPin));
  clear_registered_secrets();
}

TEST_CASE("pin: switching an existing passphrase vault to a PIN keeps the memory") {
  clear_registered_secrets();
  TempDir td;
  {
    Memory m(td.path, pin_options());
    m.create(kPass);
    m.remember("likes jazz");
    m.lock();
    m.change_passphrase(kPass, kPin);
  }
  Memory m(td.path, pin_options());
  CHECK_THROWS_AS(m.unlock(kPass), WrongPassphrase);
  m.unlock(kPin);
  CHECK(m.facts().at(0).text == "likes jazz");
  clear_registered_secrets();
}

TEST_CASE("pin: the recovery passphrase opens a PIN vault where Windows cannot open the pepper, and re-binds it") {
  clear_registered_secrets();
  TempDir td;
  {
    Memory m(td.path, pin_options());
    m.create(kPin);
    m.remember("likes jazz");
    CHECK_FALSE(m.has_recovery());
    CHECK_THROWS_AS(m.set_recovery(kPin, "short"), WeakPassphrase);
    m.set_recovery(kPin, kRecovery);
    CHECK(m.has_recovery());
    m.lock();
  }
  tamper_blob(td.path / "vault.key");  // a new Windows account or a reinstall
  {
    Memory m(td.path, pin_options());
    CHECK_THROWS_AS(m.unlock(kPin), WrongPassphrase);  // the PIN cannot work here; only the recovery passphrase does
    m.unlock(kRecovery);
    CHECK(m.facts().at(0).text == "likes jazz");
    m.lock();
    m.change_passphrase(kRecovery, "7359");  // a new PIN on the new account
  }
  Memory m(td.path, pin_options());
  m.unlock("7359");
  CHECK(m.facts().size() == 1);
  clear_registered_secrets();
}
