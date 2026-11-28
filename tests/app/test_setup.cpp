// maxapp: first-run setup, unlock, change passphrase and the voice key through a scripted Prompts (same messages as Python).
#include <doctest/doctest.h>

#include <deque>

#include "app/adapters.hpp"
#include "app/remember.hpp"
#include "app/setup.hpp"
#include "testutil.hpp"
#include "tts/voice.hpp"

using namespace max;
using namespace max::app;

namespace {
struct Scripted final : Prompts {
  std::deque<std::string> secrets, visible;
  std::vector<std::string> told, asked;
  std::string ask_secret(const std::string& p) override {
    asked.push_back(p);
    if (secrets.empty()) throw StartupAbort(1, "script exhausted");
    std::string s = secrets.front();
    secrets.pop_front();
    return s;
  }
  std::string ask_visible(const std::string& p) override {
    asked.push_back(p);
    if (visible.empty()) throw StartupAbort(1, "script exhausted");
    std::string s = visible.front();
    visible.pop_front();
    return s;
  }
  void tell(const std::string& l) override { told.push_back(l); }
  bool said(const std::string& needle) const {
    for (const auto& l : told)
      if (l.find(needle) != std::string::npos) return true;
    return false;
  }
};

MemoryOptions fast_options() {
  MemoryOptions mo;
  mo.vault.kdf = KdfParams{1024, 1, 1};
  mo.vault.use_dpapi = false;
  mo.vault.allow_weak_kdf_for_tests = true;
  mo.vault.sleep = [](double) {};
  mo.vault.clock = [] {
    static double t = 1.7e9;
    return t += 1000.0;  // every call is far in the future: the unlock throttle never makes a test wait
  };
  mo.vault.audit_enabled = false;
  return mo;
}

const char* kGood = "maple river lantern quartz";
const char* kOther = "copper window harbor violin";
}  // namespace

TEST_CASE("setup: first run asks twice, enforces the policy, then offers the ElevenLabs key") {
  maxtest::TempDir t;
  Memory m(t.path, fast_options());
  Scripted io;
  io.secrets = {"short", kGood, "not the same", kGood, kGood};
  io.visible = {""};
  open_vault(m, io);
  CHECK(m.unlocked());
  CHECK(io.said("First-time setup: let's create Max's encrypted memory."));
  CHECK(io.said(kPassphraseAdvice));
  CHECK(io.said(kDpapiWarning));
  CHECK(io.said(validate_passphrase("short", true)));            // the policy message, exactly as Python
  CHECK(io.said("Those didn't match. Let's try again."));
  CHECK(io.said("Skipped. Max will use the offline Windows voice."));
  CHECK(io.asked[0] == "New passphrase: ");
  CHECK(io.asked[1] == "New passphrase: ");   // "short" was refused before the repeat prompt
  CHECK(io.asked[2] == "Repeat passphrase: ");
  CHECK_FALSE(m.get_secret(kElevenSecret).has_value());
  // no passphrase was echoed back to the user
  CHECK_FALSE(io.said(kGood));
}

TEST_CASE("setup: a pasted ElevenLabs key is checked, shown back in part and stored in the vault") {
  maxtest::TempDir t;
  Memory m(t.path, fast_options());
  Scripted io;
  io.secrets = {kGood, kGood};
  io.visible = {"\x16", "  not-a-key  ", "sk_abcdef1234567890wxyz "};
  open_vault(m, io);
  CHECK(io.said("The paste did not come through"));
  CHECK(io.said("That doesn't start with sk_"));
  CHECK(io.said("Got 23 characters: sk_abc...wxyz"));
  CHECK(io.said("Key stored in the encrypted vault."));
  REQUIRE(m.get_secret(kElevenSecret).has_value());
  CHECK(*m.get_secret(kElevenSecret) == "sk_abcdef1234567890wxyz");
}

