#include "ask/phone_upload.hpp"

#include <windows.h>
#include <knownfolders.h>
#include <shlobj.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>

namespace max::ask {

namespace {
bool starts(std::string_view s, std::string_view p) { return s.size() >= p.size() && s.compare(0, p.size(), p) == 0; }

std::string lower(std::string s) {
  for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

/// Valid UTF-8.  With `truncated_tail` a sequence cut off at the end is accepted (the head of a longer file).
bool valid_utf8(std::string_view s, bool truncated_tail = false) {
  for (size_t i = 0; i < s.size();) {
    const auto c = static_cast<unsigned char>(s[i]);
    const size_t n = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 0;
    if (n == 0) return false;
    for (size_t k = 1; k < n && i + k < s.size(); ++k)
      if ((static_cast<unsigned char>(s[i + k]) & 0xC0) != 0x80) return false;
    if (i + n > s.size()) return truncated_tail;
    i += n;
  }
  return true;
}

size_t chars_of(std::string_view s) {
  size_t n = 0;
  for (char c : s)
    if ((static_cast<unsigned char>(c) & 0xC0) != 0x80) ++n;
  return n;
}

/// The first `max_chars` characters of `s` (UTF-8 aware).
std::string clip(std::string_view s, size_t max_chars) {
  size_t n = 0, i = 0;
  for (; i < s.size(); ++i) {
    if ((static_cast<unsigned char>(s[i]) & 0xC0) != 0x80 && n++ == max_chars) break;
  }
  return std::string(s.substr(0, i));
}

bool reserved_device(const std::string& stem) {
  const std::string l = lower(stem);
  if (l == "con" || l == "prn" || l == "aux" || l == "nul") return true;
  return l.size() == 4 && (starts(l, "com") || starts(l, "lpt")) && l[3] >= '1' && l[3] <= '9';
}

bool ext_matches(ImageType t, const std::string& e) {
  switch (t) {
    case ImageType::Jpeg: return e == "jpg" || e == "jpeg" || e == "jpe" || e == "jfif";
    case ImageType::Png: return e == "png";
    case ImageType::Heic: return e == "heic" || e == "heif" || e == "hif";
    case ImageType::Avif: return e == "avif";
    case ImageType::Gif: return e == "gif";
    case ImageType::Webp: return e == "webp";
    case ImageType::Tiff: return e == "tif" || e == "tiff" || e == "dng";
    case ImageType::Bmp: return e == "bmp" || e == "dib";
    default: return false;
  }
}

// Extensions that are never accepted, whatever the bytes (compared on the last extension, case-insensitively).
constexpr std::array<std::string_view, 38> kBlocked = {"exe",  "dll",  "com", "scr", "msi", "msix", "appx", "bat", "cmd",  "ps1",
                                                       "psm1", "vbs", "vbe", "js",  "jse", "wsf",  "wsh",  "hta", "lnk", "url",  "reg",
                                                       "jar",  "cpl", "inf", "scf", "sys", "drv",  "ocx",  "iso", "img", "vhd",  "vhdx",
                                                       "html", "htm", "svg", "xml", "mht", "chm"};
constexpr std::array<std::string_view, 5> kText = {"txt", "csv", "md", "json", "log"};
constexpr std::array<std::string_view, 10> kZipDocs = {"docx", "xlsx", "pptx", "pages", "numbers", "key", "odt", "ods", "odp", "epub"};
constexpr std::array<std::string_view, 3> kOleDocs = {"doc", "xls", "ppt"};
constexpr std::string_view kOle = std::string_view("\xD0\xCF\x11\xE0\xA1\xB1\x1A\xE1", 8);

template <size_t N>
bool one_of(const std::array<std::string_view, N>& set, std::string_view e) {
  return std::find(set.begin(), set.end(), e) != set.end();
}

/// The last extension of a file name: after the last separator, trailing dots and spaces ignored (Windows ignores them too).
std::string last_extension(std::string_view raw) {
  if (const size_t cut = raw.find_last_of("/\\"); cut != std::string_view::npos) raw.remove_prefix(cut + 1);
  while (!raw.empty() && (raw.back() == '.' || raw.back() == ' ')) raw.remove_suffix(1);
  const size_t dot = raw.find_last_of('.');
  return dot == std::string_view::npos ? std::string() : lower(std::string(raw.substr(dot + 1)));
}

/// The cleaned stem and extension (both possibly empty extension) of a raw name.
struct Cleaned {
  std::string stem, ext;
};
Cleaned clean_name(std::string_view raw, std::string_view utc_stamp) {
  std::string n(raw);
  if (!valid_utf8(n))
    for (char& c : n)
      if (static_cast<unsigned char>(c) >= 0x80) c = '_';
  if (const size_t cut = n.find_last_of("/\\"); cut != std::string::npos) n.erase(0, cut + 1);  // base name only
  std::string s;
  for (char c : n) {
    const auto u = static_cast<unsigned char>(c);
    s.push_back(u < 0x20 || u == 0x7F ? '_' : std::strchr("<>:\"/\\|?*", c) && c != 0 ? '_' : c);
  }
  for (size_t p; (p = s.find("..")) != std::string::npos;) s.replace(p, 2, "_");
  while (!s.empty() && (s.back() == '.' || s.back() == ' ')) s.pop_back();
  s.erase(0, s.find_first_not_of(' ') == std::string::npos ? s.size() : s.find_first_not_of(' '));

  Cleaned c{s, {}};
  if (const size_t dot = s.find_last_of('.'); dot != std::string::npos) {
    c.stem = s.substr(0, dot);
    c.ext = lower(s.substr(dot + 1));
  }
  while (!c.stem.empty() && (c.stem.back() == '.' || c.stem.back() == ' ')) c.stem.pop_back();
  if (c.stem.find_first_not_of("_ .") == std::string::npos) c.stem.clear();  // nothing meaningful left
  if (c.stem.empty()) c.stem = "photo-" + std::string(utc_stamp);
  return c;
}

/// Caps the length, avoids reserved device names, and joins stem and extension.
std::string finish_name(std::string stem, const std::string& ext) {
  const std::string dotext = ext.empty() ? std::string() : "." + ext;
  if (reserved_device(stem.substr(0, stem.find('.')))) stem.insert(0, "_");
  const size_t room = 120 > chars_of(dotext) ? 120 - chars_of(dotext) : 1;
  stem = clip(stem, room);
  while (!stem.empty() && (stem.back() == '.' || stem.back() == ' ')) stem.pop_back();
  return stem + dotext;
}
}  // namespace

ImageType sniff_image(std::string_view h) {
  if (starts(h, "\xFF\xD8\xFF")) return ImageType::Jpeg;
  if (starts(h, "\x89PNG\r\n\x1A\n")) return ImageType::Png;
  if (h.size() >= 12 && h.compare(4, 4, "ftyp") == 0) {
    const std::string_view b = h.substr(8, 4);
    for (const char* heic : {"heic", "heix", "hevc", "heim", "heis", "mif1", "msf1"})
      if (b == heic) return ImageType::Heic;
    if (b == "avif") return ImageType::Avif;
    return ImageType::None;
  }
  if (starts(h, "GIF87a") || starts(h, "GIF89a")) return ImageType::Gif;
  if (h.size() >= 12 && starts(h, "RIFF") && h.compare(8, 4, "WEBP") == 0) return ImageType::Webp;
  if (starts(h, std::string_view("II*\0", 4)) || starts(h, std::string_view("MM\0*", 4))) return ImageType::Tiff;
  // BMP: "BM", then the file size, then two reserved 16-bit fields that are zero.
  if (h.size() >= 10 && starts(h, "BM") && h[6] == 0 && h[7] == 0 && h[8] == 0 && h[9] == 0) return ImageType::Bmp;
  return ImageType::None;
}

const char* image_extension(ImageType t) {
  switch (t) {
    case ImageType::Jpeg: return "jpg";
    case ImageType::Png: return "png";
    case ImageType::Heic: return "heic";
    case ImageType::Avif: return "avif";
    case ImageType::Gif: return "gif";
    case ImageType::Webp: return "webp";
    case ImageType::Tiff: return "tif";
    case ImageType::Bmp: return "bmp";
    default: return "";
  }
}

size_t check_bytes(std::string_view raw_name) { return one_of(kText, last_extension(raw_name)) ? kTextCheckBytes : kSniffBytes; }

UploadType classify_upload(std::string_view raw_name, std::string_view h, uint64_t total) {
  const std::string e = last_extension(raw_name);
  // Executable or script magic, and blocked extensions, are refused whatever the bytes or the name say.
  if (starts(h, "MZ") || starts(h, "#!") || one_of(kBlocked, e)) return {};
  if (const ImageType t = sniff_image(h.substr(0, kSniffBytes)); t != ImageType::None) return {UploadKind::Photo, t};
  // Documents: the bytes and the extension must both say the same thing (no guessing).
  const bool doc = (starts(h, "%PDF-") && e == "pdf") || (starts(h, "PK\x03\x04") && one_of(kZipDocs, e)) ||
                   (starts(h, kOle) && one_of(kOleDocs, e)) || (starts(h, "{\\rtf") && e == "rtf");
  if (doc) return {UploadKind::Document, ImageType::None};
  if (one_of(kText, e)) {
    const bool whole = h.size() >= total;  // else the head of a longer file: a UTF-8 sequence may be cut off at the end
    if (h.find('\0') == std::string_view::npos && valid_utf8(h, !whole)) return {UploadKind::Document, ImageType::None};
  }
  return {};
}

std::string url_decode(std::string_view s) {
  auto hex = [](char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; };
  std::string out;
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] == '%' && i + 2 < s.size() && hex(s[i + 1]) >= 0 && hex(s[i + 2]) >= 0) {
      out.push_back(static_cast<char>(hex(s[i + 1]) * 16 + hex(s[i + 2])));
      i += 2;
    } else {
      out.push_back(s[i]);
    }
  }
  return out;
}

