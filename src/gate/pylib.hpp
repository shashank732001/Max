// maxgate: faithful ports of the CPython 3.13 library behaviours riskgate.py depends on.
// All strings are UTF-8 std::string; every operation works on code points like Python's str.
// Invalid UTF-8 cannot come from a Python str, so decoding it throws (the gate fails closed on any exception).
#pragma once
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace max::gate::py {

struct ValueError : std::runtime_error {
  using std::runtime_error::runtime_error;
};

using u32string = std::u32string;

u32string decode(std::string_view utf8);       // throws ValueError on ill-formed UTF-8
std::string encode(std::u32string_view s);
size_t len(std::string_view s);                // number of code points
std::string chr(char32_t cp);
/// s[start:stop] with Python slice semantics on code points (negative indices and None via the flags).
std::string slice(std::string_view s, std::optional<long long> start, std::optional<long long> stop = std::nullopt);

// ---- str methods
std::string lower(std::string_view s);
std::string upper(std::string_view s);
std::string casefold(std::string_view s);
bool isprintable(std::string_view s);
bool isspace_cp(char32_t c);
bool isdigit_cp(char32_t c);   // str.isdigit() of one character
bool isalpha_cp(char32_t c);   // str.isalpha() of one character
std::string strip(std::string_view s);                          // str.strip()
std::string strip_chars(std::string_view s, std::string_view chars);   // str.strip(chars)
std::string lstrip_chars(std::string_view s, std::string_view chars);
std::string rstrip_chars(std::string_view s, std::string_view chars);
std::vector<std::string> split_ws(std::string_view s);         // str.split()
std::vector<std::string> split(std::string_view s, std::string_view sep, long long maxsplit = -1);
std::string join(const std::vector<std::string>& parts, std::string_view sep);
std::string replace(std::string_view s, std::string_view from, std::string_view to);
bool starts_with(std::string_view s, std::string_view p);
bool ends_with(std::string_view s, std::string_view p);
bool is_ascii(std::string_view s);
std::string nfkc(std::string_view s);

// ---- difflib.SequenceMatcher(None, a, b).ratio()
double difflib_ratio(std::string_view a, std::string_view b);

// ---- fnmatch.fnmatchcase
bool fnmatchcase(std::string_view name, std::string_view pat);

// ---- ntpath (Windows CPython 3.13)
namespace ntpath {
struct Root { std::string drive, root, tail; };
Root splitroot(std::string_view p);
std::pair<std::string, std::string> splitdrive(std::string_view p);
std::string normpath(std::string_view p);
std::string join(std::string_view a, std::string_view b);
std::string dirname(std::string_view p);
}  // namespace ntpath

// ---- ipaddress
struct IpAddress {
  int version = 0;          // 4 or 6
  uint8_t bytes[16] = {};   // network order (4 or 16 used)
};
std::optional<IpAddress> ip_address(std::string_view s);  // nullopt = ValueError
bool ip_in_network(const IpAddress& a, std::string_view cidr);

// ---- urllib.parse
struct SplitResult {
  std::string scheme, netloc, path, query, fragment;
  std::optional<std::string> hostname() const;
};
SplitResult urlsplit(std::string_view url);  // throws ValueError like urllib
std::string unquote(std::string_view s);

// ---- json.dumps(obj, sort_keys=True) for the audit hash (ensure_ascii, ", " and ": " separators)
std::string json_float_repr(double d);

}  // namespace max::gate::py
