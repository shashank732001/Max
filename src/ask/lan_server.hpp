// maxask: the Wi-Fi (LAN) listener: the same POST /ask as the loopback one, but on 0.0.0.0:<lan_port> behind TLS (Schannel,
// self-signed pinned certificate), only for allowlisted private IPv4 peers, and rate limited per client.
#pragma once
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "ask/lan.hpp"
#include "ask/server.hpp"
#include "ask/tls.hpp"

namespace max::ask {

struct LanServerOptions {
  uint16_t port = 8778;          // 0 = pick a free port (tests)
  uint32_t bind_ip = 0;          // host order; 0 = 0.0.0.0.  Only tests set this (to 127.0.0.1, so no firewall prompt)
  std::vector<Cidr> allow;       // explicit allowlist; empty = the same /24 as this PC's active Wi-Fi / Ethernet address
  bool loopback_ok = false;      // tests only: also admit 127.0.0.0/8 when listed
  int max_connections = 4;       // more are closed at once
  int max_per_peer = 3;          // simultaneous connections from one address
  double handshake_timeout_s = 10;
  double idle_timeout_s = 15;     // longest silence while the request is being received
  double request_timeout_s = 30;  // longest the whole request may take to arrive
  int rate_max = 20;              // requests per client address ...
  double rate_window_s = 60;      // ... per this many seconds, then 429
};

class LanServer {
 public:
  LanServer(std::shared_ptr<AskService> service, std::string token, std::shared_ptr<LanCert> cert, LanServerOptions opts = {});
  ~LanServer();
  LanServer(const LanServer&) = delete;
  LanServer& operator=(const LanServer&) = delete;

  /// Bind and start accepting.  False (and `error` filled) on failure.
  bool start(std::string& error);
  /// Cancel a running question, close the listener and wait for the connection threads.  Idempotent.
  void stop();
  uint16_t port() const { return port_; }

 private:
  void accept_loop();
  void serve(uintptr_t sock, uint32_t ip);
  bool peer_allowed(uint32_t ip);

  std::shared_ptr<AskService> service_;
  std::string token_;
  std::shared_ptr<LanCert> cert_;
  LanServerOptions opts_;
  std::unique_ptr<TlsServerCreds> creds_;
  RateLimiter rate_;
  RateLimiter log_limit_;  // keeps a flood of bad peers out of the log: one line per address per 30 s
  uintptr_t listener_ = ~uintptr_t(0);
  uint16_t port_ = 0;
  std::thread accept_thread_;
  std::atomic<bool> stopping_{false};
  std::mutex mu_;
  std::condition_variable cv_;
  int active_ = 0;
  std::map<uint32_t, int> per_ip_;  // guarded by mu_
  bool wsa_ = false;
  std::vector<Cidr> default_allow_;
  double default_allow_at_ = -1e9;
};

}  // namespace max::ask
