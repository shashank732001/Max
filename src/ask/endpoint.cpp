#include "ask/endpoint.hpp"

#include "ask/brain_service.hpp"
#include "ask/http.hpp"
#include "core/log.hpp"

namespace max::ask {

AskConfig AskConfig::from_config(const Json& cfg) {
  AskConfig c;
  const Json s = section(cfg, "ask");
  if (s.contains("enabled") && s["enabled"].is_boolean()) c.enabled = s["enabled"].get<bool>();
  if (s.contains("port") && s["port"].is_number_integer()) c.port = s["port"].get<int>();
  if (s.contains("timeout_s") && s["timeout_s"].is_number() && s["timeout_s"].get<double>() > 0) c.timeout_s = s["timeout_s"].get<double>();
  return c;
}

AskEndpoint::AskEndpoint(std::shared_ptr<AskService> service, std::string token, uint16_t port)
    : server_(std::move(service), std::move(token), AskServerOptions{port}) {}

std::unique_ptr<AskEndpoint> start_endpoint(const Json& cfg, const brain::BrainConfig& brain_base, const std::filesystem::path& data_dir) {
  const AskConfig ac = AskConfig::from_config(cfg);
  if (!ac.enabled) return nullptr;
  try {
    if (!ac.port_valid()) {
      log_warn("ask", "[ask] port {} is not valid (1-65535): the ask endpoint is off", ac.port);
      return nullptr;
    }
    std::string token = load_or_create_token(data_dir);
    auto service = std::make_shared<BrainAskService>(brain_base, ac.timeout_s);
    auto ep = std::make_unique<AskEndpoint>(service, std::move(token), static_cast<uint16_t>(ac.port));
    std::string err;
    if (!ep->start(err)) {
      log_warn("ask", "the ask endpoint is off: {}", err);
      return nullptr;
    }
    log_info("ask", "ask endpoint listening on 127.0.0.1:{} (token file {})", ep->port(), "ask.token in the data folder");
    return ep;
  } catch (const std::exception& e) {
    log_warn("ask", "the ask endpoint is off: {}", e.what());
    return nullptr;
  }
}

}  // namespace max::ask
