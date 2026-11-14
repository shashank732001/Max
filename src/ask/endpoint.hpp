// maxask: the [ask] config section and the one call the app makes to start the endpoint (never throws: failures log a warning).
#pragma once
#include <cstdint>
#include <filesystem>
#include <memory>

#include "ask/server.hpp"
#include "brain/brain.hpp"
#include "core/config.hpp"

namespace max::ask {

struct AskConfig {
  bool enabled = false;
  int port = 8777;
  double timeout_s = 45.0;
  /// The [ask] section; missing or ill-typed keys keep the defaults.
  static AskConfig from_config(const Json& cfg);
  bool port_valid() const { return port >= 1 && port <= 65535; }
};

class AskEndpoint {
 public:
  AskEndpoint(std::shared_ptr<AskService> service, std::string token, uint16_t port);
  ~AskEndpoint() { stop(); }
  bool start(std::string& error) { return server_.start(error); }
  void stop() { server_.stop(); }
  uint16_t port() const { return server_.port(); }

 private:
  AskServer server_;
};

/// When [ask] enabled = true: load or create <data_dir>\ask.token and listen on 127.0.0.1:<port>, answering through a
/// separate tool-less Claude session started on the first question.  Null when disabled or on any failure (a warning is
/// logged); never blocks on the brain and never throws.
std::unique_ptr<AskEndpoint> start_endpoint(const Json& cfg, const brain::BrainConfig& brain_base, const std::filesystem::path& data_dir);

}  // namespace max::ask
