// maxapp: what the window shows to pair a phone (docs/PHONE_PLAN.md); small on purpose so the window does not pull in the server.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace max::app {

struct PhonePairInfo {
  bool available = false;
  std::string message;            // why not, or a hint (one sentence)
  std::vector<std::string> urls;  // https://<ip>:<port>/ ...
  std::string code;               // 6 digits
  int64_t expires_at = 0;         // unix seconds
  int devices = 0;                // paired phones
};

}  // namespace max::app