TEST_CASE("setup: unlock allows three attempts and gives the same messages as Python") {
  maxtest::TempDir t;
  {
    Memory m(t.path, fast_options());
    Scripted io;
    io.secrets = {kGood, kGood};
    io.visible = {""};
    open_vault(m, io);
    m.lock();
  }
  {  // wrong, then right
    Memory m(t.path, fast_options());
    Scripted io;
    io.secrets = {"wrong wrong wrong wrong", kGood};
    open_vault(m, io);
    CHECK(m.unlocked());
    CHECK(io.told == std::vector<std::string>{"Wrong passphrase. Try again."});
    m.lock();
  }
  {  // three wrong
    Memory m(t.path, fast_options());
    Scripted io;
    io.secrets = {"bad one one one", "bad two two two", "bad three three"};
    try {
      open_vault(m, io);
      FAIL("expected StartupAbort");
    } catch (const StartupAbort& e) {
      CHECK(e.code == 1);
    }
    CHECK(io.told == std::vector<std::string>{"Wrong passphrase. Try again.", "Wrong passphrase. Try again.", "Too many wrong passphrases. Goodbye."});
    CHECK_FALSE(m.unlocked());
  }
}

TEST_CASE("setup: change passphrase asks for the new one first, then the current one") {
  maxtest::TempDir t;
  {
    Memory m(t.path, fast_options());
    Scripted io;
    io.secrets = {kGood, kGood};
    io.visible = {""};
    open_vault(m, io);
    Scripted io2;
    io2.secrets = {kOther, kOther, "not the right one", kGood};
    CHECK(change_passphrase(m, io2));
    CHECK(io2.said("Choose the new passphrase first."));
    CHECK(io2.said("Wrong current passphrase. Try again."));
    CHECK(io2.said("Passphrase changed. Your memory is unchanged."));
    CHECK(io2.asked[0] == "New passphrase: ");
    CHECK(io2.asked[1] == "Repeat new passphrase: ");
    CHECK(io2.asked[2] == "Current passphrase: ");
    m.lock();
  }
  Memory m(t.path, fast_options());
  Scripted io3;
  io3.secrets = {kOther};
  open_vault(m, io3);  // the new passphrase opens it
  CHECK(m.unlocked());
}

TEST_CASE("setup: set_voice_key unlocks, stores the key and locks again; no vault is reported plainly") {
  maxtest::TempDir t;
  {
    Memory m(t.path, fast_options());
    Scripted io;
    CHECK_FALSE(set_voice_key(m, io));
    CHECK(io.said("Max has no memory vault yet. Start Max once to create it."));
  }
  {
    Memory m(t.path, fast_options());
    Scripted io;
    io.secrets = {kGood, kGood};
    io.visible = {""};
    open_vault(m, io);
    m.lock();
  }
  Memory m(t.path, fast_options());
  Scripted io;
  io.secrets = {kGood};
  io.visible = {"sk_zzzzzzzzzzzzzzzz9999"};
  CHECK(set_voice_key(m, io));
  CHECK(io.said("ElevenLabs key saved. Start Max again to use it."));
  CHECK_FALSE(m.unlocked());  // locked again
  Scripted io2;
  io2.secrets = {kGood};
  open_vault(m, io2);
  CHECK(*m.get_secret(kElevenSecret) == "sk_zzzzzzzzzzzzzzzz9999");
}

TEST_CASE("setup: vault errors are explained in one plain line, without paths or secrets") {
  CHECK(vault_message(VaultInUse("x")) == "Max is already running (its memory is in use). Close the other copy first.");
  CHECK(vault_message(VaultCorrupt("C:\\secret\\path")).find("C:\\") == std::string::npos);
  CHECK(vault_message(VaultCorrupt("x")).rfind("Max's memory files look damaged", 0) == 0);
  CHECK(vault_message(VaultUnavailable("x")).find("bound to this Windows account") != std::string::npos);
  CHECK(vault_message(VaultError("x")) == "Max's memory could not be opened.");
}

