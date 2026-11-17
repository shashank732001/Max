#include "ask/lan.hpp"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>

#include <algorithm>
#include <format>

namespace max::ask {

namespace {
uint32_t mask_of(int bits) { return bits <= 0 ? 0u : (bits >= 32 ? 0xFFFFFFFFu : ~(0xFFFFFFFFu >> bits)); }

// 1-3 decimal digits, no leading zero (except "0" itself), at most `max`.
std::optional<unsigned long> parse_uint(std::string_view s, unsigned long max) {
  if (s.empty() || s.size() > 3) return std::nullopt;
  if (s.size() > 1 && s[0] == '0') return std::nullopt;
  unsigned long v = 0;
  for (char c : s) {
    if (c < '0' || c > '9') return std::nullopt;
    v = v * 10 + static_cast<unsigned long>(c - '0');
  }
  if (v > max) return std::nullopt;
  return v;
}
}  // namespace

std::optional<uint32_t> parse_ipv4(std::string_view s) {
  uint32_t ip = 0;
  for (int i = 0; i < 4; ++i) {
    const size_t dot = s.find('.');
    if ((i < 3) != (dot != std::string_view::npos)) return std::nullopt;
    const auto v = parse_uint(s.substr(0, dot), 255);
    if (!v) return std::nullopt;
    ip = (ip << 8) | static_cast<uint32_t>(*v);
    if (i < 3) s.remove_prefix(dot + 1);
  }
  return ip;
}

std::string format_ipv4(uint32_t ip) { return std::format("{}.{}.{}.{}", ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255, ip & 255); }

bool Cidr::contains(uint32_t ip) const { return (ip & mask_of(bits)) == net; }

std::optional<Cidr> parse_cidr(std::string_view s) {
  Cidr c;
  const size_t slash = s.find('/');
  const auto ip = parse_ipv4(s.substr(0, slash));
  if (!ip) return std::nullopt;
  if (slash != std::string_view::npos) {
    const auto n = parse_uint(s.substr(slash + 1), 32);
    if (!n) return std::nullopt;
    c.bits = static_cast<int>(*n);
  }
  c.net = *ip & mask_of(c.bits);
  return c;
}

std::string format_cidr(const Cidr& c) { return c.bits == 32 ? format_ipv4(c.net) : std::format("{}/{}", format_ipv4(c.net), c.bits); }

bool is_private_ipv4(uint32_t ip) {
  return (ip >> 24) == 10 || (ip >> 20) == ((172u << 4) | 1u) || (ip >> 16) == ((192u << 8) | 168u);
}

bool is_loopback_ipv4(uint32_t ip) { return (ip >> 24) == 127; }

bool lan_peer_allowed(uint32_t peer, const std::vector<Cidr>& allow, bool loopback_ok) {
  if (!is_private_ipv4(peer) && !(loopback_ok && is_loopback_ipv4(peer))) return false;
  return std::any_of(allow.begin(), allow.end(), [&](const Cidr& c) { return c.contains(peer); });
}

std::vector<Cidr> same_subnet24(const std::vector<uint32_t>& ips) {
  std::vector<Cidr> out;
  for (uint32_t ip : ips) {
    const Cidr c{ip & mask_of(24), 24};
    if (std::none_of(out.begin(), out.end(), [&](const Cidr& o) { return o.net == c.net; })) out.push_back(c);
  }
  return out;
}

std::vector<uint32_t> local_private_ipv4s() {
  std::vector<uint32_t> out;
  ULONG size = 16 * 1024;
  std::vector<char> buf;
  ULONG rc = ERROR_BUFFER_OVERFLOW;
  const ULONG flags = GAA_FLAG_INCLUDE_GATEWAYS | GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
  for (int tries = 0; tries < 3 && rc == ERROR_BUFFER_OVERFLOW; ++tries) {
    buf.assign(size, 0);
    rc = GetAdaptersAddresses(AF_INET, flags, nullptr, reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data()), &size);
  }
  if (rc != NO_ERROR) return out;
  for (auto* a = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data()); a; a = a->Next) {
    if (a->OperStatus != IfOperStatusUp || (a->IfType != IF_TYPE_IEEE80211 && a->IfType != IF_TYPE_ETHERNET_CSMACD)) continue;
    if (!a->FirstGatewayAddress) continue;  // not the connection to the network (skips virtual switches without a router)
    for (auto* u = a->FirstUnicastAddress; u; u = u->Next) {
      if (!u->Address.lpSockaddr || u->Address.lpSockaddr->sa_family != AF_INET) continue;
      const uint32_t ip = ntohl(reinterpret_cast<sockaddr_in*>(u->Address.lpSockaddr)->sin_addr.s_addr);
      if (is_private_ipv4(ip) && std::find(out.begin(), out.end(), ip) == out.end()) out.push_back(ip);
    }
  }
  return out;
}

LanAllow parse_lan_allow(const std::vector<std::string>& raw) {
  LanAllow a;
  for (const auto& s : raw) {
    if (const auto c = parse_cidr(s)) a.entries.push_back(*c);
    else a.invalid.push_back(s);
  }
  return a;
}

std::string describe_lan_allow(const LanAllow& a, const std::vector<uint32_t>& local_ips) {
  std::string out;
  if (a.entries.empty()) {
    const auto subnets = same_subnet24(local_ips);
    if (subnets.empty()) return "nobody for now (no active private Wi-Fi/Ethernet address; the default is this PC's /24)";
    out = "the same /24 as this PC (";
    for (size_t i = 0; i < subnets.size(); ++i) out += (i ? ", " : "") + format_cidr(subnets[i]);
    return out + ")";
  }
  for (size_t i = 0; i < a.entries.size(); ++i) out += (i ? ", " : "") + format_cidr(a.entries[i]);
  return out + " (private addresses only)";
}

bool RateLimiter::allow(uint32_t ip, double now_s) {
  std::lock_guard lk(mu_);
  auto prune = [&](std::vector<double>& v) {
    v.erase(std::remove_if(v.begin(), v.end(), [&](double t) { return now_s - t >= window_s_; }), v.end());
  };
  if (hits_.size() >= max_clients_ && !hits_.count(ip)) {
    for (auto it = hits_.begin(); it != hits_.end();) {
      prune(it->second);
      it = it->second.empty() ? hits_.erase(it) : std::next(it);
    }
    if (hits_.size() >= max_clients_) return false;  // table full of active clients: refuse new ones rather than grow
  }
  auto& v = hits_[ip];
  prune(v);
  if (static_cast<int>(v.size()) >= max_hits_) return false;
  v.push_back(now_s);
  return true;
}

}  // namespace max::ask
