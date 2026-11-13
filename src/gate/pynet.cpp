// maxgate: ntpath, ipaddress, urllib.parse (urlsplit / unquote) and float repr, ported from CPython 3.13.
#include <charconv>
#include <cmath>
#include <cstring>

#include "gate/pylib.hpp"

namespace max::gate::py {

// ---------------------------------------------------------------- ntpath
namespace ntpath {

Root splitroot(std::string_view p) {
  std::string normp = replace(p, "/", "\\");
  auto sub = [&](std::string_view s, size_t a, size_t b) { return slice(s, static_cast<long long>(a), static_cast<long long>(b)); };
  std::u32string np = decode(normp), up = decode(p);
  auto u8 = [](const std::u32string& s, size_t a, size_t b) {
    a = std::min(a, s.size()); b = std::min(b, s.size());
    return b > a ? encode(std::u32string_view(s).substr(a, b - a)) : std::string();
  };
  (void)sub;
  if (!np.empty() && np[0] == U'\\') {
    if (np.size() > 1 && np[1] == U'\\') {
      size_t start = 2;
      if (np.size() >= 8 && upper(u8(np, 0, 8)) == "\\\\?\\UNC\\") start = 8;
      size_t index = np.find(U'\\', start);
      if (index == std::u32string::npos) return {std::string(p), "", ""};
      size_t index2 = np.find(U'\\', index + 1);
      if (index2 == std::u32string::npos) return {std::string(p), "", ""};
      return {u8(up, 0, index2), u8(up, index2, index2 + 1), u8(up, index2 + 1, up.size())};
    }
    return {"", u8(up, 0, 1), u8(up, 1, up.size())};
  }
  if (np.size() > 1 && np[1] == U':') {
    if (np.size() > 2 && np[2] == U'\\') return {u8(up, 0, 2), u8(up, 2, 3), u8(up, 3, up.size())};
    return {u8(up, 0, 2), "", u8(up, 2, up.size())};
  }
  return {"", "", std::string(p)};
}

std::pair<std::string, std::string> splitdrive(std::string_view p) {
  Root r = splitroot(p);
  return {r.drive, r.root + r.tail};
}

std::string normpath(std::string_view path) {
  std::string p = replace(path, "/", "\\");
  Root r = splitroot(p);
  std::string prefix = r.drive + r.root;
  // ntpath.normpath as one linear pass with a stack.  CPython's loop deletes from the middle of a list (quadratic on 100,000
  // components: tens of seconds, and outside the gate's regex-only time budget).  Same result for every input.
  std::vector<std::string> comps;
  for (std::string& c : split(r.tail, "\\")) {
    if (c.empty() || c == ".") continue;
    if (c == "..") {
      if (!comps.empty() && comps.back() != "..") comps.pop_back();
      else if (comps.empty() && !r.root.empty()) continue;
      else comps.push_back(std::move(c));
    } else {
      comps.push_back(std::move(c));
    }
  }
  if (prefix.empty() && comps.empty()) comps.push_back(".");
  return prefix + py::join(comps, "\\");
}

std::string join(std::string_view path, std::string_view p) {
  Root res = splitroot(path);
  Root pr = splitroot(p);
  auto is_sep = [](std::string_view s) { return !s.empty() && (s.back() == '\\' || s.back() == '/'); };
  if (!pr.root.empty()) {
    if (!pr.drive.empty() || res.drive.empty()) res.drive = pr.drive;
    res.root = pr.root;
    res.tail = pr.tail;
  } else {
    bool replaced = false;
    if (!pr.drive.empty() && pr.drive != res.drive) {
      if (lower(pr.drive) != lower(res.drive)) {
        res.drive = pr.drive; res.root = pr.root; res.tail = pr.tail;
        replaced = true;
      } else {
        res.drive = pr.drive;
      }
    }
    if (!replaced) {
      if (!res.tail.empty() && !is_sep(res.tail)) res.tail += "\\";
      res.tail += pr.tail;
    }
  }
  if (!res.tail.empty() && res.root.empty() && !res.drive.empty()) {
    char last = res.drive.back();
    if (last != ':' && last != '\\' && last != '/') return res.drive + "\\" + res.tail;
  }
  return res.drive + res.root + res.tail;
}

std::string dirname(std::string_view p) {
  Root r = splitroot(p);
  std::u32string t = decode(r.tail);
  size_t i = t.size();
  while (i && t[i - 1] != U'\\' && t[i - 1] != U'/') --i;
  std::string head = encode(std::u32string_view(t).substr(0, i));
  return r.drive + r.root + rstrip_chars(head, "\\/");
}

}  // namespace ntpath

// ---------------------------------------------------------------- ipaddress
namespace {

bool ascii_digit(char c) { return c >= '0' && c <= '9'; }

std::optional<IpAddress> parse_v4(std::string_view s) {
  if (s.empty() || s.find('/') != std::string_view::npos) return std::nullopt;
  std::vector<std::string> octets = split(s, ".");
  if (octets.size() != 4) return std::nullopt;
  IpAddress a;
  a.version = 4;
  for (size_t i = 0; i < 4; ++i) {
    const std::string& o = octets[i];
    if (o.empty() || o.size() > 3) return std::nullopt;
    for (char c : o) if (!ascii_digit(c)) return std::nullopt;
    if (o != "0" && o[0] == '0') return std::nullopt;
    int v = std::stoi(o);
    if (v > 255) return std::nullopt;
    a.bytes[i] = static_cast<uint8_t>(v);
  }
  return a;
}

std::optional<IpAddress> parse_v6(std::string_view in) {
  if (in.empty()) return std::nullopt;
  std::string_view addr = in;
  size_t pct = in.find('%');
  if (pct != std::string_view::npos) {
    std::string_view scope = in.substr(pct + 1);
    if (scope.empty() || scope.find('%') != std::string_view::npos) return std::nullopt;
    addr = in.substr(0, pct);
  }
  if (addr.find('/') != std::string_view::npos) return std::nullopt;
  std::vector<std::string> parts = split(addr, ":");
  if (parts.size() < 3) return std::nullopt;
  if (parts.back().find('.') != std::string::npos) {
    auto v4 = parse_v4(parts.back());
    if (!v4) return std::nullopt;
    char buf[16];
    std::snprintf(buf, sizeof buf, "%x", (v4->bytes[0] << 8) | v4->bytes[1]);
    std::string hi = buf;
    std::snprintf(buf, sizeof buf, "%x", (v4->bytes[2] << 8) | v4->bytes[3]);
    parts.back() = hi;
    parts.push_back(buf);
  }
  if (parts.size() > 9) return std::nullopt;
  int skip_index = -1;
  for (size_t i = 1; i + 1 < parts.size(); ++i) {
    if (parts[i].empty()) {
      if (skip_index >= 0) return std::nullopt;
      skip_index = static_cast<int>(i);
    }
  }
  size_t parts_hi, parts_lo, parts_skipped;
  if (skip_index >= 0) {
    parts_hi = static_cast<size_t>(skip_index);
    parts_lo = parts.size() - static_cast<size_t>(skip_index) - 1;
    if (parts[0].empty()) { if (parts_hi == 0) return std::nullopt; --parts_hi; if (parts_hi) return std::nullopt; }
    if (parts.back().empty()) { if (parts_lo == 0) return std::nullopt; --parts_lo; if (parts_lo) return std::nullopt; }
    if (parts_hi + parts_lo > 7) return std::nullopt;
    parts_skipped = 8 - (parts_hi + parts_lo);
    if (parts_skipped < 1) return std::nullopt;
  } else {
    if (parts.size() != 8) return std::nullopt;
    if (parts[0].empty() || parts.back().empty()) return std::nullopt;
    parts_hi = parts.size();
    parts_lo = 0;
    parts_skipped = 0;
  }
  auto hextet = [](const std::string& h, uint16_t& out) {
    if (h.empty() || h.size() > 4) return false;
    unsigned v = 0;
    for (char c : h) {
      int d = (c >= '0' && c <= '9') ? c - '0' : (c >= 'a' && c <= 'f') ? c - 'a' + 10 : (c >= 'A' && c <= 'F') ? c - 'A' + 10 : -1;
      if (d < 0) return false;
      v = v * 16 + static_cast<unsigned>(d);
    }
    out = static_cast<uint16_t>(v);
    return true;
  };
  IpAddress a;
  a.version = 6;
  size_t pos = 0;
  for (size_t i = 0; i < parts_hi; ++i) {
    uint16_t v;
    if (!hextet(parts[i], v)) return std::nullopt;
    a.bytes[pos++] = static_cast<uint8_t>(v >> 8);
    a.bytes[pos++] = static_cast<uint8_t>(v & 0xFF);
  }
  pos += parts_skipped * 2;
  for (size_t i = parts.size() - parts_lo; i < parts.size(); ++i) {
    uint16_t v;
    if (!hextet(parts[i], v)) return std::nullopt;
    a.bytes[pos++] = static_cast<uint8_t>(v >> 8);
    a.bytes[pos++] = static_cast<uint8_t>(v & 0xFF);
  }
  return a;
}

}  // namespace

std::optional<IpAddress> ip_address(std::string_view s) {
  if (auto v4 = parse_v4(s)) return v4;
  return parse_v6(s);
}

bool ip_in_network(const IpAddress& a, std::string_view cidr) {
  size_t slash = cidr.find('/');
  auto net = ip_address(cidr.substr(0, slash));
  int bits = std::stoi(std::string(cidr.substr(slash + 1)));
  if (!net || net->version != a.version) return false;
  for (int i = 0; i < bits; ++i)
    if (((a.bytes[i / 8] >> (7 - i % 8)) & 1) != ((net->bytes[i / 8] >> (7 - i % 8)) & 1)) return false;
  return true;
}

// ---------------------------------------------------------------- urllib.parse
std::optional<std::string> SplitResult::hostname() const {
  std::string_view nl = netloc;
  size_t at = nl.rfind('@');
  std::string_view hostinfo = at == std::string_view::npos ? nl : nl.substr(at + 1);
  std::string hostname;
  size_t br = hostinfo.find('[');
  if (br != std::string_view::npos) {
    std::string_view bracketed = hostinfo.substr(br + 1);
    size_t cl = bracketed.find(']');
    hostname = std::string(cl == std::string_view::npos ? bracketed : bracketed.substr(0, cl));
  } else {
    size_t col = hostinfo.find(':');
    hostname = std::string(col == std::string_view::npos ? hostinfo : hostinfo.substr(0, col));
  }
  if (hostname.empty()) return std::nullopt;
  size_t pct = hostname.find('%');
  if (pct == std::string::npos) return lower(hostname);
  return lower(hostname.substr(0, pct)) + hostname.substr(pct);
}

namespace {

void check_bracketed_host(const std::string& host) {
  if (starts_with(host, "v")) {
    // re.match(r"\Av[a-fA-F0-9]+\..+\Z", hostname)
    size_t i = 1;
    while (i < host.size() && std::strchr("0123456789abcdefABCDEF", host[i]) && host[i] != '\0') ++i;
    if (i == 1 || i >= host.size() || host[i] != '.' || i + 1 >= host.size() || host.find('\n', i + 1) != std::string::npos)
      throw ValueError("IPvFuture address is invalid");
    return;
  }
  auto ip = ip_address(host);
  if (!ip) throw ValueError("invalid ip");
  if (ip->version == 4) throw ValueError("An IPv4 address cannot be in brackets");
}

// CPython 3.13.7 urllib.parse._check_bracketed_netloc: mirrors NetlocResultMixins._hostinfo() (only the part after the last '@').
void check_bracketed_netloc(const std::string& netloc) {
  size_t at = netloc.rfind('@');
  std::string hp = at == std::string::npos ? netloc : netloc.substr(at + 1);
  size_t ob = hp.find('[');
  std::string hostname;
  if (ob != std::string::npos) {
    if (ob > 0) throw ValueError("Invalid IPv6 URL");
    std::string bracketed = hp.substr(ob + 1);
    size_t cl = bracketed.find(']');
    hostname = bracketed.substr(0, cl);
    std::string port = cl == std::string::npos ? std::string() : bracketed.substr(cl + 1);
    if (!port.empty() && port[0] != ':') throw ValueError("Invalid IPv6 URL");
  } else {
    hostname = hp.substr(0, hp.find(':'));
  }
  check_bracketed_host(hostname);
}

void checknetloc(const std::string& netloc) {
  if (netloc.empty() || is_ascii(netloc)) return;
  std::string n = replace(replace(replace(replace(netloc, "@", ""), ":", ""), "#", ""), "?", "");
  std::string n2 = nfkc(n);
  if (n == n2) return;
  for (char c : std::string("/?#@:")) if (n2.find(c) != std::string::npos) throw ValueError("netloc contains invalid characters under NFKC normalization");
}

}  // namespace

SplitResult urlsplit(std::string_view in) {
  std::u32string u = decode(in);
  size_t lead = 0;
  while (lead < u.size() && (u[lead] <= 0x20)) ++lead;  // _WHATWG_C0_CONTROL_OR_SPACE
  std::string url = encode(std::u32string_view(u).substr(lead));
  for (const char* b : {"\t", "\r", "\n"}) url = replace(url, b, "");
  SplitResult r;
  std::u32string uu = decode(url);
  size_t colon = uu.find(U':');
  if (colon != std::u32string::npos && colon > 0 && uu[0] < 0x80 && ((uu[0] >= 'a' && uu[0] <= 'z') || (uu[0] >= 'A' && uu[0] <= 'Z'))) {
    bool ok = true;
    for (size_t k = 0; k < colon; ++k) {
      char32_t c = uu[k];
      if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '+' || c == '-' || c == '.')) { ok = false; break; }
    }
    if (ok) {
      r.scheme = lower(encode(std::u32string_view(uu).substr(0, colon)));
      url = encode(std::u32string_view(uu).substr(colon + 1));
    }
  }
  if (starts_with(url, "//")) {
    size_t delim = url.size();
    for (char c : std::string("/?#")) { size_t w = url.find(c, 2); if (w != std::string::npos) delim = std::min(delim, w); }
    r.netloc = url.substr(2, delim - 2);
    url = url.substr(delim);
    bool ob = r.netloc.find('[') != std::string::npos, cb = r.netloc.find(']') != std::string::npos;
    if (ob != cb) throw ValueError("Invalid IPv6 URL");
    if (ob && cb) check_bracketed_netloc(r.netloc);
  }
  size_t hash = url.find('#');
  if (hash != std::string::npos) { r.fragment = url.substr(hash + 1); url = url.substr(0, hash); }
  size_t q = url.find('?');
  if (q != std::string::npos) { r.query = url.substr(q + 1); url = url.substr(0, q); }
  checknetloc(r.netloc);
  r.path = url;
  return r;
}

