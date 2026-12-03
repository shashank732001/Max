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

namespace max::app {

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

 private:
  PhoneRemote() = default;
  std::shared_ptr<PhoneBridgeImpl> bridge_;
  std::unique_ptr<ask::PhonePairing> pairing_;
  std::shared_ptr<ask::PhoneCert> cert_;
  std::unique_ptr<ask::PhoneServer> server_;
  uint16_t port_ = 0;
};

/// The window when Max is not running: remove the paired phones from `data_dir` (nothing is created).  The number removed.
size_t forget_paired_phones(const std::filesystem::path& data_dir);
/// First characters of the CA certificate thumbprint a running Max recorded in data\phone_ca.thumb ("" = not created yet).  Read only.
std::string phone_ca_fingerprint(const std::filesystem::path& data_dir, size_t chars = 16);

}  // namespace max::app
