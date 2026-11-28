// maxvault: encrypted vault, byte-compatible with maxbot/vault.py (docs/SECURITY_DESIGN.md Part A).
//
//   passphrase --Argon2id--> a  (+ DPAPI pepper) --HKDF--> KEK --AES-256-GCM--> wrapped DEK (vault.key)
//   DEK --HKDF(info = "maxbot/v1/file/<name>")--> per-file key --AES-256-GCM--> core.mem / week.mem / secrets.mem
//
// vault.key: "MXK" ver kdf flags m(u32le) t p salt[16] key_id[8] blob_len(u16le) blob nonce[12] wrapped[48]
// *.mem:     "MXV" ver type codec key_id[8] nonce[12] (26-byte header, also the GCM AAD) ciphertext tag[16]
// Payloads are <= 1 MiB; codec 1 = raw deflate (zlib wbits -15), codec 0 = stored.
#pragma once
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "core/util.hpp"

namespace max {

struct VaultError : std::runtime_error {
  using std::runtime_error::runtime_error;
};
struct WrongPassphrase : VaultError {
  using VaultError::VaultError;
};
struct TooManyAttempts : WrongPassphrase {
  TooManyAttempts(const std::string& m, double retry) : WrongPassphrase(m), retry_after_s(retry) {}
  double retry_after_s;  // infinity once this process is locked out for good
};
struct VaultCorrupt : VaultError {
  using VaultError::VaultError;
};
struct VaultLocked : VaultError {
  using VaultError::VaultError;
};
struct VaultInUse : VaultError {
  using VaultError::VaultError;
};
struct VaultUnavailable : VaultError {
  using VaultError::VaultError;
};
struct VaultExists : VaultError {
  using VaultError::VaultError;
};
struct VaultMissing : VaultError {
  using VaultError::VaultError;
};
struct WeakPassphrase : VaultError {
  explicit WeakPassphrase(std::vector<std::string> r);
  std::vector<std::string> reasons;
};

struct KdfParams {
  uint32_t memory_kib = 262144;
  uint32_t time_cost = 4;
  uint32_t lanes = 4;
};
inline constexpr KdfParams kDefaultKdf{262144, 4, 4};
inline constexpr KdfParams kMinCreateKdf{65536, 3, 1};  // floor for create()/change_passphrase()

struct VaultOptions {
  KdfParams kdf = kDefaultKdf;            // applies to create()/change_passphrase(); reads use the on-disk values
  bool use_dpapi = true;
  bool allow_weak_kdf_for_tests = false;
  std::function<void(double)> sleep;      // default: std::this_thread::sleep_for
  std::function<double()> clock;          // default: seconds since the Unix epoch
  std::function<void(const std::string& json_line_fields)> audit;  // default: append to audit.log
  bool audit_enabled = true;
};

/// Policy violations for a passphrase (empty = acceptable), same rules and messages as vault.py check_passphrase.
std::vector<std::string> check_passphrase(std::string_view passphrase_utf8, bool dpapi);

/// Policy for what create()/change_passphrase() accept: a 4-8 digit PIN (only with the Windows binding) or a passphrase.
bool is_pin(std::string_view s);
std::vector<std::string> check_credential(std::string_view secret_utf8, bool dpapi);
/// Policy for the recovery passphrase (recovery.key, no Windows binding): the passphrase rules plus 16+ characters, not digits only.
std::vector<std::string> check_recovery_passphrase(std::string_view secret_utf8);

/// Atomic file write: temp file + flush + replace (old file survives any failure).
void atomic_write(const std::filesystem::path& path, const Bytes& data,
                  const std::function<void(double)>& sleep = {});

/// Append one JSON line to audit.log (rotating once at 1 MiB), like vault.py append_audit.
void append_audit(const std::filesystem::path& data_dir, const nlohmann::ordered_json& record);

class Vault {
 public:
  explicit Vault(std::filesystem::path data_dir, VaultOptions opts = {});
  ~Vault();
  Vault(const Vault&) = delete;
  Vault& operator=(const Vault&) = delete;

  bool unlocked() const;
  bool exists() const;
  /// True when another live process holds the single-instance lock of `data_dir` (a stale .lock file left by a crashed
  /// process does not count).  Call it before this process takes the lock itself.
  static bool in_use_by_other(const std::filesystem::path& data_dir);
  const std::filesystem::path& data_dir() const { return data_dir_; }

  /// Create the vault.  `initial` maps "core"/"week"/"secrets" to plaintext.  The vault stays unlocked.
  void create(std::string_view passphrase, const std::map<std::string, Bytes>& initial);
  void unlock(std::string_view passphrase);
  /// Re-wrap the unchanged data key under a new passphrase (one atomic replace of vault.key).
  void change_passphrase(std::string_view old_pass, std::string_view new_pass);
  /// Optional recovery passphrase (recovery.key): wraps the same data key without the Windows binding, so a PIN vault can still be
  /// opened after a Windows reinstall or on a new account.  `secret` is the current PIN or passphrase.
  void set_recovery(std::string_view secret, std::string_view recovery);
  bool has_recovery() const;
  /// Plaintext of core/week/secrets, or nullopt when the file does not exist.
  std::optional<Bytes> read(const std::string& name);
  void write(const std::string& name, const Bytes& plaintext);
  /// Zero every key in RAM, run lock callbacks and release the single-instance lock.
  void lock();
  void on_lock(std::function<void()> cb);

 private:
  struct KeyFile;
  struct InstanceLock;
  static KeyFile parse_key_file(const Bytes& raw);
  Bytes decode(const std::string& name, const Bytes& raw, const SecureBytes& key);
  void audit(const char* event, int count = -1);
  void create_locked(std::string_view passphrase, const std::map<std::string, Bytes>& initial);
  KdfParams checked_create_params() const;
  Bytes build_key_file(std::string_view passphrase, const KdfParams& p, const Bytes& salt, const Bytes& key_id,
                       const SecureBytes& dek, const SecureBytes* pepper, const Bytes& blob);
  SecureBytes unwrap(const KeyFile& kf, std::string_view passphrase);
  std::optional<SecureBytes> unwrap_one(const KeyFile& kf, std::string_view passphrase);
  std::optional<KeyFile> read_recovery(const KeyFile& primary);
  std::filesystem::path recovery_path() const { return data_dir_ / L"recovery.key"; }
  void install_keys(const SecureBytes& dek, const Bytes& key_id);
  void wipe();
  SecureBytes key_for(const std::string& name);
  std::filesystem::path path_for(const std::string& name) const;
  std::filesystem::path key_path() const { return data_dir_ / L"vault.key"; }
  std::pair<int, double> read_throttle();
  void check_throttle();
  void clear_throttle();
  [[noreturn]] void fail();
  void finish_unlock();
  void sleep_for(double s);
  double now();

  std::filesystem::path data_dir_;
  VaultOptions opts_;
  std::unique_ptr<InstanceLock> instance_;
  mutable std::recursive_mutex mu_;
  SecureBytes dek_;
  bool have_dek_ = false;
  std::map<std::string, SecureBytes> file_keys_;
  Bytes key_id_;
  int process_fails_ = 0;
  std::vector<std::function<void()>> on_lock_;
};

}  // namespace max
