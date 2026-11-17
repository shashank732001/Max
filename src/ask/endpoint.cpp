#include "ask/endpoint.hpp"

#include <format>
#include <mutex>

#include "ask/brain_service.hpp"
#include "ask/http.hpp"
#include "ask/lan.hpp"
#include "core/log.hpp"

namespace max::ask {

namespace {
/// Two listeners share one brain session: only one question runs at a time, the other caller gets Busy (HTTP 429).
class SerialService final : public AskService {
 public:
  explicit SerialService(std::shared_ptr<AskService> inner) : inner_(std::move(inner)) {}
  AskResult ask(const std::string& question) override {
    std::unique_lock lk(mu_, std::try_to_lock);
    if (!lk.owns_lock()) {
      AskResult r;
      r.status = AskResult::Status::Busy;
      return r;
    }
    return inner_->ask(question);
  }
  void cancel() override { inner_->cancel(); }

 private:
  std::shared_ptr<AskService> inner_;
  std::mutex mu_;
};

/// The Wi-Fi listener, or null (with a warning) when it cannot start.
std::unique_ptr<LanServer> start_lan(const AskConfig& ac, std::shared_ptr<AskService> service, const std::string& token, const std::filesystem::path& data_dir) {
  if (!ac.lan_port_valid()) {
    log_warn("ask", "[ask] lan_port {} is not valid (1-65535 and not the same as port): ask over Wi-Fi is off", ac.lan_port);
    return nullptr;
  }
  const LanAllow allow = parse_lan_allow(ac.lan_allow);
  for (const auto& bad : allow.invalid) log_warn("ask", "[ask] lan_allow entry \"{}\" is not an IPv4 address or CIDR and is ignored", bad);
  if (allow.unusable()) {
    log_warn("ask", "[ask] lan_allow has no valid entry: ask over Wi-Fi is off (it does not fall back to this PC's /24)");
    return nullptr;
  }
  std::string err;
  LanCertOptions co;
  co.dir = data_dir;
  auto cert = LanCert::load_or_create(co, err);
  if (!cert) {
    log_warn("ask", "ask over Wi-Fi is off: {}", err);
    return nullptr;
  }
  LanServerOptions lo;
  lo.port = static_cast<uint16_t>(ac.lan_port);
  lo.allow = allow.entries;
  auto lan = std::make_unique<LanServer>(std::move(service), token, cert, lo);
  if (!lan->start(err)) {
    log_warn("ask", "ask over Wi-Fi is off: {}", err);
    return nullptr;
  }
  log_info("ask", "ask over Wi-Fi listening on 0.0.0.0:{} (TLS 1.2+, certificate SHA-256 {}..., allow {})", lan->port(), cert->sha256().substr(0, 16),
           describe_lan_allow(allow, local_private_ipv4s()));
  return lan;
}
}  // namespace

AskConfig AskConfig::from_config(const Json& cfg) {
  AskConfig c;
  const Json s = section(cfg, "ask");
  if (s.contains("enabled") && s["enabled"].is_boolean()) c.enabled = s["enabled"].get<bool>();
  if (s.contains("port") && s["port"].is_number_integer()) c.port = s["port"].get<int>();
  if (s.contains("timeout_s") && s["timeout_s"].is_number() && s["timeout_s"].get<double>() > 0) c.timeout_s = s["timeout_s"].get<double>();
  if (s.contains("lan") && s["lan"].is_boolean()) c.lan = s["lan"].get<bool>();
  if (s.contains("lan_port") && s["lan_port"].is_number_integer()) c.lan_port = s["lan_port"].get<int>();
  // Ill-typed lan_allow values are kept as (invalid) text, never dropped: an emptied list would mean "this PC's /24".
  if (s.contains("lan_allow")) {
    const Json& la = s["lan_allow"];
    if (la.is_array()) {
      for (const auto& e : la) c.lan_allow.push_back(e.is_string() ? e.get<std::string>() : e.dump());
    } else {
      c.lan_allow.push_back(la.is_string() ? la.get<std::string>() : la.dump());
    }
  }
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
    std::shared_ptr<AskService> service = std::make_shared<BrainAskService>(brain_base, ac.timeout_s);
    if (ac.lan) service = std::make_shared<SerialService>(service);
    const std::string lan_token = token;
    auto ep = std::make_unique<AskEndpoint>(service, std::move(token), static_cast<uint16_t>(ac.port));
    std::string err;
    if (!ep->start(err)) {
      log_warn("ask", "the ask endpoint is off: {}", err);
      return nullptr;
    }
    log_info("ask", "ask endpoint listening on 127.0.0.1:{} (token file {})", ep->port(), "ask.token in the data folder");
    if (ac.lan) ep->attach_lan(start_lan(ac, service, lan_token, data_dir));
    return ep;
  } catch (const std::exception& e) {
    log_warn("ask", "the ask endpoint is off: {}", e.what());
    return nullptr;
  }
}

}  // namespace max::ask