std::string unquote(std::string_view s) {
  if (s.find('%') == std::string_view::npos) return std::string(s);
  // Split into ASCII runs (percent-decoded then UTF-8 decoded with "replace") and the rest.
  std::string out;
  size_t i = 0;
  auto hexv = [](char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; };
  while (i < s.size()) {
    if (static_cast<unsigned char>(s[i]) >= 0x80) {  // non-ASCII run: kept as is
      size_t j = i;
      while (j < s.size() && static_cast<unsigned char>(s[j]) >= 0x80) ++j;
      out.append(s.substr(i, j - i));
      i = j;
      continue;
    }
    size_t j = i;
    while (j < s.size() && static_cast<unsigned char>(s[j]) < 0x80) ++j;
    std::string bytes;  // unquote_to_bytes of the ASCII run
    for (size_t k = i; k < j;) {
      if (s[k] == '%' && k + 2 < j && hexv(s[k + 1]) >= 0 && hexv(s[k + 2]) >= 0) {
        bytes.push_back(static_cast<char>(hexv(s[k + 1]) * 16 + hexv(s[k + 2])));
        k += 3;
      } else {
        bytes.push_back(s[k]);
        ++k;
      }
    }
    // bytes.decode("utf-8", "replace")
    size_t b = 0, n = bytes.size();
    while (b < n) {
      unsigned char c = static_cast<unsigned char>(bytes[b]);
      if (c < 0x80) { out.push_back(static_cast<char>(c)); ++b; continue; }
      size_t need = 0;
      unsigned char lo = 0x80, hi = 0xBF;
      if (c >= 0xC2 && c <= 0xDF) need = 1;
      else if (c == 0xE0) { need = 2; lo = 0xA0; }
      else if (c >= 0xE1 && c <= 0xEC) need = 2;
      else if (c == 0xED) { need = 2; hi = 0x9F; }
      else if (c >= 0xEE && c <= 0xEF) need = 2;
      else if (c == 0xF0) { need = 3; lo = 0x90; }
      else if (c >= 0xF1 && c <= 0xF3) need = 3;
      else if (c == 0xF4) { need = 3; hi = 0x8F; }
      if (need == 0) { out += "\xEF\xBF\xBD"; ++b; continue; }
      size_t k = 1;
      bool ok = true;
      for (; k <= need; ++k) {
        if (b + k >= n) { ok = false; break; }
        unsigned char cc = static_cast<unsigned char>(bytes[b + k]);
        unsigned char l = k == 1 ? lo : 0x80, h = k == 1 ? hi : 0xBF;
        if (cc < l || cc > h) { ok = false; break; }
      }
      if (ok) { out.append(bytes, b, need + 1); b += need + 1; }
      else { out += "\xEF\xBF\xBD"; b += k; }
    }
    i = j;
  }
  return out;
}

