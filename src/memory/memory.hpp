// maxmemory: encrypted core facts, rolling 7-day log and secrets store (port of maxbot/memory.py) on top of
// maxvault.  The plaintext payloads are byte-identical to what the Python version writes (compact JSON, UTF-8,
// ensure_ascii off), so a Python Max and a C++ Max can open each other's vault.
//   core.mem    [1, next_n, [[id, cat, ymd, text], ...]]
//   week.mem    [1, [[ymd, flag(0 = lines, 1 = summary), [line, ...]], ...]]
//   secrets.mem {"name": "value", ...}
// Everything stored is passed through scrub() first, so secret-looking text never reaches the disk.
#pragma once
#include <atomic>
#include <filesystem>
#include <functional>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "vault/vault.hpp"

namespace max {

/// A memory cap was hit; the caller should ask the user to forget something.
struct MemoryFull : std::runtime_error {
  using std::runtime_error::runtime_error;
};

inline constexpr int kMaxFacts = 200;
inline constexpr size_t kMaxCoreBytes = 20000;
inline constexpr size_t kFactMaxChars = 240;
inline constexpr size_t kLogMaxChars = 300;
inline constexpr size_t kDayCapBytes = 12000;
inline constexpr size_t kWeekCapBytes = 48000;
inline constexpr size_t kSummaryMaxChars = 800;
inline constexpr size_t kContextMaxChars = 6000;
inline constexpr int kContextTodayLines = 30;
inline constexpr int kContextEarlierLines = 8;
inline constexpr int kKeepDays = 7;
inline constexpr int kMaxSecrets = 16;

/// Local wall-clock time (what Python's datetime.now() gives); injectable for tests.
struct LocalTime {
  int year = 1970, month = 1, day = 1, hour = 0, minute = 0;
  int ymd() const { return year * 10000 + month * 100 + day; }
  /// Days since 1970-01-01 (proleptic Gregorian).
  long long day_number() const;
};
LocalTime local_now();

/// Same complaint text as validate_passphrase() in memory.py ("" when the passphrase is fine).
std::string validate_passphrase(std::string_view passphrase, bool dpapi = true);
/// Same, but a 4-8 digit PIN is accepted too (with the Windows binding).  "" when fine.
std::string validate_credential(std::string_view secret, bool dpapi = true);

/// Personal statements in what the owner said ("my name is ...", "I like ...", "I live in ...", "remember that ..."), as
/// {fact text, category}.  Questions are skipped.  The safety net for when the model forgets to call remember.
std::vector<std::pair<std::string, std::string>> personal_facts(std::string_view utterance);

struct MemoryOptions {
  std::function<LocalTime()> clock;                       // default: local_now
  VaultOptions vault;                                     // kdf, dpapi, test hooks
  std::function<void(const nlohmann::ordered_json&)> audit;  // default: audit.log through the vault module
};

struct Fact {
  std::string id, category;  // category is the long name ("general", "person", ...)
  int ymd = 0;
  std::string text;
};

struct WeekBucket {
  int ymd = 0;
  int summary = 0;  // 1 = one summary line
  std::vector<std::string> lines;
};

class Memory {
 public:
  using Summarizer = std::function<std::string(const std::string& raw_day)>;  // throws on failure

  explicit Memory(std::filesystem::path data_dir, MemoryOptions opts = {});
  ~Memory();
  Memory(const Memory&) = delete;
  Memory& operator=(const Memory&) = delete;

  bool unlocked() const { return vault_.unlocked(); }
  bool exists() const { return vault_.exists(); }
  /// Another live Max already holds this data folder's vault (see Vault::in_use_by_other).
  bool in_use_by_other() const { return Vault::in_use_by_other(vault_.data_dir()); }
  void create(std::string_view passphrase);
  void unlock(std::string_view passphrase);
  void change_passphrase(std::string_view old_pass, std::string_view new_pass);
  /// Optional recovery passphrase for a PIN vault (see Vault::set_recovery).
  void set_recovery(std::string_view secret, std::string_view recovery) { vault_.set_recovery(secret, recovery); }
  bool has_recovery() const { return vault_.has_recovery(); }
  void lock();

  /// Store one durable fact, returns its id.  std::invalid_argument when nothing is left after scrubbing;
  /// MemoryFull at the caps; VaultLocked when locked.
  std::string remember(std::string_view fact, std::string_view category = "general");
  bool forget(std::string_view fact_id);
  /// Erase every fact and the daily notes (secrets stay).  Returns how many facts were removed.
  int forget_all();
  /// How many new facts have been stored by this object (duplicates do not count).
  unsigned save_count() const { return saves_; }

  /// Append one scrubbed line to today's running memory.
  void log(std::string_view text);
  /// Drop days older than 7 and let `summarize` compact closed days (failures leave the raw lines).
  void rollover(const Summarizer& summarize = {});

  /// Compact notes for the system prompt (at most 6,000 characters; core is never truncated).
  std::string context();

  std::optional<std::string> get_secret(const std::string& name);
  void set_secret(const std::string& name, const std::string& value);

  // Read-only views (copies) for tests and tools.
  std::vector<Fact> facts();
  std::vector<WeekBucket> week();
  std::vector<std::string> secret_names();

 private:
  void require();
  void load();
  std::vector<WeekBucket> load_week();
  void save_core(int next_n, const std::vector<Fact>& items);
  void save_week();
  bool scrub_week_of(const std::string& fact_text);  // caller holds mu_
  void clear_state();
  void audit(const nlohmann::ordered_json& rec);
  void rollover_locked(const Summarizer& summarize, bool save);
  void enforce_caps(int today_ymd);
  LocalTime now() const { return clock_(); }

  std::filesystem::path dir_;
  std::function<LocalTime()> clock_;
  std::function<void(const nlohmann::ordered_json&)> audit_cb_;
  Vault vault_;
  std::recursive_mutex mu_;
  int next_n_ = 1;
  std::atomic<unsigned> saves_{0};
  std::vector<Fact> core_;
  std::vector<WeekBucket> week_;
  nlohmann::ordered_json secrets_ = nlohmann::ordered_json::object();
};

// Text helpers with Python str semantics (code points), shared with maxbrain.
namespace pytext {
size_t cp_length(std::string_view utf8);
/// text if at most `limit` code points, else text[:limit-3].rstrip() + "..."
std::string truncate(std::string_view text, size_t limit);
/// " ".join(text.split())
std::string collapse(std::string_view text);
/// Python str.casefold() (simple folding is enough for the duplicate check).
std::string casefold(std::string_view text);
}  // namespace pytext

}  // namespace max
