// maxapp: DPAPI storage of the remembered memory passphrase (current user, app-specific entropy).  See remember.hpp.
#include "app/remember.hpp"

#include <windows.h>
#include <dpapi.h>  // CryptProtectData / CryptUnprotectData (crypt32)

#include <fstream>
#include <iterator>
#include <system_error>
#include <vector>

#include "core/util.hpp"

namespace max::app {
namespace fs = std::filesystem;
namespace {

constexpr char kFileName[] = "unlock.dpapi";
constexpr char kEntropy[] = "max-assistant-unlock-v1";  // app-specific: other programs' DPAPI blobs do not open here

fs::path blob_path(const fs::path& data_dir) { return data_dir / kFileName; }

struct WipedBytes {
  std::vector<unsigned char> v;
  ~WipedBytes() {
    if (!v.empty()) secure_zero(v.data(), v.size());
  }
};

}  // namespace

bool save_passphrase(const fs::path& data_dir, std::string_view passphrase) {
  if (passphrase.empty()) return false;
  WipedBytes plain;
  plain.v.assign(passphrase.begin(), passphrase.end());
  DATA_BLOB in{static_cast<DWORD>(plain.v.size()), plain.v.data()};
  DATA_BLOB ent{static_cast<DWORD>(sizeof(kEntropy)), reinterpret_cast<BYTE*>(const_cast<char*>(kEntropy))};
  DATA_BLOB out{};
  // No CRYPTPROTECT_LOCAL_MACHINE: only this Windows user can decrypt it.
  if (!CryptProtectData(&in, L"max unlock", &ent, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out)) return false;
  bool ok = false;
  {
    std::error_code ec;
    fs::create_directories(data_dir, ec);
    const fs::path target = blob_path(data_dir);
    fs::path tmp = target;
    tmp += L".tmp";
    {
      std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
      if (f) {
        f.write(reinterpret_cast<const char*>(out.pbData), static_cast<std::streamsize>(out.cbData));
        f.flush();
        ok = f.good();
      }
    }
    if (ok) {
      fs::rename(tmp, target, ec);  // replaces an existing file
      ok = !ec;
    }
    if (!ok) fs::remove(tmp, ec);
  }
  if (out.pbData) {
    SecureZeroMemory(out.pbData, out.cbData);
    LocalFree(out.pbData);
  }
  return ok;
}

std::optional<std::string> load_passphrase(const fs::path& data_dir) {
  std::error_code ec;
  const fs::path p = blob_path(data_dir);
  if (!fs::is_regular_file(p, ec)) return std::nullopt;
  std::vector<unsigned char> blob;
  {
    std::ifstream f(p, std::ios::binary);
    if (!f) return std::nullopt;
    blob.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
  }
  if (blob.empty() || blob.size() > (1u << 20)) return std::nullopt;

  DATA_BLOB in{static_cast<DWORD>(blob.size()), blob.data()};
  DATA_BLOB ent{static_cast<DWORD>(sizeof(kEntropy)), reinterpret_cast<BYTE*>(const_cast<char*>(kEntropy))};
  DATA_BLOB out{};
  if (!CryptUnprotectData(&in, nullptr, &ent, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out)) {
    secure_zero(blob.data(), blob.size());
    return std::nullopt;
  }
  std::optional<std::string> result;
  if (out.pbData && out.cbData > 0) result.emplace(reinterpret_cast<char*>(out.pbData), out.cbData);
  if (out.pbData) {
    SecureZeroMemory(out.pbData, out.cbData);
    LocalFree(out.pbData);
  }
  secure_zero(blob.data(), blob.size());
  return result;
}

void forget_passphrase(const fs::path& data_dir) {
  std::error_code ec;
  fs::remove(blob_path(data_dir), ec);
}

bool unlock_with_remembered(const fs::path& data_dir, const std::function<bool(const std::string&)>& try_unlock) {
  std::optional<std::string> remembered = load_passphrase(data_dir);
  if (!remembered) return false;
  // Only a plain "no" from the vault (the remembered passphrase itself is wrong: stale) deletes the saved copy.  A throw
  // (another instance holds the vault, a throttle from earlier typing, I/O trouble) says nothing about the passphrase: the
  // copy stays and the exception goes to the caller.
  bool ok = false;
  try {
    ok = try_unlock(*remembered);
  } catch (...) {
    if (!remembered->empty()) secure_zero(remembered->data(), remembered->size());
    throw;
  }
  if (!remembered->empty()) secure_zero(remembered->data(), remembered->size());
  if (!ok) forget_passphrase(data_dir);
  return ok;
}

}  // namespace max::app
