// Pure desktop-tool logic: a one-to-one port of the do_* helpers in maxbot/desktop.py (same checks, same result texts).
#include <windows.h>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <map>
#include <set>

#include "desktop/desktop.hpp"

namespace max::desktop {

using nlohmann::json;

// ------------------------------------------------------------------ Python-compatible string helpers

namespace {

std::u32string to_u32(const std::string& s) {
  std::u32string out;
  out.reserve(s.size());
  for (size_t i = 0; i < s.size();) {
    unsigned char c = static_cast<unsigned char>(s[i]);
    char32_t cp;
    int n;
    if (c < 0x80) { cp = c; n = 1; }
    else if ((c >> 5) == 6) { cp = c & 0x1F; n = 2; }
    else if ((c >> 4) == 14) { cp = c & 0x0F; n = 3; }
    else if ((c >> 3) == 30) { cp = c & 0x07; n = 4; }
    else { cp = 0xFFFD; n = 1; }
    for (int k = 1; k < n; ++k) {
      if (i + static_cast<size_t>(k) < s.size()) cp = (cp << 6) | (static_cast<unsigned char>(s[i + static_cast<size_t>(k)]) & 0x3F);
    }
    out.push_back(cp);
    i += static_cast<size_t>(n);
  }
  return out;
}

void append_utf8(std::string& out, char32_t cp) {
  if (cp < 0x80) out += static_cast<char>(cp);
  else if (cp < 0x800) { out += static_cast<char>(0xC0 | (cp >> 6)); out += static_cast<char>(0x80 | (cp & 0x3F)); }
  else if (cp < 0x10000) {
    out += static_cast<char>(0xE0 | (cp >> 12)); out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
    out += static_cast<char>(0x80 | (cp & 0x3F));
  } else {
    out += static_cast<char>(0xF0 | (cp >> 18)); out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
    out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F)); out += static_cast<char>(0x80 | (cp & 0x3F));
  }
}

std::string to_utf8(const std::u32string& s) {
  std::string out;
  for (char32_t cp : s) append_utf8(out, cp);
  return out;
}

/// ASCII digit for a Unicode decimal digit (Nd), like Python's float() accepts; 0 when `c` is not one.
char ascii_digit(char32_t c) {
  if (c < 0x80 || c > 0xFFFF) return 0;
  if (c == 0xB2 || c == 0xB3 || c == 0xB9 || (c >= 0x2070 && c <= 0x209F) || (c >= 0x2460 && c <= 0x24FF) || (c >= 0x2776 && c <= 0x2793))
    return 0;  // superscripts / circled digits are not decimal digits
  wchar_t in = static_cast<wchar_t>(c), out[2] = {0, 0};
  if (FoldStringW(MAP_FOLDDIGITS, &in, 1, out, 2) < 1) return 0;
  return out[0] >= L'0' && out[0] <= L'9' ? static_cast<char>(out[0]) : 0;
}

bool is_py_space(char32_t c) {
  return (c >= 9 && c <= 13) || (c >= 0x1C && c <= 0x20) || c == 0x85 || c == 0xA0 || c == 0x1680 || (c >= 0x2000 && c <= 0x200A) ||
         c == 0x2028 || c == 0x2029 || c == 0x202F || c == 0x205F || c == 0x3000;
}

std::u32string strip32(const std::u32string& s) {
  size_t a = 0, b = s.size();
  while (a < b && is_py_space(s[a])) ++a;
  while (b > a && is_py_space(s[b - 1])) --b;
  return s.substr(a, b - a);
}

std::string py_strip(const std::string& s) { return to_utf8(strip32(to_u32(s))); }

std::string py_lower(const std::string& s) {
  if (std::all_of(s.begin(), s.end(), [](char c) { return static_cast<unsigned char>(c) < 0x80; })) {
    std::string out = s;
    for (char& c : out)
      if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32);
    return out;
  }
  int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
  std::wstring w(static_cast<size_t>(n), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
  CharLowerBuffW(w.data(), static_cast<DWORD>(w.size()));
  int m = WideCharToMultiByte(CP_UTF8, 0, w.data(), n, nullptr, 0, nullptr, nullptr);
  std::string out(static_cast<size_t>(m), '\0');
  WideCharToMultiByte(CP_UTF8, 0, w.data(), n, out.data(), m, nullptr, nullptr);
  return out;
}

