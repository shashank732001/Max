#include "app/phone_remote.hpp"

#include <algorithm>
#include <cctype>
#include <fstream>

#include "core/log.hpp"

namespace max::app {

namespace fs = std::filesystem;

std::unique_ptr<PhoneRemote> PhoneRemote::start(const Json& cfg, MaxApp& app, const fs::path& data_dir, Hooks hooks) {
  try {
    const ask::PhoneConfig pc = ask::PhoneConfig::from_config(cfg);
    if (!pc.enabled) return nullptr;
    ask::PhoneServerOptions so;
    std::string error;
    std::vector<std::string> invalid;
    if (!ask::make_phone_options(pc, so, error, &invalid)) {
      log_warn("phone", "the phone remote is off: {}", error);
      return nullptr;
    }
    for (const auto& bad : invalid) log_warn("phone", "ignoring invalid [phone] allow entry \"{}\"", bad);
    so.ready = std::move(hooks.ready);
    so.voice_on_phone = pc.voice_on_phone && static_cast<bool>(hooks.synthesize);
    ask::PhoneCertOptions co;
    co.dir = data_dir;
    co.tailscale = pc.tailscale;
    std::unique_ptr<PhoneRemote> r(new PhoneRemote());
    r->cert_ = ask::PhoneCert::load_or_create(co, error);
    if (!r->cert_) {
      log_warn("phone", "the phone remote is off: could not prepare its certificate ({})", error);
      return nullptr;
    }
    PhoneBridgeImpl::Options bo;
    bo.speak_on_pc = pc.speak_on_pc;
    bo.voice_on_phone = pc.voice_on_phone;
    bo.confirm_timeout_s = pc.confirm_timeout_s;
    bo.synthesize = std::move(hooks.synthesize);
    bo.transcribe = std::move(hooks.transcribe);
    r->bridge_ = PhoneBridgeImpl::create(app, std::move(bo));
    int idle_days = 30;  // [phone] idle_expiry_days, 0 = never
    if (cfg.contains("phone") && cfg["phone"].is_object()) idle_days = std::clamp(cfg["phone"].value("idle_expiry_days", 30), 0, 365);
    r->pairing_ = std::make_unique<ask::PhonePairing>(data_dir, std::function<int64_t()>{}, idle_days);
    r->server_ = std::make_unique<ask::PhoneServer>(*r->bridge_, *r->pairing_, r->cert_, std::move(so));
    if (!r->server_->start(error)) {
      log_warn("phone", "the phone remote is off: {}", error);
      return nullptr;
    }
    r->port_ = r->server_->port();
    log_info("phone", "phone remote listening on port {} ({} paired phone(s))", r->port_, r->pairing_->device_count());
    return r;
  } catch (const std::exception& e) {
    log_warn("phone", "the phone remote is off: {}", e.what());
    return nullptr;
  }
}

void PhoneRemote::stop() {
  if (bridge_) bridge_->close();  // ends long polls and a waiting confirmation first, so the server can stop at once
  if (server_) server_->stop();
}

PhonePairInfo PhoneRemote::new_pairing() {
  PhonePairInfo i;
  i.code = pairing_->new_code();
  i.expires_at = pairing_->code_expires_at();
  i.urls = cert_->urls(port_);
  i.devices = static_cast<int>(pairing_->device_count());
  i.available = !i.code.empty() && !i.urls.empty();
  if (i.urls.empty()) i.message = "This PC has no Wi-Fi or Ethernet address on a home network right now.";
  return i;
}

size_t PhoneRemote::forget_all() {
  const size_t n = pairing_->device_count();
  pairing_->forget_all();
  log_info("phone", "all paired phones were forgotten ({})", n);
  return n;
}

size_t forget_paired_phones(const fs::path& data_dir) {
  std::error_code ec;
  if (!fs::exists(data_dir / ask::PhonePairing::file_name(), ec)) return 0;
  ask::PhonePairing p(data_dir);
  const size_t n = p.device_count();
  p.forget_all();
  return n;
}

std::string phone_ca_fingerprint(const fs::path& data_dir, size_t chars) {
  std::ifstream in(data_dir / L"phone_ca.thumb", std::ios::binary);
  std::string line;
  std::getline(in, line);
  std::string hex;
  for (char c : line)
    if (std::isxdigit(static_cast<unsigned char>(c))) hex += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return hex.substr(0, chars);
}

}  // namespace max::app
