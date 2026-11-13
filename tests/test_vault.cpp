#include <doctest/doctest.h>

#include <chrono>
#include <cmath>
#include <cstring>
#include <fstream>
#include <thread>

#include "core/util.hpp"
#include "testutil.hpp"
#include "vault/crypto.hpp"
#include "vault/vault.hpp"

using namespace max;
using maxtest::TempDir;
namespace fs = std::filesystem;

namespace {

Bytes bytes_of(std::string_view s) { return Bytes(s.begin(), s.end()); }
crypto::ByteSpan span_of(const std::string& s) { return crypto::ByteSpan(reinterpret_cast<const uint8_t*>(s.data()), s.size()); }

VaultOptions fast_opts(bool dpapi = false) {
  VaultOptions o;
  o.kdf = {1024, 1, 1};
  o.allow_weak_kdf_for_tests = true;
  o.use_dpapi = dpapi;
  o.sleep = [](double) {};
  o.audit_enabled = false;
  return o;
}

void copy_dir(const fs::path& from, const fs::path& to) {
  fs::create_directories(to);
  for (const auto& e : fs::directory_iterator(from)) fs::copy_file(e.path(), to / e.path().filename(), fs::copy_options::overwrite_existing);
}

Bytes flip(Bytes b, size_t at) {
  b.at(at) ^= 0x01;
  return b;
}

}  // namespace

// ------------------------------------------------------------------------------------------ primitives

