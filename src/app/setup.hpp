// maxapp: first-run setup, unlock, change passphrase and the ElevenLabs key, through a Prompts object (console or a window).
// Same flow and messages as app.py.  The passphrase goes from the prompt straight into the vault call; it is never logged
// and never kept on an object (the local copies are wiped).
#pragma once
#include <filesystem>
#include <stdexcept>
#include <string>

#include "app/interfaces.hpp"
#include "core/config.hpp"
#include "memory/memory.hpp"

namespace max::app {

inline constexpr const char* kElevenSecret = "elevenlabs_api_key";

/// [memory] remember_passphrase (default true) and the data folder that holds unlock.dpapi.
/// An empty data_dir means nothing is remembered (the default for callers that do not pass one).
struct RememberOptions {
  bool enabled = true;
  std::filesystem::path data_dir;
};
RememberOptions remember_options(const Json& cfg, const std::filesystem::path& data_dir);

/// Process exit code when another Max already holds the data folder.
inline constexpr int kExitAlreadyRunning = 3;

/// Setup or unlock gave up (too many wrong passphrases, vault problem); `code` is the process exit code.
struct StartupAbort : std::runtime_error {
  StartupAbort(int c, const std::string& m) : std::runtime_error(m), code(c) {}
  int code;
};

extern const char* const kPassphraseAdvice;
extern const char* const kDpapiWarning;
extern const char* const kPinAdvice;
extern const char* const kRecoveryWarning;

/// One plain line for a vault failure (no paths, no secrets).
std::string vault_message(const std::exception& e);

/// Create the vault on first run, otherwise unlock it.  Throws StartupAbort.
/// With `remember` the passphrase is tried silently first and saved (DPAPI) after a successful unlock or setup.
void open_vault(Memory& memory, Prompts& io);
void open_vault(Memory& memory, Prompts& io, const RememberOptions& remember);
void first_time_setup(Memory& memory, Prompts& io, const RememberOptions& remember = {});
void unlock_with_retries(Memory& memory, Prompts& io, int attempts = 3, const RememberOptions& remember = {});
/// `pin` = `max.exe --set-pin`: the new secret must be a 4-8 digit PIN (same flow, memory kept).
bool change_passphrase(Memory& memory, Prompts& io, int attempts = 3, const RememberOptions& remember = {}, bool pin = false);
bool set_voice_key(Memory& memory, Prompts& io);
/// ElevenLabs key with VISIBLE input (so a paste can be checked); "" when skipped.
std::string read_api_key(Prompts& io);

/// stdin/stdout prompts (hidden input for secrets).
class ConsolePrompts final : public Prompts {
 public:
  std::string ask_secret(const std::string& prompt) override;
  std::string ask_visible(const std::string& prompt) override;
  void tell(const std::string& line) override;
};

}  // namespace max::app