std::string trunc_cp(const std::string& s, size_t n) { return cp_prefix(s, n); }

/// Python's repr(float).
std::string py_float_repr(double v) {
  if (v == 0) return std::signbit(v) ? "-0.0" : "0.0";
  char buf[64];
  auto r = std::to_chars(buf, buf + sizeof buf, v, std::chars_format::scientific);
  std::string s(buf, r.ptr);  // d.ddde+XX
  bool neg = s[0] == '-';
  if (neg) s.erase(0, 1);
  size_t e = s.find('e');
  int exp = std::atoi(s.c_str() + e + 1);
  std::string digits;
  for (size_t i = 0; i < e; ++i)
    if (s[i] != '.') digits += s[i];
  std::string out;
  if (exp >= -4 && exp < 16) {
    if (exp >= 0) {
      if (digits.size() <= static_cast<size_t>(exp) + 1) {
        out = digits + std::string(static_cast<size_t>(exp) + 1 - digits.size(), '0') + ".0";
      } else {
        out = digits.substr(0, static_cast<size_t>(exp) + 1) + "." + digits.substr(static_cast<size_t>(exp) + 1);
      }
    } else {
      out = "0." + std::string(static_cast<size_t>(-exp - 1), '0') + digits;
    }
  } else {
    out = digits.substr(0, 1) + (digits.size() > 1 ? "." + digits.substr(1) : "") + "e" + (exp < 0 ? "-" : "+") +
          (std::abs(exp) < 10 ? "0" : "") + std::to_string(std::abs(exp));
  }
  return neg ? "-" + out : out;
}

/// Python str(handle) for the JSON values a tool call can carry.
std::string py_str(const json& j) {
  if (j.is_string()) return j.get<std::string>();
  if (j.is_boolean()) return j.get<bool>() ? "True" : "False";
  if (j.is_number_integer()) return j.dump();
  if (j.is_number_float()) return py_float_repr(j.get<double>());
  return j.dump();
}

/// Python int(text, 0); nullopt when it is not an integer literal (or overflows int64).
std::optional<int64_t> parse_int0(const std::string& text) {
  std::string s = py_strip(text);
  size_t i = 0;
  bool neg = false;
  if (i < s.size() && (s[i] == '+' || s[i] == '-')) neg = s[i++] == '-';
  int base = 10;
  bool prefixed = false;
  if (i + 1 < s.size() && s[i] == '0') {
    char p = static_cast<char>(s[i + 1] | 0x20);
    if (p == 'x') base = 16;
    else if (p == 'o') base = 8;
    else if (p == 'b') base = 2;
    if (base != 10) { i += 2; prefixed = true; }
  }
  if (i >= s.size()) return std::nullopt;
  std::string digits;
  bool last_us = prefixed;  // "0x_1f" is legal, "_1" is not
  bool first = true;
  for (; i < s.size(); ++i) {
    char c = s[i];
    if (c == '_') {
      if (last_us && !(first && prefixed)) return std::nullopt;
      if (first && !prefixed) return std::nullopt;
      last_us = true;
      continue;
    }
    int d = c >= '0' && c <= '9' ? c - '0' : (c | 0x20) >= 'a' && (c | 0x20) <= 'f' ? (c | 0x20) - 'a' + 10 : 99;
    if (d >= base) return std::nullopt;
    digits += c;
    last_us = false;
    first = false;
  }
  if (last_us || digits.empty()) return std::nullopt;
  if (base == 10 && digits.size() > 1 && digits[0] == '0' &&
      std::any_of(digits.begin(), digits.end(), [](char c) { return c != '0'; }))
    return std::nullopt;  // "011" is not valid with base 0
  unsigned long long v = 0;
  for (char c : digits) {
    int d = c >= '0' && c <= '9' ? c - '0' : (c | 0x20) - 'a' + 10;
    if (v > (static_cast<unsigned long long>(INT64_MAX) - static_cast<unsigned long long>(d)) / static_cast<unsigned long long>(base))
      return std::nullopt;
    v = v * static_cast<unsigned long long>(base) + static_cast<unsigned long long>(d);
  }
  return neg ? -static_cast<int64_t>(v) : static_cast<int64_t>(v);
}

