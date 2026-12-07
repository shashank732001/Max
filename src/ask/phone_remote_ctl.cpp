#include "ask/phone_remote_ctl.hpp"

#include <windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <fstream>

#include <nlohmann/json.hpp>

#include "ask/http.hpp"
#include "core/log.hpp"

namespace max::ask {

namespace {
using nlohmann::json;
constexpr uint32_t kIterations = 310000;
constexpr size_t kSaltBytes = 16, kKeyBytes = 32;

std::string to_hex(const std::string& raw) {
  static const char* d = "0123456789abcdef";
  std::string o;
  for (unsigned char c : raw) {
    o += d[c >> 4];
    o += d[c & 15];
  }
  return o;
}

std::optional<std::string> from_hex(const std::string& h, size_t bytes) {
  if (h.size() != bytes * 2) return std::nullopt;
  std::string o;
  for (size_t i = 0; i < h.size(); i += 2) {
    auto nib = [](char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1; };
    const int a = nib(h[i]), b = nib(h[i + 1]);
    if (a < 0 || b < 0) return std::nullopt;
    o += static_cast<char>(a * 16 + b);
  }
  return o;
}

/// PBKDF2-HMAC-SHA256 through CNG.  Empty on failure.
std::string derive(const std::string& pin, const std::string& salt, uint32_t iter) {
  BCRYPT_ALG_HANDLE h = nullptr;
  if (BCryptOpenAlgorithmProvider(&h, BCRYPT_SHA256_ALGORITHM, nullptr, BCRYPT_ALG_HANDLE_HMAC_FLAG) != 0) return {};
  std::string out(kKeyBytes, '\0');
  const NTSTATUS st = BCryptDeriveKeyPBKDF2(h, reinterpret_cast<PUCHAR>(const_cast<char*>(pin.data())), static_cast<ULONG>(pin.size()),
                                            reinterpret_cast<PUCHAR>(const_cast<char*>(salt.data())), static_cast<ULONG>(salt.size()), iter,
                                            reinterpret_cast<PUCHAR>(out.data()), static_cast<ULONG>(out.size()), 0);
  BCryptCloseAlgorithmProvider(h, 0);
  return st == 0 ? out : std::string();
}
}  // namespace

// ------------------------------------------------------------------------------------------------ ControlPin
ControlPin::ControlPin(std::filesystem::path dir) : file_(std::move(dir) / file_name()) {
  std::ifstream f(file_, std::ios::binary);
  if (!f) return;
  const json j = json::parse(f, nullptr, false);
  if (!j.is_object() || !j.contains("v") || j["v"] != 1 || !j.contains("iter") || !j["iter"].is_number_unsigned() || !j.contains("salt") ||
      !j["salt"].is_string() || !j.contains("hash") || !j["hash"].is_string())
    return;
  const uint64_t it = j["iter"].get<uint64_t>();
  const auto salt = from_hex(j["salt"].get<std::string>(), kSaltBytes), hash = from_hex(j["hash"].get<std::string>(), kKeyBytes);
  if (!salt || !hash || it < 1000 || it > 10'000'000) return;
  salt_ = *salt;
  hash_ = *hash;
  iter_ = static_cast<uint32_t>(it);
}

bool ControlPin::valid_format(const std::string& pin) {
  return pin.size() >= 6 && pin.size() <= 12 && std::all_of(pin.begin(), pin.end(), [](char c) { return c >= '0' && c <= '9'; });
}

bool ControlPin::is_set() const {
  std::lock_guard lk(mu_);
  return iter_ != 0;
}

bool ControlPin::set(const std::string& pin) {
  if (!valid_format(pin)) return false;
  std::string salt(kSaltBytes, '\0');
  if (BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(salt.data()), static_cast<ULONG>(salt.size()), BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) return false;
  const std::string key = derive(pin, salt, kIterations);
  if (key.empty()) return false;
  std::lock_guard lk(mu_);
  const json j = {{"v", 1}, {"salt", to_hex(salt)}, {"iter", kIterations}, {"hash", to_hex(key)}};
  std::error_code ec;
  std::filesystem::create_directories(file_.parent_path(), ec);
  std::filesystem::path tmp = file_;
  tmp += ".tmp";
  {
    std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
    if (!f) return false;
    f << j.dump(2) << "\n";
    f.flush();
    if (!f) return false;
  }
  if (!MoveFileExW(tmp.c_str(), file_.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
    std::filesystem::remove(tmp, ec);
    return false;
  }
  salt_ = salt;
  hash_ = key;
  iter_ = kIterations;
  ++gen_;
  return true;
}

bool ControlPin::check(const std::string& pin) const {
  std::string salt, hash;
  uint32_t iter;
  {
    std::lock_guard lk(mu_);
    salt = salt_;
    hash = hash_;
    iter = iter_;
  }
  if (iter == 0 || !valid_format(pin)) return false;
  std::string key = derive(pin, salt, iter);
  const bool ok = !key.empty() && constant_time_equal(key, hash);
  SecureZeroMemory(key.data(), key.size());
  return ok;
}

// ------------------------------------------------------------------------------------------------ RemoteSessions
RemoteSessions::RemoteSessions(Opts o, std::shared_ptr<ControlPin> pin, std::shared_ptr<RemoteDesktop> desk)
    : opts_(std::move(o)), pin_(std::move(pin)), desk_(std::move(desk)) {
  if (!opts_.now)
    opts_.now = [] { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); };
  pin_gen_ = pin_->generation();
}

double RemoteSessions::now() const { return opts_.now(); }

RemoteSessions::Ended RemoteSessions::end_locked(const char*) {
  Ended e;
  if (s_) {
    e.had = true;
    e.device_name = s_->device_name;
    s_.reset();
  }
  return e;
}

void RemoteSessions::finish(const Ended& e, const char* reason) {
  if (!e.had) return;
  desk_->release_all();
  log_info("phone", "remote control session ended ({}) for \"{}\"", reason, e.device_name);
  if (on_change) on_change(false, e.device_name);
}

void RemoteSessions::expire() {
  Ended e;
  const char* why = "idle";
  {
    std::lock_guard lk(mu_);
    if (!s_) return;
    const double t = now();
    if (t - s_->started >= opts_.max_s) why = "cap";
    else if (t - s_->last >= opts_.idle_s) why = "idle";
    else return;
    e = end_locked(why);
  }
  finish(e, why);
}

bool RemoteSessions::touch(const std::string& device_id, const std::string& session, bool refresh) {
  expire();
  std::lock_guard lk(mu_);
  if (!s_ || s_->device_id != device_id || !constant_time_equal(session, s_->id)) return false;
  if (refresh) s_->last = now();
  return true;
}

void RemoteSessions::end(const std::string& device_id, const std::string& session, const char* reason) {
  Ended e;
  {
    std::lock_guard lk(mu_);
    if (!s_ || s_->device_id != device_id || !constant_time_equal(session, s_->id)) return;
    e = end_locked(reason);
  }
  finish(e, reason);
}

void RemoteSessions::end_all(const char* reason) {
  Ended e;
  {
    std::lock_guard lk(mu_);
    e = end_locked(reason);
  }
  finish(e, reason);
}

void RemoteSessions::stop_on_pc() {
  Ended e;
  {
    std::lock_guard lk(mu_);
    stopped_ = true;
    e = end_locked("stopped on PC");
  }
  log_info("phone", "remote control stopped on the PC; phone starts are refused until it is allowed again");
  finish(e, "stopped on PC");
}

void RemoteSessions::allow_again() {
  std::lock_guard lk(mu_);
  stopped_ = false;
}

RemoteStatus RemoteSessions::status(const std::string& device_id) const {
  RemoteStatus st;
  st.enabled = opts_.enabled;
  st.pin_set = pin_->is_set();
  st.idle_s = static_cast<int>(opts_.idle_s);
  std::lock_guard lk(mu_);
  st.active = s_.has_value();
  st.mine = s_ && s_->device_id == device_id;
  if (s_) st.holder = s_->device_name;
  st.stopped_on_pc = stopped_;
  if (pin_->generation() == pin_gen_) st.locked_out_s = std::max(0, static_cast<int>(std::ceil(locked_until_ - now())));
  return st;
}

RemoteStartResult RemoteSessions::start(const PhoneDevice& dev, const std::string& pin) {
  expire();
  std::lock_guard start_lk(start_mu_);
  auto fail = [](int status, const char* code, const char* msg) {
    RemoteStartResult r;
    r.status = status;
    r.code = code;
    r.message = msg;
    return r;
  };
  {
    std::lock_guard lk(mu_);
    if (!opts_.enabled) return fail(403, "off", "Remote control is off on the PC.");
    if (stopped_) return fail(403, "stopped_on_pc", "Phone control was stopped on the PC. Allow it again from the Max tray menu.");
    if (!pin_->is_set()) return fail(403, "no_pin", "Set a phone control PIN on the PC first (Max tray menu).");
    if (pin_->generation() != pin_gen_) {  // the PIN was set again at the PC: a clean slate
      pin_gen_ = pin_->generation();
      wrong_burst_ = wrong_total_ = 0;
      locked_until_ = 0;
    }
    if (wrong_total_ >= kMaxWrongTotal) return fail(403, "pin_reset_needed", "Too many wrong PINs. Set the phone control PIN again on the PC.");
    if (const double left = locked_until_ - now(); left > 0) {
      RemoteStartResult r = fail(429, "locked_out", "Too many wrong PINs. Try again later.");
      r.retry_after_s = static_cast<int>(std::ceil(left));
      return r;
    }
    if (s_ && s_->device_id != dev.id) {
      RemoteStartResult r = fail(409, "busy", "Another phone is controlling this PC.");
      r.holder = s_->device_name;
      return r;
    }
  }
  const bool good = pin_->check(pin);  // slow (PBKDF2), outside mu_; start_mu_ keeps the counters honest
  Ended replaced;
  RemoteStartResult res;
  {
    std::lock_guard lk(mu_);
    if (!good) {
      ++wrong_burst_;
      ++wrong_total_;
      log_info("phone", "wrong control PIN from \"{}\" ({} of {})", dev.name, wrong_burst_, kMaxWrongBurst);
      if (wrong_total_ >= kMaxWrongTotal) return fail(403, "pin_reset_needed", "Too many wrong PINs. Set the phone control PIN again on the PC.");
      if (wrong_burst_ >= kMaxWrongBurst) {
        wrong_burst_ = 0;
        locked_until_ = now() + kLockoutS;
        log_info("phone", "remote control locked out for {} minutes after wrong PINs", kLockoutS / 60);
        RemoteStartResult r = fail(429, "locked_out", "Too many wrong PINs. Try again later.");
        r.retry_after_s = kLockoutS;
        return r;
      }
      RemoteStartResult r = fail(403, "bad_pin", "Wrong PIN.");
      r.tries_left = kMaxWrongBurst - wrong_burst_;
      return r;
    }
    wrong_burst_ = wrong_total_ = 0;
    // stop_on_pc() may have run during the PIN check
    if (stopped_) return fail(403, "stopped_on_pc", "Phone control was stopped on the PC. Allow it again from the Max tray menu.");
    replaced = end_locked("replaced");  // only this device's own session can still be here
    Session s;
    s.id = generate_token();
    s.device_id = dev.id;
    s.device_name = dev.name;
    s.started = s.last = now();
    s_ = s;
    res.ok = true;
    res.session = s.id;
    res.idle_s = static_cast<int>(opts_.idle_s);
    res.max_s = static_cast<int>(opts_.max_s);
  }
  finish(replaced, "replaced");
  log_info("phone", "remote control session started by \"{}\"", dev.name);
  if (on_change) on_change(true, dev.name);
  return res;
}

}  // namespace max::ask
