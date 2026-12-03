// The Wi-Fi ask listener's pure parts: IPv4 / CIDR parsing, the private-range rule, the allowlist, the per-client rate limit
// and the [ask] lan keys.
#include <doctest/doctest.h>

#include "ask/endpoint.hpp"
#include "ask/lan.hpp"
#include "core/config.hpp"

using namespace max::ask;

namespace {
uint32_t ip(const char* s) { return parse_ipv4(s).value(); }
}  // namespace

TEST_CASE("lan: IPv4 parsing is strict") {
  CHECK(parse_ipv4("192.168.1.20") == 0xC0A80114u);
  CHECK(parse_ipv4("0.0.0.0") == 0u);
  CHECK(parse_ipv4("255.255.255.255") == 0xFFFFFFFFu);
  for (const char* bad : {"", "1.2.3", "1.2.3.4.5", "1.2.3.256", "01.2.3.4", "1.2.3.-4", "a.b.c.d", " 1.2.3.4", "1.2.3.4 ", "1..3.4", "1.2.3.4/24", "::1", "1.2.3.0x4"})
    CHECK_MESSAGE(!parse_ipv4(bad), bad);
  CHECK(format_ipv4(0xC0A80114u) == "192.168.1.20");
}

TEST_CASE("lan: CIDR parsing clears host bits and rejects junk") {
  auto c = parse_cidr("192.168.1.77/24");
  REQUIRE(c);
  CHECK(format_cidr(*c) == "192.168.1.0/24");
  CHECK(c->contains(ip("192.168.1.1")));
  CHECK(c->contains(ip("192.168.1.255")));
  CHECK(!c->contains(ip("192.168.2.1")));
  auto one = parse_cidr("10.0.0.5");
  REQUIRE(one);
  CHECK(one->bits == 32);
  CHECK(one->contains(ip("10.0.0.5")));
  CHECK(!one->contains(ip("10.0.0.6")));
  CHECK(parse_cidr("10.0.0.0/8")->contains(ip("10.255.255.255")));
  CHECK(parse_cidr("0.0.0.0/0")->contains(ip("8.8.8.8")));
  CHECK(format_cidr(*parse_cidr("172.16.5.9/12")) == "172.16.0.0/12");
  for (const char* bad : {"", "10.0.0.0/", "10.0.0.0/33", "10.0.0.0/-1", "10.0.0.0/8/8", "10.0.0.0/ 8", "10.0.0.0/08", "/24", "10.0.0/24", "x/24"})
    CHECK_MESSAGE(!parse_cidr(bad), bad);
}

TEST_CASE("lan: only RFC 1918 addresses are private") {
  for (const char* p : {"10.0.0.1", "10.255.255.255", "172.16.0.1", "172.31.255.255", "192.168.0.1", "192.168.255.254"})
    CHECK_MESSAGE(is_private_ipv4(ip(p)), p);
  for (const char* n : {"9.255.255.255", "11.0.0.0", "172.15.255.255", "172.32.0.0", "192.167.255.255", "192.169.0.0", "8.8.8.8", "127.0.0.1",
                        "169.254.1.1", "100.64.0.1", "0.0.0.0", "255.255.255.255", "1.1.1.1", "224.0.0.1"})
    CHECK_MESSAGE(!is_private_ipv4(ip(n)), n);
}