std::string stem(const std::string& process) {
  std::string p = py_lower(process);
  return p.size() >= 4 && p.compare(p.size() - 4, 4, ".exe") == 0 ? p.substr(0, p.size() - 4) : p;
}

std::string fg_desc(const std::optional<Foreground>& fg) {
  if (!fg) return "an unknown window";
  return "'" + trunc_cp(fg->title.empty() ? fg->process : fg->title, 60) + "'";
}

std::optional<std::string> opt_str(const json& j) {
  if (j.is_string()) return j.get<std::string>();
  return std::nullopt;
}

Outcome fail(std::string t) { return Outcome{false, std::move(t), {}}; }
Outcome good(std::string t) { return Outcome{true, std::move(t), {}}; }

bool wait_for(Backend& be, const std::function<bool()>& pred, int ms = 1500) {
  const int64_t deadline = be.now_ms() + ms;
  while (true) {
    if (pred()) return true;
    if (be.now_ms() >= deadline) return false;
    be.sleep_ms(50);
  }
}

const std::map<std::string, int>& mods() {
  static const std::map<std::string, int> m{{"ctrl", 0x11}, {"control", 0x11}, {"alt", 0x12}, {"menu", 0x12}, {"shift", 0x10},
                                            {"win", 0x5B}, {"windows", 0x5B}, {"super", 0x5B}, {"meta", 0x5B}, {"cmd", 0x5B}};
  return m;
}
const std::map<std::string, int>& keys() {
  static const std::map<std::string, int> m{
      {"enter", 0x0D}, {"return", 0x0D}, {"esc", 0x1B}, {"escape", 0x1B}, {"tab", 0x09}, {"space", 0x20}, {"backspace", 0x08},
      {"delete", 0x2E}, {"del", 0x2E}, {"insert", 0x2D}, {"ins", 0x2D}, {"home", 0x24}, {"end", 0x23}, {"pageup", 0x21},
      {"pgup", 0x21}, {"pagedown", 0x22}, {"pgdn", 0x22}, {"up", 0x26}, {"down", 0x28}, {"left", 0x25}, {"right", 0x27},
      {"capslock", 0x14}, {"printscreen", 0x2C}, {"prtsc", 0x2C}, {"apps", 0x5D}, {"volumeup", 0xAF}, {"volumedown", 0xAE},
      {"volumemute", 0xAD}, {"mute", 0xAD}, {"playpause", 0xB3}, {"nexttrack", 0xB0}, {"medianext", 0xB0},
      {"prevtrack", 0xB1}, {"previoustrack", 0xB1}, {"mediaprev", 0xB1}, {"mediastop", 0xB2}, {"stop", 0xB2},
      {"browserback", 0xA6}, {"browserforward", 0xA7}, {"browserrefresh", 0xA8}, {"browserhome", 0xAC}};
  return m;
}
const std::map<char, int>& punct() {
  static const std::map<char, int> m{{';', 0xBA}, {'=', 0xBB}, {',', 0xBC}, {'-', 0xBD}, {'.', 0xBE}, {'/', 0xBF},
                                     {'`', 0xC0}, {'[', 0xDB}, {'\\', 0xDC}, {']', 0xDD}, {'\'', 0xDE}};
  return m;
}
bool is_extended(int vk) {
  static const std::set<int> e{0x2D, 0x2E, 0x24, 0x23, 0x21, 0x22, 0x26, 0x28, 0x25, 0x27, 0x5B, 0x5C, 0x5D};
  return e.count(vk) != 0;
}
bool is_mod(int vk) { return vk == 0x11 || vk == 0x12 || vk == 0x10 || vk == 0x5B; }

}  // namespace

size_t cp_length(const std::string& utf8) {
  size_t n = 0;
  for (unsigned char c : utf8)
    if ((c & 0xC0) != 0x80) ++n;
  return n;
}