TEST_CASE("setup: a second instance on a held data folder exits without a prompt and keeps the remembered passphrase") {
  maxtest::TempDir t;
  RememberOptions ro;
  ro.enabled = true;
  ro.data_dir = t.path;
  Memory first(t.path, fast_options());
  {
    Scripted io;
    io.secrets = {kGood, kGood};
    io.visible = {""};
    open_vault(first, io, ro);  // creates the vault and remembers the passphrase; `first` stays unlocked and holds .lock
  }
  REQUIRE(std::filesystem::exists(t.path / "unlock.dpapi"));
  Memory second(t.path, fast_options());
  Scripted io;
  io.secrets = {"wrong wrong wrong wrong", "wrong wrong wrong wrong", "wrong wrong wrong wrong"};
  try {
    open_vault(second, io, ro);
    FAIL("expected StartupAbort");
  } catch (const StartupAbort& e) {
    CHECK(e.code == kExitAlreadyRunning);
  }
  CHECK(io.asked.empty());  // never prompted
  CHECK(io.said("already running"));
  CHECK(std::filesystem::exists(t.path / "unlock.dpapi"));
  CHECK_FALSE(std::filesystem::exists(t.path / "unlock.fail"));
  first.lock();
  CHECK_FALSE(std::filesystem::exists(t.path / ".lock"));  // removed on a normal exit
  // and now the remembered passphrase opens it by itself
  Scripted io2;
  open_vault(second, io2, ro);
  CHECK(second.unlocked());
  CHECK(io2.asked.empty());
}

TEST_CASE("setup: mistyped manual passphrases never delete the remembered one; a stale remembered one is deleted") {
  maxtest::TempDir t;
  RememberOptions ro;
  ro.enabled = true;
  ro.data_dir = t.path;
  {
    Memory m(t.path, fast_options());
    Scripted io;
    io.secrets = {kGood, kGood};
    io.visible = {""};
    open_vault(m, io, ro);
    m.lock();
  }
  {  // a stale remembered passphrase (it does not open the vault)
    REQUIRE(save_passphrase(t.path, "an old stale passphrase"));
    Memory m(t.path, fast_options());
    Scripted io;
    io.secrets = {"bad one one one", kGood};
    open_vault(m, io, ro);
    CHECK(m.unlocked());  // fell back to the prompt, then re-remembered the right one
    CHECK(load_passphrase(t.path) == std::string(kGood));
    m.lock();
  }
  {  // three mistyped entries with a good remembered copy present: the copy survives
    Memory m(t.path, fast_options());
    std::filesystem::remove(t.path / "unlock.dpapi");
    REQUIRE(save_passphrase(t.path, kGood));
    // make the remembered copy fail to be used (vault held elsewhere is covered above); here: type wrong entries directly
    Scripted io;
    io.secrets = {"bad one one one", "bad two two two", "bad three three"};
    CHECK_THROWS_AS(unlock_with_retries(m, io, 3, ro), StartupAbort);
    CHECK(std::filesystem::exists(t.path / "unlock.dpapi"));
  }
}

TEST_CASE("setup: first run with the input closed after the passphrase (piped stdin) still creates and unlocks the vault") {
  maxtest::TempDir t;
  Memory m(t.path, fast_options());
  Scripted io;
  io.secrets = {kGood, kGood};
  // no `visible` lines: the optional key prompt finds the input closed
  open_vault(m, io);  // must not throw StartupAbort
  CHECK(m.unlocked());
  CHECK(io.said("Skipped. Max will use the offline Windows voice."));
  CHECK_FALSE(m.get_secret(kElevenSecret).has_value());
  // and the passphrase prompts themselves still abort on a closed input
  maxtest::TempDir t2;
  Memory m2(t2.path, fast_options());
  Scripted none;
  CHECK_THROWS_AS(open_vault(m2, none), StartupAbort);
}

TEST_CASE("setup: choosing a PIN at first run offers a recovery passphrase, and the PIN opens the vault next time") {
  maxtest::TempDir t;
  MemoryOptions mo = fast_options();
  mo.vault.use_dpapi = true;
  const char* kRec = "orange harbor violin quartz 77";
  {
    Memory m(t.path, mo);
    Scripted io;
    io.secrets = {"1234", "4821", "4821", kRec, kRec};  // 1234 is refused (a run), then the PIN twice, then the recovery twice
    io.visible = {""};
    open_vault(m, io);
    CHECK(m.unlocked());
    CHECK(io.said(kPinAdvice));
    CHECK(io.said(validate_credential("1234")));
    CHECK(io.said("Recovery passphrase saved."));
    CHECK(m.has_recovery());
    m.lock();
  }
  Memory m(t.path, mo);
  Scripted io;
  io.secrets = {"4821"};
  open_vault(m, io);
  CHECK(m.unlocked());
}

