// maxask: the phone remote's HTTPS listener (docs/PHONE_PLAN.md): the embedded web app, GET /ca.cer, pairing, and the JSON API
// that moves instructions into MaxApp through PhoneBridge.  Same shape as LanServer: IPv4 allowlist checked right after accept
// (before TLS), Schannel TLS 1.2+, bounded head/body/time, per-address rate limit.  The server only authenticates and moves
// bytes; everything that acts goes through the bridge.
#pragma once
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "ask/lan.hpp"
#include "ask/phone_bridge.hpp"
#include "ask/phone_cert.hpp"
#include "ask/phone_pair.hpp"
#include "ask/phone_remote_ctl.hpp"
#include "ask/tls.hpp"
#include "core/config.hpp"

namespace max::ask {

/// The [phone] table.  Defaults live here, not in config_defaults() (that one is parity-pinned).
struct PhoneConfig {
  bool enabled = false;
  int port = 8780;
  std::vector<std::string> allow;  // like [ask] lan_allow: IPv4 / CIDR, RFC 1918 only; empty = this PC's /24
  bool speak_on_pc = false;        // the app's business: speak a phone turn aloud on the PC
  bool tailscale = false;          // also accept peers from 100.64.0.0/10 (Tailscale), put the Tailscale address in the certificate
  bool voice_on_phone = true;      // /api/status "voice"; the app decides whether to make answer audio
  int siri_quick_ms = 7000;        // [phone] siri_quick_ms: POST /api/ask and /api/ask/result never block longer (Siri gives up after ~10 s)
  double confirm_timeout_s = 60;   // how long a risk-gate question waits for the phone's Yes / No (5..600); none = No
  bool remote_control = false;     // [phone] remote_control: the "Remote screen" (docs/PHONE_PLAN.md); also needs a control PIN set on the PC
  int remote_idle_minutes = 5;     // 1..30; the session ends after this long without input or frame requests (the hard cap is 60 min)
  std::string remote_stop_hotkey = "ctrl+alt+shift+x";  // "" = none; registered by the app, only when remote_control is on
  static PhoneConfig from_config(const Json& cfg);
  bool port_valid() const { return port >= 1 && port <= 65535; }
};

struct PhoneServerOptions {
  uint16_t port = 8780;          // 0 = pick a free port (tests)
  uint32_t bind_ip = 0;          // host order; 0 = 0.0.0.0.  Only tests set this (127.0.0.1)
  std::vector<Cidr> allow;       // empty = the same /24 as this PC's active Wi-Fi / Ethernet address
  bool loopback_ok = false;      // tests only
  bool tailscale = false;        // [phone] tailscale: peers from 100.64.0.0/10 are allowed too, Host may be *.ts.net
  bool voice_on_phone = true;
  std::function<bool()> ready;   // /api/status "ready" and 503 on say/listen; empty = always ready
  int max_connections = 8;
  int max_per_peer = 3;          // simultaneous connections from one address
  double handshake_timeout_s = 10;
  double idle_timeout_s = 15;
  double request_timeout_s = 30;
  int rate_max = 60;             // requests per address per window (bad tokens count, long polls do not)
  double rate_window_s = 60;
  int pair_rate_max = 5;         // POST /api/pair per address per window
  int max_wait_ms = 25000;       // longest long poll
  int quick_ms = 7000;           // /api/ask and /api/ask/result: the longest one request blocks before "On it." (0 = ask_wait_ms)
  int ask_wait_ms = 50000;       // POST /api/ask (Siri Shortcut): longest wait; iOS gives up on a silent request after ~60 s
  // POST /api/upload (docs/PHONE_PLAN.md "Photo upload"): streamed to disk, own limits and timeouts.
  std::filesystem::path upload_dir;            // empty = <Pictures>\Max uploads; tests give a temp folder
  uint64_t upload_max_bytes = 200ull << 20;    // 413 above this
  uint64_t upload_min_free_bytes = 1ull << 30; // 507 when the disk would keep less than this free
  int upload_max_concurrent = 2;               // 429 beyond this
  double upload_idle_timeout_s = 20;           // no bytes for this long ends the upload
  double upload_total_timeout_s = 900;         // whole request
  std::shared_ptr<RemoteSessions> remote;      // null: every /api/remote route but status answers 403 "off" (lock: 503)
};

/// Options from [phone]: false and `error` when `allow` is set but nothing in it parses (stay off rather than fall back to /24).
/// `invalid` gets the unparsable entries (log them).
bool make_phone_options(const PhoneConfig& c, PhoneServerOptions& out, std::string& error, std::vector<std::string>* invalid = nullptr);

struct SiriState;  // per-device last Siri turn + cached short spoken replies (phone_server.cpp)
struct RemoteLimits;  // per-device frame / input / clipboard limiters and the per-address start limiter (phone_server.cpp)

class PhoneServer {
 public:
  /// `bridge` and `pairing` must outlive the server.
  PhoneServer(PhoneBridge& bridge, PhonePairing& pairing, std::shared_ptr<PhoneCert> cert, PhoneServerOptions opts = {});
  ~PhoneServer();
  PhoneServer(const PhoneServer&) = delete;
  PhoneServer& operator=(const PhoneServer&) = delete;

  /// Bind and start accepting.  False (and `error` filled) on failure.
  bool start(std::string& error);
  /// Close the listener, end long polls and wait for the connection threads.  Idempotent.
  void stop();
  uint16_t port() const { return port_; }

 private:
  void accept_loop();
  void serve(uintptr_t sock, uint32_t ip);
  bool peer_allowed(uint32_t ip);

  PhoneBridge& bridge_;
  PhonePairing& pairing_;
  std::shared_ptr<PhoneCert> cert_;
  PhoneServerOptions opts_;
  std::unique_ptr<TlsServerCreds> creds_;
  RateLimiter rate_, pair_rate_, log_limit_;
  uintptr_t listener_ = ~uintptr_t(0);
  uint16_t port_ = 0;
  std::thread accept_thread_;
  std::atomic<bool> stopping_{false};
  std::mutex mu_;
  std::condition_variable cv_;
  int active_ = 0;
  std::map<uint32_t, int> per_ip_;  // guarded by mu_
  std::atomic<int> uploads_{0};
  std::shared_ptr<SiriState> siri_;
  std::shared_ptr<RemoteLimits> remote_limits_;
  bool wsa_ = false;
  std::vector<Cidr> default_allow_;
  double default_allow_at_ = -1e9;
};

}  // namespace max::ask
