// maxapp: the phone remote as the app runs it (docs/PHONE_PLAN.md): the bridge into MaxApp, the pairing store, the local CA and the
// HTTPS server, started and stopped together.  AppRunner owns one while [phone] enabled = true and Max runs; the window reaches it
// through AppRunner (pairing code, forget).
#pragma once
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "app/phone_bridge_impl.hpp"
#include "app/phone_info.hpp"
#include "ask/phone_pair.hpp"
#include "ask/phone_server.hpp"
#include "core/config.hpp"
#include "desktop/desktop.hpp"
#include "desktop/remote.hpp"

namespace max::app {

/// The PC side of the phone "Remote screen" over src/desktop/remote.hpp.  Knows nothing of MaxApp, the bridge, memory or history.
/// Empty arguments = the real Windows backends; tests pass fakes.
std::shared_ptr<ask::RemoteDesktop> make_desktop_remote(std::shared_ptr<desktop::RemoteInputBackend> input = nullptr,
                                                        std::shared_ptr<desktop::ClipboardBackend> clipboard = nullptr,
                                                        std::function<std::optional<desktop::RemoteFrame>(int, uint64_t, std::string&)> frame = {},
                                                        std::function<bool()> lock = {});

class PhoneRemote {
 public:
  struct Hooks {
    std::function<std::optional<std::vector<uint8_t>>(const std::string&)> synthesize;  // Max's TTS to a WAV (empty = no audio)
    std::function<std::string(const std::vector<float>&)> transcribe;                   // command STT (empty = no microphone page)
    std::function<bool()> ready;                                                         // Max accepts requests right now
  };
  /// [phone] enabled = true: make the certificates if needed, bind and serve.  Null (a warning is logged) when off or on any failure;
  /// never throws.
  static std::unique_ptr<PhoneRemote> start(const Json& cfg, MaxApp& app, const std::filesystem::path& data_dir, Hooks hooks);
  ~PhoneRemote() { stop(); }
  void stop();

  PhoneBridgeImpl& bridge() { return *bridge_; }
  /// A fresh 6-digit code (valid 5 minutes, single use) and where to type it.
  PhonePairInfo new_pairing();
  /// Remove every paired phone and the active code; the number removed.
  size_t forget_all();

  /// Remote screen (any thread).  Safe defaults when [phone] remote_control is off.
  ask::RemoteStatus remote_status();
  void remote_stop_on_pc();     // kill: ends the session and refuses starts until remote_allow_again()
  void remote_allow_again();
  bool set_control_pin(const std::string& pin);  // 6-12 digits; PC only (tray)

 private:
  PhoneRemote() = default;
  std::shared_ptr<PhoneBridgeImpl> bridge_;
  std::unique_ptr<ask::PhonePairing> pairing_;
  std::shared_ptr<ask::PhoneCert> cert_;
  std::shared_ptr<ask::ControlPin> control_pin_;
  std::shared_ptr<ask::RemoteSessions> remote_;
  std::unique_ptr<ask::PhoneServer> server_;
  uint16_t port_ = 0;
};

/// The window when Max is not running: remove the paired phones from `data_dir` (nothing is created).  The number removed.
size_t forget_paired_phones(const std::filesystem::path& data_dir);
/// First characters of the CA certificate thumbprint a running Max recorded in data\phone_ca.thumb ("" = not created yet).  Read only.
std::string phone_ca_fingerprint(const std::filesystem::path& data_dir, size_t chars = 16);

}  // namespace max::app
