#include "brain/messages.hpp"

#include <algorithm>

namespace max::brain {

static std::string lower_ascii(std::string s) {
  std::transform(s.begin(), s.end(), s.begin(),
                 [](unsigned char c) { return static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c); });
  return s;
}

std::string spoken_for_kind(const std::string& kind, std::optional<int> status, const std::string& text) {
  const std::string low = lower_ascii(text);
  auto has = [&](const char* needle) { return low.find(needle) != std::string::npos; };
  const bool st401 = status && (*status == 401 || *status == 403);
  if (kind == "authentication_failed" || st401 || has("not logged in") || has("please run /login") ||
      has("invalid api key") || has("authentication") || has("unauthorized") || has("oauth"))
    return kMsgNotLoggedIn;
  if (kind == "rate_limit" || (status && *status == 429) || has("rate limit") || has("usage limit")) return kMsgRateLimit;
  if (kind == "billing_error" || (status && *status == 402)) return kMsgBilling;
  if (kind == "server_error" || (status && *status >= 500)) return kMsgServer;
  return kMsgGeneric;
}

}  // namespace max::brain