std::string safe_upload_name(std::string_view raw, ImageType type, std::string_view utc_stamp) {
  Cleaned c = clean_name(raw, utc_stamp);
  if (!ext_matches(type, c.ext)) c.ext = image_extension(type);
  return finish_name(c.stem, c.ext);
}

std::string safe_document_name(std::string_view raw, std::string_view utc_stamp) {
  const Cleaned c = clean_name(raw, utc_stamp);
  return finish_name(c.stem, c.ext);
}

std::string numbered_name(std::string_view name, int n) {
  if (n <= 1) return std::string(name);
  const size_t dot = name.find_last_of('.');
  const std::string suffix = " (" + std::to_string(n) + ")";
  if (dot == std::string_view::npos || dot == 0) return std::string(name) + suffix;
  return std::string(name.substr(0, dot)) + suffix + std::string(name.substr(dot));
}

bool mark_of_the_web(const std::filesystem::path& file) {
  const std::wstring ads = file.native() + L":Zone.Identifier";
  const HANDLE h = CreateFileW(ads.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h == INVALID_HANDLE_VALUE) return false;
  static constexpr char kZone[] = "[ZoneTransfer]\r\nZoneId=3\r\n";
  DWORD w = 0;
  const bool ok = WriteFile(h, kZone, sizeof(kZone) - 1, &w, nullptr) && w == sizeof(kZone) - 1;
  CloseHandle(h);
  return ok;
}

std::filesystem::path default_uploads_dir() {
  PWSTR p = nullptr;
  if (FAILED(SHGetKnownFolderPath(FOLDERID_Pictures, 0, nullptr, &p)) || !p) {
    CoTaskMemFree(p);
    return {};
  }
  std::filesystem::path r = std::filesystem::path(p) / L"Max uploads";
  CoTaskMemFree(p);
  return r;
}

}  // namespace max::ask