TEST_CASE("lan: 100.64.0.0/10 (Tailscale) is let in only with the flag, and nothing else public is") {
  const std::vector<Cidr> allow = {*parse_cidr("192.168.1.0/24")};
  for (const char* p : {"100.64.0.0", "100.100.1.2", "100.127.255.255"}) {
    CHECK_MESSAGE(is_tailscale_ipv4(ip(p)), p);
    CHECK_MESSAGE(!lan_peer_allowed(ip(p), allow), p);
    CHECK_MESSAGE(lan_peer_allowed(ip(p), allow, false, true), p);
    CHECK_MESSAGE(lan_peer_allowed(ip(p), {}, false, true), p);  // in addition to the allowlist, not through it
  }
  for (const char* p : {"100.63.255.255", "100.128.0.1", "8.8.8.8", "169.254.1.1", "127.0.0.1"}) {
    CHECK_MESSAGE(!is_tailscale_ipv4(ip(p)), p);
    CHECK_MESSAGE(!lan_peer_allowed(ip(p), allow, false, true), p);
    CHECK_MESSAGE(!lan_peer_allowed(ip(p), {*parse_cidr("0.0.0.0/0")}, false, true), p);
  }
  CHECK(lan_peer_allowed(ip("192.168.1.9"), allow, false, true));   // the normal rule still works
  CHECK(!lan_peer_allowed(ip("192.168.2.9"), allow, false, true));  // and still limits
}

TEST_CASE("lan: a peer needs a private address AND an allowlist entry") {
  const std::vector<Cidr> allow = {*parse_cidr("192.168.1.0/24"), *parse_cidr("10.1.2.3")};
  CHECK(lan_peer_allowed(ip("192.168.1.50"), allow));
  CHECK(lan_peer_allowed(ip("10.1.2.3"), allow));
  CHECK(!lan_peer_allowed(ip("10.1.2.4"), allow));
  CHECK(!lan_peer_allowed(ip("192.168.2.50"), allow));
  CHECK(!lan_peer_allowed(ip("192.168.1.50"), {}));  // an empty list admits nobody
  // listing a public range or everything never lets a public address in
  const std::vector<Cidr> wide = {*parse_cidr("0.0.0.0/0")};
  CHECK(!lan_peer_allowed(ip("8.8.8.8"), wide));
  CHECK(!lan_peer_allowed(ip("169.254.9.9"), wide));
  CHECK(!lan_peer_allowed(ip("100.64.1.1"), wide));
  CHECK(!lan_peer_allowed(ip("127.0.0.1"), wide));
  CHECK(lan_peer_allowed(ip("172.20.1.1"), wide));
  const std::vector<Cidr> pub = {*parse_cidr("8.8.8.0/24")};
  CHECK(!lan_peer_allowed(ip("8.8.8.8"), pub));
  // loopback only with the test switch
  const std::vector<Cidr> lo = {*parse_cidr("127.0.0.0/8")};
  CHECK(!lan_peer_allowed(ip("127.0.0.1"), lo));
  CHECK(lan_peer_allowed(ip("127.0.0.1"), lo, true));
  CHECK(!lan_peer_allowed(ip("8.8.8.8"), wide, true));
}

TEST_CASE("lan: default allowlist is the /24 of each active address") {
  const auto s = same_subnet24({ip("192.168.1.20"), ip("192.168.1.99"), ip("10.0.5.7")});
  REQUIRE(s.size() == 2);
  CHECK(format_cidr(s[0]) == "192.168.1.0/24");
  CHECK(format_cidr(s[1]) == "10.0.5.0/24");
  CHECK(same_subnet24({}).empty());
  const LanAllow none;
  CHECK(describe_lan_allow(none, {ip("192.168.1.20")}) == "the same /24 as this PC (192.168.1.0/24)");
  CHECK(describe_lan_allow(none, {}).find("nobody") == 0);
  CHECK(describe_lan_allow(parse_lan_allow({"10.0.0.0/8", "192.168.1.5"}), {}) == "10.0.0.0/8, 192.168.1.5 (private addresses only)");
  for (uint32_t a : local_private_ipv4s()) CHECK(is_private_ipv4(a));
}

TEST_CASE("lan: lan_allow keeps valid entries and reports the rest") {
  const LanAllow a = parse_lan_allow({"192.168.1.0/24", "nonsense", "10.0.0.9", "300.1.1.1"});
  CHECK(a.entries.size() == 2);
  REQUIRE(a.invalid.size() == 2);
  CHECK(a.invalid[0] == "nonsense");
  CHECK(a.invalid[1] == "300.1.1.1");
}