std::string cp_prefix(const std::string& utf8, size_t n) {
  size_t count = 0, i = 0;
  while (i < utf8.size()) {
    if ((static_cast<unsigned char>(utf8[i]) & 0xC0) != 0x80) {
      if (count == n) break;
      ++count;
    }
    ++i;
  }
  return utf8.substr(0, i);
}

// ------------------------------------------------------------------ volume, matching, keys

int clamp_volume(const json& level) {
  static const char* msg = "volume level must be a number from 0 to 100";
  if (level.is_boolean() || !(level.is_number() || level.is_string())) throw std::invalid_argument(msg);
  double value;
  if (level.is_string()) {
    std::string s;
    for (char32_t c : to_u32(py_strip(level.get<std::string>()))) {
      if (char d = ascii_digit(c)) s += d;
      else append_utf8(s, c);
    }
    std::string t;  // Python float() accepts single underscores between digits
    for (size_t i = 0; i < s.size(); ++i) {
      if (s[i] == '_') {
        if (i == 0 || i + 1 >= s.size() || !std::isdigit(static_cast<unsigned char>(s[i - 1])) ||
            !std::isdigit(static_cast<unsigned char>(s[i + 1])))
          throw std::invalid_argument(msg);
        continue;
      }
      t += s[i];
    }
    if (t.empty() || t.find_first_of("xXpP(") != std::string::npos || std::any_of(t.begin(), t.end(), [](char c) { return static_cast<unsigned char>(c) > 0x7F || std::isspace(static_cast<unsigned char>(c)); }))
      throw std::invalid_argument(msg);
    char* end = nullptr;
    value = std::strtod(t.c_str(), &end);
    if (end == t.c_str() || *end != '\0') throw std::invalid_argument(msg);
  } else {
    value = level.get<double>();
  }
  if (std::isnan(value) || std::isinf(value)) throw std::invalid_argument(msg);
  const double r = std::nearbyint(value);  // round-half-even like Python's round()
  return static_cast<int>(std::max(0.0, std::min(100.0, r)));
}

std::pair<std::optional<Win>, std::string> match_window(const std::vector<Win>& wins, const std::optional<std::string>& query,
                                                        const json& handle) {
  const bool has_handle = !handle.is_null() && !(handle.is_string() && handle.get<std::string>().empty());
  if (has_handle) {
    const std::string hs = py_str(handle);
    auto wanted = parse_int0(hs);
    if (!wanted) {
      if (handle.is_number_integer()) return {std::nullopt, "no visible window has handle " + hs};  // beyond int64
      return {std::nullopt, "'" + hs + "' is not a window handle id"};
    }
    for (const auto& w : wins)
      if (w.hwnd == *wanted) return {w, ""};
    return {std::nullopt, "no visible window has handle " + std::to_string(*wanted)};
  }
  const std::string q = py_lower(py_strip(query.value_or("")));
  if (q.empty()) return {std::nullopt, "give a window handle or a title / program name to look for"};
  const std::string qs = stem(q);
  std::vector<const Win*> exact, starts, inside;
  for (const auto& w : wins) {
    const std::string title = py_lower(w.title);
    if (stem(w.process) == qs) exact.push_back(&w);
    if (title.compare(0, q.size(), q) == 0) starts.push_back(&w);
    if (title.find(q) != std::string::npos || py_lower(w.process).find(q) != std::string::npos) inside.push_back(&w);
  }
  for (const auto* group : {&exact, &starts, &inside})
    if (!group->empty()) return {*group->front(), ""};
  return {std::nullopt, "no visible window matches '" + *query + "'"};
}

int resolve_key(const std::string& token) {
  const std::string t = py_lower(py_strip(token));
  if (auto it = mods().find(t); it != mods().end()) return it->second;
  if (auto it = keys().find(t); it != keys().end()) return it->second;
  if (t.size() == 1 && t[0] >= 'a' && t[0] <= 'z') return t[0] - 32;
  if (t.size() == 1 && t[0] >= '0' && t[0] <= '9') return t[0];
  if (t.size() == 1)
    if (auto it = punct().find(t[0]); it != punct().end()) return it->second;
  if ((t.size() == 2 || t.size() == 3) && t[0] == 'f' &&
      std::all_of(t.begin() + 1, t.end(), [](char c) { return c >= '0' && c <= '9'; })) {
    int n = std::atoi(t.c_str() + 1);
    if (n >= 1 && n <= 24) return 0x70 + n - 1;
  }
  throw std::invalid_argument("unknown key '" + token + "'");
}

