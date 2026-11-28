#include "vault/vault.hpp"

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <format>
#include <fstream>
#include <iterator>
#include <set>
#include <sstream>
#include <thread>

#include <nlohmann/json.hpp>

#include "core/log.hpp"
#include "core/scrub.hpp"
#include "core/text.hpp"
#include "vault/crypto.hpp"

namespace max {

namespace fs = std::filesystem;

namespace {

constexpr uint8_t kKeyMagic[3] = {'M', 'X', 'K'};
constexpr uint8_t kDataMagic[3] = {'M', 'X', 'V'};
constexpr uint8_t kFormatVersion = 1;
constexpr uint8_t kKdfArgon2id = 1;
constexpr uint8_t kFlagDpapi = 0x01;
constexpr size_t kHeaderLen = 26;
constexpr size_t kTagLen = 16;
constexpr size_t kNonceLen = 12;
constexpr size_t kFixedKeyPart = 38;
constexpr size_t kMaxPlaintext = size_t{1} << 20;
constexpr uint32_t kCeilMemoryKib = 1'048'576;
constexpr uint32_t kCeilTime = 20;
constexpr uint32_t kCeilLanes = 16;
constexpr int kMaxFailsPerProcess = 6;
constexpr double kMaxWaitS = 30;
constexpr uintmax_t kAuditMaxBytes = size_t{1} << 20;

const char* const kWriteOrder[] = {"secrets", "week", "core"};
const char* const kRequiredFiles[] = {"core", "secrets"};

uint8_t file_type(const std::string& name) {
  if (name == "core") return 1;
  if (name == "week") return 2;
  if (name == "secrets") return 3;
  return 0;
}
const char* const kFileNames[] = {"core", "week", "secrets"};

using crypto::ByteSpan;
ByteSpan ByteSpan_from(const std::string& s) { return ByteSpan(reinterpret_cast<const uint8_t*>(s.data()), s.size()); }

Bytes to_bytes(std::string_view s) { return Bytes(s.begin(), s.end()); }

// Read a whole file and close it again (an open handle without FILE_SHARE_DELETE would block the atomic replace).
Bytes slurp(const fs::path& p) {
  std::ifstream in(p, std::ios::binary);
  return Bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

// Python's repr(float) style: fixed notation, shortest round trip is not needed, at least one decimal.
std::string py_float(double v) {
  std::string s = std::format("{:.6f}", v);
  while (s.size() > 2 && s.back() == '0' && s[s.size() - 2] != '.') s.pop_back();
  return s;
}

void put_u32le(Bytes& b, uint32_t v) {
  for (int i = 0; i < 4; ++i) b.push_back(static_cast<uint8_t>((v >> (8 * i)) & 0xFF));
}
uint32_t get_u32le(const uint8_t* p) {
  return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) | (static_cast<uint32_t>(p[2]) << 16) |
         (static_cast<uint32_t>(p[3]) << 24);
}

std::u32string to_u32(std::wstring_view w) {
  std::u32string out;
  for (size_t i = 0; i < w.size(); ++i) {
    char32_t c = w[i];
    if (c >= 0xD800 && c <= 0xDBFF && i + 1 < w.size() && w[i + 1] >= 0xDC00 && w[i + 1] <= 0xDFFF) {
      c = 0x10000 + ((c - 0xD800) << 10) + (static_cast<char32_t>(w[i + 1]) - 0xDC00);
      ++i;
    }
    out.push_back(c);
  }
  return out;
}

std::string nfc_utf8(std::string_view s) { return narrow(text::nfc(widen(s))); }

bool is_run(const std::u32string& s) {
  if (s.size() < 2) return false;
  std::set<long> diffs;
  for (size_t i = 0; i + 1 < s.size(); ++i) diffs.insert(static_cast<long>(s[i + 1]) - static_cast<long>(s[i]));
  return diffs.size() == 1 && (*diffs.begin() == 1 || *diffs.begin() == -1);
}

bool is_repeat(const std::u32string& s) {
  for (size_t k : {size_t{2}, size_t{3}, size_t{4}}) {
    if (s.size() > k && s.size() % k == 0) {
      bool ok = true;
      for (size_t i = k; i < s.size() && ok; ++i) ok = s[i] == s[i % k];
      if (ok) return true;
    }
  }
  return false;
}

const std::set<std::string> kBlocklist = {"password", "passw0rd", "iloveyou", "qwertyuiop", "letmein123",
                                          "welcome123", "heymaxheymax", "maxmaxmaxmax", "administrator", "1q2w3e4r5t"};

bool parse_int_token(const std::string& tok, long& out) {
  if (tok.empty()) return false;
  char* end = nullptr;
  errno = 0;
  long v = std::strtol(tok.c_str(), &end, 10);
  if (errno != 0 || end != tok.c_str() + tok.size()) return false;
  out = v;
  return true;
}

bool parse_double_token(const std::string& tok, double& out) {
  if (tok.empty()) return false;
  char* end = nullptr;
  double v = std::strtod(tok.c_str(), &end);
  if (end != tok.c_str() + tok.size()) return false;
  out = v;
  return true;
}

}  // namespace

// ------------------------------------------------------------------------------------------ policy

WeakPassphrase::WeakPassphrase(std::vector<std::string> r) : VaultError([&] {
  std::string s;
  for (size_t i = 0; i < r.size(); ++i) s += (i ? "; " : "") + r[i];
  return s;
}()), reasons(std::move(r)) {}

std::vector<std::string> check_passphrase(std::string_view pw, bool dpapi) {
  std::wstring w = text::nfc(widen(pw));
  std::u32string s = to_u32(w);
  std::vector<std::string> reasons;
  if (s.size() < 8) reasons.emplace_back("too short: use at least 8 characters");
  if (s.size() > 256) reasons.emplace_back("too long: at most 256 characters");
  if (!s.empty() && std::set<char32_t>(s.begin(), s.end()).size() == 1) reasons.emplace_back("all one character");
  bool all_digits = !s.empty();
  for (char32_t c : s) all_digits = all_digits && c < 0x10000 && text::is_digit_char(static_cast<wchar_t>(c));
  if (all_digits) {
    size_t need = dpapi ? 8 : 10;
    if (s.size() < need)
      reasons.push_back("a number-only passphrase needs at least " + std::to_string(need) + " digits");
  } else {
    if (s.size() < 10) reasons.emplace_back("use at least 10 characters (or an all-digit PIN of 8+ digits)");
    if (kBlocklist.count(narrow(text::lower(w)))) reasons.emplace_back("that passphrase is too common");
  }
  if (is_run(s)) reasons.emplace_back("runs like 12345678 or abcdefgh are not allowed");
  if (is_repeat(s)) reasons.emplace_back("a short block repeated over and over is not allowed");
  return reasons;
}

bool is_pin(std::string_view s) {
  if (s.size() < 4 || s.size() > 8) return false;
  for (char c : s)
    if (c < '0' || c > '9') return false;
  return true;
}

// A 4-8 digit PIN is only acceptable with the Windows binding (the DPAPI pepper is the real secret; the PIN is the second
// factor).  Everything else follows the passphrase policy.
std::vector<std::string> check_credential(std::string_view pw, bool dpapi) {
  if (!is_pin(pw)) return check_passphrase(pw, dpapi);
  if (!dpapi) return {"a PIN needs the Windows account binding: use a passphrase instead"};
  std::u32string s = to_u32(widen(pw));
  std::vector<std::string> reasons;
  if (std::set<char32_t>(s.begin(), s.end()).size() == 1) reasons.emplace_back("all one digit");
  if (is_run(s)) reasons.emplace_back("runs like 1234 or 4321 are not allowed");
  if (is_repeat(s)) reasons.emplace_back("a short block repeated over and over is not allowed");
  return reasons;
}

// recovery.key has no Windows binding: a copy of the data folder can be attacked offline, so only a long passphrase will do.
std::vector<std::string> check_recovery_passphrase(std::string_view pw) {
  std::vector<std::string> reasons = check_passphrase(pw, false);
  std::u32string s = to_u32(text::nfc(widen(pw)));
  bool all_digits = !s.empty();
  for (char32_t c : s) all_digits = all_digits && c >= U'0' && c <= U'9';
  if (s.size() < 16 || all_digits || std::set<char32_t>(s.begin(), s.end()).size() < 8)
    reasons.emplace_back("a recovery passphrase can be guessed offline from a copy of the data folder: use at least 16 characters, "
                         "for example four or more random words");
  return reasons;
}

// ------------------------------------------------------------------------------------------ files

void atomic_write(const fs::path& path, const Bytes& data, const std::function<void(double)>& sleep) {
  fs::path tmp = path;
  tmp += L".tmp";
  std::error_code ec;
  fs::remove(tmp, ec);
  HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h == INVALID_HANDLE_VALUE) throw VaultError("cannot create temporary file for " + narrow(path.wstring()));
  auto cleanup = [&] { fs::remove(tmp, ec); };
  size_t off = 0;
  while (off < data.size()) {
    DWORD wrote = 0;
    DWORD chunk = static_cast<DWORD>(std::min<size_t>(data.size() - off, 1 << 20));
    if (!WriteFile(h, data.data() + off, chunk, &wrote, nullptr)) {
      CloseHandle(h);
      cleanup();
      throw VaultError("write failed for " + narrow(path.wstring()));
    }
    off += wrote;
  }
  bool flushed = FlushFileBuffers(h) != 0;
  CloseHandle(h);
  if (!flushed) {
    cleanup();
    throw VaultError("flush failed for " + narrow(path.wstring()));
  }
  for (int attempt = 0; attempt < 10; ++attempt) {
    if (MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return;
    if (attempt == 9) break;
    if (sleep) sleep(0.05);
    else std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  cleanup();
  throw VaultError("cannot replace " + narrow(path.wstring()));
}

void append_audit(const fs::path& dir, const nlohmann::ordered_json& record) {
  using namespace std::chrono;
  auto now = floor<seconds>(system_clock::now());
  std::string ts = std::format("{:%FT%T%Ez}", zoned_time{current_zone(), now});
  nlohmann::ordered_json entry = nlohmann::ordered_json::object();
  entry["ts"] = ts;
  for (auto it = record.begin(); it != record.end(); ++it) entry[it.key()] = *it;
  std::string line = entry.dump() + "\n";
  fs::path path = dir / L"audit.log";
  std::error_code ec;
  fs::create_directories(dir, ec);
  auto size = fs::exists(path, ec) ? fs::file_size(path, ec) : 0;
  if (!ec && size > kAuditMaxBytes) fs::rename(path, dir / L"audit.log.1", ec);
  if (ec) { /* rotation is best effort */ }
  std::ofstream out(path, std::ios::binary | std::ios::app);
  out.write(line.data(), static_cast<std::streamsize>(line.size()));
}

// ------------------------------------------------------------------------------------------ internals

struct Vault::KeyFile {
  uint8_t flags = 0;
  KdfParams params;
  Bytes salt, key_id, blob, nonce, wrapped, aad;
};

struct Vault::InstanceLock {
  fs::path path;
  HANDLE h = INVALID_HANDLE_VALUE;
  bool held() const { return h != INVALID_HANDLE_VALUE; }
  void acquire() {
    if (held()) return;
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) throw VaultInUse("cannot open the vault lock file");
    // Same one-byte lock at offset 0 that Python's msvcrt.locking(fd, LK_NBLCK, 1) takes: Python Max and C++ Max exclude each other.
    if (!LockFile(f, 0, 0, 1, 0)) {
      CloseHandle(f);
      throw VaultInUse("another Max process is using this vault");
    }
    h = f;
  }
  void release() {
    if (!held()) return;
    DeleteFileW(path.c_str());  // still holding the lock: nobody else can have taken it; the file goes when the handle closes
    UnlockFile(h, 0, 0, 1, 0);
    CloseHandle(h);
    h = INVALID_HANDLE_VALUE;
  }
};

Vault::Vault(fs::path data_dir, VaultOptions opts) : data_dir_(std::move(data_dir)), opts_(std::move(opts)) {
  instance_ = std::make_unique<InstanceLock>();
  instance_->path = data_dir_ / L".lock";
}

Vault::~Vault() {
  try {
    wipe();
    instance_->release();
  } catch (...) {
  }
}

bool Vault::in_use_by_other(const fs::path& data_dir) {
  // The lock is a byte-range lock the OS drops when its owner dies, so a .lock file left behind by a crashed process
  // never counts: only a live holder makes LockFile fail.
  HANDLE f = CreateFileW((data_dir / L".lock").c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                         nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (f == INVALID_HANDLE_VALUE) return false;  // no lock file: nobody holds it
  const bool held = !LockFile(f, 0, 0, 1, 0);
  if (!held) UnlockFile(f, 0, 0, 1, 0);
  CloseHandle(f);
  return held;
}

bool Vault::unlocked() const {
  std::lock_guard lk(mu_);
  return have_dek_;
}

bool Vault::exists() const {
  std::error_code ec;
  return fs::is_regular_file(data_dir_ / L"vault.key", ec);
}

void Vault::on_lock(std::function<void()> cb) { on_lock_.push_back(std::move(cb)); }

double Vault::now() { return opts_.clock ? opts_.clock() : unix_time(); }

void Vault::sleep_for(double s) {
  if (opts_.sleep) opts_.sleep(s);
  else std::this_thread::sleep_for(std::chrono::duration<double>(s));
}

void Vault::audit(const char* event, int count) {
  if (!opts_.audit_enabled) return;
  try {
    nlohmann::ordered_json rec = nlohmann::ordered_json::object();
    rec["ev"] = event;
    if (count >= 0) rec["count"] = count;
    if (opts_.audit) opts_.audit(rec.dump());
    else append_audit(data_dir_, rec);
  } catch (const std::exception&) {
    log_warn("vault", "vault audit write failed");
  }
}

static void check_params(const KdfParams& p) {
  if (!(1 <= p.time_cost && p.time_cost <= kCeilTime && 1 <= p.lanes && p.lanes <= kCeilLanes &&
        8 * p.lanes <= p.memory_kib && p.memory_kib <= kCeilMemoryKib))
    throw VaultCorrupt("key file KDF parameters out of range");
}

Vault::KeyFile Vault::parse_key_file(const Bytes& raw) {
  if (raw.size() < kFixedKeyPart + kNonceLen + 32 + kTagLen) throw VaultCorrupt("key file truncated");
  const uint8_t* p = raw.data();
  if (std::memcmp(p, kKeyMagic, 3) != 0 || p[3] != kFormatVersion || p[4] != kKdfArgon2id)
    throw VaultCorrupt("key file header invalid");
  uint8_t flags = p[5];
  if (flags & ~kFlagDpapi) throw VaultCorrupt("key file flags invalid");
  KdfParams params;
  params.memory_kib = get_u32le(p + 6);
  params.time_cost = p[10];
  params.lanes = p[11];
  size_t blob_len = static_cast<size_t>(p[36]) | (static_cast<size_t>(p[37]) << 8);
  if (static_cast<bool>(flags & kFlagDpapi) != (blob_len > 0)) throw VaultCorrupt("key file pepper flag inconsistent");
  size_t end = kFixedKeyPart + blob_len;
  if (raw.size() != end + kNonceLen + 32 + kTagLen) throw VaultCorrupt("key file length invalid");
  check_params(params);
  KeyFile kf;
  kf.flags = flags;
  kf.params = params;
  kf.salt.assign(p + 12, p + 28);
  kf.key_id.assign(p + 28, p + 36);
  kf.blob.assign(p + kFixedKeyPart, p + end);
  kf.nonce.assign(p + end, p + end + kNonceLen);
  kf.wrapped.assign(p + end + kNonceLen, p + raw.size());
  kf.aad.assign(p, p + end + kNonceLen);
  return kf;
}

static SecureBytes derive_kek(std::string_view passphrase, const Bytes& salt, const KdfParams& params,
                              const SecureBytes* pepper) {
  SecureBytes secret;
  {
    std::string nfc = nfc_utf8(passphrase);
    secret.assign(nfc.begin(), nfc.end());
    secure_zero(nfc.data(), nfc.size());
  }
  SecureBytes a = crypto::argon2id_raw(secret, salt, params.time_cost, params.memory_kib, params.lanes, 32);
  secure_zero(secret.data(), secret.size());
  SecureBytes ikm(a.begin(), a.end());
  if (pepper) ikm.insert(ikm.end(), pepper->begin(), pepper->end());
  const std::string info = "maxbot/v1/kek";
  SecureBytes kek = crypto::hkdf_sha256(ikm, salt, ByteSpan_from(info), 32);
  secure_zero(ikm.data(), ikm.size());
  return kek;
}

// ------------------------------------------------------------------------------------------ create

void Vault::create(std::string_view passphrase, const std::map<std::string, Bytes>& initial) {
  if (exists()) throw VaultExists(narrow(key_path().wstring()));
  auto reasons = check_credential(passphrase, opts_.use_dpapi);
  if (!reasons.empty()) throw WeakPassphrase(reasons);
  for (const auto& [name, _] : initial)
    if (file_type(name) == 0) throw VaultError("unknown vault file name: " + name);
  if (unlocked()) throw VaultError("vault already unlocked");
  std::error_code ec;
  fs::create_directories(data_dir_, ec);
  instance_->acquire();
  try {
    create_locked(passphrase, initial);
  } catch (...) {
    wipe();
    instance_->release();
    throw;
  }
  audit("create");
}

KdfParams Vault::checked_create_params() const {
  const KdfParams& p = opts_.kdf;
  check_params(p);
  if (!opts_.allow_weak_kdf_for_tests &&
      (p.memory_kib < kMinCreateKdf.memory_kib || p.time_cost < kMinCreateKdf.time_cost || p.lanes < kMinCreateKdf.lanes))
    throw VaultError("KDF parameters are below the minimum allowed for a new key file");
  return p;
}

Bytes Vault::build_key_file(std::string_view passphrase, const KdfParams& p, const Bytes& salt, const Bytes& key_id,
                            const SecureBytes& dek, const SecureBytes* pepper, const Bytes& blob) {
  Bytes head;
  head.insert(head.end(), kKeyMagic, kKeyMagic + 3);
  head.push_back(kFormatVersion);
  head.push_back(kKdfArgon2id);
  head.push_back(pepper ? kFlagDpapi : 0);
  put_u32le(head, p.memory_kib);
  head.push_back(static_cast<uint8_t>(p.time_cost));
  head.push_back(static_cast<uint8_t>(p.lanes));
  head.insert(head.end(), salt.begin(), salt.end());
  head.insert(head.end(), key_id.begin(), key_id.end());
  head.push_back(static_cast<uint8_t>(blob.size() & 0xFF));
  head.push_back(static_cast<uint8_t>((blob.size() >> 8) & 0xFF));
  head.insert(head.end(), blob.begin(), blob.end());
  Bytes nonce = crypto::random_bytes(kNonceLen);
  SecureBytes kek = derive_kek(passphrase, salt, p, pepper);
  Bytes aad = head;
  aad.insert(aad.end(), nonce.begin(), nonce.end());
  Bytes wrapped = crypto::aes256gcm_encrypt(kek, nonce, aad, dek);
  secure_zero(kek.data(), kek.size());
  Bytes out = aad;
  out.insert(out.end(), wrapped.begin(), wrapped.end());
  return out;
}

void Vault::create_locked(std::string_view passphrase, const std::map<std::string, Bytes>& initial) {
  KdfParams params = checked_create_params();
  Bytes salt = crypto::random_bytes(16), key_id = crypto::random_bytes(8);
  Bytes dek_raw = crypto::random_bytes(32);
  SecureBytes dek(dek_raw.begin(), dek_raw.end());
  secure_zero(dek_raw.data(), dek_raw.size());
  std::optional<SecureBytes> pepper;
  Bytes blob;
  if (opts_.use_dpapi) {
    Bytes pr = crypto::random_bytes(32);
    pepper = SecureBytes(pr.begin(), pr.end());
    secure_zero(pr.data(), pr.size());
    try {
      blob = crypto::dpapi_protect(*pepper);
    } catch (const crypto::CryptoError& e) {
      throw VaultUnavailable(e.what());
    }
  }
  Bytes key_file = build_key_file(passphrase, params, salt, key_id, dek, pepper ? &*pepper : nullptr, blob);
  install_keys(dek, key_id);
  for (const char* name : kWriteOrder) {
    auto it = initial.find(name);
    if (it != initial.end()) write(name, it->second);
  }
  atomic_write(key_path(), key_file, opts_.sleep);
}

// ------------------------------------------------------------------------------------------ unlock / throttle

void Vault::unlock(std::string_view passphrase) {
  if (unlocked()) throw VaultError("vault already unlocked");
  if (process_fails_ >= kMaxFailsPerProcess)
    throw TooManyAttempts("too many wrong passphrases; restart Max", HUGE_VAL);
  if (!exists()) throw VaultMissing(narrow(key_path().wstring()));
  instance_->acquire();
  try {
    check_throttle();
    Bytes raw = slurp(key_path());
    KeyFile kf = parse_key_file(raw);
    SecureBytes dek = unwrap(kf, passphrase);
    install_keys(dek, kf.key_id);
    finish_unlock();
  } catch (...) {
    wipe();
    instance_->release();
    throw;
  }
  audit("unlock_ok");
}

void Vault::finish_unlock() {
  std::error_code ec;
  for (const auto& e : fs::directory_iterator(data_dir_, ec)) {
    if (e.path().extension() == L".tmp") fs::remove(e.path(), ec);
  }
  for (const char* name : kRequiredFiles) {
    if (!fs::is_regular_file(path_for(name), ec)) throw VaultCorrupt(std::string(name) + ".mem is missing");
  }
  clear_throttle();
}

std::optional<SecureBytes> Vault::unwrap_one(const KeyFile& kf, std::string_view passphrase) {
  std::optional<SecureBytes> pepper;
  if (kf.flags & kFlagDpapi) {
    try {
      pepper = crypto::dpapi_unprotect(kf.blob);  // VaultUnavailable: no throttle increment
    } catch (const crypto::CryptoError& e) {
      throw VaultUnavailable(e.what());
    }
    if (pepper->size() != 32) throw VaultCorrupt("pepper blob invalid");
  }
  SecureBytes kek = derive_kek(passphrase, kf.salt, kf.params, pepper ? &*pepper : nullptr);
  auto dek = crypto::aes256gcm_decrypt(kek, kf.nonce, kf.aad, kf.wrapped);
  secure_zero(kek.data(), kek.size());
  return dek;
}

// recovery.key: the same data key wrapped under a recovery passphrase with no Windows binding (optional, PIN mode).
std::optional<Vault::KeyFile> Vault::read_recovery(const KeyFile& primary) {
  std::error_code ec;
  if (!fs::is_regular_file(recovery_path(), ec)) return std::nullopt;
  try {
    KeyFile rec = parse_key_file(slurp(recovery_path()));
    if (rec.key_id != primary.key_id || (rec.flags & kFlagDpapi)) return std::nullopt;
    return rec;
  } catch (const VaultCorrupt&) {
    return std::nullopt;
  }
}

SecureBytes Vault::unwrap(const KeyFile& kf, std::string_view passphrase) {
  std::optional<KeyFile> rec = read_recovery(kf);
  std::optional<SecureBytes> dek;
  try {
    dek = unwrap_one(kf, passphrase);
  } catch (const VaultUnavailable&) {  // another Windows account: only the recovery passphrase can still open it
    if (!rec) throw;
  }
  if (!dek && rec) dek = unwrap_one(*rec, passphrase);
  if (!dek) fail();
  return std::move(*dek);
}

bool Vault::has_recovery() const {
  std::error_code ec;
  return fs::is_regular_file(recovery_path(), ec);
}

void Vault::set_recovery(std::string_view secret, std::string_view recovery) {
  if (!exists()) throw VaultMissing(narrow(key_path().wstring()));
  auto reasons = check_recovery_passphrase(recovery);
  if (!reasons.empty()) throw WeakPassphrase(reasons);
  bool held_before = instance_->held();
  instance_->acquire();
  try {
    check_throttle();
    KeyFile kf = parse_key_file(slurp(key_path()));
    SecureBytes dek = unwrap(kf, secret);
    Bytes data = build_key_file(recovery, checked_create_params(), crypto::random_bytes(16), kf.key_id, dek, nullptr, {});
    atomic_write(recovery_path(), data, opts_.sleep);
    clear_throttle();
  } catch (...) {
    if (!held_before) instance_->release();
    throw;
  }
  if (!held_before) instance_->release();
  audit("recovery_set");
}

std::pair<int, double> Vault::read_throttle() {
  fs::path p = data_dir_ / L"unlock.fail";
  std::ifstream in(p, std::ios::binary);
  if (!in) return {0, 0.0};
  std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  std::istringstream ss(content);
  std::string a, b;
  ss >> a >> b;
  long count = 0;
  double ts = 0;
  // Ruling j: unparsable throttle state fails closed as if 3 failures just happened.
  if (!parse_int_token(a, count) || !parse_double_token(b, ts) || count < 0) return {3, now()};
  double t = now();
  if (!std::isfinite(ts) || ts > t + 60) ts = t;  // a forged or garbled timestamp must not shorten the wait (ruling L1)
  return {static_cast<int>(std::min<long>(count, 1000)), ts};
}

void Vault::check_throttle() {
  auto [count, ts] = read_throttle();
  if (count < 1) return;
  double need = std::min(std::pow(2.0, std::min(count - 1, 5)), kMaxWaitS);
  double elapsed = now() - ts;
  if (elapsed < need) {
    double wait = std::min(need, need - elapsed);
    throw TooManyAttempts(std::format("try again in {:.0f} s", wait), wait);
  }
}

void Vault::clear_throttle() {
  std::error_code ec;
  fs::remove(data_dir_ / L"unlock.fail", ec);
}

void Vault::fail() {
  auto [count, ts] = read_throttle();
  (void)ts;
  ++count;
  ++process_fails_;
  try {
    atomic_write(data_dir_ / L"unlock.fail", to_bytes(std::format("{} {}", count, py_float(now()))), opts_.sleep);
  } catch (const std::exception&) {
    log_warn("vault", "could not persist unlock throttle");
  }
  audit("unlock_fail", count);
  if (process_fails_ >= kMaxFailsPerProcess)
    throw TooManyAttempts("too many wrong passphrases; restart Max", HUGE_VAL);
  sleep_for(std::min(std::pow(2.0, std::min(count - 1, 5)), kMaxWaitS));
  throw WrongPassphrase("wrong passphrase");
}

// ------------------------------------------------------------------------------------------ passphrase change

void Vault::change_passphrase(std::string_view old_pass, std::string_view new_pass) {
  if (!exists()) throw VaultMissing(narrow(key_path().wstring()));
  bool held_before = instance_->held();
  instance_->acquire();
  try {
    check_throttle();
    Bytes raw = slurp(key_path());
    KeyFile kf = parse_key_file(raw);
    // Ruling k: a passphrase change never removes the DPAPI binding (it is added if use_dpapi is set).
    bool dpapi = (kf.flags & kFlagDpapi) != 0 || opts_.use_dpapi;
    auto reasons = check_credential(new_pass, dpapi);
    if (!reasons.empty()) throw WeakPassphrase(reasons);
    SecureBytes dek = unwrap(kf, old_pass);
    KdfParams params = checked_create_params();
    std::optional<SecureBytes> pepper;
    Bytes blob;
    if (dpapi) {
      Bytes pr = crypto::random_bytes(32);
      pepper = SecureBytes(pr.begin(), pr.end());
      secure_zero(pr.data(), pr.size());
      try {
        blob = crypto::dpapi_protect(*pepper);
      } catch (const crypto::CryptoError& e) {
        throw VaultUnavailable(e.what());
      }
    }
    Bytes data = build_key_file(new_pass, params, crypto::random_bytes(16), kf.key_id, dek, pepper ? &*pepper : nullptr, blob);
    atomic_write(key_path(), data, opts_.sleep);
    clear_throttle();
  } catch (...) {
    if (!held_before) instance_->release();
    throw;
  }
  if (!held_before) instance_->release();
  audit("passphrase_changed");
}

// ------------------------------------------------------------------------------------------ file access

void Vault::install_keys(const SecureBytes& dek, const Bytes& key_id) {
  std::lock_guard lk(mu_);
  dek_ = dek;
  have_dek_ = true;
  key_id_ = key_id;
  file_keys_.clear();
  for (const char* name : kFileNames) {
    std::string info = std::string("maxbot/v1/file/") + name;
    file_keys_[name] = crypto::hkdf_sha256(dek, key_id, ByteSpan_from(info), 32);
  }
}

void Vault::wipe() {
  std::lock_guard lk(mu_);
  for (auto& [_, k] : file_keys_) secure_zero(k.data(), k.size());
  file_keys_.clear();
  secure_zero(dek_.data(), dek_.size());
  dek_.clear();
  have_dek_ = false;
  key_id_.clear();
}

SecureBytes Vault::key_for(const std::string& name) {
  if (file_type(name) == 0) throw VaultError("unknown vault file name: " + name);
  std::lock_guard lk(mu_);
  if (!have_dek_) throw VaultLocked("vault is locked");
  return file_keys_.at(name);
}

fs::path Vault::path_for(const std::string& name) const { return data_dir_ / widen(name + ".mem"); }

std::optional<Bytes> Vault::read(const std::string& name) {
  SecureBytes key = key_for(name);
  std::error_code ec;
  if (!fs::is_regular_file(path_for(name), ec)) return std::nullopt;
  Bytes raw = slurp(path_for(name));
  return decode(name, raw, key);
}

Bytes Vault::decode(const std::string& name, const Bytes& raw, const SecureBytes& key) {
  if (raw.size() < kHeaderLen + kTagLen) throw VaultCorrupt(name + ".mem truncated");
  const uint8_t* h = raw.data();
  if (std::memcmp(h, kDataMagic, 3) != 0 || h[3] != kFormatVersion) throw VaultCorrupt(name + ".mem header invalid");
  if (h[4] != file_type(name)) throw VaultCorrupt(name + ".mem has the wrong file type");
  if (h[5] > 1) throw VaultCorrupt(name + ".mem codec invalid");
  if (key_id_.size() != 8 || std::memcmp(h + 6, key_id_.data(), 8) != 0)
    throw VaultCorrupt(name + ".mem belongs to a different vault");
  ByteSpan header(h, kHeaderLen), nonce(h + 14, kNonceLen);
  auto body = crypto::aes256gcm_decrypt(key, nonce, header, ByteSpan(raw.data() + kHeaderLen, raw.size() - kHeaderLen));
  if (!body) throw VaultCorrupt(name + ".mem failed authentication");
  if (h[5] == 0) {
    if (body->size() > kMaxPlaintext) throw VaultCorrupt("plaintext too large");
    return Bytes(body->begin(), body->end());
  }
  auto out = crypto::inflate_raw(*body, kMaxPlaintext);
  secure_zero(body->data(), body->size());
  if (!out) throw VaultCorrupt("compressed body invalid or too large");
  return std::move(*out);
}

void Vault::write(const std::string& name, const Bytes& plaintext) {
  SecureBytes key = key_for(name);
  if (plaintext.size() > kMaxPlaintext) throw VaultError("plaintext too large");
  Bytes packed = crypto::deflate_raw(plaintext);
  uint8_t codec = packed.size() < plaintext.size() ? 1 : 0;
  const Bytes& body = codec ? packed : plaintext;
  Bytes head;
  head.insert(head.end(), kDataMagic, kDataMagic + 3);
  head.push_back(kFormatVersion);
  head.push_back(file_type(name));
  head.push_back(codec);
  head.insert(head.end(), key_id_.begin(), key_id_.end());
  Bytes nonce = crypto::random_bytes(kNonceLen);
  Bytes blob = head;
  blob.insert(blob.end(), nonce.begin(), nonce.end());
  Bytes ct = crypto::aes256gcm_encrypt(key, nonce, blob, body);
  blob.insert(blob.end(), ct.begin(), ct.end());
  atomic_write(path_for(name), blob, opts_.sleep);
}

// ------------------------------------------------------------------------------------------ lock

void Vault::lock() {
  bool was_unlocked = unlocked();
  wipe();
  for (auto& cb : on_lock_) {
    try {
      cb();
    } catch (const std::exception&) {
      log_warn("vault", "lock callback failed");
    }
  }
  clear_registered_secrets();
  instance_->release();
  if (was_unlocked) audit("lock");
}

}  // namespace max