TEST_CASE("setup: --set-pin switches a passphrase vault to a PIN and keeps the memory; skipping the recovery is fine") {
  maxtest::TempDir t;
  MemoryOptions mo = fast_options();
  mo.vault.use_dpapi = true;
  {
    Memory m(t.path, mo);
    m.create(kGood);
    m.remember("likes jazz");
    m.lock();
  }
  Memory m(t.path, mo);
  Scripted io;
  io.secrets = {"words are not a pin", "4821", "4821", kGood, ""};
  CHECK(change_passphrase(m, io, 3, {}, true));
  CHECK(io.said("A PIN is 4 to 8 digits."));
  CHECK(io.said("PIN set. Your memory is unchanged."));
  CHECK(io.said("No recovery passphrase."));
  CHECK_FALSE(m.has_recovery());
  Scripted again;
  again.secrets = {"4821"};
  open_vault(m, again);
  CHECK(m.facts().at(0).text == "likes jazz");
}

TEST_CASE("setup: --set-pin drops a remembered old passphrase when remembering is off, and refuses a short recovery passphrase") {
  maxtest::TempDir t;
  MemoryOptions mo = fast_options();
  mo.vault.use_dpapi = true;
  {
    Memory m(t.path, mo);
    m.create(kGood);
    m.lock();
  }
  REQUIRE(save_passphrase(t.path, kGood));  // remembered earlier, then remember_passphrase = false
  RememberOptions off;
  off.enabled = false;
  off.data_dir = t.path;
  const char* kRec = "orange harbor violin quartz 77";
  Memory m(t.path, mo);
  Scripted io;
  io.secrets = {"4821", "4821", kGood, "Summer2024!x", kRec, kRec};
  CHECK(change_passphrase(m, io, 3, off, true));
  CHECK_FALSE(std::filesystem::exists(t.path / "unlock.dpapi"));
  CHECK(io.said(kRecoveryWarning));
  CHECK(io.said("at least 16 characters"));
  CHECK(io.said("Recovery passphrase saved."));
  CHECK(m.has_recovery());
}

TEST_CASE("memory adapter: keeps what the owner says about themselves unless the model already saved something this turn") {
  maxtest::TempDir t;
  Memory m(t.path, fast_options());
  m.create(kGood);
  MemoryAdapter ad(m);
  ad.learn("My name is Sam and I like jazz.");  // the model saved nothing: the safety net does
  REQUIRE(m.facts().size() == 1);
  m.remember("likes tea");                      // the model saved its own note this turn
  ad.learn("I love tea.");
  CHECK(m.facts().size() == 2);
  ad.learn("I live in Oslo.");                  // next turn, nothing saved by the model: learned
  CHECK(m.facts().size() == 3);
}

TEST_CASE("cache: clearing the voice cache removes only cached phrases; memory and the vault stay intact") {
  maxtest::TempDir t;
  {
    Memory m(t.path / "data", fast_options());
    m.create(kGood);
    m.remember("likes jazz");
    m.lock();
  }
  const auto cache = t.path / "cache" / "tts";
  std::filesystem::create_directories(cache);
  maxtest::write_file(cache / "abc_111.pcm", {1, 2, 3});
  maxtest::write_file(cache / "abc_222.pcm", {4, 5});
  maxtest::write_file(cache / "notes.txt", {6});
  CHECK(tts::clear_stock_cache(cache) == 2);
  CHECK(std::filesystem::exists(cache / "notes.txt"));
  CHECK(tts::clear_stock_cache(cache) == 0);
  CHECK(tts::clear_stock_cache(t.path / "missing") == 0);
  Memory m(t.path / "data", fast_options());
  m.unlock(kGood);
  CHECK(m.facts().at(0).text == "likes jazz");
}