std::vector<std::vector<int>> parse_key_sequence(const json& spec) {
  if (!spec.is_string() || py_strip(spec.get<std::string>()).empty()) throw std::invalid_argument("no keys given");
  const std::u32string all = strip32(to_u32(spec.get<std::string>()));
  std::vector<std::string> combos;
  std::u32string cur;
  for (char32_t c : all) {
    if (is_py_space(c) || c == U',') {
      if (!cur.empty()) combos.push_back(to_utf8(cur));
      cur.clear();
    } else {
      cur.push_back(c);
    }
  }
  if (!cur.empty()) combos.push_back(to_utf8(cur));
  std::vector<std::vector<int>> out;
  for (const auto& combo : combos) {
    std::vector<std::string> parts;
    std::string p;
    for (char c : combo) {
      if (c == '+') { if (!p.empty()) parts.push_back(p); p.clear(); }
      else p += c;
    }
    if (!p.empty()) parts.push_back(p);
    if (parts.empty() || (combo.back() == '+' && parts.size() == 1))
      throw std::invalid_argument("cannot read key combination '" + combo + "'");
    std::vector<int> vks;
    for (const auto& part : parts) vks.push_back(resolve_key(part));
    for (size_t i = 0; i + 1 < vks.size(); ++i)
      if (!is_mod(vks[i])) throw std::invalid_argument("only modifiers may precede the last key in '" + combo + "'");
    out.push_back(std::move(vks));
  }
  if (out.empty() || out.size() > 20) throw std::invalid_argument("give between 1 and 20 key combinations");
  return out;
}

std::vector<KeyEvent> combo_events(const std::vector<int>& vks) {
  std::vector<KeyEvent> ev;
  for (int vk : vks) ev.push_back({vk, 0, is_extended(vk) ? EXTENDED : 0});
  for (auto it = vks.rbegin(); it != vks.rend(); ++it) ev.push_back({*it, 0, (is_extended(*it) ? EXTENDED : 0) | KEYUP});
  return ev;
}

std::vector<std::vector<KeyEvent>> text_chunks(const std::string& utf8, int size) {
  const std::u32string text = to_u32(utf8);
  std::vector<std::vector<KeyEvent>> chunks;
  std::vector<KeyEvent> cur;
  int count = 0;
  for (size_t i = 0; i < text.size(); ++i) {
    const char32_t ch = text[i];
    if (ch == U'\r' && i + 1 < text.size() && text[i + 1] == U'\n') continue;
    if (ch == U'\r' || ch == U'\n') {
      for (auto& e : combo_events({0x0D})) cur.push_back(e);
    } else if (ch == U'\t') {
      for (auto& e : combo_events({0x09})) cur.push_back(e);
    } else {
      char16_t units[2];
      int n = 1;
      if (ch >= 0x10000) {
        const char32_t v = ch - 0x10000;
        units[0] = static_cast<char16_t>(0xD800 + (v >> 10));
        units[1] = static_cast<char16_t>(0xDC00 + (v & 0x3FF));
        n = 2;
      } else {
        units[0] = static_cast<char16_t>(ch);
      }
      for (int k = 0; k < n; ++k) {
        cur.push_back({0, units[k], UNICODE_FLAG});
        cur.push_back({0, units[k], UNICODE_FLAG | KEYUP});
      }
    }
    if (++count >= size) {
      chunks.push_back(std::move(cur));
      cur.clear();
      count = 0;
    }
  }
  if (!cur.empty()) chunks.push_back(std::move(cur));
  return chunks;
}

std::pair<int, int> scaled_size(int w, int h, int edge) {
  if (std::max(w, h) <= edge) return {w, h};
  const double k = static_cast<double>(edge) / std::max(w, h);
  return {std::max(1, static_cast<int>(w * k)), std::max(1, static_cast<int>(h * k))};
}

// ------------------------------------------------------------------ the tools' logic

