#include "core/text.hpp"

#include <windows.h>

#include <vector>

namespace max::text {

static WORD ctype1(wchar_t c) {
  WORD t = 0;
  GetStringTypeW(CT_CTYPE1, &c, 1, &t);
  return t;
}

bool is_word_char(wchar_t c) {
  if (c == L'_') return true;
  if (c < 0x80) return (c >= L'0' && c <= L'9') || (c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z');
  if (c >= 0xD800 && c <= 0xDFFF) return false;
  return (ctype1(c) & (C1_ALPHA | C1_DIGIT)) != 0;
}

bool is_digit_char(wchar_t c) {
  if (c < 0x80) return c >= L'0' && c <= L'9';
  if (c >= 0xD800 && c <= 0xDFFF) return false;
  return (ctype1(c) & C1_DIGIT) != 0;
}

bool is_space_char(wchar_t c) {
  if ((c >= 9 && c <= 13) || (c >= 0x1c && c <= 0x20)) return true;
  switch (c) {
    case 0x85: case 0xA0: case 0x1680: case 0x2028: case 0x2029: case 0x202F: case 0x205F: case 0x3000:
      return true;
    default:
      return c >= 0x2000 && c <= 0x200A;
  }
}

wchar_t lower(wchar_t c) {
  if (c < 0x80) return (c >= L'A' && c <= L'Z') ? static_cast<wchar_t>(c + 32) : c;
  if (c >= 0xD800 && c <= 0xDFFF) return c;
  wchar_t out = c;
  CharLowerBuffW(&out, 1);
  return out;
}

std::wstring lower(std::wstring_view s) {
  std::wstring out(s);
  for (auto& c : out) c = lower(c);
  return out;
}

std::wstring strip(std::wstring_view s) {
  size_t a = 0, b = s.size();
  while (a < b && is_space_char(s[a])) ++a;
  while (b > a && is_space_char(s[b - 1])) --b;
  return std::wstring(s.substr(a, b - a));
}

std::wstring rstrip_chars(std::wstring_view s, std::wstring_view chars) {
  size_t b = s.size();
  while (b > 0 && chars.find(s[b - 1]) != std::wstring_view::npos) --b;
  return std::wstring(s.substr(0, b));
}

std::wstring nfc(std::wstring_view s) {
  if (s.empty()) return {};
  bool ascii = true;
  for (wchar_t c : s)
    if (c >= 0x80) { ascii = false; break; }
  if (ascii) return std::wstring(s);
  int n = NormalizeString(NormalizationC, s.data(), static_cast<int>(s.size()), nullptr, 0);
  for (int tries = 0; tries < 4 && n > 0; ++tries) {
    std::vector<wchar_t> buf(static_cast<size_t>(n));
    int got = NormalizeString(NormalizationC, s.data(), static_cast<int>(s.size()), buf.data(), n);
    if (got > 0) return std::wstring(buf.data(), static_cast<size_t>(got));
    if (GetLastError() != ERROR_INSUFFICIENT_BUFFER) break;
    n = -got;
    if (n <= 0) break;
  }
  return std::wstring(s);  // normalization failed: use as is
}

std::wstring collapse_ws(std::wstring_view s) {
  std::wstring out;
  bool pending = false;
  for (wchar_t c : s) {
    if (is_space_char(c)) {
      pending = !out.empty();
    } else {
      if (pending) out.push_back(L' ');
      pending = false;
      out.push_back(c);
    }
  }
  return out;
}

}  // namespace max::text
