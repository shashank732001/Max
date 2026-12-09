#include "app/phone_remote.hpp"

#include <algorithm>
#include <cctype>
#include <fstream>

#include <mutex>

#include "core/log.hpp"
#include "desktop/desktop.hpp"

namespace max::app {

namespace fs = std::filesystem;

namespace {
class DesktopRemote final : public ask::RemoteDesktop {
 public:
  DesktopRemote(std::shared_ptr<desktop::RemoteInputBackend> in, std::shared_ptr<desktop::ClipboardBackend> clip,
                std::function<std::optional<desktop::RemoteFrame>(int, uint64_t, std::string&)> frame, std::function<bool()> lock)
      : in_(in ? std::move(in) : desktop::make_win32_remote_input()),
        clip_(clip ? std::move(clip) : desktop::make_win32_clipboard()),
        frame_(frame ? std::move(frame) : [](int e, uint64_t t, std::string& c) { return desktop::remote_frame(e, c, {}, {}, t); }),
        lock_(lock ? std::move(lock) : std::function<bool()>(desktop::lock_workstation)) {}

  std::optional<Frame> frame(int max_edge, uint64_t if_etag, std::string& code) override {
    auto f = frame_(max_edge, if_etag, code);
    if (!f) return std::nullopt;
    return Frame{std::move(f->jpeg), f->w, f->h, f->rect.x, f->rect.y, f->rect.w, f->rect.h, f->etag, f->same};
  }
  Sent input(const nlohmann::json& events, std::string& bad_request) override {
    std::vector<desktop::RemoteOp> ops;
    try {
      ops = desktop::parse_remote_events(events);
    } catch (const std::invalid_argument& e) {
      bad_request = e.what();  // static text, never a value
      return {};
    }
    std::lock_guard lk(mu_);
    Sent s;
    try {
      const auto r = desktop::send_remote_ops(ops, *in_, held_);
      s.ok = r.ok;
      s.code = r.code;
      s.sent = r.sent;
    } catch (const std::exception&) {
      s.code = "blocked";
    }
    return s;
  }
  void release_all() override {
    std::lock_guard lk(mu_);
    try {
      desktop::release_held(*in_, held_);
    } catch (const std::exception&) {
    }
  }
  std::optional<std::string> clipboard_get(std::string& code) override {
    if (!in_->input_desktop_is_default()) {
      code = "secure_desktop";
      return std::nullopt;
    }
    return clip_->get();
  }
  bool clipboard_set(const std::string& utf8) override {
    try {
      clip_->set(utf8);
      return true;
    } catch (const std::exception&) {
      return false;
    }
  }
  bool lock() override { return lock_(); }

 private:
  std::mutex mu_;
  std::array<bool, 3> held_{};
  std::shared_ptr<desktop::RemoteInputBackend> in_;
  std::shared_ptr<desktop::ClipboardBackend> clip_;
  std::function<std::optional<desktop::RemoteFrame>(int, uint64_t, std::string&)> frame_;
  std::function<bool()> lock_;
};
}  // namespace

std::shared_ptr<ask::RemoteDesktop> make_desktop_remote(std::shared_ptr<desktop::RemoteInputBackend> input,
                                                        std::shared_ptr<desktop::ClipboardBackend> clipboard,
                                                        std::function<std::optional<desktop::RemoteFrame>(int, uint64_t, std::string&)> frame,
                                                        std::function<bool()> lock) {
  return std::make_shared<DesktopRemote>(std::move(input), std::move(clipboard), std::move(frame), std::move(lock));
}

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
    r->control_pin_ = std::make_shared<ask::ControlPin>(data_dir);
    {
      ask::RemoteSessions::Opts ro;
      ro.enabled = pc.remote_control;
      ro.idle_s = pc.remote_idle_minutes * 60.0;
      r->remote_ = std::make_shared<ask::RemoteSessions>(ro, r->control_pin_, make_desktop_remote());
      so.remote = r->remote_;
    }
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
  if (remote_) remote_->end_all("phones forgotten");  // a forgotten phone must not keep holding or driving the PC
  log_info("phone", "all paired phones were forgotten ({})", n);
  return n;
}

ask::RemoteStatus PhoneRemote::remote_status() { return remote_ ? remote_->status("") : ask::RemoteStatus{}; }
void PhoneRemote::remote_stop_on_pc() {
  if (remote_) remote_->stop_on_pc();
}
void PhoneRemote::remote_allow_again() {
  if (remote_) remote_->allow_again();
}
bool PhoneRemote::set_control_pin(const std::string& pin) { return control_pin_ && control_pin_->set(pin); }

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