TEST_CASE("lan: rate limiter counts per client within the window") {
  RateLimiter r(3, 10.0, 4);
  const uint32_t a = ip("192.168.1.2"), b = ip("192.168.1.3");
  CHECK(r.allow(a, 0));
  CHECK(r.allow(a, 1));
  CHECK(r.allow(a, 2));
  CHECK(!r.allow(a, 3));
  CHECK(r.allow(b, 3));    // another client is not affected
  CHECK(!r.allow(a, 9.9));  // still inside the window of the first hit
  CHECK(r.allow(a, 10.5));  // the first hit has expired
  // the table is bounded: when full of active clients, a new one is refused rather than growing it
  RateLimiter small(5, 100.0, 2);
  CHECK(small.allow(1, 0));
  CHECK(small.allow(2, 0));
  CHECK(!small.allow(3, 1));
  CHECK(small.allow(3, 101));  // the old entries expired
}

TEST_CASE("lan: [ask] config keys, defaults and ill-typed values") {
  using max::toml_to_json;
  AskConfig d = AskConfig::from_config(max::config_defaults());
  CHECK(!d.lan);
  CHECK(d.lan_port == 8778);
  CHECK(d.lan_allow.empty());
  CHECK(!d.enabled);
  CHECK(d.port == 8777);

  AskConfig c = AskConfig::from_config(toml_to_json("[ask]\nenabled = true\nlan = true\nlan_port = 9000\nlan_allow = [\"192.168.1.0/24\", \"10.0.0.7\"]\n"));
  CHECK(c.lan);
  CHECK(c.lan_port == 9000);
  CHECK(c.lan_allow == std::vector<std::string>{"192.168.1.0/24", "10.0.0.7"});
  CHECK(c.lan_port_valid());
  CHECK(c.port == 8777);

  AskConfig e = AskConfig::from_config(toml_to_json("[ask]\nlan = true\nlan_allow = []\n"));
  CHECK(e.lan);
  CHECK(e.lan_allow.empty());

  AskConfig bad = AskConfig::from_config(toml_to_json("[ask]\nlan = \"yes\"\nlan_port = \"x\"\nlan_allow = \"10.0.0.0/8\"\n"));
  CHECK(!bad.lan);
  CHECK(bad.lan_port == 8778);
  CHECK(bad.lan_allow == std::vector<std::string>{"10.0.0.0/8"});  // a single string is taken as one entry, never dropped

  AskConfig mixed = AskConfig::from_config(toml_to_json("[ask]\nlan_allow = [\"10.0.0.1\", 5, true]\n"));
  CHECK(mixed.lan_allow == std::vector<std::string>{"10.0.0.1", "5", "true"});  // kept, then reported as invalid
  CHECK(parse_lan_allow(mixed.lan_allow).invalid.size() == 2);

  // A lan_allow with nothing usable fails closed (the listener stays off) instead of becoming the automatic /24.
  for (const char* toml : {"[ask]\nlan_allow = [\"192.168.1.5 \"]\n", "[ask]\nlan_allow = [5]\n", "[ask]\nlan_allow = 7\n", "[ask]\nlan_allow = \"nonsense\"\n"}) {
    const AskConfig t = AskConfig::from_config(toml_to_json(toml));
    CHECK_MESSAGE(!t.lan_allow.empty(), toml);
    CHECK_MESSAGE(parse_lan_allow(t.lan_allow).unusable(), toml);
  }
  CHECK(!parse_lan_allow({}).unusable());  // empty = the documented automatic /24
  CHECK(!parse_lan_allow({"bad", "10.0.0.1"}).unusable());

  CHECK(!AskConfig::from_config(toml_to_json("[ask]\nlan_port = 0\n")).lan_port_valid());
  CHECK(!AskConfig::from_config(toml_to_json("[ask]\nlan_port = 70000\n")).lan_port_valid());
  CHECK(!AskConfig::from_config(toml_to_json("[ask]\nport = 8888\nlan_port = 8888\n")).lan_port_valid());  // must differ from port
}
