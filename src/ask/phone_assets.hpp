// maxask: the phone web app (web/phone/*) embedded in the exe; the table is generated at build time by gen_phone_assets.cmake.
#pragma once
#include <cstddef>
#include <string_view>

namespace max::ask {

struct PhoneAsset {
  const char* path;  // URL path: "/", "/app.js", ...
  const char* type;  // Content-Type
  const unsigned char* data;
  size_t size;       // 0 = the file did not exist at build time (served as 404)
};
extern const PhoneAsset kPhoneAssets[];
extern const size_t kPhoneAssetCount;

/// The embedded file for an exact URL path (no query), or null.
const PhoneAsset* find_phone_asset(std::string_view path);

}  // namespace max::ask
