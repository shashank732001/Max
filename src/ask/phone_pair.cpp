#include "ask/phone_pair.hpp"

#include <windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <chrono>
#include <ctime>
#include <fstream>
#include <sstream>

#include <nlohmann/json.hpp>

#include "ask/http.hpp"
#include "ask/tls.hpp"
#include "core/log.hpp"

namespace max::ask {

namespace {
using nlohmann::json;

bool random_bytes(void* p, size_t n) { return BCryptGenRandom(nullptr, static_cast<PUCHAR>(p), static_cast<ULONG>(n), BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0; }

/// Uniform 000000..999999 (rejection sampling, no modulo bias).
std::string random_code() {
  uint32_t v = 0;
  do {
    if (!random_bytes(&v, sizeof v)) throw std::runtime_error("no random numbers");
  } while (v >= 4'294'000'000u);
  char b[8];
  snprintf(b, sizeof b, "%06u", v % 1'000'000u);
  return b;
}

std::string clean_name(const std::string& in) {
  std::string out;
  for (unsigned char c : in) {
    if (c < 0x20 || c == 0x7F) continue;
    if (out.size() >= 40) break;  // may cut a UTF-8 sequence: keep only whole ones below
    out += static_cast<char>(c);
  }
  while (!out.empty() && (static_cast<unsigned char>(out.back()) & 0xC0) == 0x80) out.pop_back();  // trailing continuation bytes
  if (!out.empty() && static_cast<unsigned char>(out.back()) >= 0xC0) out.pop_back();              // lone lead byte
  const size_t a = out.find_first_not_of(' ');
  if (a == std::string::npos) return "iPhone";
  out = out.substr(a, out.find_last_not_of(' ') - a + 1);
  return out.empty() ? "iPhone" : out;
}
}  // namespace

PhonePairing::PhonePairing(std::filesystem::path dir, std::function<int64_t()> now_unix, int idle_expiry_days)
    : file_(std::move(dir) / file_name()), now_(now_unix ? std::move(now_unix) : [] {
        return static_cast<int64_t>(std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count());
      }),
      idle_days_(std::clamp(idle_expiry_days, 0, 3650)) {
  std::ifstream f(file_, std::ios::binary);
  if (!f) return;
  const json j = json::parse(f, nullptr, false);
  if (!j.is_array()) return;
  for (const auto& e : j) {
    if (!e.is_object()) continue;
    Rec r;
    auto str = [&](const char* k) { return e.contains(k) && e[k].is_string() ? e[k].get<std::string>() : std::string(); };
    r.d.id = str("id");
    r.d.name = str("name");
    r.d.created = str("created");
    r.d.last_seen = str("last_seen");
    r.token_sha256 = str("token_sha256");
    if (r.d.last_seen.empty()) r.d.last_seen = iso(now_());  // pre-expiry file: treat as used now, not expired
    if (r.token_sha256.size() == 64 && !r.d.id.empty()) devs_.push_back(std::move(r));
  }
}

std::string PhonePairing::iso(int64_t t) const {
  const std::time_t tt = static_cast<std::time_t>(t);
  std::tm tm{};
  gmtime_s(&tm, &tt);
  char b[32];
  strftime(b, sizeof b, "%Y-%m-%dT%H:%M:%SZ", &tm);
  return b;
}

bool PhonePairing::save_locked() const {
  json a = json::array();
  for (const auto& r : devs_)
    a.push_back({{"id", r.d.id}, {"name", r.d.name}, {"token_sha256", r.token_sha256}, {"created", r.d.created}, {"last_seen", r.d.last_seen}});
  std::error_code ec;
  std::filesystem::create_directories(file_.parent_path(), ec);
  std::filesystem::path tmp = file_;
  tmp += ".tmp";
  {
    std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
    if (!f) return false;
    f << a.dump(2) << "\n";
    f.flush();
    if (!f) return false;
  }
  if (!MoveFileExW(tmp.c_str(), file_.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
    std::filesystem::remove(tmp, ec);
    return false;
  }
  return true;
}

std::string PhonePairing::new_code() {
  std::lock_guard lk(mu_);
  code_ = random_code();
  code_exp_ = now_() + code_ttl_s();
  wrong_ = 0;
  wrong_by_peer_.clear();
  return code_;
}

int64_t PhonePairing::code_expires_at() const {
  std::lock_guard lk(mu_);
  return code_.empty() || now_() >= code_exp_ ? 0 : code_exp_;
}

PairResult PhonePairing::redeem(const std::string& code, const std::string& device_name, uint32_t peer) {
  PairResult r;
  std::lock_guard lk(mu_);
  if (code_.empty() || now_() >= code_exp_) {
    code_.clear();
    r.error = "There is no active pairing code; open Pair a phone in Max for a new one.";
    return r;
  }
  int& mine = wrong_by_peer_[peer];
  if (mine >= max_wrong_tries()) {  // this address burnt its tries; even the right code is refused
    r.error = "Too many wrong codes from this device. Try again with a new code.";
    return r;
  }
  if (!constant_time_equal(code, code_)) {
    ++mine;
    if (++wrong_ >= max_wrong_total()) {
      code_.clear();
      log_warn("phone", "pairing code killed after {} wrong tries", max_wrong_total());
      r.error = "Too many wrong codes; the pairing code is no longer valid. Make a new one in Max.";
    } else {
      r.error = "That code is not right.";
    }
    return r;
  }
  code_.clear();  // single use
  unsigned char idb[8];
  Rec rec;
  try {
    if (!random_bytes(idb, sizeof idb)) throw std::runtime_error("rng");
    r.token = generate_token();
  } catch (const std::exception&) {
    r.error = "Max could not make a secure token.";
    return r;
  }
  static const char* hex = "0123456789abcdef";
  for (unsigned char b : idb) {
    rec.d.id += hex[b >> 4];
    rec.d.id += hex[b & 15];
  }
  rec.d.name = clean_name(device_name);
  rec.d.created = rec.d.last_seen = iso(now_());
  rec.token_sha256 = sha256_hex(r.token.data(), r.token.size());
  rec.last_write = now_();
  devs_.push_back(rec);
  if (!save_locked()) {
    devs_.pop_back();
    r.token.clear();
    r.error = "Max could not save the paired device.";
    return r;
  }
  r.ok = true;
  r.device_id = rec.d.id;
  log_info("phone", "paired a phone as \"{}\" (id {})", rec.d.name, rec.d.id);
  return r;
}

std::optional<PhoneDevice> PhonePairing::verify(const std::string& token) {
  if (!is_valid_token(token)) return std::nullopt;
  const std::string h = sha256_hex(token.data(), token.size());
  std::lock_guard lk(mu_);
  Rec* hit = nullptr;
  for (auto& r : devs_)  // no early exit: the time does not tell where (or whether) it matched
    if (constant_time_equal(h, r.token_sha256) && !hit) hit = &r;
  if (!hit) return std::nullopt;
  const int64_t t = now_();
  if (idle_days_ > 0) {
    std::tm tm{};
    int64_t seen = -1;
    if (sscanf_s(hit->d.last_seen.c_str(), "%d-%d-%dT%d:%d:%dZ", &tm.tm_year, &tm.tm_mon, &tm.tm_mday, &tm.tm_hour, &tm.tm_min, &tm.tm_sec) == 6) {
      tm.tm_year -= 1900;
      tm.tm_mon -= 1;
      seen = static_cast<int64_t>(_mkgmtime(&tm));
    }
    if (seen < 0 || t - seen > static_cast<int64_t>(idle_days_) * 86400) {  // unparseable = expired (fails closed)
      log_info("phone", "phone '{}' expired after {} idle days", hit->d.name, idle_days_);
      devs_.erase(devs_.begin() + (hit - devs_.data()));
      save_locked();
      return std::nullopt;
    }
  }
  hit->d.last_seen = iso(t);
  if (t - hit->last_write >= 60) {
    hit->last_write = t;
    save_locked();
  }
  return hit->d;
}

std::vector<PhoneDevice> PhonePairing::list() const {
  std::lock_guard lk(mu_);
  std::vector<PhoneDevice> out;
  for (const auto& r : devs_) out.push_back(r.d);
  return out;
}

size_t PhonePairing::device_count() const {
  std::lock_guard lk(mu_);
  return devs_.size();
}

void PhonePairing::forget_all() {
  std::lock_guard lk(mu_);
  devs_.clear();
  code_.clear();
  save_locked();
}

}  // namespace max::ask
