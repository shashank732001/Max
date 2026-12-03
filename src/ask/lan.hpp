// maxask: the pure policy of the Wi-Fi (LAN) ask listener: IPv4 / CIDR parsing, the private-range rule, the peer
// allowlist, a per-client rate limiter and the active local subnets.  No sockets, no TLS here.
#pragma once
#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace max::ask {

/// "a.b.c.d" (four decimal numbers 0-255, no leading zeros, nothing else) -> host-order address.
std::optional<uint32_t> parse_ipv4(std::string_view s);
std::string format_ipv4(uint32_t ip);

struct Cidr {
  uint32_t net = 0;  // host order, already masked
  int bits = 32;     // 0..32
  bool contains(uint32_t ip) const;
};
/// "a.b.c.d" (= /32) or "a.b.c.d/n" (n 0-32).  Host bits are cleared.  Nullopt for anything else.
std::optional<Cidr> parse_cidr(std::string_view s);
std::string format_cidr(const Cidr& c);

/// RFC 1918 only: 10/8, 172.16/12, 192.168/16.  (Loopback, link-local, CGNAT and public addresses are not private here.)
bool is_private_ipv4(uint32_t ip);
bool is_loopback_ipv4(uint32_t ip);
/// 100.64.0.0/10 (CGNAT, which Tailscale uses for its addresses).  Not private in the RFC 1918 sense.
bool is_tailscale_ipv4(uint32_t ip);

/// May `peer` connect?  Always requires a private address (RFC 1918) and a match in `allow`.  `loopback_ok` (tests only)
/// additionally lets 127.0.0.0/8 through when it is listed.  `tailscale_ok` (the [phone] tailscale flag) lets 100.64.0.0/10 in as well
/// (and nothing else beyond the rule above).
bool lan_peer_allowed(uint32_t peer, const std::vector<Cidr>& allow, bool loopback_ok = false, bool tailscale_ok = false);

/// The same /24 as each given address.
std::vector<Cidr> same_subnet24(const std::vector<uint32_t>& ips);

/// Private IPv4 addresses of the active Wi-Fi / Ethernet adapters (up, with a default gateway).  Empty when offline.
std::vector<uint32_t> local_private_ipv4s();

/// This PC's addresses in 100.64.0.0/10 on adapters that are up (Tailscale's).  Empty when Tailscale is not connected.
std::vector<uint32_t> local_tailscale_ipv4s();

/// Parsed [ask] lan_allow: valid entries and the strings that could not be parsed.
struct LanAllow {
  std::vector<Cidr> entries;
  std::vector<std::string> invalid;
  /// Set, but nothing in it parses: stay off rather than fall back to the automatic /24 (fail closed on a typo).
  bool unusable() const { return entries.empty() && !invalid.empty(); }
};
LanAllow parse_lan_allow(const std::vector<std::string>& raw);

/// What the owner sees in `max.exe --check` / the log: the explicit list, or "the same /24 as <this PC's subnets>".
std::string describe_lan_allow(const LanAllow& a, const std::vector<uint32_t>& local_ips);

/// At most `max_hits` per client address within `window_s` seconds (all requests count, good or bad).  Thread safe.
class RateLimiter {
 public:
  RateLimiter(int max_hits, double window_s, size_t max_clients = 256) : max_hits_(max_hits), window_s_(window_s), max_clients_(max_clients) {}
  /// True when this hit is within the limit (and counts it).  `now_s` is any monotonic clock in seconds.
  bool allow(uint32_t ip, double now_s);

 private:
  int max_hits_;
  double window_s_;
  size_t max_clients_;
  std::mutex mu_;
  std::map<uint32_t, std::vector<double>> hits_;
};

}  // namespace max::ask
