// maxask: phone "Remote screen" control (docs/PHONE_PLAN.md): the control PIN, the single remote session and the PC-side interface the
// app implements.  Nothing here knows MaxApp or the PhoneBridge; typed text, keys, coordinates and clipboard contents are never
// logged or kept.
#pragma once
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "ask/phone_pair.hpp"

namespace max::ask {

/// What the app lends the server (implemented over src/desktop/remote.hpp).  Thread safe.
class RemoteDesktop {
 public:
  virtual ~RemoteDesktop() = default;
  struct Frame {
    std::vector<uint8_t> jpeg;  // empty when `same`
    int w = 0, h = 0;           // the JPEG's size
    int rx = 0, ry = 0, rw = 0, rh = 0;  // the captured rect on the virtual desktop (physical pixels): the picture covers exactly this
    uint64_t etag = 0;
    bool same = false;          // unchanged since `if_etag`: no picture
  };
  /// code on failure: "secure_desktop" or "capture".  `if_etag` 0 = send a picture whatever it looks like.
  virtual std::optional<Frame> frame(int max_edge, uint64_t if_etag, std::string& code) = 0;
  struct Sent {
    bool ok = false;
    std::string code;  // "secure_desktop" | "blocked" when !ok
    int sent = 0;
  };
  /// `bad_request` gets a STATIC reason (never a value from the events) when the batch is invalid; nothing is sent then.
  virtual Sent input(const nlohmann::json& events, std::string& bad_request) = 0;
  virtual void release_all() = 0;  // held mouse buttons, on every session end
  virtual std::optional<std::string> clipboard_get(std::string& code) = 0;
  virtual bool clipboard_set(const std::string& utf8) = 0;
  virtual bool lock() = 0;
};

/// <dir>\phone_control.json {"v":1,"salt","iter","hash"}: PBKDF2-HMAC-SHA256, 310000 iterations, 16-byte salt.  Set only on the PC.
class ControlPin {
 public:
  explicit ControlPin(std::filesystem::path dir);
  bool is_set() const;
  /// 6-12 digits; false on a bad format or a write failure.  Bumps generation().
  bool set(const std::string& pin);
  /// Constant-time compare of the derived key.
  bool check(const std::string& pin) const;
  /// Changes on every set(): the session manager forgets its wrong-try counters then.
  uint64_t generation() const { return gen_; }
  static const char* file_name() { return "phone_control.json"; }
  static bool valid_format(const std::string& pin);

 private:
  std::filesystem::path file_;
  mutable std::mutex mu_;
  std::string salt_, hash_;  // raw bytes
  uint32_t iter_ = 0;
  std::atomic<uint64_t> gen_{0};
};

struct RemoteStatus {
  bool enabled = false, pin_set = false, active = false, mine = false, stopped_on_pc = false;
  std::string holder;
  int locked_out_s = 0, idle_s = 0;
};

struct RemoteStartResult {
  bool ok = false;
  std::string session;                // 64 hex, when ok
  int status = 0;                     // HTTP status when !ok
  std::string code, message, holder;  // static message
  int tries_left = -1, retry_after_s = 0;
  int idle_s = 0, max_s = 0;
};

class RemoteSessions {
 public:
  struct Opts {
    bool enabled = false;
    double idle_s = 300;
    double max_s = 3600;
    std::function<double()> now;  // seconds, monotonic; empty = steady_clock
  };
  RemoteSessions(Opts, std::shared_ptr<ControlPin>, std::shared_ptr<RemoteDesktop>);

  RemoteStartResult start(const PhoneDevice&, const std::string& pin);
  /// The session is live and belongs to this device: refreshes the idle timer unless `refresh` is false (screen polling is not a touch).
  bool touch(const std::string& device_id, const std::string& session, bool refresh = true);
  void end(const std::string& device_id, const std::string& session, const char* reason);
  /// The PC's owner pressed stop: end, and refuse starts until allow_again().
  void stop_on_pc();
  void allow_again();
  /// End whatever is running (reason is logged), without refusing later starts.
  void end_all(const char* reason);
  void expire();  // idle limit and hard cap
  RemoteStatus status(const std::string& device_id) const;
  bool enabled() const { return opts_.enabled; }
  RemoteDesktop& desk() { return *desk_; }
  /// Serializes screen captures; take it with try_lock_for(2 s).
  std::timed_mutex& frame_mutex() { return frame_mu_; }

  /// Set before the server starts; called outside the lock.
  std::function<void(bool active, const std::string& device_name)> on_change;

  static constexpr int kMaxWrongBurst = 5;
  static constexpr int kMaxWrongTotal = 15;
  static constexpr int kLockoutS = 900;

 private:
  struct Session {
    std::string id, device_id, device_name;
    double started = 0, last = 0;
  };
  struct Ended {
    bool had = false;
    std::string device_name;
  };
  double now() const;
  Ended end_locked(const char* reason);  // caller holds mu_ and then calls finish() after unlocking
  void finish(const Ended&, const char* reason);

  Opts opts_;
  std::shared_ptr<ControlPin> pin_;
  std::shared_ptr<RemoteDesktop> desk_;
  std::mutex start_mu_;  // one PIN check at a time (PBKDF2 is slow, the counters must not race)
  mutable std::mutex mu_;
  std::optional<Session> s_;
  bool stopped_ = false;
  int wrong_burst_ = 0, wrong_total_ = 0;
  double locked_until_ = 0;
  uint64_t pin_gen_ = 0;
  std::timed_mutex frame_mu_;
};

}  // namespace max::ask