namespace {

std::string check_foreground(Backend& be, std::optional<int64_t> expected) {
  if (!expected || *expected == 0) return {};
  auto fg = be.foreground();
  if (fg && fg->hwnd == *expected) return {};
  return "Refused: the foreground window changed (now " + fg_desc(fg) + "); nothing was sent.";
}

std::string front_report(Backend& be, const std::set<int64_t>& before, std::optional<int64_t> before_fg) {
  const int64_t deadline = be.now_ms() + 2000;
  std::optional<Foreground> shown;
  while (be.now_ms() < deadline) {
    auto wins = be.windows();
    const Win* fg = nullptr;
    std::vector<const Win*> fresh;
    for (const auto& w : wins) {
      if (w.foreground && !fg) fg = &w;
      if (!before.count(w.hwnd)) fresh.push_back(&w);
    }
    const bool fg_is_new = fg && std::any_of(fresh.begin(), fresh.end(), [&](const Win* w) { return w->hwnd == fg->hwnd; });
    if (!fresh.empty() && (!fg || !fg_is_new)) {
      try {
        be.raise_window(fresh[0]->hwnd);
      } catch (const std::exception&) {
      }
      be.sleep_ms(200);
      auto now = be.foreground();
      shown = now;
      if (now && now->hwnd == fresh[0]->hwnd) break;
    } else if (fg && (!fresh.empty() || !before_fg || fg->hwnd != *before_fg)) {
      shown = Foreground{fg->hwnd, fg->process, fg->title, "", fg->pid};
      break;
    }
    be.sleep_ms(150);
  }
  if (!shown) shown = be.foreground();
  if (!shown) return " No window came to the front yet.";
  return " In front now: '" + trunc_cp(shown->title.empty() ? shown->process : shown->title, 70) + "' (" +
         (shown->process.empty() ? "?" : shown->process) + ").";
}

}  // namespace

Outcome do_list(Backend& be) {
  auto wins = be.windows();
  if (wins.empty()) return good("No visible windows.");
  std::string text = "Visible windows (handle | title | program):\n";
  const size_t n = std::min<size_t>(wins.size(), 60);
  for (size_t i = 0; i < n; ++i) {
    const auto& w = wins[i];
    text += std::to_string(w.hwnd) + " | " + trunc_cp(w.title, 80) + " | " + (w.process.empty() ? "?" : w.process) + " pid " +
            std::to_string(w.pid) + (w.foreground ? " [foreground]" : "") + (w.minimized ? " [minimised]" : "") +
            (w.maximized ? " [maximised]" : "");
    if (i + 1 < n) text += "\n";
  }
  if (wins.size() > 60) text += "\n(+" + std::to_string(wins.size() - 60) + " more)";
  return good(text);
}

Outcome do_focus(Backend& be, const json& handle, const json& title) {
  auto [win, why] = match_window(be.windows(), opt_str(title), handle);
  if (!win) return fail("Could not focus: " + why + ".");
  if (win->minimized) be.restore(win->hwnd);
  be.raise_window(win->hwnd);
  const int64_t deadline = be.now_ms() + 600;
  auto fg = be.foreground();
  while ((!fg || fg->hwnd != win->hwnd) && be.now_ms() < deadline) {
    be.sleep_ms(50);
    fg = be.foreground();
  }
  const std::string proc = win->process.empty() ? "?" : win->process;
  if (fg && fg->hwnd == win->hwnd)
    return good("Focused '" + trunc_cp(win->title, 80) + "' (" + proc + ", handle " + std::to_string(win->hwnd) +
                "); it is now in front.");
  return fail("Windows did not let '" + trunc_cp(win->title, 80) + "' come to the front; the window in front is " + fg_desc(fg) +
              ". Try again or ask the user to click it.");
}

Outcome do_close(Backend& be, const json& handle, const json& title) {
  auto [win, why] = match_window(be.windows(), opt_str(title), handle);
  if (!win) return fail("Could not close: " + why + ".");
  be.close(win->hwnd);
  const int64_t hwnd = win->hwnd;
  const std::string proc = win->process.empty() ? "?" : win->process;
  if (wait_for(be, [&] {
        for (const auto& w : be.windows())
          if (w.hwnd == hwnd) return false;
        return true;
      }))
    return good("Closed '" + trunc_cp(win->title, 80) + "' (" + proc + ").");
  return fail("Asked '" + trunc_cp(win->title, 80) +
              "' to close, but it is still open (it may be showing a prompt such as 'Save changes?'). "
              "Look at the screen or list the windows to see what it wants.");
}

