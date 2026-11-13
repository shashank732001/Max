// maxcore: Unicode text helpers that mimic the Python semantics the ported modules rely on
// (str.lower, str.strip, \w, NFC).  Text is handled as UTF-16 (std::wstring); characters outside the BMP are
// treated as non-word, non-space characters.
#pragma once
#include <string>
#include <string_view>

namespace max::text {

bool is_word_char(wchar_t c);   // like Python's \w: alphanumeric or underscore
bool is_digit_char(wchar_t c);  // like str.isdigit (decimal digits and similar)
bool is_space_char(wchar_t c);  // like str.isspace
wchar_t lower(wchar_t c);
std::wstring lower(std::wstring_view s);
std::wstring strip(std::wstring_view s);                         // whitespace
std::wstring rstrip_chars(std::wstring_view s, std::wstring_view chars);
std::wstring nfc(std::wstring_view s);                           // Unicode normalization form C
std::wstring collapse_ws(std::wstring_view s);                   // " ".join(s.split())

}  // namespace max::text
