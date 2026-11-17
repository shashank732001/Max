// maxask: the [ask] config section and the one call the app makes to start the endpoint (never throws: failures log a warning).
#pragma once
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include "ask/lan_server.hpp"
#include "ask/server.hpp"
#include "brain/brain.hpp"
#include "core/config.hpp"

namespace max::ask {

struct AskConfig {
  bool enabled = false;
  int port = 8777;
  double timeout_s = 45.0;
  // Wi-Fi listener (TLS, see lan_server.hpp); off by default.  Defaults live here, not in config_defaults().
  bool lan = false;
  int lan_port = 8778;
  std::vector<std::string> lan_allow;  // IPv4 addresses / CIDRs; empty = the same /24 as this PC's active Wi-Fi / Ethernet address
  /// The [ask] section; missing or ill-typed keys keep the defaults.
  static AskConfig from_config(const Json& cfg);
  bool port_valid() const { return port >= 1 && port <= 65535; }
  bool lan_port_valid() const { return lan_port >= 1 && lan_port <= 65535 && lan_port != port; }
};

class AskEndpoint {
 public:
  AskEndpoint(std::shared_ptr<AskService> service, std::string token, uint16_t port);
  ~AskEndpoint() { stop(); }
  bool start(std::string& error) { return server_.start(error); }
  void stop() {
    server_.stop();
    if (lan_) lan_->stop();
  }
  uint16_t port() const { return server_.port(); }
  /// The started Wi-Fi listener, if any (owned and stopped with the endpoint).
  void attach_lan(std::unique_ptr<LanServer> lan) { lan_ = std::move(lan); }
  const LanServer* lan() const { return lan_.get(); }

 private:
  AskServer server_;
  std::unique_ptr<LanServer> lan_;
};

/// When [ask] enabled = true: load or create <data_dir>\ask.token and listen on 127.0.0.1:<port>, answering through a
/// separate tool-less Claude session started on the first question.  Null when disabled or on any failure (a warning is
/// logged); never blocks on the brain and never throws.
std::unique_ptr<AskEndpoint> start_endpoint(const Json& cfg, const brain::BrainConfig& brain_base, const std::filesystem::path& data_dir);

}  // namespace max::ask