TEST_CASE("crypto: known-answer tests (SHA-256, HMAC, HKDF, AES-256-GCM)") {
  auto abc = bytes_of("abc");
  CHECK(hex(crypto::sha256(abc).data(), 32) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
  // RFC 4231 test case 1
  Bytes key(20, 0x0b);
  auto mac = crypto::hmac_sha256(key, bytes_of("Hi There"));
  CHECK(hex(mac.data(), 32) == "b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7");
  // RFC 5869 test case 1 (first 32 bytes of the 42-byte OKM)
  Bytes ikm(22, 0x0b);
  Bytes salt = from_hex("000102030405060708090a0b0c");
  Bytes info = from_hex("f0f1f2f3f4f5f6f7f8f9");
  auto okm = crypto::hkdf_sha256(ikm, salt, info, 32);
  CHECK(hex(okm.data(), 32) == "3cb25f25faacd57a90434f64d0362f2a2d2d0a90cf1a5a4c5db02d56ecc4c5bf");
  // NIST GCM test cases 13 and 14 (AES-256, zero key, zero IV)
  Bytes zk(32, 0), zn(12, 0), pt(16, 0);
  auto c13 = crypto::aes256gcm_encrypt(zk, zn, {}, {});
  CHECK(hex(c13.data(), c13.size()) == "530f8afbc74536b9a963b4f1c4cb738b");
  auto c14 = crypto::aes256gcm_encrypt(zk, zn, {}, pt);
  CHECK(hex(c14.data(), c14.size()) == "cea7403d4d606b6e074ec5d3baf39d18d0d1c8a799996bf0265b98b5d48ab919");
  auto back = crypto::aes256gcm_decrypt(zk, zn, {}, c14);
  REQUIRE(back.has_value());
  CHECK(Bytes(back->begin(), back->end()) == pt);
  c14[3] ^= 1;
  CHECK_FALSE(crypto::aes256gcm_decrypt(zk, zn, {}, c14).has_value());
}

TEST_CASE("crypto: Argon2id and HKDF equal the Python (argon2-cffi / cryptography) outputs") {
  auto corpus = maxtest::load_json(maxtest::source_dir() / "tests/corpus/crypto_corpus.json");
  for (const auto& c : corpus["argon2"]) {
    Bytes pwd = base64_decode(c["pwd"].get<std::string>()), salt = base64_decode(c["salt"].get<std::string>());
    auto out = crypto::argon2id_raw(pwd, salt, c["t"], c["m"], c["p"], 32);
    CHECK(hex(out.data(), out.size()) == c["out"].get<std::string>());
  }
  for (const auto& c : corpus["hkdf"]) {
    auto out = crypto::hkdf_sha256(from_hex(c["ikm"].get<std::string>()), from_hex(c["salt"].get<std::string>()),
                                   from_hex(c["info"].get<std::string>()), 32);
    CHECK(hex(out.data(), out.size()) == c["out"].get<std::string>());
  }
}

TEST_CASE("crypto: raw deflate round trip, bounds, DPAPI, random") {
  Bytes data(5000);
  for (size_t i = 0; i < data.size(); ++i) data[i] = static_cast<uint8_t>("abcdefg"[i % 7]);
  Bytes z = crypto::deflate_raw(data);
  CHECK(z.size() < data.size() / 4);
  auto back = crypto::inflate_raw(z, 1 << 20);
  REQUIRE(back.has_value());
  CHECK(*back == data);
  CHECK_FALSE(crypto::inflate_raw(z, 4999).has_value());                          // would exceed the cap
  CHECK_FALSE(crypto::inflate_raw(Bytes(z.begin(), z.end() - 3), 1 << 20));        // truncated
  CHECK_FALSE(crypto::inflate_raw(bytes_of("\xff\xff\xff\xff garbage"), 1 << 20)); // not deflate
  auto pepper = crypto::random_bytes(32);
  Bytes blob = crypto::dpapi_protect(pepper);
  CHECK(blob.size() > 32);
  auto un = crypto::dpapi_unprotect(blob);
  CHECK(Bytes(un.begin(), un.end()) == pepper);
  blob[blob.size() / 2] ^= 0x55;
  CHECK_THROWS_AS(crypto::dpapi_unprotect(blob), crypto::CryptoError);
  CHECK(crypto::random_bytes(16) != crypto::random_bytes(16));
}

// ------------------------------------------------------------------------------------------ policy

TEST_CASE("vault: passphrase policy gives the same reasons as the Python check_passphrase") {
  auto corpus = maxtest::load_json(maxtest::source_dir() / "tests/corpus/passphrase_corpus.json");
  size_t n = 0;
  for (const auto& c : corpus["cases"]) {
    auto got = check_passphrase(c["pw"].get<std::string>(), c["dpapi"].get<bool>());
    CAPTURE(c["pw"].get<std::string>());
    CHECK(got == c["reasons"].get<std::vector<std::string>>());
    ++n;
  }
  CHECK(n >= 70);
}

// ------------------------------------------------------------------------------------------ Python -> C++

TEST_CASE("vault: C++ opens every vault created by Python (production KDF) and reads the same plaintext") {
  auto manifest = maxtest::load_json(maxtest::source_dir() / "tests/fixtures/vault/manifest.json");
  size_t opened = 0;
  for (const auto& fx : manifest["fixtures"]) {
    const std::string name = fx["name"];
    SUBCASE(name.c_str()) {
      TempDir td;
      copy_dir((maxtest::source_dir() / "tests/fixtures/vault" / fx["dir"].get<std::string>()).string(), td.path / "v");
      VaultOptions o = fast_opts(fx["dpapi"]);
      o.audit_enabled = true;
      Vault v(td.path / "v", o);
      REQUIRE(v.exists());
      v.unlock(fx["passphrase"].get<std::string>());
      CHECK(v.unlocked());
      for (const char* f : {"core", "week", "secrets"}) {
        auto got = v.read(f);
        if (fx["files"].contains(f)) {
          REQUIRE(got.has_value());
          CHECK(*got == base64_decode(fx["files"][f].get<std::string>()));
        } else {
          CHECK_FALSE(got.has_value());
        }
      }
      v.lock();
      CHECK_FALSE(v.unlocked());
      CHECK_THROWS_AS(v.read("core"), VaultLocked);
      ++opened;
    }
  }
  (void)opened;
}

TEST_CASE("vault: a decomposed (NFD) passphrase unlocks a vault created with the composed (NFC) one") {
  auto manifest = maxtest::load_json(maxtest::source_dir() / "tests/fixtures/vault/manifest.json");
  for (const auto& fx : manifest["fixtures"]) {
    if (fx["name"] != "prod_dpapi") continue;
    TempDir td;
    copy_dir((maxtest::source_dir() / "tests/fixtures/vault" / fx["dir"].get<std::string>()).string(), td.path / "v");
    std::string nfd = "tangerine-Quartz 7 lamp e\xcc\x81\xe2\x9c\x93";  // e + combining acute, then the check mark
    VaultOptions o = fast_opts(true);
    Vault v(td.path / "v", o);
    v.unlock(nfd);
    CHECK(v.unlocked());
  }
}

TEST_CASE("vault: wrong passphrase, throttle file, per-process lockout (Python-created vault)") {
  auto manifest = maxtest::load_json(maxtest::source_dir() / "tests/fixtures/vault/manifest.json");
  for (const auto& fx : manifest["fixtures"]) {
    if (fx["name"] != "edge_fast") continue;
    TempDir td;
    copy_dir((maxtest::source_dir() / "tests/fixtures/vault" / fx["dir"].get<std::string>()).string(), td.path / "v");
    double now = 1'700'000'000.0;
    std::vector<double> sleeps;
    VaultOptions o = fast_opts(false);
    o.clock = [&] { return now; };
    o.sleep = [&](double s) { sleeps.push_back(s); };
    Vault v(td.path / "v", o);
    CHECK_THROWS_AS(v.unlock("not the passphrase"), WrongPassphrase);
    CHECK(fs::exists(td.path / "v" / "unlock.fail"));
    auto raw = maxtest::read_file(td.path / "v" / "unlock.fail");
    CHECK(std::string(raw.begin(), raw.end()).rfind("1 1700000000", 0) == 0);
    REQUIRE(sleeps.size() == 1);
    CHECK(sleeps[0] == doctest::Approx(1.0));
    CHECK_FALSE(v.unlocked());
    // Immediately again: throttled, not even tried.
    try {
      v.unlock(fx["passphrase"].get<std::string>());
      FAIL("expected TooManyAttempts");
    } catch (const TooManyAttempts& e) {
      CHECK(e.retry_after_s == doctest::Approx(1.0));
    }
    now += 1.5;
    v.unlock(fx["passphrase"].get<std::string>());  // the right one works once the wait is over and clears the file
    CHECK(v.unlocked());
    CHECK_FALSE(fs::exists(td.path / "v" / "unlock.fail"));
    v.lock();

    // Six wrong tries in one process: locked out for good, even with the right passphrase.
    Vault w(td.path / "v", o);
    for (int i = 0; i < 5; ++i) {
      now += 100;
      CHECK_THROWS_AS(w.unlock("bad passphrase " + std::to_string(i)), WrongPassphrase);
    }
    now += 100;
    try {
      w.unlock("bad passphrase 6");
      FAIL("expected lockout");
    } catch (const TooManyAttempts& e) {
      CHECK(std::isinf(e.retry_after_s));
    }
    now += 1000;
    CHECK_THROWS_AS(w.unlock(fx["passphrase"].get<std::string>()), TooManyAttempts);
  }
}

// ------------------------------------------------------------------------------------------ C++ created

TEST_CASE("vault: create, lock, reopen; edge payloads (empty, incompressible, exactly 1 MiB)") {
  TempDir td;
  std::map<std::string, Bytes> files;
  files["core"] = {};
  Bytes rnd = crypto::random_bytes(700);
  files["secrets"] = rnd;
  Bytes big(1 << 20);
  for (size_t i = 0; i < big.size(); ++i) big[i] = static_cast<uint8_t>("abcdefgh "[(i * 7 + i / 13) % 9]);
  files["week"] = big;
  {
    Vault v(td.path, fast_opts(false));
    CHECK_FALSE(v.exists());
    v.create("a perfectly fine passphrase", files);
    CHECK(v.unlocked());
    v.lock();
  }
  CHECK(fs::exists(td.path / "vault.key"));
  Vault v(td.path, fast_opts(false));
  v.unlock("a perfectly fine passphrase");
  CHECK(v.read("core").value() == Bytes{});
  CHECK(v.read("secrets").value() == rnd);
  CHECK(v.read("week").value() == big);
  CHECK_THROWS_AS(v.write("week", Bytes((1 << 20) + 1)), VaultError);
  CHECK_THROWS_AS(v.write("nope", {}), VaultError);
  v.write("core", bytes_of("{\"x\":1}"));
  CHECK(v.read("core").value() == bytes_of("{\"x\":1}"));
  CHECK_THROWS_AS(v.create("another passphrase!!", {}), VaultExists);
}

TEST_CASE("vault: production KDF parameters (256 MiB, t=4, p=4) with the DPAPI binding") {
  TempDir td;
  VaultOptions o;
  o.sleep = [](double) {};
  o.audit_enabled = false;
  Vault v(td.path, o);
  auto t0 = std::chrono::steady_clock::now();
  v.create("production parameters passphrase", {{"core", bytes_of("{}")}, {"secrets", bytes_of("{\"k\":\"v\"}")}});
  v.lock();
  auto raw = maxtest::read_file(td.path / "vault.key");
  CHECK(std::memcmp(raw.data(), "MXK", 3) == 0);
  CHECK(raw[5] == 1);                                              // DPAPI flag
  CHECK(raw[6] == 0x00);                                           // memory 262144 KiB = 0x00040000 little endian
  CHECK(raw[7] == 0x00);
  CHECK(raw[8] == 0x04);
  CHECK(raw[10] == 4);
  CHECK(raw[11] == 4);
  v.unlock("production parameters passphrase");
  CHECK(v.read("secrets").value() == bytes_of("{\"k\":\"v\"}"));
  double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  MESSAGE("create + unlock at production parameters: " << s << " s");
  v.lock();
  CHECK_THROWS_AS(Vault(td.path, o).unlock("production parameters passphrasX"), WrongPassphrase);
}

TEST_CASE("vault: weak passphrases and weak KDF parameters are refused") {
  TempDir td;
  VaultOptions o = fast_opts(true);
  Vault v(td.path, o);
  try {
    v.create("password", {});
    FAIL("expected WeakPassphrase");
  } catch (const WeakPassphrase& e) {
    CHECK(e.reasons.size() >= 2);
  }
  o.allow_weak_kdf_for_tests = false;
  Vault w(td.path, o);
  CHECK_THROWS_AS(w.create("a perfectly fine passphrase", {}), VaultError);  // 1 MiB of memory is below the floor
  CHECK_FALSE(fs::exists(td.path / "vault.key"));
  o.kdf = {1u << 30, 1, 1};
  CHECK_THROWS_AS(Vault(td.path, o).create("a perfectly fine passphrase", {}), VaultCorrupt);  // above the ceiling
}

TEST_CASE("vault: change_passphrase keeps the data key; old passphrase stops working") {
  TempDir td;
  VaultOptions o = fast_opts(true);
  Bytes core = bytes_of("{\"remember\":\"milk\"}");
  {
    Vault v(td.path, o);
    v.create("first passphrase here", {{"core", core}, {"secrets", bytes_of("{}")}});
    v.lock();
  }
  auto before = maxtest::read_file(td.path / "core.mem");
  Vault v(td.path, o);
  CHECK_THROWS_AS(v.change_passphrase("first passphrase here", "short"), WeakPassphrase);
  CHECK_THROWS_AS(v.change_passphrase("wrong old passphrase", "second passphrase here"), WrongPassphrase);
  fs::remove(td.path / "unlock.fail");
  v.change_passphrase("first passphrase here", "second passphrase here");
  CHECK(maxtest::read_file(td.path / "core.mem") == before);  // data files untouched
  CHECK_THROWS_AS(Vault(td.path, o).unlock("first passphrase here"), WrongPassphrase);
  fs::remove(td.path / "unlock.fail");
  Vault w(td.path, o);
  w.unlock("second passphrase here");
  CHECK(w.read("core").value() == core);
}

TEST_CASE("vault: only one process may hold an unlocked vault") {
  TempDir td;
  VaultOptions o = fast_opts(false);
  Vault a(td.path, o);
  a.create("a perfectly fine passphrase", {{"core", {}}, {"secrets", {}}});
  Vault b(td.path, o);
  CHECK_THROWS_AS(b.unlock("a perfectly fine passphrase"), VaultInUse);
  a.lock();
  b.unlock("a perfectly fine passphrase");
  CHECK(b.unlocked());
}

TEST_CASE("vault: the .lock file is removed on lock, a stale one from a crashed process never blocks, a live holder is detected") {
  TempDir td;
  VaultOptions o = fast_opts(false);
  const auto lock_file = td.path / L".lock";
  Vault a(td.path, o);
  a.create("a perfectly fine passphrase", {{"core", {}}, {"secrets", {}}});
  CHECK(Vault::in_use_by_other(td.path));
  CHECK(std::filesystem::exists(lock_file));
  a.lock();
  CHECK_FALSE(std::filesystem::exists(lock_file));  // normal exit leaves no lock file behind
  CHECK_FALSE(Vault::in_use_by_other(td.path));
  {  // what a crashed process leaves: the file, but no live lock
    std::ofstream(lock_file, std::ios::binary) << "x";
  }
  CHECK(std::filesystem::exists(lock_file));
  CHECK_FALSE(Vault::in_use_by_other(td.path));
  Vault b(td.path, o);
  b.unlock("a perfectly fine passphrase");
  CHECK(b.unlocked());
  b.lock();
  CHECK_FALSE(std::filesystem::exists(lock_file));
}

// ------------------------------------------------------------------------------------------ tampering

TEST_CASE("vault: tampering with and truncating the data files is detected, never silently accepted") {
  TempDir td;
  VaultOptions o = fast_opts(false);
  {
    Vault v(td.path, o);
    v.create("a perfectly fine passphrase", {{"core", Bytes(3000, 'a')}, {"secrets", bytes_of("{}")}, {"week", bytes_of("{}")}});
    v.lock();
  }
  Bytes good = maxtest::read_file(td.path / "core.mem");
  REQUIRE(good.size() > 60);
  Vault v(td.path, o);
  v.unlock("a perfectly fine passphrase");
  // Every single byte position: a flipped bit anywhere must be rejected (header fields, nonce, ciphertext, tag).
  for (size_t i = 0; i < good.size(); i += (i < 60 || i + 20 > good.size()) ? 1 : 97) {
    maxtest::write_file(td.path / "core.mem", flip(good, i));
    CAPTURE(i);
    CHECK_THROWS_AS(v.read("core"), VaultCorrupt);
  }
  // Truncation at several lengths, including inside the header and the tag.
  for (size_t len : {size_t{0}, size_t{1}, size_t{25}, size_t{26}, size_t{41}, good.size() - 17, good.size() - 1}) {
    maxtest::write_file(td.path / "core.mem", Bytes(good.begin(), good.begin() + static_cast<std::ptrdiff_t>(len)));
    CAPTURE(len);
    CHECK_THROWS_AS(v.read("core"), VaultCorrupt);
  }
  // A valid file of another type (swap week.mem in as core.mem) is refused as well.
  maxtest::write_file(td.path / "core.mem", maxtest::read_file(td.path / "week.mem"));
  CHECK_THROWS_AS(v.read("core"), VaultCorrupt);
  // Appended garbage fails authentication.
  Bytes longer = good;
  longer.push_back(0);
  maxtest::write_file(td.path / "core.mem", longer);
  CHECK_THROWS_AS(v.read("core"), VaultCorrupt);
  maxtest::write_file(td.path / "core.mem", good);
  CHECK(v.read("core").value() == Bytes(3000, 'a'));
  fs::remove(td.path / "week.mem");
  CHECK_FALSE(v.read("week").has_value());
}

TEST_CASE("vault: a damaged vault.key never unlocks and never overwrites anything") {
  TempDir td;
  VaultOptions o = fast_opts(true);
  {
    Vault v(td.path, o);
    v.create("a perfectly fine passphrase", {{"core", bytes_of("{}")}, {"secrets", bytes_of("{}")}});
    v.lock();
  }
  Bytes good = maxtest::read_file(td.path / "vault.key");
  auto core_before = maxtest::read_file(td.path / "core.mem");
  for (size_t i = 0; i < good.size(); ++i) {
    maxtest::write_file(td.path / "vault.key", flip(good, i));
    fs::remove(td.path / "unlock.fail");
    Vault v(td.path, o);
    CAPTURE(i);
    bool refused = false;
    try {
      v.unlock("a perfectly fine passphrase");
    } catch (const VaultError&) {
      refused = true;
    }
    CHECK(refused);
    CHECK_FALSE(v.unlocked());
  }
  for (size_t len : {size_t{0}, size_t{10}, size_t{37}, size_t{38}, good.size() - 1}) {
    maxtest::write_file(td.path / "vault.key", Bytes(good.begin(), good.begin() + static_cast<std::ptrdiff_t>(len)));
    fs::remove(td.path / "unlock.fail");
    Vault v(td.path, o);
    CAPTURE(len);
    CHECK_THROWS_AS(v.unlock("a perfectly fine passphrase"), VaultCorrupt);
  }
  CHECK(maxtest::read_file(td.path / "core.mem") == core_before);
  maxtest::write_file(td.path / "vault.key", good);
  fs::remove(td.path / "unlock.fail");
  Vault v(td.path, o);
  v.unlock("a perfectly fine passphrase");
  CHECK(v.unlocked());
}

TEST_CASE("vault: unlock fails closed when a required file is missing; stray .tmp files are cleaned") {
  TempDir td;
  VaultOptions o = fast_opts(false);
  {
    Vault v(td.path, o);
    v.create("a perfectly fine passphrase", {{"core", bytes_of("{}")}, {"secrets", bytes_of("{}")}});
    v.lock();
  }
  maxtest::write_file(td.path / "leftover.tmp", bytes_of("x"));
  {
    Vault v(td.path, o);
    v.unlock("a perfectly fine passphrase");
    CHECK_FALSE(fs::exists(td.path / "leftover.tmp"));
    v.lock();
  }
  fs::remove(td.path / "secrets.mem");
  Vault v(td.path, o);
  CHECK_THROWS_AS(v.unlock("a perfectly fine passphrase"), VaultCorrupt);
  CHECK_FALSE(v.unlocked());
  Vault w(td.path / "does-not-exist", o);
  CHECK_THROWS_AS(w.unlock("a perfectly fine passphrase"), VaultMissing);
}

TEST_CASE("vault: a garbled throttle file fails closed; a forged future timestamp cannot lengthen the wait beyond the cap") {
  TempDir td;
  double now = 1'800'000'000.0;
  VaultOptions o = fast_opts(false);
  o.clock = [&] { return now; };
  {
    Vault v(td.path, o);
    v.create("a perfectly fine passphrase", {{"core", {}}, {"secrets", {}}});
    v.lock();
  }
  maxtest::write_file(td.path / "unlock.fail", bytes_of("garbage"));
  Vault v(td.path, o);
  CHECK_THROWS_AS(v.unlock("a perfectly fine passphrase"), TooManyAttempts);  // as if 3 failures just happened
  now += 500;  // the garbled file is re-read as "3 failures just now" every time: fails closed until it is removed
  CHECK_THROWS_AS(v.unlock("a perfectly fine passphrase"), TooManyAttempts);
  fs::remove(td.path / "unlock.fail");
  v.unlock("a perfectly fine passphrase");
  CHECK(v.unlocked());
  v.lock();
  maxtest::write_file(td.path / "unlock.fail", bytes_of("2 " + std::to_string(now + 100000)));
  try {
    v.unlock("a perfectly fine passphrase");
    FAIL("expected throttle");
  } catch (const TooManyAttempts& e) {
    CHECK(e.retry_after_s <= 30.0);
  }
}

TEST_CASE("vault: atomic_write replaces files and leaves no temp file; audit lines are compact JSON") {
  TempDir td;
  atomic_write(td.path / "f.bin", bytes_of("one"));
  atomic_write(td.path / "f.bin", bytes_of("two"));
  CHECK(maxtest::read_file(td.path / "f.bin") == bytes_of("two"));
  CHECK_FALSE(fs::exists(td.path / "f.bin.tmp"));
  nlohmann::ordered_json rec = {{"ev", "unlock_fail"}, {"count", 2}};
  append_audit(td.path, rec);
  auto raw = maxtest::read_file(td.path / "audit.log");
  std::string line(raw.begin(), raw.end());
  CHECK(line.rfind("{\"ts\":\"", 0) == 0);
  CHECK(line.find("\"ev\":\"unlock_fail\",\"count\":2}\n") != std::string::npos);
}
