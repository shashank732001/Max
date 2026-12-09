// maxask: pairing for the phone remote (docs/PHONE_PLAN.md).  A 6-digit code (Windows RNG, 5 minutes, single use, killed by
// 5 wrong tries) is exchanged for a 32-byte token; only the token's SHA-256 is stored, in <data>\phone_devices.json.
#pragma once
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace max::ask {

struct PhoneDevice {
  std::string id, name, created, last_seen;  // ISO-8601 UTC
};

struct PairResult {
  bool ok = false;
  std::string token, device_id;  // when ok
  std::string error;             // one sentence, when !ok
};

class PhonePairing {
 public:
  /// `now_unix`: seconds since the epoch (tests inject a clock).  The device file is read here (a corrupt file = no devices).
  /// `idle_expiry_days`: a phone unused this long is removed on its next verify() (0 = never).  A device file without last_seen
  /// (older versions) counts as used at load time, so existing phones survive the upgrade.
  explicit PhonePairing(std::filesystem::path dir, std::function<int64_t()> now_unix = {}, int idle_expiry_days = 30);

  /// A fresh code (replaces any earlier one).  Valid for code_ttl_s().
  std::string new_code();
  /// Unix time at which the current code stops working, 0 when there is none (never made, used up or killed).
  int64_t code_expires_at() const;
  static constexpr int code_ttl_s() { return 300; }
  static constexpr int max_wrong_tries() { return 5; }        // per peer address
  static constexpr int max_wrong_total() { return 20; }       // backstop across all addresses

  /// Exchange the code for a token and store the device.  A wrong code counts a try against its peer address; that address is
  /// locked out after 5 (the code survives for others), and the code dies after 20 wrong tries overall.
  PairResult redeem(const std::string& code, const std::string& device_name, uint32_t peer = 0);
  /// The device whose token this is (constant time over all stored hashes); updates last_seen (written at most once a minute).
  std::optional<PhoneDevice> verify(const std::string& token);
  std::vector<PhoneDevice> list() const;
  size_t device_count() const;
  /// Remove every paired device (and the active code).
  void forget_all();

  static const char* file_name() { return "phone_devices.json"; }

 private:
  struct Rec {
    PhoneDevice d;
    std::string token_sha256;
    int64_t last_write = 0;
  };
  bool save_locked() const;
  std::string iso(int64_t t) const;

  std::filesystem::path file_;
  std::function<int64_t()> now_;
  int idle_days_;
  mutable std::mutex mu_;
  std::vector<Rec> devs_;
  std::string code_;
  int64_t code_exp_ = 0;
  int wrong_ = 0;
  std::map<uint32_t, int> wrong_by_peer_;
};

}  // namespace max::ask