Outcome do_window_state(Backend& be, const json& handle, const json& title, const json& state) {
  static const std::map<std::string, std::string> states{
      {"minimize", "minimized"}, {"minimise", "minimized"}, {"minimized", "minimized"}, {"minimised", "minimized"},
      {"maximize", "maximized"}, {"maximise", "maximized"}, {"maximized", "maximized"}, {"maximised", "maximized"},
      {"restore", "restored"},   {"normal", "restored"},    {"restored", "restored"}};
  std::string want;
  if (state.is_string()) {
    auto it = states.find(py_lower(py_strip(state.get<std::string>())));
    if (it != states.end()) want = it->second;
  }
  if (want.empty()) return fail("Invalid state: use 'minimize', 'maximize' or 'restore'.");
  auto [win, why] = match_window(be.windows(), opt_str(title), handle);
  if (!win) return fail("Could not change the window: " + why + ".");
  be.show(win->hwnd, want == "minimized" ? 6 : want == "maximized" ? 3 : 9);
  const int64_t hwnd = win->hwnd;
  auto done = [&] {
    for (const auto& w : be.windows()) {
      if (w.hwnd != hwnd) continue;
      if (want == "minimized") return w.minimized;
      if (want == "maximized") return w.maximized && !w.minimized;
      return !w.minimized && !w.maximized;
    }
    return false;
  };
  if (wait_for(be, done)) return good("'" + trunc_cp(win->title, 80) + "' is now " + want + ".");
  return fail("Asked '" + trunc_cp(win->title, 80) + "' to be " + want + ", but it did not change (some windows cannot be resized).");
}

Outcome do_clipboard(ClipboardBackend& clip, const json& text) {
  if (text.is_null()) {
    const std::string cur = clip.get();
    if (cur.empty()) return good("The clipboard has no text.");
    const size_t n = cp_length(cur);
    const std::string shown = n <= static_cast<size_t>(MAX_TYPE_CHARS) ? cur : cp_prefix(cur, MAX_TYPE_CHARS) + "...";
    return good("Clipboard text (" + std::to_string(n) + " characters):\n" + shown);
  }
  if (!text.is_string()) return fail("Clipboard text must be a string.");
  const std::string& s = text.get_ref<const std::string&>();
  const size_t n = cp_length(s);
  if (n > 100000) return fail("Refused: text is longer than 100000 characters.");
  clip.set(s);
  return good("Clipboard set (" + std::to_string(n) + " characters).");
}

Outcome do_keys(Backend& be, const json& keys_arg, std::optional<int64_t> expected) {
  std::vector<std::vector<int>> seq;
  try {
    seq = parse_key_sequence(keys_arg);
  } catch (const std::invalid_argument& e) {
    return fail(std::string("Invalid keys: ") + e.what() + ".");
  }
  for (const auto& vks : seq) {
    const std::string err = check_foreground(be, expected);
    if (!err.empty()) return fail(err);
    be.send(combo_events(vks));
    be.sleep_ms(20);
  }
  return good("Pressed " + std::to_string(seq.size()) + " key combination" + (seq.size() != 1 ? "s" : "") + ".");
}

Outcome do_type(Backend& be, const json& text, std::optional<int64_t> expected) {
  if (!text.is_string() || text.get_ref<const std::string&>().empty()) return fail("Nothing to type: give some text.");
  const std::string& s = text.get_ref<const std::string&>();
  const size_t len = cp_length(s);
  if (len > static_cast<size_t>(MAX_TYPE_CHARS)) return fail("Refused: text is longer than " + std::to_string(MAX_TYPE_CHARS) + " characters.");
  size_t sent = 0;
  for (const auto& chunk : text_chunks(s)) {
    const std::string err = check_foreground(be, expected);
    if (!err.empty())
      return fail(err + (sent ? " (" + std::to_string(sent) + " of " + std::to_string(len) + " characters were typed before the change.)" : ""));
    be.send(chunk);
    sent += std::min<size_t>(TYPE_CHUNK, len - sent);
    be.sleep_ms(5);
  }
  return good("Typed " + std::to_string(len) + " characters.");
}