// ---------------------------------------------------------------- float repr
std::string json_float_repr(double d) {
  if (std::isnan(d)) return "NaN";
  if (std::isinf(d)) return d < 0 ? "-Infinity" : "Infinity";
  if (d == 0) return std::signbit(d) ? "-0.0" : "0.0";
  char buf[64];
  auto res = std::to_chars(buf, buf + sizeof buf, d, std::chars_format::scientific);
  std::string sci(buf, res.ptr);  // like -1.2345e+22
  bool neg = sci[0] == '-';
  if (neg) sci.erase(0, 1);
  size_t e = sci.find('e');
  std::string mant = sci.substr(0, e);
  int exp10 = std::stoi(sci.substr(e + 1));
  std::string digits;
  for (char c : mant) if (c != '.') digits.push_back(c);
  int decpt = exp10 + 1;  // position of the decimal point relative to the digit string
  std::string out;
  if (decpt > 16 || decpt < -3) {  // repr switches to exponent form
    out = digits.substr(0, 1);
    if (digits.size() > 1) out += "." + digits.substr(1);
    char eb[16];
    std::snprintf(eb, sizeof eb, "e%c%02d", exp10 < 0 ? '-' : '+', std::abs(exp10));
    out += eb;
  } else if (decpt <= 0) {
    out = "0." + std::string(static_cast<size_t>(-decpt), '0') + digits;
  } else if (static_cast<size_t>(decpt) >= digits.size()) {
    out = digits + std::string(static_cast<size_t>(decpt) - digits.size(), '0') + ".0";
  } else {
    out = digits.substr(0, static_cast<size_t>(decpt)) + "." + digits.substr(static_cast<size_t>(decpt));
  }
  return neg ? "-" + out : out;
}

}  // namespace max::gate::py
