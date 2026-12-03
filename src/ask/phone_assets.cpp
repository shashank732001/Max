#include "ask/phone_assets.hpp"

namespace max::ask {

const PhoneAsset* find_phone_asset(std::string_view path) {
  for (size_t i = 0; i < kPhoneAssetCount; ++i)
    if (path == kPhoneAssets[i].path && kPhoneAssets[i].size > 0) return &kPhoneAssets[i];
  return nullptr;
}

}  // namespace max::ask