Outcome do_open(const Opener& opener, const json& target, const json& args, Backend* be) {
  if (!target.is_string() || py_strip(target.get<std::string>()).empty())
    return fail("Give a program name, a file path, a web address or an ms-settings: link.");
  std::optional<std::string> a;
  if (args.is_array()) {
    std::string joined;
    for (size_t i = 0; i < args.size(); ++i) joined += (i ? " " : "") + py_str(args[i]);
    a = joined;
  } else if (args.is_string()) {
    a = args.get<std::string>();
  } else if (!args.is_null()) {
    return fail("Arguments must be a string.");
  }
  const std::string t = py_strip(target.get<std::string>());
  std::set<int64_t> before;
  std::optional<int64_t> before_fg;
  if (be) {
    try {
      for (const auto& w : be->windows()) before.insert(w.hwnd);
      auto f = be->foreground();
      if (f) before_fg = f->hwnd;
    } catch (const std::exception&) {
      be = nullptr;
    }
  }
  std::optional<std::string> a_stripped;
  if (a && !py_strip(*a).empty()) a_stripped = py_strip(*a);
  if (auto err = opener(t, a_stripped)) return fail("Could not open '" + trunc_cp(t, 80) + "': " + *err + ".");
  std::string note;
  if (be) {
    try {
      note = front_report(*be, before, before_fg);
    } catch (const std::exception&) {
    }
  }
  return good("Opened '" + trunc_cp(t, 80) + "'." + note);
}

Outcome do_volume(VolumeBackend& vol, const json& level, const json& mute) {
  auto describe = [](std::pair<int, bool> v) { return std::to_string(v.first) + "%" + (v.second ? " (muted)" : ""); };
  if (level.is_null() && mute.is_null()) return good("Volume is " + describe(vol.get()) + ".");
  std::string note;
  if (!level.is_null()) {
    int value;
    try {
      value = clamp_volume(level);
    } catch (const std::invalid_argument& e) {
      return fail(std::string("Invalid volume: ") + e.what() + ".");
    }
    if (level.is_number_integer() && !level.is_boolean()) {
      if (level.is_number_unsigned() ? level.get<uint64_t>() != static_cast<uint64_t>(value) : level.get<int64_t>() != value)
        note = " (clamped from " + py_str(level) + ")";
    } else if (level.is_number_float() && static_cast<double>(value) != level.get<double>()) {
      note = " (clamped from " + py_float_repr(level.get<double>()) + ")";
    }
    vol.set_level(value);
  }
  if (!mute.is_null()) {
    if (!mute.is_boolean()) return fail("Invalid mute value: use true or false.");
    vol.set_mute(mute.get<bool>());
  }
  return good("Volume is now " + describe(vol.get()) + note + ".");
}

Outcome do_screenshot(const Grabber& grab, const JpegEncoder& encode, const json& target) {
  std::string mode;
  if (target.is_null() || (target.is_string() && (target == "" || target == "screen" || target == "full"))) mode = "screen";
  else if (target.is_string() && (target == "foreground" || target == "window")) mode = "foreground";
  else return fail("Invalid target: use 'screen' or 'foreground'.");
  GrabResult g = grab(mode);
  if (!g.image) return fail("Screenshot failed: " + g.error + ".");
  const auto [w, h] = scaled_size(g.image->width, g.image->height);
  std::vector<uint8_t> jpeg = encode(*g.image, w, h);
  const bool scaled = w != g.image->width || h != g.image->height;
  Outcome o;
  o.ok = true;
  o.text = std::string("Screenshot of the ") + (mode == "screen" ? "whole screen" : "foreground window") + ": " + std::to_string(w) + "x" +
           std::to_string(h) +
           (scaled ? " (scaled from " + std::to_string(g.image->width) + "x" + std::to_string(g.image->height) + ")." : ".");
  o.images.push_back({base64_encode(jpeg), "image/jpeg"});
  return o;
}

}  // namespace max::desktop
