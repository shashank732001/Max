#include "app/setup.hpp"

#include <windows.h>

#include <cmath>
#include <iostream>

#include "app/remember.hpp"
#include "core/scrub.hpp"
#include "core/util.hpp"

namespace max::app {

RememberOptions remember_options(const Json& cfg, const std::filesystem::path& data_dir) {
  RememberOptions r;
  r.data_dir = data_dir;
  try {
    r.enabled = section(cfg, "memory").value("remember_passphrase", true);
  } catch (const std::exception&) {
    r.enabled = true;
  }
  return r;
}

const char* const kPassphraseAdvice =
    "Choose four random words (for example from a dice-word list) as the passphrase: that is about 51 bits "
    "of randomness and would take a GPU farm thousands of years. A PIN is only acceptable with the Windows "
    "binding on: 8 digits take about 4 days per GPU to brute force, 10 digits about a year.";
const char* const kPinAdvice =
    "Or use a PIN of 4 to 8 digits instead of a passphrase. A PIN works because it is tied to this Windows account: a copied "
    "memory file cannot be opened without this Windows login AND the PIN. Wrong PINs are slowed down more and more.";
const char* const kRecoveryWarning =
    "The recovery passphrase is NOT tied to Windows: anyone who copies the data folder can try to guess it offline, so the memory "
    "is only as safe as this passphrase. Use four or more random words (at least 16 characters).";
const char* const kDpapiWarning =
    "Max's memory is bound to this Windows account: it can only be opened on this PC with this Windows login. "
    "If you reset (not change) your Windows password, move to another PC or reinstall Windows, the memory "
    "becomes unrecoverable.";

std::string vault_message(const std::exception& e) {
  if (dynamic_cast<const VaultInUse*>(&e)) return "Max is already running (its memory is in use). Close the other copy first.";
  if (dynamic_cast<const VaultCorrupt*>(&e))
    return "Max's memory files look damaged or were changed from outside. Nothing was modified. "
           "Restore the data folder from a backup, or move it aside to start fresh.";
  if (dynamic_cast<const VaultUnavailable*>(&e))
    return "Max's memory is bound to this Windows account and can't be opened right now "
           "(Windows data protection is unavailable or the account changed).";
  return "Max's memory could not be opened.";
}

namespace {
/// A std::string whose contents are wiped when it goes away.
struct Secret {
  std::string v;
  Secret() = default;
  explicit Secret(std::string s) : v(std::move(s)) {}
  Secret(const Secret&) = delete;
  Secret& operator=(const Secret&) = delete;
  Secret& operator=(std::string s) {
    wipe();
    v = std::move(s);
    return *this;
  }
  ~Secret() { wipe(); }
  void wipe() {
    if (!v.empty()) secure_zero(v.data(), v.size());
    v.clear();
  }
};

/// Loop until the policy accepts the passphrase and it was typed twice identically.
std::string choose_passphrase(Prompts& io, const std::string& first_prompt, const std::string& repeat_prompt,
                              bool pin_only = false) {
  for (;;) {
    Secret first(io.ask_secret(first_prompt));
    if (pin_only && !is_pin(first.v)) {
      io.tell("A PIN is 4 to 8 digits.");
      continue;
    }
    const std::string problem = validate_credential(first.v, true);
    if (!problem.empty()) {
      io.tell(problem);
      continue;
    }
    Secret again(io.ask_secret(repeat_prompt));
    if (again.v != first.v) {
      io.tell("Those didn't match. Let's try again.");
      continue;
    }
    return first.v;  // copy: the caller wipes it
  }
}

std::string join_reasons(const WeakPassphrase& e) {
  std::string out;
  for (const auto& r : e.reasons) out += (out.empty() ? "" : "; ") + r;
  return out.empty() ? std::string("That passphrase isn't strong enough.") : out;
}

/// After a passphrase was accepted by the vault: remember it (if the setting allows), telling the owner once.
void remember_after_unlock(const std::string& pass, Prompts& io, const RememberOptions& r) {
  if (!r.enabled || r.data_dir.empty()) return;
  const bool first = !std::filesystem::exists(r.data_dir / "unlock.dpapi");
  if (save_passphrase(r.data_dir, pass) && first)
    io.tell("I'll remember your passphrase on this Windows account, so I can start on my own. "
            "Turn this off with remember_passphrase = false in config.toml.");
}

/// A PIN vault should have a way back in after a Windows reinstall: offer an optional recovery passphrase.
void offer_recovery(Memory& memory, Prompts& io, const std::string& pin) {
  if (!is_pin(pin) || memory.has_recovery()) return;
  io.tell("Optional: a recovery passphrase opens your memory even without this Windows account (after a reinstall or on another PC). "
          "Without one, a lost Windows login means the memory is gone. Keep it somewhere safe.");
  io.tell(kRecoveryWarning);
  for (;;) {
    Secret rec(io.ask_secret("Recovery passphrase (Enter to skip): "));
    if (rec.v.empty()) {
      io.tell("No recovery passphrase. Your memory is tied to this Windows account.");
      return;
    }
    const std::vector<std::string> problems = check_recovery_passphrase(rec.v);
    if (!problems.empty()) {
      io.tell(join_reasons(WeakPassphrase(problems)));
      continue;
    }
    Secret again(io.ask_secret("Repeat recovery passphrase: "));
    if (again.v != rec.v) {
      io.tell("Those didn't match. Let's try again.");
      continue;
    }
    try {
      memory.set_recovery(pin, rec.v);
      io.tell("Recovery passphrase saved.");
    } catch (const VaultError& e) {
      io.tell(vault_message(e));
    }
    return;
  }
}

std::string retry_text(double wait, const char* tail_inf, const char* fmt_prefix, const char* fmt_suffix) {
  if (std::isinf(wait)) return tail_inf;
  return std::string(fmt_prefix) + std::to_string(static_cast<long long>(wait + 0.5)) + fmt_suffix;
}
}  // namespace

void first_time_setup(Memory& memory, Prompts& io, const RememberOptions& remember) {
  io.tell("First-time setup: let's create Max's encrypted memory.");
  io.tell("You'll type the passphrase each time Max starts; it is never spoken, logged or stored.");
  io.tell(kPassphraseAdvice);
  io.tell(kPinAdvice);
  io.tell(kDpapiWarning);
  for (;;) {
    Secret pass(choose_passphrase(io, "New passphrase: ", "Repeat passphrase: "));
    try {
      memory.create(pass.v);
    } catch (const WeakPassphrase& e) {
      io.tell(join_reasons(e));
      continue;
    } catch (const VaultError& e) {
      io.tell(vault_message(e));
      throw StartupAbort(1, "vault setup failed");
    }
    remember_after_unlock(pass.v, io, remember);
    offer_recovery(memory, io, pass.v);
    break;
  }
  io.tell("Optional: paste your ElevenLabs API key for the natural voice (press Enter to skip and use the offline voice).");
  // The vault exists and is unlocked now; a closed input (piped stdin that held only the passphrase) just means "no key".
  Secret key;
  try {
    key = read_api_key(io);
  } catch (const StartupAbort&) {
    io.tell("Skipped. Max will use the offline Windows voice.");
    return;
  }
  if (key.v.empty()) {
    io.tell("Skipped. Max will use the offline Windows voice.");
    return;
  }
  try {
    register_secret(key.v);
    memory.set_secret(kElevenSecret, key.v);
    io.tell("Key stored in the encrypted vault.");
  } catch (const std::exception&) {
    io.tell("That key could not be stored; Max will use the offline voice.");
  }
}

void unlock_with_retries(Memory& memory, Prompts& io, int attempts, const RememberOptions& remember) {
  for (int attempt = 1; attempt <= attempts; ++attempt) {
    try {
      Secret pass(io.ask_secret("Passphrase: "));
      memory.unlock(pass.v);
      remember_after_unlock(pass.v, io, remember);
      return;
    } catch (const TooManyAttempts& e) {
      if (std::isinf(e.retry_after_s))
        io.tell("Too many wrong passphrases. Goodbye.");
      else
        io.tell(retry_text(e.retry_after_s, "", "Too many wrong passphrases recently. Wait about ", " seconds, then start Max again."));
      throw StartupAbort(1, "locked out");
    } catch (const WrongPassphrase&) {
      if (attempt < attempts) io.tell("Wrong passphrase. Try again.");
    } catch (const VaultError& e) {
      io.tell(vault_message(e));
      throw StartupAbort(1, "vault error");
    }
  }
  io.tell("Too many wrong passphrases. Goodbye.");
  throw StartupAbort(1, "too many wrong passphrases");
}

bool change_passphrase(Memory& memory, Prompts& io, int attempts, const RememberOptions& remember, bool pin) {
  io.tell(pin ? "Choose the new PIN first." : "Choose the new passphrase first.");
  io.tell(pin ? kPinAdvice : kPassphraseAdvice);
  Secret fresh(pin ? choose_passphrase(io, "New PIN (4-8 digits): ", "Repeat new PIN: ", true)
                   : choose_passphrase(io, "New passphrase: ", "Repeat new passphrase: "));
  for (int attempt = 1; attempt <= attempts; ++attempt) {
    try {
      Secret current(io.ask_secret(pin ? "Current PIN or passphrase: " : "Current passphrase: "));
      memory.change_passphrase(current.v, fresh.v);
    } catch (const TooManyAttempts& e) {
      io.tell(std::isinf(e.retry_after_s)
                  ? std::string("Too many wrong passphrases. Try again later.")
                  : retry_text(e.retry_after_s, "", "Too many wrong passphrases recently. Wait about ", " seconds and try again."));
      return false;
    } catch (const WrongPassphrase&) {
      io.tell(std::string("Wrong current passphrase.") + (attempt < attempts ? " Try again." : ""));
      continue;
    } catch (const WeakPassphrase& e) {
      io.tell(join_reasons(e));
      return false;
    } catch (const VaultError& e) {
      io.tell(vault_message(e));
      return false;
    }
    io.tell(pin ? "PIN set. Your memory is unchanged." : "Passphrase changed. Your memory is unchanged.");
    // A remembered copy of the OLD secret must not outlive it: it is replaced below, or removed when remembering is off.
    if (!remember.enabled && !remember.data_dir.empty()) forget_passphrase(remember.data_dir);
    remember_after_unlock(fresh.v, io, remember);
    offer_recovery(memory, io, fresh.v);
    return true;
  }
  return false;
}

std::string read_api_key(Prompts& io) {
  for (;;) {
    Secret raw(io.ask_visible("ElevenLabs API key (visible; paste with right-click or Ctrl+Shift+V, Enter to skip): "));
    std::string key;
    for (unsigned char c : raw.v)
      if (c > 0x20 && c != 0x7f) key.push_back(static_cast<char>(c));
    bool raw_blank = true;
    for (unsigned char c : raw.v) raw_blank = raw_blank && (c == ' ' || (c >= 0x09 && c <= 0x0d) || (c >= 0x1c && c <= 0x1f));  // str.isspace
    if (key.empty() && !raw_blank) {
      io.tell("The paste did not come through (only a control character arrived). Use right-click or Ctrl+Shift+V.");
      continue;
    }
    if (key.empty()) return {};
    io.tell("Got " + std::to_string(key.size()) + " characters: " + key.substr(0, 6) + "..." + key.substr(key.size() - std::min<size_t>(4, key.size())));
    if (key.rfind("sk_", 0) == 0) return key;
    io.tell("That doesn't start with sk_, so it is not an ElevenLabs API key. Copy the key itself and try again.");
  }
}

bool set_voice_key(Memory& memory, Prompts& io) {
  if (!memory.exists()) {
    io.tell("Max has no memory vault yet. Start Max once to create it.");
    return false;
  }
  unlock_with_retries(memory, io);
  struct Lock {
    Memory& m;
    ~Lock() {
      try {
        m.lock();
      } catch (const std::exception&) {
      }
    }
  } lock{memory};
  try {
    Secret key(read_api_key(io));
    if (key.v.empty()) {
      io.tell("Nothing entered. The stored key is unchanged.");
      return false;
    }
    register_secret(key.v);
    memory.set_secret(kElevenSecret, key.v);
    io.tell("ElevenLabs key saved. Start Max again to use it.");
    return true;
  } catch (const VaultError& e) {
    io.tell(vault_message(e));
    return false;
  }
}

void open_vault(Memory& memory, Prompts& io) { open_vault(memory, io, RememberOptions{}); }

void open_vault(Memory& memory, Prompts& io, const RememberOptions& remember) {
  if (!remember.data_dir.empty() && !remember.enabled) forget_passphrase(remember.data_dir);  // turned off: delete it
  if (memory.exists()) {
    // A second Max on a data folder that a live one already holds: say so and leave, never prompt for a passphrase.
    if (memory.in_use_by_other()) {
      io.tell("Max is already running with this data folder. Close the other copy first.");
      throw StartupAbort(kExitAlreadyRunning, "another Max instance is running");
    }
    try {
      if (remember.enabled && !remember.data_dir.empty() &&
          unlock_with_remembered(remember.data_dir, [&memory](const std::string& p) {
            try {
              memory.unlock(p);
              return true;
            } catch (const TooManyAttempts&) {
              throw;  // throttled by earlier wrong entries: says nothing about the remembered copy, which must stay
            } catch (const WrongPassphrase&) {
              return false;
            }
          }))
        return;  // unlocked by itself
    } catch (const TooManyAttempts& e) {
      io.tell(retry_text(e.retry_after_s, "Too many wrong passphrases. Goodbye.", "Too many wrong passphrases recently. Wait about ",
                         " seconds, then start Max again."));
      throw StartupAbort(1, "locked out");
    } catch (const VaultInUse&) {
      io.tell("Max is already running with this data folder. Close the other copy first.");
      throw StartupAbort(kExitAlreadyRunning, "another Max instance is running");
    }
    unlock_with_retries(memory, io, 3, remember);
  } else {
    first_time_setup(memory, io, remember);
  }
}

// ---------------------------------------------------------------------------------------------- console

std::string ConsolePrompts::ask_secret(const std::string& prompt) {
  std::cout << prompt << std::flush;
  HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
  DWORD mode = 0;
  const bool tty = GetConsoleMode(in, &mode) != 0;
  if (tty) SetConsoleMode(in, mode & ~static_cast<DWORD>(ENABLE_ECHO_INPUT));
  std::string line;
  if (!std::getline(std::cin, line)) throw StartupAbort(1, "input closed");
  if (tty) {
    SetConsoleMode(in, mode);
    std::cout << std::endl;
  }
  while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
  return line;
}

std::string ConsolePrompts::ask_visible(const std::string& prompt) {
  std::cout << prompt << std::flush;
  std::string line;
  if (!std::getline(std::cin, line)) throw StartupAbort(1, "input closed");
  while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
  return line;
}

void ConsolePrompts::tell(const std::string& line) { std::cout << line << std::endl; }

}  // namespace max::app
